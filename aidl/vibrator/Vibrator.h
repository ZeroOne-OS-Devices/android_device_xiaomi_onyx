/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <linux/input.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

// One waveform from the haptics driver's RAM, played at a share of the primitive's scale.
struct WaveStep {
    int16_t waveId;
    float gain;
    int32_t durationMs;
};

class Vibrator : public BnVibrator {
  public:
    Vibrator();

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* maxDelayMs) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* supported) override;
    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* durationMs) override;
    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, Effect effect, EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* resonantFreqHz) override;
    ndk::ScopedAStatus getQFactor(float* qFactor) override;
    ndk::ScopedAStatus getFrequencyResolution(float* freqResolutionHz) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* freqMinimumHz) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* supported) override;
    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override;

  private:
    // Ends pending compositions and waits, and returns the generation the next request owns.
    uint64_t cancel();
    // Waits up to ms; false when a newer request (or off) cancelled the wait.
    bool waitFor(uint64_t generation, int32_t ms);
    void completeAfter(uint64_t generation, int32_t ms,
                       const std::shared_ptr<IVibratorCallback>& callback);

    int playWave(uint64_t generation, int16_t waveId, uint16_t magnitude, int32_t* lengthMs);
    int playConstant(uint64_t generation, int32_t timeoutMs);
    void stopConstantLocked();
    int uploadLocked(struct ff_effect* effect, int16_t* slot);
    int writeEvent(uint16_t code, int32_t value);

    void composeThread(uint64_t generation, std::vector<CompositeEffect> composite,
                       std::shared_ptr<IVibratorCallback> callback);

    int mFd = -1;
    std::mutex mDeviceLock;
    int16_t mWaveId = -1;
    int16_t mConstantId = -1;
    std::chrono::steady_clock::time_point mConstantEnd;
    std::atomic<uint16_t> mMagnitude;

    std::mutex mCancelLock;
    std::condition_variable mCancelCv;
    std::atomic<uint64_t> mGeneration = 0;
};

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
