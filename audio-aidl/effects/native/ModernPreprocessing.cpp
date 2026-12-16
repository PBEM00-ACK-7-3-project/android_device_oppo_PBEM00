// SPDX-License-Identifier: Apache-2.0
#include "ModernPreprocessing.h"
namespace pbem00::audio::effects {
namespace {
// The unique installed name avoids selecting the old vendor preprocessing file.
constexpr char path[] = "/vendor/lib64/soundfx/libaudio_preprocessing_webrtc.so";
}
const PluginSpec& modernNoiseSuppression() {
    static const PluginSpec spec{
        path,
        {{0x58b4b260,0x8e06,0x11e0,0xaa8e,{0x00,0x02,0xa5,0xd5,0xc5,0x1b}},
         {0xc06c8400,0x8e06,0x11e0,0x9cb6,{0x00,0x02,0xa5,0xd5,0xc5,0x1b}},
         EFFECT_CONTROL_API_VERSION,0x203,0,0,"Noise Suppression","The Android Open Source Project"},
        AUDIO_FORMAT_PCM_16_BIT,{48000},{0x10},{{0,4,true}},16384,0,false,
        100,true,true,kModernPreprocessingSha256,false};
    return spec;
}
const PluginSpec& modernAcousticEchoCanceler() {
    // Each AEC/NS has its OWN private APM session. This intentionally avoids the
    // shared-engine processing barrier; no vendor bundled-equivalence claim.
    // 48k mono and 10ms multiples are adapter integration policy, not an
    // exhaustive assertion about the binary's accepted formats.
    static const PluginSpec spec{
        path,
        {{0x7b491460,0x8d4d,0x11e0,0xbd61,{0x00,0x02,0xa5,0xd5,0xc5,0x1b}},
         {0xbb392ec0,0x8d4d,0x11e0,0xa896,{0x00,0x02,0xa5,0xd5,0xc5,0x1b}},
         EFFECT_CONTROL_API_VERSION,0x203,0,0,"Acoustic Echo Canceler","The Android Open Source Project"},
        AUDIO_FORMAT_PCM_16_BIT,{48000},{0x10},{{0,4,true},{2,4,true}},16384,0,false,
        100,true,false,kModernPreprocessingSha256,true};
    return spec;
}
} // namespace pbem00::audio::effects
