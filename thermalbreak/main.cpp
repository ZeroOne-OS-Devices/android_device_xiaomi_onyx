/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "onyx-thermalbreak"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

using namespace std::chrono_literals;
using android::base::ReadFileToString;
using android::base::unique_fd;
using android::base::WaitForProperty;
using android::base::WriteStringToFile;
using Clock = std::chrono::steady_clock;

// The power HAL sets this to 1 while the LAUNCH mode or an INTERACTION boost is on
// (powerhint.json). Evolution X sends no INTERACTION boost for touches, hence the touchscreen.
static constexpr char kLaunchProp[] = "vendor.powerhal.onyx.interaction";

// mi_thermald reads "boost:1 time:<ms> cpuN:<kHz>..." from here and lifts its limit on the
// cluster of each CPU named to the highest frequency not above the given one, within ~40 ms,
// until the time runs out or "boost:0". This is how stock lifts the normal thermal profile's
// limits while scrolling and launching (odm/etc/thermalbreakboostconfig.xml).
static constexpr char kBoostNode[] = "/sys/devices/virtual/thermal/thermal_message/boost";
static constexpr char kBoardTempNode[] =
        "/sys/devices/virtual/thermal/thermal_message/board_sensor_temp";
// The thermal scenario NotGameTurbo picks. Only the normal one (0, everyday apps) is lifted; the
// game, camera, video and navigation scenarios keep their own limits, which a boost could lower.
static constexpr char kScenarioNode[] = "/sys/devices/virtual/thermal/thermal_message/sconfig";

struct Tier {
    int belowMilliC;
    const char* limits;
};

// The scroll entries of the stock config. The boost overrides mi_thermald's limits for a hot
// phone too (at 43 C the normal profile allowed 1.4..1.8 GHz), so from 45 C up there is none
// and its own limits hold.
static constexpr Tier kTiers[] = {
        {37000, "cpu0:1900800 cpu2:2803200 cpu5:2611200 cpu7:2841600"},
        {39000, "cpu0:1785600 cpu2:2611200 cpu5:2611200 cpu7:2745600"},
        {41000, "cpu0:1516800 cpu2:2438400 cpu5:2438400 cpu7:2630400"},
        {43000, "cpu0:1401600 cpu2:2323200 cpu5:2323200 cpu7:2515200"},
        {45000, "cpu0:1286400 cpu2:2073600 cpu5:2073600 cpu7:2284800"},
};

// The boost is renewed every second while it is wanted, so it ends by itself within a few
// seconds if this daemon dies.
static constexpr int kBoostTimeMs = 3000;
static constexpr auto kRenewInterval = 1s;
// A touch keeps the boost for this long after its last event, which covers a fling.
static constexpr auto kTouchHold = 1500ms;
// While a finger moves, events are read in batches at this interval instead of one by one.
static constexpr auto kTouchBatch = 50ms;

class Booster {
  public:
    void setTouch(bool active) { set(&mTouch, active); }
    void setLaunch(bool active) { set(&mLaunch, active); }

    // Renews the boost and picks the tier again, at most once per kRenewInterval.
    void renew() {
        std::lock_guard<std::mutex> lock(mLock);
        if ((mTouch || mLaunch) && Clock::now() - mLastWrite >= kRenewInterval) applyLocked();
    }

  private:
    void set(bool* flag, bool active) {
        std::lock_guard<std::mutex> lock(mLock);
        if (*flag == active) return;
        *flag = active;
        applyLocked();
    }

    void applyLocked() {
        const char* limits = (mTouch || mLaunch) ? limitsForBoardTemp() : nullptr;
        if (limits) {
            write(android::base::StringPrintf("boost:1 time:%d %s", kBoostTimeMs, limits));
            mBoosting = true;
        } else if (mBoosting) {
            write("boost:0");
            mBoosting = false;
        }
        mLastWrite = Clock::now();
    }

    static const char* limitsForBoardTemp() {
        std::string value;
        if (!ReadFileToString(kScenarioNode, &value) || android::base::Trim(value) != "0") {
            return nullptr;
        }
        int milliC;
        if (!ReadFileToString(kBoardTempNode, &value) ||
            !android::base::ParseInt(android::base::Trim(value), &milliC)) {
            LOG(ERROR) << "Cannot read the board temperature";
            return nullptr;
        }
        for (const auto& tier : kTiers) {
            if (milliC < tier.belowMilliC) return tier.limits;
        }
        return nullptr;
    }

    static void write(const std::string& command) {
        if (!WriteStringToFile(command, kBoostNode)) {
            PLOG(ERROR) << "Failed to write " << kBoostNode;
        }
    }

    std::mutex mLock;
    bool mTouch = false;
    bool mLaunch = false;
    bool mBoosting = false;
    Clock::time_point mLastWrite;
};

#define test_bit(bit, array) ((array)[(bit) / 8] & (1 << ((bit) % 8)))

// The touchscreen is the direct input device that reports multi-touch positions.
static unique_fd openTouchscreen() {
    DIR* dir = opendir("/dev/input");
    if (!dir) {
        PLOG(ERROR) << "Failed to open /dev/input";
        return {};
    }
    unique_fd result;
    while (struct dirent* entry = readdir(dir)) {
        if (strncmp(entry->d_name, "event", 5) != 0) continue;
        std::string path = std::string("/dev/input/") + entry->d_name;
        unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)));
        if (fd < 0) continue;

        uint8_t absBits[ABS_CNT / 8] = {};
        uint8_t propBits[INPUT_PROP_CNT / 8] = {};
        char name[64] = {};
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0 &&
            ioctl(fd, EVIOCGPROP(sizeof(propBits)), propBits) >= 0 &&
            test_bit(ABS_MT_POSITION_X, absBits) && test_bit(INPUT_PROP_DIRECT, propBits)) {
            ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            LOG(INFO) << "Using touchscreen " << name << " at " << path;
            result = std::move(fd);
            break;
        }
    }
    closedir(dir);
    return result;
}

static void watchTouch(Booster* booster) {
    unique_fd fd;
    while ((fd = openTouchscreen()) < 0) std::this_thread::sleep_for(5s);

    struct input_event events[64];
    Clock::time_point lastEvent;
    bool active = false;
    while (true) {
        int timeoutMs = -1;
        if (active) {
            auto left = kTouchHold - (Clock::now() - lastEvent);
            timeoutMs = std::max<int>(
                    0, std::chrono::duration_cast<std::chrono::milliseconds>(left).count());
            timeoutMs = std::min<int>(timeoutMs, 1000);
        }

        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int ret = TEMP_FAILURE_RETRY(poll(&pfd, 1, timeoutMs));
        if (ret < 0) {
            PLOG(ERROR) << "poll failed";
            std::this_thread::sleep_for(1s);
            continue;
        }

        if (ret > 0) {
            bool any = false;
            while (TEMP_FAILURE_RETRY(read(fd, events, sizeof(events))) > 0) any = true;
            if (any) {
                lastEvent = Clock::now();
                if (!active) {
                    active = true;
                    booster->setTouch(true);
                }
                booster->renew();
                std::this_thread::sleep_for(kTouchBatch);
                continue;
            }
        }

        if (active && Clock::now() - lastEvent >= kTouchHold) {
            active = false;
            booster->setTouch(false);
        } else {
            booster->renew();
        }
    }
}

int main() {
    Booster booster;
    std::thread touch(watchTouch, &booster);

    while (true) {
        WaitForProperty(kLaunchProp, "1");
        booster.setLaunch(true);
        while (!WaitForProperty(kLaunchProp, "0", kRenewInterval)) booster.renew();
        booster.setLaunch(false);
    }
}
