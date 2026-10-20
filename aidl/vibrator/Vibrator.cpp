/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.onyx"

#include "Vibrator.h"

#include <android-base/logging.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

// The SiH688x and Awinic drivers turn an FF magnitude into a gain of 30..128 with
// (magnitude - 0x3fff) / 128, so 0x3fff and below all play at the floor of 30.
static constexpr uint16_t kLightMagnitude = 0x3fff;
static constexpr uint16_t kMediumMagnitude = 0x5fff;
static constexpr uint16_t kStrongMagnitude = 0x7fff;
static constexpr int32_t kMinGain = 30;
static constexpr int32_t kMaxGain = 128;

static constexpr int32_t kComposeDelayMaxMs = 1000;
static constexpr int32_t kComposeSizeMax = 256;
static constexpr int32_t kDefaultEffectMs = 20;

static const char* const kHapticsDevices[] = {"si_haptic", "awinic_haptic", "aw8697_haptic"};

#define test_bit(bit, array) ((array)[(bit) / 8] & (1 << ((bit) % 8)))

// Waveforms in aw8697_haptic.bin, which both drivers load into the chip's RAM. A FF_PERIODIC
// custom effect with ID n plays waveform n. Measured lengths and main frequency (the LRA
// resonates near 175 Hz):
//   0 CLICK        14.5 ms  ~275 Hz, decaying
//   2 TICK         17.6 ms  ~170 Hz
//   3 THUD         15.8 ms   ~95 Hz
//   4 POP          15.8 ms   ~95 Hz
//   5 HEAVY_CLICK  17.5 ms  ~171 Hz
//   7              12.3 ms  ~203 Hz
// The ~95 Hz waveforms are far below resonance and barely move the motor, so primitives
// use the waveforms near 175 Hz and leave the lightness to the scale.
static constexpr int16_t kWaveClick = 0;
static constexpr int16_t kWaveTick = 2;
static constexpr int16_t kWaveHeavy = 5;
static constexpr int16_t kWaveShort = 7;

static const std::vector<WaveStep>& primitiveSteps(CompositePrimitive primitive) {
    static const std::vector<WaveStep> kNone;
    static const std::vector<WaveStep> kClick = {{kWaveClick, 1.0f, 15}};
    static const std::vector<WaveStep> kThud = {{kWaveHeavy, 1.0f, 18}, {kWaveTick, 0.5f, 18}};
    // The ramps are trains of the resonant tick with a rising or falling gain.
    static const std::vector<WaveStep> kSpin = {
            {kWaveTick, 0.5f, 18}, {kWaveTick, 0.75f, 18}, {kWaveTick, 1.0f, 18},
            {kWaveTick, 1.0f, 18}, {kWaveTick, 0.75f, 18}, {kWaveTick, 0.5f, 18}};
    static const std::vector<WaveStep> kQuickRise = {
            {kWaveTick, 0.3f, 18},  {kWaveTick, 0.45f, 18}, {kWaveTick, 0.6f, 18},
            {kWaveTick, 0.75f, 18}, {kWaveTick, 0.9f, 18},  {kWaveTick, 1.0f, 18}};
    static const std::vector<WaveStep> kSlowRise = [] {
        constexpr int kSteps = 14;
        std::vector<WaveStep> steps;
        for (int i = 0; i < kSteps; i++)
            steps.push_back({kWaveTick, 0.25f + 0.75f * i / (kSteps - 1), 18});
        return steps;
    }();
    static const std::vector<WaveStep> kQuickFall = {
            {kWaveTick, 1.0f, 18}, {kWaveTick, 0.75f, 18}, {kWaveTick, 0.5f, 18},
            {kWaveTick, 0.3f, 18}};
    static const std::vector<WaveStep> kLightTick = {{kWaveShort, 1.0f, 13}};
    static const std::vector<WaveStep> kLowTick = {{kWaveTick, 1.0f, 18}};

    switch (primitive) {
        case CompositePrimitive::CLICK:
            return kClick;
        case CompositePrimitive::THUD:
            return kThud;
        case CompositePrimitive::SPIN:
            return kSpin;
        case CompositePrimitive::QUICK_RISE:
            return kQuickRise;
        case CompositePrimitive::SLOW_RISE:
            return kSlowRise;
        case CompositePrimitive::QUICK_FALL:
            return kQuickFall;
        case CompositePrimitive::LIGHT_TICK:
            return kLightTick;
        case CompositePrimitive::LOW_TICK:
            return kLowTick;
        default:
            return kNone;
    }
}

static int32_t primitiveDurationMs(CompositePrimitive primitive) {
    int32_t total = 0;
    for (const auto& step : primitiveSteps(primitive)) total += step.durationMs;
    return total;
}

