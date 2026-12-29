// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Controller.h"

#include <aidl/android/hardware/vibrator/BnVibrator.h>

#include <memory>
#include <vector>

namespace pbem00::vibrator {
namespace hal = ::aidl::android::hardware::vibrator;

// Complete android.hardware.vibrator frozen V4 IVibrator surface. ERM only:
// callbacks + on() amplitude; no composition/frequency/vendor capabilities.
class Vibrator final : public hal::BnVibrator {
  public:
    Vibrator();
    ndk::ScopedAStatus getCapabilities(int32_t* capabilities) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<hal::IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(hal::Effect effect, hal::EffectStrength strength,
                               const std::shared_ptr<hal::IVibratorCallback>& callback,
                               int32_t* durationMs) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<hal::Effect>* effects) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* maxDelayMs) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedPrimitives(std::vector<hal::CompositePrimitive>* supported) override;
    ndk::ScopedAStatus getPrimitiveDuration(hal::CompositePrimitive primitive,
                                            int32_t* durationMs) override;
    ndk::ScopedAStatus compose(const std::vector<hal::CompositeEffect>& composite,
                               const std::shared_ptr<hal::IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<hal::Effect>* effects) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, hal::Effect effect,
                                      hal::EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* frequencyHz) override;
    ndk::ScopedAStatus getQFactor(float* qFactor) override;
    ndk::ScopedAStatus getFrequencyResolution(float* resolutionHz) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* minimumHz) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* amplitudes) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<hal::Braking>* supported) override;
    ndk::ScopedAStatus composePwle(const std::vector<hal::PrimitivePwle>& composite,
                                   const std::shared_ptr<hal::IVibratorCallback>& callback) override;
    ndk::ScopedAStatus performVendorEffect(
            const hal::VendorEffect& effect,
            const std::shared_ptr<hal::IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getFrequencyToOutputAccelerationMap(
            std::vector<hal::FrequencyAccelerationMapEntry>* entries) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) override;
    ndk::ScopedAStatus getPwleV2CompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) override;
    ndk::ScopedAStatus composePwleV2(
            const hal::CompositePwleV2& composite,
            const std::shared_ptr<hal::IVibratorCallback>& callback) override;

  private:
    Controller controller_;
};

}  // namespace pbem00::vibrator
