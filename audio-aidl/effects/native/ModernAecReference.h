// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../hooks/StreamEffectRegistry.h"
#include "NativeBackend.h"
#include <vector>
namespace pbem00::audio::effects {
// Single-slot, keyed notification shared by the controller and source-fake tests.
// publish()/take() run under the controller work mutex; request() is bounded RT.
// Epoch+pending share one atomic so an old request cannot overwrite a new run.
class CaptureRecoveryQueue final {
  public:
    void publish(hooks::StreamKey, bool enabled) noexcept;
    bool request(hooks::StreamKey) noexcept;
    bool pending() const noexcept { return (mEpoch.load(std::memory_order_seq_cst) & 1) != 0; }
    bool take() noexcept;
  private:
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    uint64_t mSerial = 0; // Controller work mutex only; never reused across runs.
    std::atomic<uint64_t> mEpoch{0}, mId{0}, mGeneration{0};
};
// Device-owned bridge: real route-selected render PCM -> mono float reference.
// No native calls, Binder IPC, allocation or silence substitution in prepare().
enum class CaptureDisposition { Ready, ReferencePreflight, ContinuityGap, Unsupported, Invalid, NativeFailure };
struct CaptureProcessingResult {
    int error = 0;
    CaptureDisposition disposition = CaptureDisposition::Ready;
    bool backendEntered = false;
};
class ModernAecReference final {
  public:
    void configure(uint32_t maxFrames);
    int bind(const hooks::StreamMetadata&, std::shared_ptr<hooks::ReferenceProvider>);
    void detach(hooks::StreamKey);
    void changed(const hooks::StreamMetadata&);
    void reset(); // Explicit algorithm reset permits a fresh timeline/route snapshot.
    bool bound() const { return bool(mProvider); }
    CaptureProcessingResult preflight(uint32_t frames, const hooks::PcmStamp&);
    void commit() noexcept;
    void abort() noexcept { mPrepared = false; }
    bool committed() const { return mHaveAvailability; }
    bool needsReference() const { return mPendingAvailability.mode == hooks::ReferenceMode::Reference; }
    const float* mono() const { return mMono.data(); }
  private:
    int prepareStaged(uint32_t, const hooks::PcmStamp&);
    int providerResult(hooks::Status);
    std::shared_ptr<hooks::ReferenceProvider> mProvider;
    hooks::StreamKey mCapture;
    uint64_t mCaptureRoute = 0, mDiscontinuity = 0;
    hooks::ReferenceFormat mSnapshot;
    bool mHaveSnapshot = false, mHaveAvailability = false, mChanged = false, mPrepared = false;
    hooks::ReferenceAvailability mAvailability, mPendingAvailability;
    CaptureProcessingResult mPreflight;
    hooks::ReferenceFormat mPendingSnapshot;
    uint64_t mPendingDiscontinuity = 0;
    hooks::PcmStamp mPendingCapture;
    uint32_t mPendingFrames = 0;
    int64_t mNextFrame = -1, mNextTimeNs = 0, mPreviousUncertaintyNs = 0;
    std::vector<int16_t> mStereo16;
    std::vector<float> mStereoFloat, mMono;
};
// Actual local stream sample path, shared by NativeEffect and source-fake tests.
// Control-plane state/attachment checks stay in NativeEffect; this owns bounded
// scratch and exact reference/sample processing, with no per-period allocation.
class ModernCaptureProcessor final {
  public:
    void configure(uint32_t frames) {
        mInput.resize(frames); mOutput.resize(frames); mReference.configure(frames);
    }
    ModernAecReference& reference() { return mReference; }
    uint32_t capacity() const { return mInput.size(); }
    // Control/worker only. Recreate the audited no-op-RESET engines, restore
    // committed controls and restart; never invoked by processResult().
    int recover(NativeBackend& backend) {
        int error = backend.reset();
        if (!error) error = backend.start();
        if (!error) mReference.reset();
        return error;
    }
    CaptureProcessingResult processResult(NativeBackend&, bool aec, const hooks::PcmStamp&,
                                           void* pcm, uint32_t frames) noexcept;
    int process(NativeBackend& backend, bool aec, const hooks::PcmStamp& stamp,
                void* pcm, uint32_t frames) noexcept {
        return processResult(backend,aec,stamp,pcm,frames).error;
    }
  private:
    ModernAecReference mReference;
    std::vector<float> mInput,mOutput;
};
} // namespace pbem00::audio::effects
