#include "StreamEffectRegistry.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace pbem00::audio::hooks {
// One lifetime journal allocation, <= 40 KiB including bounded route/device keys
// (16 * 2 * 1024 bytes). Packed state+sequence is one indivisible observation:
// 16 two-bit endpoint lanes, sticky unresolved-close tombstone, 30-bit sequence.
// Saturation permanently fails closed rather than allowing snapshot ABA.
struct PlaybackRouteHistory {
    std::string route, device;
    std::atomic<uint64_t> activity{0};
};
struct PlaybackActivityJournal {
    std::array<PlaybackRouteHistory, 16> routes;
    size_t count = 0; // Control only; RT uses already-published entry addresses.
};
namespace {
static_assert(std::atomic<uint64_t>::is_always_lock_free);
constexpr uint64_t kUnknownHistory = uint64_t{1} << 32;
constexpr uint64_t kActivitySequence = uint64_t{1} << 34;
constexpr uint64_t kActivitySequenceMask = ~(kActivitySequence - 1);
constexpr uint64_t kMayPlayLanes = 0x55555555;
bool idleActivity(uint64_t word) { return !(word & (kUnknownHistory | kMayPlayLanes)); }
void changeActivity(PlaybackRouteHistory& history, size_t lane, PlaybackState state,
                    bool retire = false, bool forceSequence = false) noexcept {
    const unsigned shift = static_cast<unsigned>(lane * 2);
    const uint64_t mask = uint64_t{3} << shift;
    auto old = history.activity.load(std::memory_order_acquire);
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint64_t next = (old & ~mask) | (static_cast<uint64_t>(state) << shift);
        if (retire && ((old >> shift) & 1)) next |= kUnknownHistory;
        if (!forceSequence && next == old) return;
        if ((old & kActivitySequenceMask) == kActivitySequenceMask) next |= kUnknownHistory;
        else next += kActivitySequence;
        if (history.activity.compare_exchange_weak(old, next, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) return;
    }
    // Bounded contention fallback: never wait/spin indefinitely before enqueue.
    // An unresolved tombstone cannot subsequently be cleared by any stop/open.
    history.activity.fetch_or(kUnknownHistory, std::memory_order_acq_rel);
}
constexpr int64_t kSecond = 1000000000;
bool usableStamp(const PcmStamp& s) {
    return s.timeNs > 0 && s.clock == ClockDomain::Monotonic &&
           s.kind != TimestampKind::Unknown && s.routeGeneration != 0;
}
}
size_t PcmFormat::frameBytes() const {
    if (!rate || rate > 384000 || !channels || channels > 32 || layoutTag < 0) return 0;
    size_t width = 0;
    switch (sample) {
        case SampleFormat::S16LE: width = 2; break;
        case SampleFormat::S24PackedLE: width = 3; break;
        case SampleFormat::S24In32LE:
        case SampleFormat::S32LE:
        case SampleFormat::Float32LE: width = 4; break;
        case SampleFormat::Unknown: break;
    }
    return width * channels;
}
bool PcmFormat::operator==(const PcmFormat& o) const {
    return sample == o.sample && rate == o.rate && channels == o.channels &&
           layoutTag == o.layoutTag && layout == o.layout;
}
StreamEndpoint::StreamEndpoint(StreamMetadata m, uint32_t frames, uint32_t blocks,
                               uint32_t minimumHistoryFrames,
                               std::shared_ptr<PlaybackActivityJournal> journal)
    : mCaptureScratch(m.direction == Direction::Capture ? frames * m.pcm.frameBytes() : 0),
      mKey(m.key), mMetadata(std::move(m)), mMaxFrames(frames),
      mMinimumHistoryFrames(minimumHistoryFrames),
      mSlotFrames(std::max(frames, (mMetadata.pcm.rate + 99) / 100)),
      mBlockBytes(mSlotFrames * mMetadata.pcm.frameBytes()), mStorage(mBlockBytes * blocks),
      mStaging(frames * mMetadata.pcm.frameBytes()), mBlocks(blocks),
      mActivityJournal(std::move(journal)) {
    if (mMetadata.direction == Direction::Playback)
        mPlaybackState.store(PlaybackState::NeverSubmitted, std::memory_order_relaxed);
}