// Spreads the scale over the drivers' usable gain range, as the QTI HAL does, so that
// primitives at a low scale (toggles, sliders) still play above the floor.
static uint16_t magnitudeForScale(float scale) {
    int32_t gain = kMinGain + static_cast<int32_t>(std::lround(scale * (kMaxGain - kMinGain)));
    return kLightMagnitude + std::clamp(gain, kMinGain, kMaxGain) * 128;
}

Vibrator::Vibrator() : mMagnitude(kStrongMagnitude) {
    DIR* dir = opendir("/dev/input");
    if (!dir) {
        PLOG(ERROR) << "Failed to open /dev/input";
        return;
    }

    while (struct dirent* entry = readdir(dir)) {
        if (strncmp(entry->d_name, "event", 5) != 0) continue;

        std::string path = std::string("/dev/input/") + entry->d_name;
        int fd = TEMP_FAILURE_RETRY(open(path.c_str(), O_RDWR | O_CLOEXEC));
        if (fd < 0) continue;

        char name[32] = {};
        uint8_t ffBits[FF_CNT / 8] = {};
        bool match = ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
                     std::any_of(std::begin(kHapticsDevices), std::end(kHapticsDevices),
                                 [&](const char* n) { return strcmp(name, n) == 0; }) &&
                     ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits) >= 0 &&
                     test_bit(FF_CUSTOM, ffBits) && test_bit(FF_GAIN, ffBits);
        if (match) {
            LOG(INFO) << "Using " << name << " at " << path;
            mFd = fd;
            break;
        }
        close(fd);
    }
    closedir(dir);

    if (mFd < 0) LOG(ERROR) << "No haptics input device found";
}

uint64_t Vibrator::cancel() {
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(mCancelLock);
        generation = ++mGeneration;
    }
    mCancelCv.notify_all();

    // A RAM waveform lasts at most ~20 ms and stops by itself. The framework calls off() once
    // the length it was told has passed, counted from the request, but the driver starts the
    // waveform 5..17 ms later, so stopping it here cut taps short by varying amounts.
    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mEffectIsConstant) removeEffectLocked();
    return generation;
}

bool Vibrator::waitFor(uint64_t generation, int32_t ms) {
    std::unique_lock<std::mutex> lock(mCancelLock);
    return !mCancelCv.wait_for(lock, std::chrono::milliseconds(ms),
                               [&] { return mGeneration != generation; });
}

void Vibrator::completeAfter(uint64_t generation, int32_t ms,
                             const std::shared_ptr<IVibratorCallback>& callback) {
    if (!callback) return;
    std::thread([self = ref<Vibrator>(), generation, ms, callback] {
        self->waitFor(generation, ms);
        if (!callback->onComplete().isOk()) LOG(ERROR) << "Failed to call onComplete";
    }).detach();
}

int Vibrator::writeEvent(uint16_t code, int32_t value) {
    struct input_event event = {};
    event.type = EV_FF;
    event.code = code;
    event.value = value;
    if (TEMP_FAILURE_RETRY(write(mFd, &event, sizeof(event))) < 0) {
        PLOG(ERROR) << "Failed to write FF event " << code;
        return -errno;
    }
    return 0;
}

void Vibrator::removeEffectLocked() {
    if (mFd < 0 || mEffectId < 0) return;
    if (ioctl(mFd, EVIOCRMFF, mEffectId) < 0) PLOG(ERROR) << "EVIOCRMFF failed";
    mEffectId = -1;
}

int Vibrator::playWave(uint64_t generation, int16_t waveId, uint16_t magnitude,
                       int32_t* lengthMs) {
    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mGeneration != generation) return -ECANCELED;
    if (mFd < 0) {
        if (lengthMs) *lengthMs = 0;
        return 0;
    }
    removeEffectLocked();

    // The driver returns the play length in data[1] (s) and data[2] (ms).
    int16_t data[3] = {waveId, 0, 0};
    struct ff_effect effect = {};
    effect.type = FF_PERIODIC;
    effect.id = -1;
    effect.u.periodic.waveform = FF_CUSTOM;
    effect.u.periodic.magnitude = magnitude;
    effect.u.periodic.custom_data = data;
    effect.u.periodic.custom_len = sizeof(data);
    if (ioctl(mFd, EVIOCSFF, &effect) < 0) {
        PLOG(ERROR) << "EVIOCSFF failed for wave " << waveId;
        return -errno;
    }
    mEffectId = effect.id;
    mEffectIsConstant = false;

    if (lengthMs) {
        *lengthMs = data[1] * 1000 + data[2];
        if (*lengthMs <= 0) *lengthMs = kDefaultEffectMs;
    }
    return writeEvent(mEffectId, 1);
}

