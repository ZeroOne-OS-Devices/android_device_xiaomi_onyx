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
#include <climits>
#include <cstring>
#include <iterator>
#include <mutex>
#include <span>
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
// The back of the phone, where it is held. While scrolling a feed it reads ~4 C above the board
// sensor (38-39 C against 34-35 C).
static constexpr char kThermalDir[] = "/sys/devices/virtual/thermal";
static constexpr char kSkinZoneType[] = "quiet_therm";
// The thermal scenario ZeroEngine picks: 0 normal (everyday apps, and games on Balanced or Battery
// saver), 50 per-normal (Normal but not Normal), 18..20 game (games on Performance). Camera, video and navigation keep their own limits.
static constexpr char kScenarioNode[] = "/sys/devices/virtual/thermal/thermal_message/sconfig";

struct Tier {
    int belowMilliC;
    int goldKHz;  // the cpu2 target in limits
    const char* limits;
};

static constexpr char kGoldMaxNode[] = "/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq";

// Normal profile (everyday apps, and games on Balanced or Battery), by the back of the phone.
// Step down smoothly like stock odm/etc/thermalbreakboostconfig.xml: allow fast race-to-idle
// bursts while the phone is cool (<38.5 C), step through the V/F efficiency knee up to 41.5 C,
// and drop boost completely above 41.5 C so the phone stays cool.
static constexpr Tier kNormalTiers[] = {
        {36500, 2803200, "cpu2:2803200 cpu5:2707200 cpu7:2841600"},
        {38500, 2611200, "cpu2:2611200 cpu5:2611200 cpu7:2745600"},
        {40000, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"},
        {41500, 2208000, "cpu2:2208000 cpu5:2208000 cpu7:2400000"},
};
// App launches in Normal profile keep full burst headroom up to 40.5 C skin, as stock does.
static constexpr Tier kNormalLaunchTiers[] = {
        {40500, 2803200, "cpu2:2803200 cpu5:2707200 cpu7:2841600"},
        {41500, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"},
};
// Normal but not Normal: relaxed skin ceiling (40 C) to avoid micro-stuttering during active feed
static constexpr Tier kNormalPlusTiers[] = {
        {40000, 2803200, "cpu2:2803200 cpu5:2611200 cpu7:2841600"},
};
// A touch that goes on longer than this (scrolling a feed) is no longer boosted in the normal
// profile. AOSP describes touch boost as a short frequency floor after a touch (jank_capacity).
static constexpr auto kTouchBurst = 1800ms;
static constexpr auto kTouchBurstPlus = 2500ms;

// Balanced game profile (sconfig 19 / mgame): keeps thermals cool (~38-40.5 C) in the V/F
// efficiency sweet spot while preventing normal-mode 1.47 GHz drops during gameplay.
static constexpr Tier kBalancedGameTiers[] = {
        {38500, 2611200, "cpu2:2611200 cpu5:2515200 cpu7:2745600"},
        {40500, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"},
        {42000, 2208000, "cpu2:2208000 cpu5:2208000 cpu7:2284800"},
};

// The game profile (Performance mode: sconfig 18 / tgame) allows full clocks up to 39 C board,
// stepping down smoothly through 45 C while touched. Heavy Game (sconfig 20 / yuanshen) is
// intentionally left untouched here because mi_thermald already keeps CPU & GPU unconstrained
// up to 48 C — applying kGameTiers to scenario 20 would cap it downward.
static constexpr Tier kGameTiers[] = {
        {39000, 3014400, "cpu2:3014400 cpu5:2803200 cpu7:3206400"},
        {41000, 2803200, "cpu2:2803200 cpu5:2611200 cpu7:2956800"},
        {43000, 2611200, "cpu2:2611200 cpu5:2515200 cpu7:2745600"},
        {45000, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2630400"},
};

// Ultra Performance (Bypass Everything): unconstrained hardware max clocks
static constexpr Tier kBypassTiers[] = {
        {100000, 3014400, "cpu2:3014400 cpu5:2803200 cpu7:3206400"},
};

// The boost is renewed every second while it is wanted, so it ends by itself within a few
// seconds if this daemon dies.
static constexpr int kBoostTimeMs = 3000;
static constexpr auto kRenewInterval = 1s;
static constexpr auto kScenarioCacheTtl = 1500ms;
// WaitForProperty sometimes reports the end of LAUNCH only when its timeout runs out (measured
// release after 54 ms or ~970 ms with a 1 s timeout), so it waits in short steps.
static constexpr auto kPropertyPoll = 250ms;
// A touch keeps the boost for this long after its last event, which covers a fling.
// 500ms covers full inertial fling at 120Hz without wasting power after finger release.
static constexpr auto kTouchHold = 500ms;
// While a finger moves, events are read in batches at this interval instead of one by one.
static constexpr auto kTouchBatch = 50ms;

class Booster {
  public:
    void setTouch(bool active) { set(&mTouch, active); }
    void setLaunch(bool active) { set(&mLaunch, active); }

    // Renews the boost and picks the tier again, at most once per kRenewInterval, and right away
    // when a touch has gone on past kTouchBurst.
    void renew() {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mTouch && !mLaunch) return;
        const auto now = Clock::now();
        const bool needRenew = now - mLastWrite >= kRenewInterval;
        // Only where a long touch actually ends the boost: in the game scenarios it never does,
        // and checking there would apply on every touch batch (20 times a second).
        const bool maybeSustained = !mSustained && mTouch && !mLaunch &&
                                    canSustain(mCachedScenario) &&
                                    now - mTouchStart >= touchBurst(mCachedScenario);
        if (needRenew || maybeSustained) {
            applyLocked();
        }
    }

  private:
    void set(bool* flag, bool active) {
        std::lock_guard<std::mutex> lock(mLock);
        if (*flag == active) return;
        *flag = active;
        if (active) mScenarioReadTime = {};
        if (flag == &mTouch && active) mTouchStart = Clock::now();
        applyLocked();
    }

    // The scenarios where a touch that goes on past its burst is no longer boosted.
    static bool canSustain(const std::string& scenario) {
        return scenario == "0" || scenario == "50";
    }

    static std::chrono::milliseconds touchBurst(const std::string& scenario) {
        return scenario == "50" ? kTouchBurstPlus : kTouchBurst;
    }

    bool sustainedLocked(const std::string& scenario) const {
        if (!mTouch || mLaunch || !canSustain(scenario)) return false;
        return Clock::now() - mTouchStart >= touchBurst(scenario);
    }

    const std::string& readScenarioLocked(Clock::time_point now) {
        if (mCachedScenario.empty() || now - mScenarioReadTime >= kScenarioCacheTtl) {
            std::string value;
            if (ReadFileToString(kScenarioNode, &value)) {
                mCachedScenario = android::base::Trim(value);
                mScenarioReadTime = now;
            }
        }
        return mCachedScenario;
    }

    void applyLocked() {
        const auto now = Clock::now();
        const std::string& scenario = (mTouch || mLaunch) ? readScenarioLocked(now) : kEmptyScenario;
        mSustained = sustainedLocked(scenario);
        const Tier* tier = (mTouch || mLaunch) ? pickTier(scenario, mLaunch, mSustained) : nullptr;
        // A boost sets the clusters to its targets, so it would lower limits that are higher
        // (e.g. sconfig 18/19 before mi_thermald actually throttles). Only start one where it
        // lifts the gold cluster; if temperature steps down our target tier while a boost is
        // already active, release boost:0 for one cycle so mi_thermald's real ceiling can be
        // re-sampled instead of clamping below it.
        if (tier) {
            if (!mBoosting && currentGoldKHz() >= tier->goldKHz) {
                tier = nullptr;
            } else if (mBoosting && tier->goldKHz < mBoostedGoldKHz) {
                tier = nullptr;
            }
        }
        const char* limits = tier ? tier->limits : nullptr;
        if (limits) {
            write(android::base::StringPrintf("boost:1 time:%d %s", kBoostTimeMs, limits));
            mBoosting = true;
            mBoostedGoldKHz = tier->goldKHz;
        } else if (mBoosting) {
            write("boost:0");
            mBoosting = false;
            mBoostedGoldKHz = 0;
        }
        mLastWrite = now;
    }

    static int currentGoldKHz() {
        std::string value;
        int kHz;
        if (!ReadFileToString(kGoldMaxNode, &value) ||
            !android::base::ParseInt(android::base::Trim(value), &kHz)) {
            return INT32_MAX;
        }
        return kHz;
    }

    static const std::string& skinTempNode() {
        static const std::string node = [] {
            std::string result;
            DIR* dir = opendir(kThermalDir);
            if (!dir) return result;
            while (struct dirent* entry = readdir(dir)) {
                if (strncmp(entry->d_name, "thermal_zone", 12) != 0) continue;
                std::string zone = std::string(kThermalDir) + "/" + entry->d_name;
                std::string type;
                if (ReadFileToString(zone + "/type", &type) &&
                    android::base::Trim(type) == kSkinZoneType) {
                    result = zone + "/temp";
                    break;
                }
            }
            closedir(dir);
            if (result.empty()) LOG(ERROR) << "Cannot find the " << kSkinZoneType << " zone";
            return result;
        }();
        return node;
    }

    static const Tier* pickTier(const std::string& scenario, bool isLaunch, bool sustainedTouch) {
        if (scenario.empty()) return nullptr;
        std::span<const Tier> tiers;
        std::string tempNode;
        if (scenario == "1" || scenario == "11") {
            // Ultra Cool Battery: Suppress all boosts to keep thermals strictly low
            return nullptr;
        } else if (scenario == "0") {
            if (isLaunch) {
                tiers = kNormalLaunchTiers;
            } else {
                if (sustainedTouch) return nullptr;
                tiers = kNormalTiers;
            }
            tempNode = skinTempNode();
        } else if (scenario == "50") {
            // Normal but not Normal (per-normal): Relaxed skin ceiling and longer burst
            if (sustainedTouch) return nullptr;
            tiers = kNormalPlusTiers;
            tempNode = skinTempNode();
        } else if (scenario == "18") {
            tiers = kGameTiers;
            tempNode = kBoardTempNode;
        } else if (scenario == "19") {
            tiers = kBalancedGameTiers;
            tempNode = kBoardTempNode;
        } else if (scenario == "20") {
            // Heavy Game (yuanshen): mi_thermald already leaves CPU & GPU free up to 48 C;
            // do not override with lower kGameTiers caps.
            return nullptr;
        } else if (scenario == "6") {
            // Ultra Performance (Bypass Everything): Unconstrained max clocks
            tiers = kBypassTiers;
            tempNode = kBoardTempNode;
        } else {
            return nullptr;
        }

        std::string value;
        int milliC;
        if (tempNode.empty() || !ReadFileToString(tempNode, &value) ||
            !android::base::ParseInt(android::base::Trim(value), &milliC)) {
            LOG(ERROR) << "Cannot read the temperature from " << tempNode;
            return nullptr;
        }
        for (const auto& tier : tiers) {
            if (milliC < tier.belowMilliC) return &tier;
        }
        return nullptr;
    }

    static void write(const std::string& command) {
        if (!WriteStringToFile(command, kBoostNode)) {
            PLOG(ERROR) << "Failed to write " << kBoostNode;
        }
    }

    static inline const std::string kEmptyScenario;

    std::mutex mLock;
    bool mTouch = false;
    bool mLaunch = false;
    bool mBoosting = false;
    bool mSustained = false;
    int mBoostedGoldKHz = 0;
    std::string mCachedScenario;
    Clock::time_point mScenarioReadTime;
    Clock::time_point mTouchStart;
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

        if (ret > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            // The node is gone (the touch driver registered its input device again). poll would
            // return at once from now on, so drop the boost and look for the touchscreen again.
            LOG(WARNING) << "Lost the touchscreen node, opening it again";
            if (active) {
                active = false;
                booster->setTouch(false);
            }
            fd.reset();
            while ((fd = openTouchscreen()) < 0) std::this_thread::sleep_for(5s);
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
        while (!WaitForProperty(kLaunchProp, "0", kPropertyPoll)) booster.renew();
        booster.setLaunch(false);
    }
}