Status StreamEndpoint::playbackMayPlay(uint64_t generation) noexcept {
    const auto binding = mPlaybackBinding.load(std::memory_order_acquire);
    if (!live()) return Status::Closed;
    if (!generation || (binding >> 5) != generation || !(binding & 31)) {
        // A caller may still attempt hardware I/O after a failed signal. Never
        // let a later binding invent a clean NeverSubmitted history for it.
        mPlaybackState.store(PlaybackState::Unknown, std::memory_order_release);
        if (binding & 31) changeActivity(mActivityJournal->routes[(binding & 31) - 1],
                                        mKey.id - 1, PlaybackState::Unknown);
        return Status::Discontinuity;
    }
    auto& history = mActivityJournal->routes[(binding & 31) - 1];
    changeActivity(history, mKey.id - 1, PlaybackState::MayPlay);
    mPlaybackState.store(PlaybackState::MayPlay, std::memory_order_release);
    return binding == mPlaybackBinding.load(std::memory_order_acquire) ? Status::Ok : Status::Discontinuity;
}
Status StreamEndpoint::playbackStopped(uint64_t generation, bool success) noexcept {
    const auto binding = mPlaybackBinding.load(std::memory_order_acquire);
    if (!live()) return Status::Closed;
    if (!generation || (binding >> 5) != generation || !(binding & 31)) return Status::Discontinuity;
    const auto state = success ? PlaybackState::StoppedConfirmed : PlaybackState::Unknown;
    changeActivity(mActivityJournal->routes[(binding & 31) - 1], mKey.id - 1, state);
    mPlaybackState.store(state, std::memory_order_release);
    discontinuity(); // A stopped queue cannot supply a new continuous reference interval.
    return binding == mPlaybackBinding.load(std::memory_order_acquire) ? Status::Ok : Status::Discontinuity;
}
void StreamEndpoint::retirePlaybackLocked() noexcept {
    const auto binding = mPlaybackBinding.exchange(0, std::memory_order_acq_rel);
    if (binding & 31) {
        changeActivity(mActivityJournal->routes[(binding & 31) - 1], mKey.id - 1,
                       PlaybackState::NeverSubmitted, true, true);
        // The old exact route owns its tombstone; a new exact route is separate.
        mPlaybackState.store(PlaybackState::NeverSubmitted, std::memory_order_release);
    } // An unbound attempt's Unknown must survive until it can be journaled.
}
Status StreamEndpoint::queryAvailabilityLocked(ReferenceAvailability* out) noexcept {
    if (!live()) return Status::Closed;
    if (mMetadata.direction != Direction::Capture) return Status::Unsupported;
    if (!mRuleKnown) return Status::NotFound;
    if (mAvailabilityEpoch == std::numeric_limits<uint64_t>::max()) return Status::ReferenceWarmup;
    ReferenceAvailability snapshot;
    snapshot.epoch = mAvailabilityEpoch;
    snapshot.captureRouteGeneration = mMetadata.routeGeneration;
    bool idle = mActivityComplete && mActivityRouteCount != 0;
    for (size_t i = 0; i < mActivityRouteCount; ++i) {
        snapshot.activitySequences[i] = mActivityRoutes[i]->activity.load(std::memory_order_acquire);
        idle &= idleActivity(snapshot.activitySequences[i]);
    }
    snapshot.mode = idle ? ReferenceMode::NoPlayback : ReferenceMode::Reference;
    *out = snapshot;
    return Status::Ok;
}
Status StreamEndpoint::queryAvailability(ReferenceAvailability* out) noexcept {
    if (!out) return Status::Invalid;
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    return queryAvailabilityLocked(out);
}
Status StreamEndpoint::validateAvailability(const ReferenceAvailability& snapshot) noexcept {
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    ReferenceAvailability current;
    const auto status = queryAvailabilityLocked(&current);
    if (status != Status::Ok) return status;
    return snapshot.epoch == current.epoch &&
            snapshot.captureRouteGeneration == current.captureRouteGeneration &&
            snapshot.mode == current.mode && snapshot.activitySequences == current.activitySequences ?
            Status::Ok : Status::ReferenceWarmup;
}
StreamMetadata StreamEndpoint::metadata() const {
    std::lock_guard lock(mMutex);
    return mMetadata;
}
void StreamEndpoint::resetLocked() {
    mHead = mCount = 0;
    mStoredFrames = 0;
    mPending = false;
    mCapture = {};
    mAppliedEpoch = mEpoch.load(std::memory_order_acquire);
}
void StreamEndpoint::discontinuity() noexcept {
    mEpoch.fetch_add(1, std::memory_order_acq_rel);
}
Status StreamEndpoint::stageRender(const void* data, uint32_t frames, const PcmStamp& stamp) noexcept {
    // Also fail closed for direct callers. Primary signals earlier, before a pipe
    // enqueue/write attempt, even when timestamp staging itself cannot succeed.
    playbackMayPlay(stamp.routeGeneration);
    if (!live()) return Status::Closed;
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        mDrops.fetch_add(1, std::memory_order_relaxed);
        discontinuity();
        return Status::Busy;
    }
    if (!live()) return Status::Closed;
    if (mAppliedEpoch != mEpoch.load(std::memory_order_acquire)) resetLocked();
    if (mMetadata.direction != Direction::Playback || !data || !frames || frames > mMaxFrames ||
        !usableStamp(stamp) || stamp.routeGeneration != mMetadata.routeGeneration) {
        discontinuity(); resetLocked();
        return Status::Invalid;
    }
    if (mPending) { discontinuity(); resetLocked(); return Status::Discontinuity; }
    if (mCount) {
        const auto& prev = mBlocks[(mHead + mCount - 1) % mBlocks.size()];
        const auto expected = prev.stamp.timeNs + int64_t(prev.frames) * kSecond / mMetadata.pcm.rate;
        // The driver must supply a consistent FIRST-frame timeline, not write completion times.
        const auto tolerance = kSecond / mMetadata.pcm.rate + std::max<int64_t>(0, stamp.uncertaintyNs);
        if (stamp.kind != prev.stamp.kind || stamp.clock != prev.stamp.clock ||
            stamp.timeNs < prev.stamp.timeNs || stamp.timeNs - expected > tolerance ||
            expected - stamp.timeNs > tolerance ||
            (prev.stamp.framePosition >= 0 && stamp.framePosition >= 0 &&
             stamp.framePosition != prev.stamp.framePosition + prev.frames)) {
            discontinuity(); resetLocked();
        }
    }
    std::memcpy(mStaging.data(), data, frames * mMetadata.pcm.frameBytes());
    mPendingBlock = {stamp, frames, mAppliedEpoch};
    mPending = true;
    return Status::Ok;
}
Status StreamEndpoint::commitRender(bool success) noexcept {
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        mDrops.fetch_add(1, std::memory_order_relaxed);
        discontinuity();
        return Status::Busy;
    }
    if (!live()) { resetLocked(); return Status::Closed; }
    if (!success) { discontinuity(); resetLocked(); return Status::BackendFailure; }
    if (mAppliedEpoch != mEpoch.load(std::memory_order_acquire)) {
        resetLocked(); return Status::Discontinuity;
    }
    if (!mPending) return Status::NotFound;
    const size_t frameBytes = mMetadata.pcm.frameBytes();
    uint32_t copied = 0;
    while (copied < mPendingBlock.frames) {
        size_t index = mCount ? (mHead + mCount - 1) % mBlocks.size() : 0;
        if (!mCount || mBlocks[index].frames == mSlotFrames) {
            if (mCount == mBlocks.size()) {
                const uint32_t oldest = mBlocks[mHead].frames;
                if (mStoredFrames - oldest + mPendingBlock.frames - copied < mMinimumHistoryFrames) {
                    mDrops.fetch_add(1, std::memory_order_relaxed);
                    discontinuity(); resetLocked(); return Status::Overflow;
                }
                mStoredFrames -= oldest;
                mHead = (mHead + 1) % mBlocks.size();
                --mCount;
            }
            index = (mHead + mCount++) % mBlocks.size();
            auto stamp = mPendingBlock.stamp;
            stamp.timeNs += int64_t(copied) * kSecond / mMetadata.pcm.rate;
            if (stamp.framePosition >= 0) stamp.framePosition += copied;
            mBlocks[index] = {stamp, 0, mAppliedEpoch};
        }
        auto& block = mBlocks[index];
        const uint32_t count = std::min(mPendingBlock.frames - copied, mSlotFrames - block.frames);
        std::memcpy(mStorage.data() + index * mBlockBytes + block.frames * frameBytes,
                    mStaging.data() + copied * frameBytes, count * frameBytes);
        block.frames += count;
        block.stamp.uncertaintyNs = std::max(block.stamp.uncertaintyNs, mPendingBlock.stamp.uncertaintyNs);
        mStoredFrames += count;
        copied += count;
    }
    mPending = false;
    return Status::Ok;
}
void StreamEndpoint::captureStamp(const PcmStamp& stamp) noexcept {
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) { discontinuity(); return; }
    if (mAppliedEpoch != mEpoch.load(std::memory_order_acquire)) resetLocked();
    if (live() && usableStamp(stamp) && stamp.routeGeneration == mMetadata.routeGeneration)
        mCapture = stamp;
    else { discontinuity(); resetLocked(); }
}
Status StreamEndpoint::latestCaptureStamp(PcmStamp* out) noexcept {
    if (!out) return Status::Invalid;
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    if (!live()) return Status::Closed;
    if (mAppliedEpoch != mEpoch.load(std::memory_order_acquire)) return Status::Discontinuity;
    if (!usableStamp(mCapture)) return Status::Underflow;
    *out = mCapture;
    return Status::Ok;
}
Status StreamEndpoint::readOwn(const ReferenceRequest& r, void* out, size_t bytes,
                              ReferenceResult* result) noexcept {
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    if (!live()) return Status::Closed;
    if (r.reference.render != mKey ||
        r.reference.renderRouteGeneration != mMetadata.routeGeneration)
        return Status::Discontinuity;
    if (r.pcm != r.reference.pcm || r.pcm != mMetadata.pcm) return Status::FormatMismatch;
    if (!out || !result || !r.frames || uint64_t(r.frames) > uint64_t(mBlocks.size()) * mSlotFrames ||
        bytes < r.frames * r.pcm.frameBytes() || r.firstFrameTimeNs <= 0 || r.maxAgeNs < 0 ||
        !usableStamp(r.capture)) return Status::Invalid;
    if (r.requireHardwareTiming && r.capture.kind != TimestampKind::HardwareCapture)
        return Status::Unsupported;
    if (r.capture.timeNs < r.firstFrameTimeNs ||
        r.capture.timeNs - r.firstFrameTimeNs > r.maxAgeNs) return Status::Underflow;
    const uint64_t epoch = mEpoch.load(std::memory_order_acquire);
    if (mAppliedEpoch != epoch || !mCount) return Status::ReferenceWarmup;
    size_t startBlock = mCount;
    uint32_t startOffset = 0;
    for (size_t i = 0; i < mCount; ++i) {
        const auto& b = mBlocks[(mHead + i) % mBlocks.size()];
        if (r.firstFrameTimeNs < b.stamp.timeNs) continue;
        const int64_t delta = r.firstFrameTimeNs - b.stamp.timeNs;
        if (delta > int64_t(b.frames) * kSecond / r.pcm.rate) continue;
        const uint64_t offset = (uint64_t(delta) * r.pcm.rate + kSecond / 2) / kSecond;
        if (offset < b.frames) { startBlock = i; startOffset = offset; break; }
    }
    if (startBlock == mCount) return Status::ReferenceWarmup;
    uint32_t remaining = r.frames;
    for (size_t i = startBlock; i < mCount && remaining; ++i) {
        const auto& b = mBlocks[(mHead + i) % mBlocks.size()];
        if (b.epoch != epoch || b.stamp.routeGeneration != mMetadata.routeGeneration)
            return Status::Discontinuity;
        if (r.requireHardwareTiming && b.stamp.kind != TimestampKind::HardwarePresentation)
            return Status::Unsupported;
        const uint32_t offset = i == startBlock ? startOffset : 0;
        remaining -= std::min(remaining, b.frames - offset);
    }
    if (remaining) return Status::ReferenceWarmup;
    remaining = r.frames;
    auto* dst = static_cast<uint8_t*>(out);
    for (size_t i = startBlock; remaining; ++i) {
        const size_t index = (mHead + i) % mBlocks.size();
        const auto& b = mBlocks[index];
        const uint32_t offset = i == startBlock ? startOffset : 0;
        const uint32_t copied = std::min(remaining, b.frames - offset);
        const size_t count = copied * r.pcm.frameBytes();
        std::memcpy(dst, mStorage.data() + index * mBlockBytes + offset * r.pcm.frameBytes(), count);
        dst += count; remaining -= copied;
    }
    // An invalidation may occur concurrently without acquiring the data lock.
    if (epoch != mEpoch.load(std::memory_order_acquire)) return Status::Discontinuity;
    const auto& b = mBlocks[(mHead + startBlock) % mBlocks.size()];
    *result = {mKey, b.stamp, epoch, r.frames};
    result->stamp.timeNs += int64_t(startOffset) * kSecond / r.pcm.rate;
    if (result->stamp.framePosition >= 0) result->stamp.framePosition += startOffset;
    // Timestamp-addressed history is non-destructive. The writer evicts oldest
    // complete slots only while retaining the bounded >=500 ms actual-frame window.
    return Status::Ok;
}
Status StreamEndpoint::selectReferenceLocked(StreamEndpoint** selected,
                                             uint64_t* renderRouteGeneration) noexcept {
    *selected = nullptr;
    *renderRouteGeneration = 0;
    if (!live()) return Status::Closed;
    if (mMetadata.direction != Direction::Capture) return Status::Unsupported;
    if (!mRuleKnown) return Status::NotFound;
    for (size_t i = 0; i < mCandidateCount; ++i) {
        auto* candidate = mCandidates[i].get();
        if (!candidate || !candidate->live()) continue;
        if (*selected) return Status::Ambiguous;
        *selected = candidate;
        *renderRouteGeneration = mCandidateRouteGenerations[i];
    }
    // mRuleKnown means this exact capture route AND device matched an explicit
    // rule, independently of render existence. Unknown routes remain NotFound.
    return *selected ? Status::Ok : Status::ReferenceWarmup;
}
Status StreamEndpoint::referenceFormat(ReferenceFormat* out) noexcept {
    if (!out) return Status::Invalid;
    // Same bounded selector and lock order as readReference: capture then render.
    // Copy fixed-size metadata only; capture mono does not filter out render stereo.
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    StreamEndpoint* selected = nullptr;
    uint64_t matchedGeneration = 0;
    const auto status = selectReferenceLocked(&selected, &matchedGeneration);
    if (status != Status::Ok) return status;
    std::unique_lock renderLock(selected->mMutex, std::try_to_lock);
    if (!renderLock.owns_lock()) return Status::Busy;
    if (!live()) return Status::Closed;
    if (!selected->live()) return Status::Discontinuity;
    const auto& render = selected->mMetadata;
    if (render.routeGeneration != matchedGeneration) return Status::Discontinuity;
    if (!render.pcm.frameBytes()) return Status::Unsupported;
    *out = {render.pcm, selected->mKey, mMetadata.routeGeneration, render.routeGeneration};
    return Status::Ok;
}
Status StreamEndpoint::readReference(const ReferenceRequest& r, void* dst, size_t bytes,
                                    ReferenceResult* result) noexcept {
    // Hold the capture metadata lock with try_lock while consulting the render.
    // Candidate ownership changes ONLY on the control plane; a last shared_ptr
    // release/free must never happen on this real-time reader.
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Busy;
    if (!live()) return Status::Closed;
    if (r.capture.routeGeneration != mMetadata.routeGeneration ||
        r.reference.captureRouteGeneration != mMetadata.routeGeneration) return Status::Discontinuity;
    StreamEndpoint* selected = nullptr;
    uint64_t matchedGeneration = 0;
    const auto selection = selectReferenceLocked(&selected, &matchedGeneration);
    if (selection != Status::Ok)
        return (selection == Status::NotFound || selection == Status::ReferenceWarmup) &&
                r.reference.render.id ? Status::Discontinuity : selection;
    if (r.reference.render != selected->mKey ||
        r.reference.renderRouteGeneration != matchedGeneration) return Status::Discontinuity;
    const auto status = selected->readOwn(r, dst, bytes, result);
    return live() ? status : Status::Closed;
}
Status StreamEndpoint::bindCapture(EffectKey key, CaptureStage stage,
                                  const std::shared_ptr<AttachmentClient>& client) {
    if (stage == CaptureStage::None) return Status::Ok;
    if (stage != CaptureStage::Aec && stage != CaptureStage::Ns) return Status::Unsupported;
    std::lock_guard lock(mProcessMutex);
    auto& binding = mCaptureBindings[stage == CaptureStage::Aec ? 0 : 1];
    if (binding.client) return Status::Busy;
    binding = {key, client, false};
    mCaptureProcessorCount.fetch_add(1, std::memory_order_release);
    return Status::Ok;
}
void StreamEndpoint::activateCapture(EffectKey key) {
    std::lock_guard lock(mProcessMutex);
    for (auto& binding : mCaptureBindings) if (binding.client && binding.key == key) binding.ready = true;
}
void StreamEndpoint::unbindCapture(EffectKey key) {
    std::shared_ptr<AttachmentClient> released;
    {
        std::lock_guard lock(mProcessMutex);
        for (auto& binding : mCaptureBindings) if (binding.client && binding.key == key) {
            released = std::move(binding.client);
            binding.ready = false; binding.key = {}; binding.backendAdvanced = false;
            mCaptureProcessorCount.fetch_sub(1, std::memory_order_release);
        }
    } // Never destroy a plugin client while holding the process gate.
}
void StreamEndpoint::captureDropped() noexcept {
    mCaptureDropPending.store(true, std::memory_order_release);
    discontinuity();
}
void StreamEndpoint::recoverDroppedCaptureLocked() noexcept {
    if (!mCaptureDropPending.exchange(false, std::memory_order_acq_rel)) return;
    for (auto& binding : mCaptureBindings) if (binding.client && binding.backendAdvanced) {
        // Notification only. The client owns an idempotent off-RT reconstruction
        // queue; no native reset or lock wait is allowed on this thread.
        binding.client->requestCaptureRecovery(mKey);
        binding.backendAdvanced = false;
    }
}
Status StreamEndpoint::processCapture(void* pcm, uint32_t frames, const PcmStamp& stamp) noexcept {
    std::unique_lock processLock(mProcessMutex, std::try_to_lock);
    if (!processLock.owns_lock()) { captureDropped(); return Status::ReferenceWarmup; }
    if (!live()) return Status::Closed;
    if (!hasCaptureProcessors()) return Status::Ok;
    recoverDroppedCaptureLocked();
    const auto drop = [&](Status status) {
        captureDropped();
        recoverDroppedCaptureLocked();
        return status;
    };
    PcmFormat format;
    uint64_t epoch;
    Status validation = Status::Ok;
    {
        std::unique_lock lock(mMutex, std::try_to_lock);
        if (!lock.owns_lock()) validation = Status::ReferenceWarmup;
        else {
            format = mMetadata.pcm;
            if (mMetadata.direction != Direction::Capture || format.sample != SampleFormat::S16LE ||
                format.rate != 48000 || format.channels != 1 || format.layoutTag != 3 || format.layout != 1)
                validation = Status::FormatMismatch;
            else if (!pcm || !frames || frames > mMaxFrames || frames % 480) validation = Status::Invalid;
            // NS needs no echo clock; AEC validates hardware clock quality itself.
            else if (stamp.routeGeneration != mMetadata.routeGeneration) validation = Status::Discontinuity;
            epoch = mEpoch.load(std::memory_order_acquire);
        }
    }
    if (validation != Status::Ok) return drop(validation);
    const size_t bytes = frames * format.frameBytes();
    if (bytes > mCaptureScratch.size()) return drop(Status::Invalid);
    for (const auto& binding : mCaptureBindings)
        if (binding.client && !binding.ready) return drop(Status::ReferenceWarmup);
    ReferenceAvailability availability;
    bool availabilityTracked = false, aecEntered = false;
    if (mCaptureBindings[0].client) {
        const auto available = queryAvailability(&availability);
        // Unknown rules are still the native AEC's responsibility; inactive AEC
        // must not gate independent NS. Contention must not bypass race protection.
        if (available == Status::Busy) return drop(Status::ReferenceWarmup);
        availabilityTracked = available == Status::Ok;
        if (availabilityTracked && validateAvailability(availability) != Status::Ok)
            return drop(Status::ReferenceWarmup);
    }
    std::memcpy(mCaptureScratch.data(), pcm, bytes);
    // Fixed AEC->NS order, with explicit native-entry accounting. A successful
    // earlier stage must recover if a later stage drops this same transaction.
    for (auto& binding : mCaptureBindings) if (binding.client) {
        const auto result = binding.client->processCapture(mKey, stamp, format, mCaptureScratch.data(), frames);
        binding.backendAdvanced |= result.backendEntered;
        if (&binding == &mCaptureBindings[0]) aecEntered = result.backendEntered;
        if (result.status != Status::Ok) {
            // A backend that was entered can never label an error as harmless warmup.
            return drop(result.backendEntered && result.status == Status::ReferenceWarmup ?
                        Status::BackendFailure : result.status);
        }
    }
    if (!live()) return drop(Status::Closed);
    if (availabilityTracked && aecEntered && validateAvailability(availability) != Status::Ok)
        return drop(Status::ReferenceWarmup); // PCM rollback AND recovery of every entered stage.
    if (epoch != mEpoch.load(std::memory_order_acquire)) return drop(Status::ReferenceWarmup);
    std::memcpy(pcm, mCaptureScratch.data(), bytes);
    return Status::Ok;
}
StreamEffectRegistry::StreamEffectRegistry()
    : mActivityJournal(std::make_shared<PlaybackActivityJournal>()) {}
