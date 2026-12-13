#pragma once
#include "StreamEffectRegistry.h"
namespace pbem00::audio::hooks {
// Same equations as system/media/alsa_utils/alsa_device_proxy.c, but timestamp
// describes the FIRST actual block frame, and zero/fallback clocks are forbidden.
Status firstFrameStamp(bool capture, uint32_t rate, uint64_t transferred,
                       uint32_t available, uint32_t kernelBufferFrames, uint32_t blockFrames,
                       int64_t hardwareTimeNs, uint64_t routeGeneration,
                       int64_t uncertaintyNs, PcmStamp*) noexcept;
// Tracks metadata through MonoPipe separately from samples, using absolute frame
// offsets. Missing metadata never shifts a later stamp onto the wrong PCM block.
// Exactly one PCM-reader producer and one stream-worker consumer. reset() requires
// both threads stopped/joined (or before first start); it is not an RT operation.
// Testable bounded MonoPipe gather; callbacks are stack-only callables. A partial
// result is never a successful capture period. The caller invalidates metadata.
struct CaptureGatherResult { Status status; uint32_t frames; };
template <class Read, class Now, class Cancelled, class Wait>
CaptureGatherResult gatherCapture(void* buffer, uint32_t frames, size_t frameBytes,
                                  int64_t deadlineNs, Read&& read, Now&& now,
                                  Cancelled&& cancelled, Wait&& wait) noexcept {
    if (!buffer || !frames || !frameBytes || frames > SIZE_MAX / frameBytes)
        return {Status::Invalid, 0};
    uint32_t gathered = 0;
    while (gathered < frames) {
        if (cancelled()) return {Status::Closed, gathered};
        const auto count = read(static_cast<uint8_t*>(buffer) + gathered * frameBytes, frames - gathered);
        if (count < 0 || uint64_t(count) > frames - gathered) return {Status::BackendFailure, gathered};
        gathered += static_cast<uint32_t>(count);
        if (gathered == frames) return {Status::Ok, gathered};
        const int64_t remainingNs = deadlineNs - now();
        if (remainingNs <= 0) return {Status::Underflow, gathered};
        wait(remainingNs < 1000000 ? remainingNs : 1000000); // At most 1 ms per wait.
    }
    return {Status::Ok, gathered};
}
class CaptureTimeline {
  public:
    void reset(uint32_t rate) noexcept; // Only after producer/consumer have stopped.
    void produced(uint32_t frames, const PcmStamp&) noexcept;
    Status consumed(uint32_t frames, PcmStamp*) noexcept;
  private:
    struct Entry { uint64_t first = 0; uint32_t frames = 0; PcmStamp stamp; };
    std::array<Entry, 16> mEntries;
    std::mutex mMutex;
    std::atomic<uint64_t> mProduced{0};
    uint64_t mConsumed = 0;
    size_t mHead = 0, mCount = 0;
    uint32_t mRate = 0;
};
}
