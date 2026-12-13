// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "NativeBackend.h"
namespace pbem00::audio::effects {
// Required digest of the Android 16 preprocessing engine.
inline constexpr char kModernPreprocessingSha256[] =
    "b2671137fd255ed2726e34639e32c3c25c255952653054cda525928aa5dffcc2";
const PluginSpec& modernNoiseSuppression();
const PluginSpec& modernAcousticEchoCanceler();
} // namespace pbem00::audio::effects
