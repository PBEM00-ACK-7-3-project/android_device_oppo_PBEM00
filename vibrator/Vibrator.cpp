// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "VibratorPBEM00"
#include "Vibrator.h"

#include "Evdev.h"

#include <android/binder_status.h>
#include <log/log.h>

#include <cerrno>
#include <cstring>

namespace pbem00::vibrator {
namespace {

ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus status(int error) {
    if (error == 0) return ndk::ScopedAStatus::ok();
    if (error == EINVAL) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    if (error == EOPNOTSUPP) return unsupported();
    ALOGE("Vibrator operation failed: %s (%d)", strerror(error), error);
    return ndk::ScopedAStatus::fromServiceSpecificError(error);
}

Controller::Callback completion(const std::shared_ptr<hal::IVibratorCallback>& callback) {
    if (!callback) return {};
    return [callback] {
        const auto result = callback->onComplete();
        if (!result.isOk()) ALOGW("onComplete failed: %s", result.getDescription().c_str());
    };
}

}  // namespace

Vibrator::Vibrator()
    : controller_(std::make_unique<EvdevBackend>(), [](int error) {
          ALOGE("Vibrator playback canceled after backend error: %s (%d)", strerror(error), error);
      }) {}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* capabilities) {
    *capabilities = CAP_ON_CALLBACK | CAP_PERFORM_CALLBACK | CAP_AMPLITUDE_CONTROL;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    return status(controller_.off());
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                               const std::shared_ptr<hal::IVibratorCallback>& callback) {
    return status(controller_.on(timeoutMs, completion(callback)));
}

ndk::ScopedAStatus Vibrator::perform(hal::Effect effect, hal::EffectStrength strength,
                                    const std::shared_ptr<hal::IVibratorCallback>& callback,
                                    int32_t* durationMs) {
    *durationMs = 0;
    Effect selected;
    switch (effect) {
        case hal::Effect::CLICK: selected = Effect::Click; break;
        case hal::Effect::TICK: selected = Effect::Tick; break;
        case hal::Effect::HEAVY_CLICK: selected = Effect::HeavyClick; break;
        case hal::Effect::DOUBLE_CLICK: selected = Effect::DoubleClick; break;
        case hal::Effect::THUD: selected = Effect::Thud; break;
        case hal::Effect::POP: selected = Effect::Pop; break;
        default: return unsupported();
    }
    Strength level;
    switch (strength) {
        case hal::EffectStrength::LIGHT: level = Strength::Light; break;
        case hal::EffectStrength::MEDIUM: level = Strength::Medium; break;
        case hal::EffectStrength::STRONG: level = Strength::Strong; break;
        default: return unsupported();
    }
    return status(controller_.perform(selected, level, completion(callback), durationMs));
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<hal::Effect>* effects) {
    *effects = {hal::Effect::CLICK, hal::Effect::TICK, hal::Effect::HEAVY_CLICK,
                hal::Effect::DOUBLE_CLICK, hal::Effect::THUD, hal::Effect::POP};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    return status(controller_.setAmplitude(amplitude));
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<hal::CompositePrimitive>* supported) {
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(hal::CompositePrimitive, int32_t* durationMs) {
    *durationMs = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<hal::CompositeEffect>&,
                                    const std::shared_ptr<hal::IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<hal::Effect>* effects) {
    effects->clear();
    return unsupported();
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t, hal::Effect, hal::EffectStrength) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* frequencyHz) {
    *frequencyHz = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getQFactor(float* qFactor) {
    *qFactor = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* resolutionHz) {
    *resolutionHz = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* minimumHz) {
    *minimumHz = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* amplitudes) {
    amplitudes->clear();
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* durationMs) {
    *durationMs = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<hal::Braking>* supported) {
    supported->clear();
    return unsupported();
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<hal::PrimitivePwle>&,
                                        const std::shared_ptr<hal::IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(const hal::VendorEffect&,
                                                const std::shared_ptr<hal::IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<hal::FrequencyAccelerationMapEntry>* entries) {
    entries->clear();
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) {
    *maxDurationMs = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2CompositionSizeMax(int32_t* maxSize) {
    *maxSize = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) {
    *minDurationMs = 0;
    return unsupported();
}

ndk::ScopedAStatus Vibrator::composePwleV2(const hal::CompositePwleV2&,
                                          const std::shared_ptr<hal::IVibratorCallback>&) {
    return unsupported();
}

}  // namespace pbem00::vibrator
