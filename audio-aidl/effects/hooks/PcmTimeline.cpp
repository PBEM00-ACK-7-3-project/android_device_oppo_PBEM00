#include "PcmTimeline.h"
#include <limits>
namespace pbem00::audio::hooks {
Status firstFrameStamp(bool capture, uint32_t rate, uint64_t transferred,
                       uint32_t available, uint32_t kernelFrames, uint32_t frames,
                       int64_t ns, uint64_t generation, int64_t uncertainty, PcmStamp* out) noexcept {
    if (!out || !rate || rate > 384000 || !frames || !kernelFrames || available > kernelFrames ||
        ns <= 0 || !generation || uncertainty < 0 ||
        transferred > uint64_t(std::numeric_limits<int64_t>::max()) - kernelFrames)
        return Status::Invalid;
    if (capture && transferred < frames) return Status::Underflow;
    // Before playback write, firstFrame=transferred and hardwareFrame=transferred-kernel+avail.
    // After capture read, firstFrame=transferred-frames and hardwareFrame=transferred+avail.
    const int64_t first = static_cast<int64_t>(transferred) - (capture ? frames : 0);
    const int64_t deltaFrames = capture ? -int64_t(frames) - available : int64_t(kernelFrames) - available;
    const int64_t offset = deltaFrames * 1000000000 / rate;
    if ((offset < 0 && ns <= -offset) ||
        (offset > 0 && ns > std::numeric_limits<int64_t>::max() - offset)) return Status::Invalid;
    *out = {ns + offset, first, ClockDomain::Monotonic,
            capture ? TimestampKind::HardwareCapture : TimestampKind::HardwarePresentation,
            uncertainty, generation};
    return Status::Ok;
}
}
