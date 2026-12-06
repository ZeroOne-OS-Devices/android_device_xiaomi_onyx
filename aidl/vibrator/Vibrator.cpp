/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.onyx"

#include "Vibrator.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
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
static constexpr uint16_t kStrongMagnitude = 0x7fff;
static constexpr int32_t kMinGain = 30;
static constexpr int32_t kMaxGain = 128;

static constexpr int32_t kComposeDelayMaxMs = 1000;
static constexpr int32_t kComposeSizeMax = 256;
static constexpr int32_t kDefaultEffectMs = 20;
// The SiH driver starts a RAM waveform 6..14 ms after the request (kernel log of 123 plays,
// median 8 ms), and its stop only waits for the first 10 ms of a waveform. Reported lengths
// and the steps of a composition include this latency, so that the next stop comes after the
// waveform has played out instead of cutting its last few ms.
static constexpr int32_t kStartLatencyMs = 14;
// Gap between the two pulses of Effect::DOUBLE_CLICK (HyperOS alert wave 8 is a single pulse).
static constexpr int32_t kDoubleClickGapMs = 50;

static const char* const kHapticsDevices[] = {"si_haptic", "awinic_haptic", "aw8697_haptic"};

#define test_bit(bit, array) ((array)[(bit) / 8] & (1 << ((bit) % 8)))

// Waveforms in aw8697_haptic.bin, which both drivers load into the chip's RAM. A FF_PERIODIC
// custom effect with ID n plays waveform n. Lengths, and the frequencies of their half cycles
// after the SiH trim (the LRA resonates at ~173 Hz):
//   0 CLICK         14.5 ms  191..339 Hz, kick and brake
//   1 DOUBLE_CLICK  18.9 ms  170..200 Hz, two kicks
//   2 TICK          17.6 ms  105..140 Hz
//   3 THUD, 4 POP   15.8 ms  147..156 Hz (the same waveform)
//   5 HEAVY_CLICK   17.5 ms  144..298 Hz, kick and brake
//   7               12.3 ms  230..284 Hz
// Clicks and ticks (the CLICK, TICK and POP effects, the CLICK, LOW_TICK and LIGHT_TICK
// primitives and the ramps) play waveform 3, the closest to resonance. HyperOS plays it for an
// ordinary tap too (sys.haptic.tap.normal=3 in odm/etc/build.prop), and next to waveform 0 at
// the same gain it is the deeper, fuller click. Waveform 2 below it felt weaker, and waveform 7
// above it too weak for the light ticks of recents scrolling. Primitives leave the lightness to
// the scale.
static constexpr int16_t kWaveTick = 3;
static constexpr int16_t kWaveHeavy = 5;

// A CLICK primitive at this scale or above plays at full gain. Apps send taps as CLICK at
// 0.6..0.7, which the framework's HIGH touch intensity only lifts to 0.73..0.82 (driver gain
// ~102..110 of 128), while HyperOS plays every UI tap at full amplitude. Side by side on the
// phone, the full-gain click was clearly better. Lighter clicks, and the LOW_TICK and LIGHT_TICK
// textures of sliders and recents scrolling, keep their scale.
static constexpr float kFullGainClickScale = 0.5f;

// Lengths of RAM waveforms 0..9, rounded up.
static constexpr int32_t kWaveLengthMs[] = {15, 19, 18, 16, 16, 18, 13, 13, 20, 18};

