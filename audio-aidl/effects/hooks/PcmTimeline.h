#pragma once
#include "StreamEffectRegistry.h"
namespace pbem00::audio::hooks {
// Same equations as system/media/alsa_utils/alsa_device_proxy.c, but timestamp
// describes the FIRST actual block frame, and zero/fallback clocks are forbidden.
Status firstFrameStamp(bool capture, uint32_t rate, uint64_t transferred,
                       uint32_t available, uint32_t kernelBufferFrames, uint32_t blockFrames,
                       int64_t hardwareTimeNs, uint64_t routeGeneration,
                       int64_t uncertaintyNs, PcmStamp*) noexcept;
}
