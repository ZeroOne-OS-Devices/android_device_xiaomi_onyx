/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.touch-service.onyx"

#include <aidl/vendor/lineage/touch/BnGloveMode.h>
#include <aidl/vendor/lineage/touch/BnHighTouchPollingRate.h>
#include <aidl/vendor/xiaomi/hw/touchfeature/ITouchFeature.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <mutex>
#include <thread>

using aidl::vendor::lineage::touch::BnGloveMode;
using aidl::vendor::lineage::touch::BnHighTouchPollingRate;
using aidl::vendor::xiaomi::hw::touchfeature::ITouchFeature;

// Both features go through Xiaomi's touchfeature HAL, the same way ZeroEngine drives the touch
// game mode (xiaomi_touch.h mode ids).
static constexpr int kTouchId = 0;
static constexpr int kModeGame = 0;              // Touch_Game_Mode
static constexpr int kModeGloveStatus = 101;     // TOUCH_CLOUD_MODE_GLOVE_STATUS
static constexpr int kModeSuperReport = 202;
static constexpr int kModeThpReportRate = 1011;  // THP_REPORT_RATE
static constexpr int kRateDefault = 120;
static constexpr int kRateHigh = 240;

class TouchFeature {
  public:
    void setGlove(bool enabled) {
        std::lock_guard<std::mutex> lock(mLock);
        mGlove = enabled;
        applyGloveLocked();
    }

    // The THP picks its report rate from the touch mode (rate_normal in the normal one), so a
    // report rate command alone has no effect outside the game mode. The high rate turns the
    // game mode on, like a game in ZeroEngine does.
    void setHighRate(bool enabled) {
        std::lock_guard<std::mutex> lock(mLock);
        mHighRate = enabled;
        applyHighRateLocked();
    }

    bool glove() {
        std::lock_guard<std::mutex> lock(mLock);
        return mGlove;
    }

    bool highRate() {
        std::lock_guard<std::mutex> lock(mLock);
        return mHighRate;
    }

  private:
    std::shared_ptr<ITouchFeature> halLocked() {
        if (mHal) return mHal;
        const std::string instance = std::string(ITouchFeature::descriptor) + "/default";
        mHal = ITouchFeature::fromBinder(
                ndk::SpAIBinder(AServiceManager_waitForService(instance.c_str())));
        if (!mHal) {
            LOG(ERROR) << "Cannot get " << instance;
            return nullptr;
        }
        mDeath = ndk::ScopedAIBinder_DeathRecipient(AIBinder_DeathRecipient_new(onHalDied));
        AIBinder_linkToDeath(mHal->asBinder().get(), mDeath.get(), this);
        return mHal;
    }

    // touchfeature forgets the modes when it restarts, so send them again.
    static void onHalDied(void* cookie) {
        auto* self = static_cast<TouchFeature*>(cookie);
        LOG(WARNING) << "touchfeature died";
        std::thread([self] {
            std::lock_guard<std::mutex> lock(self->mLock);
            self->mHal = nullptr;
            if (self->mGlove) self->applyGloveLocked();
            if (self->mHighRate) self->applyHighRateLocked();
        }).detach();
    }

    void setModeLocked(int mode, int value) {
        auto hal = halLocked();
        if (!hal) return;
        int32_t result;
        auto status = hal->setModeValue(kTouchId, mode, value, &result);
        if (!status.isOk()) {
            LOG(ERROR) << "setModeValue(" << mode << ", " << value
                       << ") failed: " << status.getDescription();
        }
    }

    void applyGloveLocked() { setModeLocked(kModeGloveStatus, mGlove ? 1 : 0); }

    void applyHighRateLocked() {
        setModeLocked(kModeGame, mHighRate ? 1 : 0);
        setModeLocked(kModeThpReportRate, mHighRate ? kRateHigh : kRateDefault);
        setModeLocked(kModeSuperReport, mHighRate ? 1 : 0);
    }

    std::mutex mLock;
    std::shared_ptr<ITouchFeature> mHal;
    ndk::ScopedAIBinder_DeathRecipient mDeath;
    bool mGlove = false;
    bool mHighRate = false;
};

class GloveMode : public BnGloveMode {
  public:
    explicit GloveMode(TouchFeature* touch) : mTouch(touch) {}

    ndk::ScopedAStatus getEnabled(bool* _aidl_return) override {
        *_aidl_return = mTouch->glove();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setEnabled(bool enabled) override {
        mTouch->setGlove(enabled);
        return ndk::ScopedAStatus::ok();
    }

  private:
    TouchFeature* mTouch;
};

class HighTouchPollingRate : public BnHighTouchPollingRate {
  public:
    explicit HighTouchPollingRate(TouchFeature* touch) : mTouch(touch) {}

    ndk::ScopedAStatus getEnabled(bool* _aidl_return) override {
        *_aidl_return = mTouch->highRate();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setEnabled(bool enabled) override {
        mTouch->setHighRate(enabled);
        return ndk::ScopedAStatus::ok();
    }

  private:
    TouchFeature* mTouch;
};

int main() {
    // One binder pool thread in addition to the main thread so AIBinder_linkToDeath on
    // ITouchFeature/default can always be delivered and cached cleanly by libbinder.
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();

    static TouchFeature touch;

    auto glove = ndk::SharedRefBase::make<GloveMode>(&touch);
    const std::string gloveInstance = std::string(GloveMode::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(glove->asBinder().get(), gloveInstance.c_str());
    CHECK_EQ(status, STATUS_OK) << "Failed to add service " << gloveInstance << " " << status;

    auto htpr = ndk::SharedRefBase::make<HighTouchPollingRate>(&touch);
    const std::string htprInstance = std::string(HighTouchPollingRate::descriptor) + "/default";
    status = AServiceManager_addService(htpr->asBinder().get(), htprInstance.c_str());
    CHECK_EQ(status, STATUS_OK) << "Failed to add service " << htprInstance << " " << status;

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
