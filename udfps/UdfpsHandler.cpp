/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.onyx"

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <fstream>
#include <mutex>
#include <thread>

#include <display/drm/mi_disp.h>
#include <touch/xiaomi_touch.h>

#include "UdfpsHandler.h"

#define COMMAND_NIT 10
#define PARAM_NIT_FOD 1
#define PARAM_NIT_NONE 0

#define COMMAND_FOD_PRESS_STATUS 1
#define PARAM_FOD_PRESSED 1
#define PARAM_FOD_RELEASED 0

#define DISP_FEATURE_PATH "/dev/mi_display/disp_feature"
#define TOUCH_DEV_PATH "/dev/xiaomi-touch"

using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;
using namespace std::chrono_literals;

namespace {

static std::shared_ptr<disp_event_resp> parseDispEvent(int fd) {
    disp_event header;
    ssize_t headerSize = read(fd, &header, sizeof(header));
    // read() returns -1 on error; compared as unsigned with sizeof, that passed as a full header
    if (headerSize < static_cast<ssize_t>(sizeof(header))) {
        LOG(ERROR) << "unexpected display event header size: " << headerSize;
        return nullptr;
    }
    // A length below the header would make the copy below write past the allocation
    if (header.length < sizeof(header)) {
        LOG(ERROR) << "invalid display event length: " << header.length;
        return nullptr;
    }

    std::shared_ptr<disp_event_resp> response(static_cast<disp_event_resp*>(malloc(header.length)),
                                              free);
    if (!response) {
        LOG(ERROR) << "failed to allocate memory for display event response";
        return nullptr;
    }
    response->base = header;

    int dataLength = response->base.length - sizeof(response->base);
    if (dataLength < 0) {
        LOG(ERROR) << "invalid data length: " << response->base.length;
        return nullptr;
    }

    ssize_t dataSize = read(fd, &response->data, dataLength);
    if (dataSize < dataLength) {
        LOG(ERROR) << "unexpected display event data size: " << dataSize;
        return nullptr;
    }

    return response;
}

struct disp_base displayBasePrimary = {
        .flag = 0,
        .disp_id = MI_DISP_PRIMARY,
};

// Opens the display feature node and registers for FOD events on it
static android::base::unique_fd openFodEvents() {
    android::base::unique_fd fd(open(DISP_FEATURE_PATH, O_RDWR));
    if (fd < 0) {
        PLOG(ERROR) << "failed to open " << DISP_FEATURE_PATH;
        return {};
    }
    struct disp_event_req displayEventRequest = {
            .base = displayBasePrimary,
            .type = MI_DISP_EVENT_FOD,
    };
    if (ioctl(fd.get(), MI_DISP_IOCTL_REGISTER_EVENT, &displayEventRequest) < 0) {
        PLOG(ERROR) << "failed to register FOD event";
        return {};
    }
    return fd;
}

common_data_t touchDataPrimary = {
        .touch_id = MI_DISP_PRIMARY,
        .cmd = SET_CUR_VALUE,
        .mode = 0,
        .data_len = 1,
        .data_buf = {},
};

}  // anonymous namespace

class XiaomiOnyxUdfpsHandler : public UdfpsHandler {
  public:
    void init(fingerprint_device_t* device) {
        mDevice = device;
        touch_fd_ = android::base::unique_fd(open(TOUCH_DEV_PATH, O_RDWR));
        disp_fd_ = android::base::unique_fd(open(DISP_FEATURE_PATH, O_RDWR));

        ioctl(touch_fd_.get(), TOUCH_IOC_SELECT_TOUCH_ID, MI_DISP_PRIMARY);

        // Thread to listen for fod ui changes
        std::thread([this]() {
            android::base::unique_fd fd;
            while ((fd = openFodEvents()) < 0) std::this_thread::sleep_for(5s);

            struct pollfd dispEventPoll = {
                    .fd = fd.get(),
                    .events = POLLIN,
                    .revents = 0,
            };

            while (true) {
                int rc = poll(&dispEventPoll, 1, -1);
                if (rc < 0) {
                    if (errno != EINTR) {
                        PLOG(ERROR) << "failed to poll " << DISP_FEATURE_PATH;
                        std::this_thread::sleep_for(1s);
                    }
                    continue;
                }

                if (dispEventPoll.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    // poll would return at once from now on and every read fail, so the loop
                    // would spin. Open the node and register for FOD events again.
                    LOG(WARNING) << "lost " << DISP_FEATURE_PATH << ", opening it again";
                    fd.reset();
                    while ((fd = openFodEvents()) < 0) std::this_thread::sleep_for(5s);
                    dispEventPoll.fd = fd.get();
                    continue;
                }

                if (!(dispEventPoll.revents & POLLIN)) {
                    continue;
                }

                std::shared_ptr<disp_event_resp> response = parseDispEvent(fd.get());
                if (!response) {
                    continue;
                }

                if (response->base.type != MI_DISP_EVENT_FOD) {
                    LOG(ERROR) << "unexpected display event: " << response->base.type;
                    continue;
                }

                if (response->base.length <= sizeof(response->base)) {
                    LOG(ERROR) << "FOD event without data";
                    continue;
                }

                int value = response->data[0];
                LOG(DEBUG) << "received data: " << std::bitset<8>(value);

                bool localHbmUiReady = value & LOCAL_HBM_UI_READY;

                mDevice->extCmd(mDevice, COMMAND_NIT,
                                localHbmUiReady ? PARAM_NIT_FOD : PARAM_NIT_NONE);
            }
        }).detach();
    }

