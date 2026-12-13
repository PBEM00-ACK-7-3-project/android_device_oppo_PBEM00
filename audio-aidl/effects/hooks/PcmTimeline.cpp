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
void CaptureTimeline::reset(uint32_t rate) noexcept {
    std::lock_guard lock(mMutex);
    mProduced = 0; mConsumed = 0; mHead = mCount = 0; mRate = rate;
}
void CaptureTimeline::produced(uint32_t frames, const PcmStamp& stamp) noexcept {
    const uint64_t first = mProduced.fetch_add(frames, std::memory_order_acq_rel);
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock() || !frames || mCount == mEntries.size()) return;
    mEntries[(mHead + mCount++) % mEntries.size()] = {first, frames, stamp};
}
Status CaptureTimeline::consumed(uint32_t frames, PcmStamp* out) noexcept {
    const uint64_t first = mConsumed;
    mConsumed += frames;
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    if (!out || !frames || !mRate) return Status::Invalid;
    while (mCount && mEntries[mHead].first + mEntries[mHead].frames <= first) {
        mHead = (mHead + 1) % mEntries.size(); --mCount;
    }
    if (!mCount || mEntries[mHead].first > first) return Status::Underflow;
    const auto& start = mEntries[mHead];
    const uint32_t offset = first - start.first;
    uint64_t next = start.first + start.frames;
    const uint64_t end = first + frames;
    for (size_t i = 1; next < end && i < mCount; ++i) {
        const auto& entry = mEntries[(mHead + i) % mEntries.size()];
        if (entry.first != next || entry.stamp.routeGeneration != start.stamp.routeGeneration ||
            entry.stamp.kind != start.stamp.kind) return Status::Discontinuity;
        const auto expected = start.stamp.timeNs + int64_t(entry.first - start.first) * 1000000000 / mRate;
        const auto tolerance = int64_t(1000000000) / mRate + entry.stamp.uncertaintyNs;
        if (entry.stamp.timeNs - expected > tolerance || expected - entry.stamp.timeNs > tolerance)
            return Status::Discontinuity;
        next += entry.frames;
    }
    if (next < end || start.stamp.kind != TimestampKind::HardwareCapture) return Status::Underflow;
    *out = start.stamp;
    out->timeNs += int64_t(offset) * 1000000000 / mRate;
    if (out->framePosition >= 0) out->framePosition += offset;
    return Status::Ok;
}
}
