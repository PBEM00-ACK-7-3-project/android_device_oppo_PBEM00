// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "NativeBackend.h"
namespace pbem00::audio::effects {
// SHA-256 of the matching arm64 WebRTC preprocessing engine.
inline constexpr char kModernPreprocessingSha256[] =
    "3fb5ab0cb3b7d083c03a1daa3fdb6dba7c3dddc25ab53a403ef6dc45f75ee6a8";
const PluginSpec& modernNoiseSuppression();
const PluginSpec& modernAcousticEchoCanceler();
} // namespace pbem00::audio::effects
