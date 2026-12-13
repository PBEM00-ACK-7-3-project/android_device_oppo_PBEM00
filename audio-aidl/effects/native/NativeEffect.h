// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "NativeBackend.h"
#include <aidl/android/hardware/audio/effect/BnEffect.h>
#include <aidl/android/media/audio/common/AudioUuid.h>

namespace pbem00::audio::effects {
namespace ae = ::aidl::android::hardware::audio::effect;
namespace ac = ::aidl::android::media::audio::common;

// Factory-facing, explicit allowlist. Empty means blocked, not a functional fallback.
std::vector<ac::AudioUuid> querySupportedNativeEffects();
bool isSupportedNativeEffect(const ac::AudioUuid&);
// C entrypoints below use this same list and query the native descriptor before success.
// VendorExtension uses DefaultExtension bytes, strictly LE:
// { magic='PBN1', uint32 parameterId, uint32 valueBytes, uint8 value[valueBytes] }.
// A GET id contains just the 12-byte header; valueBytes must match the manifest rule.
// Capability.vendorExtension has magic='PBC1', count, then {id,size,writable} triples.
// No raw effect_param_t, native pointers, file descriptors, or proprietary command numbers.
inline constexpr uint32_t kVendorPayloadMagic = 0x314e4250;
inline constexpr uint32_t kVendorCapabilityMagic = 0x31434250;
} // namespace pbem00::audio::effects

extern "C" binder_exception_t createEffect(
    const pbem00::audio::effects::ac::AudioUuid*,
    std::shared_ptr<pbem00::audio::effects::ae::IEffect>*);
extern "C" binder_exception_t queryEffect(
    const pbem00::audio::effects::ac::AudioUuid*, pbem00::audio::effects::ae::Descriptor*);
extern "C" binder_exception_t destroyEffect(
    const std::shared_ptr<pbem00::audio::effects::ae::IEffect>&);