PlaybackRouteHistory* StreamEffectRegistry::ensureHistoryLocked(const std::string& route,
                                                                const std::string& device) {
    if (route.empty() || device.empty() || route.size() > 1024 || device.size() > 1024) return nullptr;
    for (size_t i = 0; i < mActivityJournal->count; ++i) {
        auto& history = mActivityJournal->routes[i];
        if (history.route == route && history.device == device) return &history;
    }
    if (mActivityJournal->count == mActivityJournal->routes.size()) return nullptr;
    auto& history = mActivityJournal->routes[mActivityJournal->count++];
    history.route = route; history.device = device;
    return &history;
}
void StreamEffectRegistry::bindPlaybackLocked(StreamEndpoint& stream) {
    if (stream.mMetadata.direction != Direction::Playback) return;
    const auto& m = stream.mMetadata;
    auto* history = ensureHistoryLocked(m.route, m.device);
    if (!history || m.routeGeneration > (std::numeric_limits<uint64_t>::max() >> 5)) return;
    const auto index = static_cast<uint64_t>(history - mActivityJournal->routes.data());
    // Slot reuse never clears an unresolved history: retirement has already folded
    // the old lane into a sticky tombstone. New lanes describe ONLY this generation.
    const bool unboundAttempt = stream.mPlaybackState.load(std::memory_order_acquire) == PlaybackState::Unknown;
    if (unboundAttempt) history->activity.fetch_or(kUnknownHistory, std::memory_order_acq_rel);
    const auto initial = m.pcmCard >= 0 && m.pcmDevice >= 0 && !unboundAttempt ?
            PlaybackState::NeverSubmitted : PlaybackState::Unknown;
    changeActivity(*history, stream.mKey.id - 1, initial, true, true);
    stream.mPlaybackState.store(initial, std::memory_order_release);
    stream.mPlaybackBinding.store((m.routeGeneration << 5) | (index + 1), std::memory_order_release);
}
StreamEffectRegistry& StreamEffectRegistry::instance() {
    static StreamEffectRegistry registry;
    return registry;
}
std::shared_ptr<StreamEndpoint> StreamEffectRegistry::open(StreamMetadata m, uint32_t frames,
                                                          uint32_t blocks) {
    // Fixed allocation, <=256 KiB per endpoint including samples/staging/Block metadata.
    // Slots coalesce actual short writes; sixteen 192-frame writes are NOT 500 ms.
    constexpr uint64_t kBudgetBytes = 256 * 1024;
    constexpr uint32_t kMaxHistoryBlocks = 256;
    const size_t frameBytes = m.pcm.frameBytes();
    if (!frames || !frameBytes || frames > 65536 / frameBytes ||
        blocks < 2 || blocks > kMaxHistoryBlocks) return {};
    const uint32_t slotFrames = std::max(frames, (m.pcm.rate + 99) / 100);
    const uint32_t minimumFrames = (m.pcm.rate + 1) / 2; // At least 500 ms at actual render rate.
    const uint32_t minimumBlocks = (minimumFrames + slotFrames - 1) / slotFrames + 1;
    const uint64_t fixedBytes = sizeof(StreamEndpoint) + uint64_t(frames) * frameBytes *
            (m.direction == Direction::Capture ? 2 : 1); // staging + capture transaction scratch
    const uint64_t slotBytes = uint64_t(slotFrames) * frameBytes + sizeof(StreamEndpoint::Block);
    if (fixedBytes >= kBudgetBytes) return {};
    const uint64_t affordable = std::min<uint64_t>(kMaxHistoryBlocks, (kBudgetBytes - fixedBytes) / slotBytes);
    if (minimumBlocks > affordable) return {}; // Unsupported geometry, never an undersized ring.
    blocks = static_cast<uint32_t>(std::min<uint64_t>(std::max(blocks, minimumBlocks), affordable));
    std::lock_guard lock(mMutex);
    for (size_t i = 0; i < mStreams.size(); ++i) {
        if (auto old = mStreams[i].lock(); old && old->live()) continue;
        m.key = {i + 1, ++mGenerations[i]};
        m.routeGeneration = 1;
        auto endpoint = std::shared_ptr<StreamEndpoint>(new StreamEndpoint(std::move(m), frames, blocks, minimumFrames, mActivityJournal));
        bindPlaybackLocked(*endpoint);
        mStreams[i] = endpoint;
        rebuildCandidatesLocked();
        return endpoint;
    }
    return {};
}
void StreamEffectRegistry::rebuildCandidatesLocked() {
    for (auto& weak : mStreams) {
        auto capture = weak.lock();
        if (!capture || !capture->live()) continue;
        std::lock_guard lock(capture->mMutex);
        if (capture->mMetadata.direction != Direction::Capture) continue;
        for (auto& candidate : capture->mCandidates) candidate.reset();
        capture->mCandidateCount = 0;
        capture->mRuleKnown = false;
        capture->mActivityComplete = true;
        capture->mActivityRouteCount = 0;
        capture->mActivityRoutes.fill(nullptr);
        if (capture->mAvailabilityEpoch != std::numeric_limits<uint64_t>::max())
            ++capture->mAvailabilityEpoch; // Saturation fails closed; never token ABA.
        for (const auto& rule : mRules) {
            if (rule.captureRoute != capture->mMetadata.route ||
                rule.captureDevice != capture->mMetadata.device) continue;
            capture->mRuleKnown = true;
            auto* history = ensureHistoryLocked(rule.renderRoute, rule.renderDevice);
            if (!history) capture->mActivityComplete = false;
            else {
                bool duplicate = false;
                for (size_t i = 0; i < capture->mActivityRouteCount; ++i)
                    duplicate |= capture->mActivityRoutes[i] == history;
                if (!duplicate) capture->mActivityRoutes[capture->mActivityRouteCount++] = history;
            }
            for (const auto& renderWeak : mStreams) {
                auto render = renderWeak.lock();
                if (!render || render == capture || !render->live()) continue;
                std::lock_guard renderLock(render->mMutex);
                const auto& m = render->mMetadata;
                if (m.direction != Direction::Playback || rule.renderRoute != m.route ||
                    rule.renderDevice != m.device || m.pcmCard < 0 || m.pcmDevice < 0) continue;
                bool duplicate = false;
                for (size_t i = 0; i < capture->mCandidateCount; ++i)
                    if (capture->mCandidates[i] == render) duplicate = true;
                if (!duplicate) {
                    const size_t index = capture->mCandidateCount++;
                    capture->mCandidates[index] = render;
                    capture->mCandidateRouteGenerations[index] = m.routeGeneration;
                }
            }
        }
    }
}
Status StreamEffectRegistry::setReferenceRules(std::vector<ReferenceRule> rules) {
    if (rules.size() > kMaxStreams) return Status::Invalid;
    for (const auto& r : rules)
        if (r.captureRoute.empty() || r.captureDevice.empty() || r.renderRoute.empty() || r.renderDevice.empty())
            return Status::Invalid;
    std::lock_guard lock(mMutex);
    mRules = std::move(rules);
    rebuildCandidatesLocked();
    return Status::Ok;
}
Status StreamEffectRegistry::update(const std::shared_ptr<StreamEndpoint>& stream, StreamMetadata m) {
    if (!stream) return Status::Invalid;
    struct Job { size_t index; uint64_t serial; std::shared_ptr<AttachmentClient> client;
                 std::shared_ptr<std::recursive_mutex> gate; };
    std::array<Job, kMaxEffects> jobs;
    size_t count = 0;
    {
        std::lock_guard registryLock(mMutex);
        if (!stream->live()) return Status::Closed;
        {
            std::lock_guard lock(stream->mMutex);
            if (m.pcm != stream->mMetadata.pcm || m.direction != stream->mMetadata.direction)
                return Status::FormatMismatch;
            m.key = stream->mKey;
            const auto& previous = stream->mMetadata;
            const bool routeChanged = m.route != previous.route || m.device != previous.device ||
                    m.pcmCard != previous.pcmCard || m.pcmDevice != previous.pcmDevice;
            m.routeGeneration = previous.routeGeneration + (routeChanged ? 1 : 0);
            if (routeChanged) stream->retirePlaybackLocked();
            stream->mMetadata = m;
            if (routeChanged) bindPlaybackLocked(*stream);
            stream->discontinuity(); stream->resetLocked();
        }
        rebuildCandidatesLocked();
        for (size_t i = 0; i < mEffects.size(); ++i) {
            auto& e = mEffects[i];
            if (e.stream == stream && e.state == EffectEntry::State::Attached)
                jobs[count++] = {i, e.serial, e.client, e.callbackGate};
        }
    }
    for (size_t i = 0; i < count; ++i) {
        auto& job = jobs[i];
        std::lock_guard callbackLock(*job.gate);
        {
            std::lock_guard lock(mMutex);
            const auto& e = mEffects[job.index];
            if (e.serial != job.serial || e.state != EffectEntry::State::Attached) continue;
        }
        // Consult latest metadata after acquiring callback gate: no stale change may
        // overtake a later change/close while a plugin callback was in flight.
        job.client->onStreamChanged(stream->metadata());
    }
    return Status::Ok;
}
void StreamEffectRegistry::finishDetach(size_t index, uint64_t serial,
        std::shared_ptr<AttachmentClient> client, std::shared_ptr<StreamEndpoint> stream,
        std::shared_ptr<std::recursive_mutex> gate) {
    std::lock_guard callbackLock(*gate);
    // Wait only on this control thread for an in-flight local process, then remove
    // its owning slot before notifying the plugin. No registry/metadata lock held.
    EffectKey key;
    {
        std::lock_guard lock(mMutex);
        const auto& entry = mEffects[index];
        if (entry.serial != serial || entry.state != EffectEntry::State::Detaching) return;
        key = entry.key;
    }
    stream->unbindCapture(key);
    client->onDetach(stream->key()); // No registry or endpoint lock is held.
    {
        std::lock_guard lock(mMutex);
        auto& e = mEffects[index];
        if (e.serial != serial || e.state != EffectEntry::State::Detaching) return;
        e.stream.reset(); e.state = EffectEntry::State::None;
        if (!e.registered) { e.client.reset(); e.callbackGate.reset(); }
    } // Local client/gate references ensure destruction cannot occur under registry lock.
}
void StreamEffectRegistry::close(const std::shared_ptr<StreamEndpoint>& stream) {
    if (!stream) return;
    struct Job { size_t index; uint64_t serial; std::shared_ptr<AttachmentClient> client;
                 std::shared_ptr<std::recursive_mutex> gate; };
    std::array<Job, kMaxEffects> jobs;
    size_t count = 0;
    {
        std::lock_guard lock(mMutex);
        if (!stream->mLive.exchange(false, std::memory_order_acq_rel)) return;
        stream->discontinuity();
        {
            std::lock_guard endpointLock(stream->mMutex);
            stream->retirePlaybackLocked();
            for (auto& candidate : stream->mCandidates) candidate.reset();
            stream->mCandidateCount = 0; stream->mRuleKnown = false;
        }
        for (size_t i = 0; i < mEffects.size(); ++i) {
            auto& e = mEffects[i];
            if (e.stream != stream) continue;
            if (e.state == EffectEntry::State::Pending) e.state = EffectEntry::State::CancelledPending;
            else if (e.state == EffectEntry::State::Attached) {
                e.state = EffectEntry::State::Detaching;
                jobs[count++] = {i, ++e.serial, e.client, e.callbackGate};
            }
        }
        rebuildCandidatesLocked();
    }
    for (size_t i = 0; i < count; ++i) {
        auto& job = jobs[i];
        finishDetach(job.index, job.serial, job.client, stream, job.gate);
    }
}
EffectKey StreamEffectRegistry::registerClient(std::shared_ptr<AttachmentClient> client) {
    if (!client) return {};
    const auto stage = client->captureStage();
    if (stage != CaptureStage::None && stage != CaptureStage::Aec && stage != CaptureStage::Ns) return {};
    std::lock_guard lock(mMutex);
    for (auto& e : mEffects) if (!e.client) {
        e.key = {mNextEffect++}; e.client = std::move(client); e.stage = stage; ++e.serial;
        e.callbackGate = std::make_shared<std::recursive_mutex>(); e.registered = true;
        return e.key;
    }
    return {};
}
void StreamEffectRegistry::unregisterClient(EffectKey key) {
    std::shared_ptr<AttachmentClient> client;
    std::shared_ptr<StreamEndpoint> stream;
    std::shared_ptr<std::recursive_mutex> gate;
    size_t index = 0;
    uint64_t serial = 0;
    {
        std::lock_guard lock(mMutex);
        for (; index < mEffects.size(); ++index) if (mEffects[index].registered && mEffects[index].key == key) break;
        if (index == mEffects.size()) return;
        auto& e = mEffects[index]; e.registered = false;
        if (e.state == EffectEntry::State::Pending) { e.state = EffectEntry::State::CancelledPending; return; }
        if (e.state == EffectEntry::State::CancelledPending || e.state == EffectEntry::State::Detaching) return;
        client = e.client; gate = e.callbackGate;
        if (e.state == EffectEntry::State::Attached) {
            stream = e.stream; e.state = EffectEntry::State::Detaching; serial = ++e.serial;
        } else { e.client.reset(); e.callbackGate.reset(); }
    }
    if (stream) finishDetach(index, serial, client, stream, gate);
}
Status StreamEffectRegistry::attach(const std::shared_ptr<StreamEndpoint>& stream, EffectKey key) {
    if (!stream || !key.value) return Status::Invalid;
    std::shared_ptr<AttachmentClient> client;
    std::shared_ptr<std::recursive_mutex> gate;
    size_t index = 0;
    uint64_t serial = 0;
    CaptureStage stage = CaptureStage::None;
    {
        std::lock_guard lock(mMutex);
        if (!stream->live()) return Status::Closed;
        for (; index < mEffects.size(); ++index) if (mEffects[index].registered && mEffects[index].key == key) break;
        if (index == mEffects.size()) return Status::Unsupported;
        auto& e = mEffects[index];
        if (e.state != EffectEntry::State::None)
            return e.stream == stream && e.state == EffectEntry::State::Attached ? Status::Ok : Status::Busy;
        client = e.client; gate = e.callbackGate; stage = e.stage;
        e.stream = stream; e.state = EffectEntry::State::Pending; serial = ++e.serial;
    }
    std::lock_guard callbackLock(*gate);
    const auto attachedMetadata = stream->metadata();
    Status result = Status::Closed;
    bool invoke = false;
    {
        std::lock_guard lock(mMutex);
        const auto& e = mEffects[index];
        invoke = e.serial == serial && e.state == EffectEntry::State::Pending && e.registered && stream->live();
    }
    bool reserved = false;
    if (invoke) {
        const auto& pcm = attachedMetadata.pcm;
        if (stage != CaptureStage::None &&
            (attachedMetadata.direction != Direction::Capture || pcm.sample != SampleFormat::S16LE ||
             pcm.rate != 48000 || pcm.channels != 1 || pcm.layoutTag != 3 || pcm.layout != 1))
            result = Status::FormatMismatch;
        else {
            result = stream->bindCapture(key, stage, client);
            reserved = result == Status::Ok && stage != CaptureStage::None;
            if (result == Status::Ok) result = client->onAttach(attachedMetadata, stream);
        }
    }
    if (reserved && result != Status::Ok) stream->unbindCapture(key);
    bool rollback = false;
    Status status = result;
    {
        std::lock_guard lock(mMutex);
        auto& e = mEffects[index];
        const bool cancelled = e.state == EffectEntry::State::CancelledPending || !e.registered || !stream->live();
        const bool changed = stream->metadata().routeGeneration != attachedMetadata.routeGeneration;
        if (cancelled || changed || result != Status::Ok) {
            status = cancelled ? Status::Closed : changed ? Status::Discontinuity : result;
            rollback = result == Status::Ok;
            e.state = rollback ? EffectEntry::State::Detaching : EffectEntry::State::None;
            if (!rollback) {
                e.stream.reset();
                if (!e.registered) { e.client.reset(); e.callbackGate.reset(); }
            }
        } else e.state = EffectEntry::State::Attached;
    }
    if (status == Status::Ok && reserved) stream->activateCapture(key);
    if (rollback) finishDetach(index, serial, client, stream, gate);
    return status;
}
Status StreamEffectRegistry::detach(const std::shared_ptr<StreamEndpoint>& stream, EffectKey key) {
    if (!stream || !key.value) return Status::Invalid;
    std::shared_ptr<AttachmentClient> client;
    std::shared_ptr<std::recursive_mutex> gate;
    size_t index = 0;
    uint64_t serial = 0;
    {
        std::lock_guard lock(mMutex);
        for (; index < mEffects.size(); ++index) if (mEffects[index].registered && mEffects[index].key == key) break;
        if (index == mEffects.size()) return Status::NotFound;
        auto& e = mEffects[index];
        if (e.stream != stream || e.state == EffectEntry::State::None) return Status::NotFound;
        if (e.state == EffectEntry::State::Pending) { e.state = EffectEntry::State::CancelledPending; return Status::Busy; }
        if (e.state != EffectEntry::State::Attached) return Status::Busy;
        client = e.client; gate = e.callbackGate; e.state = EffectEntry::State::Detaching; serial = ++e.serial;
    }
    finishDetach(index, serial, client, stream, gate);
    return Status::Ok;
}
} // namespace pbem00::audio::hooks