static const std::vector<WaveStep>& primitiveSteps(CompositePrimitive primitive) {
    static const std::vector<WaveStep> kNone;
    static const std::vector<WaveStep> kClick = {{kWaveTick, 1.0f, 18}};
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
    static const std::vector<WaveStep> kLightTick = {{kWaveTick, 1.0f, 18}};
    static const std::vector<WaveStep> kLowTick = {{kWaveTick, 1.0f, 12}};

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

// The effects are waveforms 0..5 in Effect order, except CLICK, TICK and POP, which play the
// tick waveform, and THUD, which plays the heavy click (chosen by feel: Gboard plays THUD for
// every key).
// HEAVY_CLICK (long press) and DOUBLE_CLICK (reject, alerts) follow HyperOS's own table in
// odm build.prop: sys.haptic.long.press=0 and sys.haptic.alert=8.
static constexpr int16_t kWaveLongPress = 0;
static constexpr int16_t kWaveAlert = 8;
// FrameworkOverlayOnyx sends keyboard keys as TEXTURE_TICK
// and toggles as POP: sys.haptic.keyboard=7 and sys.haptic.switch=9.
static constexpr int16_t kWaveKeyboard = 7;
static constexpr int16_t kWaveSwitch = 9;

static int16_t effectWave(Effect effect) {
    switch (effect) {
        case Effect::HEAVY_CLICK:
            return kWaveLongPress;
        case Effect::DOUBLE_CLICK:
            return kWaveAlert;
        case Effect::THUD:
            return kWaveHeavy;
        case Effect::TEXTURE_TICK:
            return kWaveKeyboard;
        case Effect::POP:
            return kWaveSwitch;
        case Effect::CLICK:
        case Effect::TICK:
            return kWaveTick;
        default:
            return static_cast<int16_t>(effect);
    }
}

static int32_t primitiveDurationMs(CompositePrimitive primitive) {
    int32_t total = 0;
    for (const auto& step : primitiveSteps(primitive)) total += step.durationMs + kStartLatencyMs;
    return total;
}

// Spreads the scale over the drivers' usable gain range, as the QTI HAL does, so that
// primitives at a low scale (toggles, sliders) still play above the floor.
static uint16_t magnitudeForScale(float scale) {
    int32_t gain = kMinGain + static_cast<int32_t>(std::lround(scale * (kMaxGain - kMinGain)));
    return kLightMagnitude + std::clamp(gain, kMinGain, kMaxGain) * 128;
}

// The SiH driver measures the LRA's resonance at probe and trims every RAM waveform to it.
// Stock (Xiaomi's vibratorfeature HAL) replaces that with the factory value, which differs a
// little (1729 against 1749..1751 from the driver on the tested unit), so do the same. The
// Awinic driver takes a trim code in f0_save, not a frequency, so Awinic units keep their own.
static void loadFactoryF0(const std::string& event) {
    static const char kCalDir[] = "/mnt/vendor/persist/haptics/";
    std::string check, value;
    int32_t f0;
    if (!::android::base::ReadFileToString(std::string(kCalDir) + "vib_cal_f0_check", &check) ||
        ::android::base::Trim(check) != "1" ||
        !::android::base::ReadFileToString(std::string(kCalDir) + "vib_cal_f0", &value) ||
        !::android::base::ParseInt(::android::base::Trim(value), &f0, 1600, 1800)) {
        LOG(INFO) << "No usable factory f0 calibration";
        return;
    }

    std::string node = "/sys/class/input/" + event + "/device/device/f0_save";
    if (!::android::base::WriteStringToFile(std::to_string(f0), node)) {
        PLOG(ERROR) << "Failed to write " << node;
        return;
    }
    LOG(INFO) << "Loaded factory f0 " << f0;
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
            if (strcmp(name, "si_haptic") == 0) loadFactoryF0(entry->d_name);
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

// Effects are never removed: the drivers queue a stop on removal and a start on play, and
// when the two run back to back the stop also sees the new effect active and plays it, so
// the waveform played twice (kernel log: 703 plays for 547 requests). Each kind of effect
// reuses one slot instead (a slot keeps its kind), and RAM waveforms stop by themselves; the
// driver ends the previous one before it plays the next.
//
// A constant vibration is stopped explicitly, because the driver holds up any upload until
// its timer has run out.
void Vibrator::stopConstantLocked() {
    if (mFd < 0 || mConstantId < 0) return;
    if (std::chrono::steady_clock::now() >= mConstantEnd) return;
    writeEvent(mConstantId, 0);
    mConstantEnd = {};
}

int Vibrator::uploadLocked(struct ff_effect* effect, int16_t* slot) {
    effect->id = *slot;
    if (ioctl(mFd, EVIOCSFF, effect) < 0) {
        PLOG(ERROR) << "EVIOCSFF failed for effect type " << effect->type;
        return -errno;
    }
    *slot = effect->id;
    return 0;
}

int Vibrator::playWave(uint64_t generation, int16_t waveId, uint16_t magnitude,
                       int32_t* lengthMs) {
    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mGeneration != generation) return -ECANCELED;
    if (mFd < 0) {
        if (lengthMs) *lengthMs = 0;
        return 0;
    }
    stopConstantLocked();

    // The driver returns the play length in data[1] (s) and data[2] (ms).
    int16_t data[3] = {waveId, 0, 0};
    struct ff_effect effect = {};
    effect.type = FF_PERIODIC;
    effect.u.periodic.waveform = FF_CUSTOM;
    effect.u.periodic.magnitude = magnitude;
    effect.u.periodic.custom_data = data;
    effect.u.periodic.custom_len = sizeof(data);
    int ret = uploadLocked(&effect, &mWaveId);
    if (ret) return ret;

    if (lengthMs) {
        *lengthMs = data[1] * 1000 + data[2];
        if (*lengthMs <= 0) *lengthMs = kDefaultEffectMs;
    }
    return writeEvent(mWaveId, 1);
}

int Vibrator::playConstant(uint64_t generation, int32_t timeoutMs) {
    std::lock_guard<std::mutex> lock(mDeviceLock);
    if (mGeneration != generation) return -ECANCELED;
    if (mFd < 0) return 0;
    stopConstantLocked();

    // The drivers ignore the constant level and play at the last FF gain, which an effect
    // or primitive may have changed, so set it again.
    uint16_t magnitude = mMagnitude;
    int ret = writeEvent(FF_GAIN, magnitude);
    if (ret) return ret;

    struct ff_effect effect = {};
    effect.type = FF_CONSTANT;
    effect.u.constant.level = magnitude;
    effect.replay.length = timeoutMs;
    ret = uploadLocked(&effect, &mConstantId);
    if (ret) return ret;
    mConstantEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    return writeEvent(mConstantId, 1);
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
    std::lock_guard<std::mutex> lock(mDeviceLock);
    stopConstantLocked();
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

    // The strengths as on Pixel, spread over the gain range like primitive scales.
    float intensity;
    switch (strength) {
        case EffectStrength::LIGHT:
            intensity = 0.5f;
            break;
        case EffectStrength::MEDIUM:
            intensity = 0.7f;
            break;
        case EffectStrength::STRONG:
            intensity = 1.0f;
            break;
        default:
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    int16_t wave = effectWave(effect);
    int32_t stepMs = kWaveLengthMs[wave] + kStartLatencyMs;
    uint16_t mag = magnitudeForScale(intensity);
    uint64_t generation = cancel();
    if (playWave(generation, wave, mag, nullptr) != 0)
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);

    if (effect == Effect::DOUBLE_CLICK) {
        int32_t totalMs = stepMs * 2 + kDoubleClickGapMs;
        std::thread([self = ref<Vibrator>(), generation, wave, mag, stepMs, callback] {
            if (self->waitFor(generation, stepMs + kDoubleClickGapMs)) {
                if (self->playWave(generation, wave, mag, nullptr) == 0) {
                    self->waitFor(generation, stepMs);
                }
            }
            if (callback && !callback->onComplete().isOk())
                LOG(ERROR) << "Failed to call onComplete";
        }).detach();
        *_aidl_return = totalMs;
        return ndk::ScopedAStatus::ok();
    }

    completeAfter(generation, stepMs, callback);
    *_aidl_return = stepMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,
                     Effect::THUD,  Effect::POP,          Effect::HEAVY_CLICK,
                     Effect::TEXTURE_TICK};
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
        float primitiveScale = e.scale;
        if (e.primitive == CompositePrimitive::CLICK && primitiveScale >= kFullGainClickScale)
            primitiveScale = 1.0f;
        for (const auto& step : primitiveSteps(e.primitive)) {
            float scale = primitiveScale * step.gain;
            if (scale > 0.0f &&
                playWave(generation, step.waveId, magnitudeForScale(scale), nullptr) == -ECANCELED) {
                cancelled = true;
                break;
            }
            if (!waitFor(generation, step.durationMs + kStartLatencyMs)) {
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
