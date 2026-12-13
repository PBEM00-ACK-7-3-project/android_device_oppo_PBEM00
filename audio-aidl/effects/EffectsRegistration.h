// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <aidl/android/hardware/audio/effect/IFactory.h>
#include <memory>
#include <string>
#include <utils/Errors.h>

namespace pbem00::audio::effects {
// Caller owns the one existing Binder pool and retains this reference until exit.
// This registers only IFactory/default; it never registers core or Bluetooth HALs.
android::status_t registerEffectsFactory(
        const std::string& configPath,
        std::shared_ptr<aidl::android::hardware::audio::effect::IFactory>* retainedFactory);
}  // namespace pbem00::audio::effects
