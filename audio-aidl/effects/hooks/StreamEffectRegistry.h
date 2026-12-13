#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pbem00::audio::hooks {

enum class Status { Ok, Invalid, Closed, Unsupported, Busy, NotFound, Ambiguous,
                    FormatMismatch, Underflow, Discontinuity, Overflow, BackendFailure,
                    ReferenceWarmup }; // Known reference path temporarily lacks usable samples/readiness.
struct CaptureResult {
    Status status;
    // True once native reverse/forward was entered, including failed/partial calls.
    // Zero published/consumed frames does NOT imply an unchanged engine.
    bool backendEntered = false;
};
struct StreamKey {
    uint64_t id = 0;
    uint64_t generation = 0;
    bool operator==(const StreamKey& o) const { return id == o.id && generation == o.generation; }
    bool operator!=(const StreamKey& o) const { return !(*this == o); }
};
struct EffectKey {
    uint64_t value = 0;
    bool operator==(const EffectKey& o) const { return value == o.value; }
};
enum class Direction { Capture, Playback };
enum class CaptureStage { None, Aec, Ns };
class AttachmentClient;
enum class SampleFormat { Unknown, S16LE, S24PackedLE, S24In32LE, S32LE, Float32LE };
struct PcmFormat {
    SampleFormat sample = SampleFormat::Unknown;
    uint32_t rate = 0;
    uint32_t channels = 0;
    // Preserve layout identity; equal channel counts alone do not imply equal layouts.
    int32_t layoutTag = -1;
    int64_t layout = 0;
    size_t frameBytes() const;
    bool operator==(const PcmFormat& o) const;
    bool operator!=(const PcmFormat& o) const { return !(*this == o); }
};
struct StreamMetadata {
    StreamKey key;
    Direction direction = Direction::Capture;
    int32_t portConfigId = 0;
    int32_t portId = 0;
    int32_t mixPortHandle = 0; // Provenance: opened AudioPortConfig.ext.mix.handle, NOT session.
    PcmFormat pcm;
    std::string route;
    std::string device; // Exact AudioDevice serialization, not just device type.
    int32_t pcmCard = -1;
    int32_t pcmDevice = -1;
    uint64_t routeGeneration = 0;
    int32_t captureSource = -1; // Actual SinkMetadata track source; -1 unknown/mixed.
};
enum class ClockDomain { Unknown, Monotonic };
enum class TimestampKind { Unknown, PcmSubmission, HardwarePresentation, HardwareCapture };
struct PcmStamp {
    int64_t timeNs = 0; // Timestamp of FIRST frame in the supplied block.
    int64_t framePosition = -1;
    ClockDomain clock = ClockDomain::Unknown;
    TimestampKind kind = TimestampKind::Unknown;
    int64_t uncertaintyNs = -1;
    uint64_t routeGeneration = 0;
};
struct ReferenceFormat {
    PcmFormat pcm; // Actual selected render PCM, never the capture/engine format.
    StreamKey render;
    uint64_t captureRouteGeneration = 0;
    uint64_t renderRouteGeneration = 0;
};
struct ReferenceRequest {
    PcmFormat pcm; // Must equal the actual render PCM returned by referenceFormat().
    int64_t firstFrameTimeNs = 0;
    uint32_t frames = 0;
    int64_t maxAgeNs = 0;
    PcmStamp capture;
    // Submission timing is useful for a visualizer, not a measured acoustic delay.
    bool requireHardwareTiming = true;
    // Required selection snapshot. Never silently follow a different same-format stream.
    ReferenceFormat reference;
};
struct ReferenceResult {
    StreamKey render;
    PcmStamp stamp;
    uint64_t discontinuity = 0;
    uint32_t frames = 0;
};
struct ReferenceRule {
    std::string captureRoute;
    std::string captureDevice;
    std::string renderRoute;
    std::string renderDevice;
};
// Digital-queue policy only: NoPlayback does not assert room/acoustic decay.
// A snapshot is opaque, bounded POD; it never carries an RT-owned pointer.
enum class ReferenceMode { Reference, NoPlayback };
struct ReferenceAvailability {
    ReferenceMode mode = ReferenceMode::Reference;
    uint64_t epoch = 0;
    uint64_t captureRouteGeneration = 0;
    std::array<uint64_t, 16> activitySequences{};
};
enum class PlaybackState : uint64_t { NeverSubmitted, MayPlay, StoppedConfirmed, Unknown };
struct PlaybackActivityJournal;
struct PlaybackRouteHistory;
class ReferenceProvider {
  public:
    virtual ~ReferenceProvider() = default;
    // Caller-owned memory. No conversion, no silence substitution, no successful partial read.
    virtual Status readReference(const ReferenceRequest&, void* dst, size_t bytes,
                                 ReferenceResult*) noexcept = 0;
    virtual Status latestCaptureStamp(PcmStamp*) noexcept = 0;
    // Bounded POD query of the unique explicit route/device candidate. No samples,
    // conversion, allocation or Binder IPC. Failure leaves caller output unchanged.
    // Refresh after selection/route changes; reads validate this snapshot again.
    virtual Status referenceFormat(ReferenceFormat*) noexcept = 0;
    // NoPlayback requires an exact known rule and complete authoritative idle
    // history for EVERY matching render route/device. Never infer it from underflow.
    virtual Status queryAvailability(ReferenceAvailability*) noexcept = 0;
    virtual Status validateAvailability(const ReferenceAvailability&) noexcept = 0;
};
class StreamEndpoint final : public ReferenceProvider {
  public:
    StreamKey key() const { return mKey; }
    bool live() const { return mLive.load(std::memory_order_acquire); }
    StreamMetadata metadata() const;
    // Bounded, try-lock only. Copy into a preallocated block before PCM write, commit ONLY
    // after a successful write. No consumer can see uncommitted/failed PCM.
    Status stageRender(const void*, uint32_t frames, const PcmStamp&) noexcept;
    Status commitRender(bool pcmWriteSucceeded) noexcept;
    void discontinuity() noexcept;
    void captureStamp(const PcmStamp&) noexcept;
    Status latestCaptureStamp(PcmStamp*) noexcept override;
    Status readReference(const ReferenceRequest&, void*, size_t, ReferenceResult*) noexcept override;
    Status referenceFormat(ReferenceFormat*) noexcept override;
    Status queryAvailability(ReferenceAvailability*) noexcept override;
    Status validateAvailability(const ReferenceAvailability&) noexcept override;
    // Signal BEFORE MonoPipe enqueue, and before every direct PCM write attempt.
    // Failed/partial writes remain MayPlay; neither underflow nor discontinuity is idle proof.
    Status playbackMayPlay(uint64_t routeGeneration) noexcept;
    // Control/worker only AFTER all writers joined and all final DROP/stop calls
    // checked. Caller excludes further enqueue until a later start. Generation checked.
    Status playbackStopped(uint64_t routeGeneration, bool finalStopSucceeded) noexcept;
    PlaybackState playbackState() const { return mPlaybackState.load(std::memory_order_acquire); }
    bool hasCaptureProcessors() const { return mCaptureProcessorCount.load(std::memory_order_acquire) != 0; }
    // Synchronous actual capture PCM before input-FMQ publication. Caller retains
    // its buffer; scratch is committed only after every attached stage succeeds.
    Status processCapture(void*, uint32_t frames, const PcmStamp&) noexcept;
    // Record a real capture drop without taking the process gate. The next gated
    // capture dispatches idempotent off-RT recovery requests before any new processing.
    void captureDropped() noexcept;
    uint64_t droppedBlocks() const { return mDrops.load(std::memory_order_relaxed); }
    uint64_t discontinuities() const { return mEpoch.load(std::memory_order_acquire); }
  private:
    friend class StreamEffectRegistry;
    struct Block { PcmStamp stamp; uint32_t frames = 0; uint64_t epoch = 0; };
    StreamEndpoint(StreamMetadata, uint32_t maxFrames, uint32_t blocks,
                   uint32_t minimumHistoryFrames, std::shared_ptr<PlaybackActivityJournal>);
    Status queryAvailabilityLocked(ReferenceAvailability*) noexcept;
    void retirePlaybackLocked() noexcept; // Control only; preserves unresolved tombstones.
    Status readOwn(const ReferenceRequest&, void*, size_t, ReferenceResult*) noexcept;
    // Caller owns this capture endpoint's mMutex. Never releases candidate ownership on RT.
    Status selectReferenceLocked(StreamEndpoint**, uint64_t* renderRouteGeneration) noexcept;
    void resetLocked();
    Status bindCapture(EffectKey, CaptureStage, const std::shared_ptr<AttachmentClient>&);
    void activateCapture(EffectKey);
    void unbindCapture(EffectKey);
    void recoverDroppedCaptureLocked() noexcept; // mProcessMutex held; notifications only.
    struct CaptureBinding {
        EffectKey key;
        std::shared_ptr<AttachmentClient> client;
        bool ready = false;
        bool backendAdvanced = false; // Since last drop notification, not inferred from errno.
    };
    // Separate from reference metadata; no registry/metadata lock spans processing.
    // Ownership changes only on control threads while this gate excludes the RT reader.
    std::mutex mProcessMutex;
    std::array<CaptureBinding, 2> mCaptureBindings;
    std::atomic<uint32_t> mCaptureProcessorCount{0};
    std::atomic<bool> mCaptureDropPending{false};
    std::vector<uint8_t> mCaptureScratch;
    const StreamKey mKey;
    std::atomic<bool> mLive{true};
    mutable std::mutex mMutex;
    StreamMetadata mMetadata;
    const uint32_t mMaxFrames;
    const uint32_t mMinimumHistoryFrames;
    const uint32_t mSlotFrames;
    const size_t mBlockBytes;
    std::vector<uint8_t> mStorage;
    std::vector<uint8_t> mStaging;
    std::vector<Block> mBlocks;
    size_t mHead = 0;
    size_t mCount = 0;
    uint64_t mStoredFrames = 0;
    bool mPending = false;
    Block mPendingBlock;
    PcmStamp mCapture;
    std::atomic<uint64_t> mEpoch{1};
    uint64_t mAppliedEpoch = 1;
    std::atomic<uint64_t> mDrops{0};
    // Set by control plane only; reads protected by mMutex. Registry prepares all
    // candidates, so the RT reader rejects multiple live routes rather than choosing first.
    std::array<std::shared_ptr<StreamEndpoint>, 16> mCandidates;
    // Route generation at explicit rule matching, checked again under render lock.
    std::array<uint64_t, 16> mCandidateRouteGenerations{};
    size_t mCandidateCount = 0;
    bool mRuleKnown = false;
    bool mActivityComplete = false;
    uint64_t mAvailabilityEpoch = 1; // Selection/rule generation; mMutex protected.
    std::array<PlaybackRouteHistory*, 16> mActivityRoutes{}; // Stable journal entries, RT never owns.
    size_t mActivityRouteCount = 0;
    const std::shared_ptr<PlaybackActivityJournal> mActivityJournal; // Control ownership only.
    // Low 5 bits are journal index+1; upper bits are exact endpoint route generation.
    std::atomic<uint64_t> mPlaybackBinding{0};
    std::atomic<PlaybackState> mPlaybackState{PlaybackState::Unknown};
};
class AttachmentClient {
  public:
    virtual ~AttachmentClient() = default;
    // No registry/stream lock is held during callbacks. Failure is not acknowledged as attach.
    // Implementations must not keep a strong reference to the effect Binder in this client.
    virtual Status onAttach(const StreamMetadata&, std::shared_ptr<ReferenceProvider>) = 0;
    virtual void onDetach(StreamKey) = 0;
    virtual void onStreamChanged(const StreamMetadata&) = 0;
    virtual CaptureStage captureStage() const noexcept { return CaptureStage::None; }
    // Same attached backend/engine; no effect FMQ, Binder calls or allocation here.
    // Ok without modification is allowed only for a genuinely inactive effect.
    virtual CaptureResult processCapture(StreamKey, const PcmStamp&, const PcmFormat&,
                                         void*, uint32_t) noexcept { return {Status::Unsupported, false}; }
    // Capture-stage implementations enqueue an idempotent keyed recovery request;
    // never reconstruct an engine, wait for a lock, allocate or use Binder here.
    // An unprimed/inactive effect may ignore the request. Real recovery runs off RT.
    virtual void requestCaptureRecovery(StreamKey) noexcept {}
};
class StreamEffectRegistry {
  public:
    static constexpr size_t kMaxStreams = 16;
    static constexpr size_t kMaxEffects = 64;
    static StreamEffectRegistry& instance(); // ONE shared DSO instance in the core/factory process.
    std::shared_ptr<StreamEndpoint> open(StreamMetadata, uint32_t maxPeriodFrames,
                                         uint32_t historyBlocks = 16);
    Status update(const std::shared_ptr<StreamEndpoint>&, StreamMetadata);
    void close(const std::shared_ptr<StreamEndpoint>&);
    EffectKey registerClient(std::shared_ptr<AttachmentClient>);
    void unregisterClient(EffectKey);
    Status attach(const std::shared_ptr<StreamEndpoint>&, EffectKey);
    Status detach(const std::shared_ptr<StreamEndpoint>&, EffectKey);
    // Empty/unknown rules deliberately disable AEC reference selection.
    Status setReferenceRules(std::vector<ReferenceRule>);
  private:
    struct EffectEntry {
        EffectKey key;
        std::shared_ptr<AttachmentClient> client;
        CaptureStage stage = CaptureStage::None; // Queried once at control-plane registration.
        std::shared_ptr<StreamEndpoint> stream;
        // Control-plane only; recursive so callbacks may synchronously close/detach.
        std::shared_ptr<std::recursive_mutex> callbackGate;
        bool registered = false;
        uint64_t serial = 0;
        enum class State { None, Pending, CancelledPending, Attached, Detaching } state = State::None;
    };
    void finishDetach(size_t index, uint64_t serial, std::shared_ptr<AttachmentClient>,
                      std::shared_ptr<StreamEndpoint>, std::shared_ptr<std::recursive_mutex>);
    StreamEffectRegistry();
    PlaybackRouteHistory* ensureHistoryLocked(const std::string&, const std::string&);
    void bindPlaybackLocked(StreamEndpoint&);
    void rebuildCandidatesLocked();
    std::mutex mMutex;
    std::array<std::weak_ptr<StreamEndpoint>, kMaxStreams> mStreams;
    std::array<uint64_t, kMaxStreams> mGenerations{};
    std::array<EffectEntry, kMaxEffects> mEffects;
    std::vector<ReferenceRule> mRules;
    // Max16 sticky route/device histories, preallocated once; never evicted/reset by
    // rule/capture changes. RT atomics only. Exhaustion disables NoPlayback, not audio.
    const std::shared_ptr<PlaybackActivityJournal> mActivityJournal;
    uint64_t mNextEffect = 1;
};
} // namespace pbem00::audio::hooks