    // The finger events come from several threads (the fingerprint HAL callbacks and the binder
    // thread), and one touch ends in several of them (acquired, authenticated, cancel). Taking
    // the lock keeps the touch and display requests in order, and the local HBM is only
    // switched off once per touch, so the panel does not get a second request at the moment the
    // display is changing state.
    void onFingerDown(uint32_t /*x*/, uint32_t /*y*/, float /*minor*/, float /*major*/) {
        std::lock_guard<std::mutex> lock(mLock);
        if (mAuthSuccess) return;
        mFingerDown = true;
        LOG(INFO) << __func__;
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_PRESSED);

        common_data_t data = touchDataPrimary;
        data.mode = THP_FOD_DOWNUP_CTL;
        data.data_buf[0] = 1;
        ioctl(touch_fd_.get(), TOUCH_IOC_COMMON_DATA, &data);

        // Request HBM
        struct disp_local_hbm_req displayLhbmRequest = {
                .base = displayBasePrimary,
                .local_hbm_value = LHBM_TARGET_BRIGHTNESS_WHITE_1000NIT,
        };
        ioctl(disp_fd_.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &displayLhbmRequest);
    }

    void onFingerUp() {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mFingerDown) {
            LOG(INFO) << __func__ << ": already up, skipped";
            return;
        }
        mFingerDown = false;
        LOG(INFO) << __func__;
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_RELEASED);

        common_data_t data = touchDataPrimary;
        data.mode = THP_FOD_DOWNUP_CTL;
        data.data_buf[0] = 0;
        ioctl(touch_fd_.get(), TOUCH_IOC_COMMON_DATA, &data);

        // Disable HBM
        struct disp_local_hbm_req displayLhbmRequest = {
                .base = displayBasePrimary,
                .local_hbm_value = LHBM_TARGET_BRIGHTNESS_OFF_FINGER_UP,
        };
        ioctl(disp_fd_.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &displayLhbmRequest);
    }

    void onAcquired(int32_t result, int32_t vendorCode) {
        LOG(INFO) << __func__ << " result: " << result << " vendorCode: " << vendorCode;
        switch (static_cast<AcquiredInfo>(result)) {
            case AcquiredInfo::GOOD:
            case AcquiredInfo::PARTIAL:
            case AcquiredInfo::INSUFFICIENT:
            case AcquiredInfo::SENSOR_DIRTY:
            case AcquiredInfo::TOO_SLOW:
            case AcquiredInfo::TOO_FAST:
            case AcquiredInfo::TOO_DARK:
            case AcquiredInfo::TOO_BRIGHT:
            case AcquiredInfo::IMMOBILE:
            case AcquiredInfo::LIFT_TOO_SOON:
                onFingerUp();
                break;
            default:
                break;
        }
    }

    void cancel() {
        LOG(INFO) << __func__;
        onFingerUp();
    }

    void onAuthenticationSucceeded() {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mAuthSuccess = true;
        }
        onFingerUp();
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard<std::mutex> lock(mLock);
            mAuthSuccess = false;
        }).detach();
    }

    void onAuthenticationFailed() { onFingerUp(); }

  private:
    fingerprint_device_t* mDevice;
    android::base::unique_fd touch_fd_;
    android::base::unique_fd disp_fd_;
    std::mutex mLock;
    // Both guarded by mLock
    bool mAuthSuccess = false;
    bool mFingerDown = false;
};

static UdfpsHandler* create() {
    return new XiaomiOnyxUdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
