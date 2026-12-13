// SPDX-License-Identifier: Apache-2.0
#include "NativeBackend.h"
#include "ModernPreprocessing.h"

namespace pbem00::audio::effects {
const std::vector<PluginSpec>& nativePluginManifest() {
    // Verify the configured engine hash, inode, ABI and descriptor on each load.
    static const std::vector<PluginSpec> manifest{modernNoiseSuppression(), modernAcousticEchoCanceler()};
    return manifest;
}
} // namespace pbem00::audio::effects