int Vibrator::playConstant(uint64_t generation, int32_t timeoutMs) {
    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mGeneration != generation) return -ECANCELED;
    if (mFd < 0) return 0;
    removeEffectLocked();

    // The drivers ignore the constant level and play at the last FF gain, which an effect
    // or primitive may have changed, so set it again.
    uint16_t magnitude = mMagnitude;
    int ret = writeEvent(FF_GAIN, magnitude);
    if (ret) return ret;

    struct ff_effect effect = {};
    effect.type = FF_CONSTANT;
    effect.id = -1;
    effect.u.constant.level = magnitude;
    effect.replay.length = timeoutMs;
    if (ioctl(mFd, EVIOCSFF, &effect) < 0) {
        PLOG(ERROR) << "EVIOCSFF failed for constant effect";
        return -errno;
    }
    mEffectId = effect.id;
    mEffectIsConstant = true;
    return writeEvent(mEffectId, 1);
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK;
    *_aidl_return |= IVibrator::CAP_PERFORM_CALLBACK;
    *_aidl_return |= IVibrator::CAP_AMPLITUDE_CONTROL;
    *_aidl_return |= IVibrator::CAP_COMPOSE_EFFECTS;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    cancel();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs <= 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);

    uint64_t generation = cancel();
    if (playConstant(generation, timeoutMs) != 0)
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);

    completeAfter(generation, timeoutMs, callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    std::vector<Effect> supported;
    getSupportedEffects(&supported);
    if (std::find(supported.begin(), supported.end(), effect) == supported.end())
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);

    uint16_t magnitude;
    switch (strength) {
        case EffectStrength::LIGHT:
            magnitude = kLightMagnitude;
            break;
        case EffectStrength::MEDIUM:
            magnitude = kMediumMagnitude;
            break;
        case EffectStrength::STRONG:
            magnitude = kStrongMagnitude;
            break;
        default:
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    // The supported effects are waveforms 0..5, in Effect order.
    int32_t lengthMs = 0;
    uint64_t generation = cancel();
    if (playWave(generation, static_cast<int16_t>(effect), magnitude, &lengthMs) != 0)
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);

    completeAfter(generation, lengthMs, callback);
    *_aidl_return = lengthMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,
                     Effect::THUD,  Effect::POP,          Effect::HEAVY_CLICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f)
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);

    uint16_t magnitude =
            kLightMagnitude + std::lround(amplitude * (kStrongMagnitude - kLightMagnitude));
    mMagnitude = magnitude;

    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mFd >= 0 && writeEvent(FF_GAIN, magnitude) != 0)
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool /* enabled */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = kComposeDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = kComposeSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    *supported = {CompositePrimitive::NOOP,       CompositePrimitive::CLICK,
                  CompositePrimitive::THUD,       CompositePrimitive::SPIN,
                  CompositePrimitive::QUICK_RISE, CompositePrimitive::SLOW_RISE,
                  CompositePrimitive::QUICK_FALL, CompositePrimitive::LIGHT_TICK,
                  CompositePrimitive::LOW_TICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    std::vector<CompositePrimitive> supported;
    getSupportedPrimitives(&supported);
    if (std::find(supported.begin(), supported.end(), primitive) == supported.end())
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);

    *durationMs = primitiveDurationMs(primitive);
    return ndk::ScopedAStatus::ok();
}

void Vibrator::composeThread(uint64_t generation, std::vector<CompositeEffect> composite,
                             std::shared_ptr<IVibratorCallback> callback) {
    for (const auto& e : composite) {
        if (e.delayMs > 0 && !waitFor(generation, e.delayMs)) break;

        bool cancelled = false;
        for (const auto& step : primitiveSteps(e.primitive)) {
            float scale = e.scale * step.gain;
            if (scale > 0.0f &&
                playWave(generation, step.waveId, magnitudeForScale(scale), nullptr) == -ECANCELED) {
                cancelled = true;
                break;
            }
            if (!waitFor(generation, step.durationMs)) {
                cancelled = true;
                break;
            }
        }
        if (cancelled) break;
    }

    if (callback && !callback->onComplete().isOk()) LOG(ERROR) << "Failed to call onComplete";
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.size() > kComposeSizeMax)
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);

    std::vector<CompositePrimitive> supported;
    getSupportedPrimitives(&supported);
    for (const auto& e : composite) {
        if (e.delayMs < 0 || e.delayMs > kComposeDelayMaxMs)
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        if (e.scale < 0.0f || e.scale > 1.0f)
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        if (std::find(supported.begin(), supported.end(), e.primitive) == supported.end())
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    uint64_t generation = cancel();
    std::thread([self = ref<Vibrator>(), generation, composite, callback] {
        self->composeThread(generation, composite, callback);
    }).detach();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* /* _aidl_return */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t /* id */, Effect /* effect */,
                                            EffectStrength /* strength */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t /* id */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* /* resonantFreqHz */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getQFactor(float* /* qFactor */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* /* freqResolutionHz */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* /* freqMinimumHz */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* /* _aidl_return */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* /* durationMs */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* /* maxSize */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* /* supported */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& /* composite */,
                                         const std::shared_ptr<IVibratorCallback>& /* callback */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
