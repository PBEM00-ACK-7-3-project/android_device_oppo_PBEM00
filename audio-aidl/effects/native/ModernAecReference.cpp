// SPDX-License-Identifier: Apache-2.0
#include "ModernAecReference.h"
#include <cerrno>
#include <cmath>
#include <algorithm>
namespace pbem00::audio::effects {
namespace {
int statusError(hooks::Status s) {
    using S = hooks::Status;
    switch (s) {
        case S::Ok: return 0;
        case S::ReferenceWarmup: case S::Underflow: return -ENODATA;
        case S::Busy: return -EAGAIN;
        case S::Discontinuity: return -ESTALE;
        case S::FormatMismatch: return -EINVAL;
        case S::Closed: return -ENODEV;
        case S::Unsupported: case S::NotFound: return -ENOTSUP;
        default: return -EIO;
    }
}
// Product policy: hardware stamps preserve primary's conservative one-period
// plus query-time uncertainty. 4320@48k=90ms leaves <=10ms query budget. This
// bound is NOT a claim of 100ms (or 1ms) measured acoustic alignment precision.
constexpr int64_t kMaxSourceUncertaintyNs = 100000000;
bool same(const hooks::ReferenceFormat& a, const hooks::ReferenceFormat& b) {
    return a.pcm == b.pcm && a.render == b.render &&
        a.captureRouteGeneration == b.captureRouteGeneration &&
        a.renderRouteGeneration == b.renderRouteGeneration;
}
}
void CaptureRecoveryQueue::publish(hooks::StreamKey key, bool enabled) noexcept {
    mEpoch.store(0,std::memory_order_seq_cst);
    mId.store(key.id,std::memory_order_seq_cst);
    mGeneration.store(key.generation,std::memory_order_seq_cst);
    // Saturation disables recovery rather than ever reusing a token (practically unreachable).
    if (mSerial != UINT64_MAX - 1) mSerial += 2;
    mEpoch.store(enabled && key.id && key.generation && mSerial != UINT64_MAX - 1 ? mSerial : 0,
                 std::memory_order_seq_cst);
}
bool CaptureRecoveryQueue::request(hooks::StreamKey key) noexcept {
    auto epoch = mEpoch.load(std::memory_order_seq_cst);
    if (!epoch || (epoch & 1) || mId.load(std::memory_order_seq_cst) != key.id ||
        mGeneration.load(std::memory_order_seq_cst) != key.generation) return false;
    // A single CAS validates the exact run and queues it atomically. No retry,
    // allocation, mutex, or optional metadata read on the capture thread.
    return mEpoch.compare_exchange_strong(epoch,epoch | 1,std::memory_order_seq_cst);
}
bool CaptureRecoveryQueue::take() noexcept {
    auto epoch = mEpoch.load(std::memory_order_seq_cst);
    return (epoch & 1) && mEpoch.compare_exchange_strong(epoch,epoch & ~uint64_t{1},
                                                       std::memory_order_seq_cst);
}
void ModernAecReference::configure(uint32_t frames) {
    mStereo16.resize(size_t(frames) * 2);
    mStereoFloat.resize(size_t(frames) * 2);
    mMono.resize(frames);
    reset();
}
int ModernAecReference::bind(const hooks::StreamMetadata& metadata,
                            std::shared_ptr<hooks::ReferenceProvider> provider) {
    if (!provider || metadata.direction != hooks::Direction::Capture || metadata.pcm.rate != 48000 ||
        metadata.pcm.channels != 1 || metadata.pcm.sample != hooks::SampleFormat::S16LE ||
        metadata.pcm.layoutTag != 3 || metadata.pcm.layout != 1 ||
        !metadata.key.id || !metadata.key.generation || !metadata.routeGeneration) return -EINVAL;
    mProvider = std::move(provider); mCapture = metadata.key;
    mCaptureRoute = metadata.routeGeneration;
    reset(); return 0;
}
void ModernAecReference::detach(hooks::StreamKey key) {
    if (key == mCapture) { mProvider.reset(); reset(); }
}
void ModernAecReference::changed(const hooks::StreamMetadata& metadata) {
    if (metadata.key != mCapture) return;
    mChanged = true; // Explicit reset/rebind required; don't silently carry old adaptation across routes.
    mCaptureRoute = metadata.routeGeneration;
}
void ModernAecReference::reset() {
    mHaveSnapshot = false; mHaveAvailability = false; mChanged = false; mNextFrame = -1; mNextTimeNs = 0;
    mPrepared = false; mPreflight = {};
}
int ModernAecReference::providerResult(hooks::Status status) {
    using S = hooks::Status;
    if (status == S::Ok) return 0;
    const bool transient = status == S::ReferenceWarmup || status == S::Busy || status == S::Underflow;
    mPreflight = {statusError(status), transient ? CaptureDisposition::ReferencePreflight :
        status == S::Discontinuity ? CaptureDisposition::ContinuityGap : CaptureDisposition::Unsupported,false};
    return mPreflight.error;
}
CaptureProcessingResult ModernAecReference::preflight(uint32_t frames, const hooks::PcmStamp& capture) {
    mPrepared = false; mPreflight = {};
    const int error = prepareStaged(frames,capture);
    if (!error) return {};
    if (mPreflight.error) return mPreflight;
    return {error,CaptureDisposition::Invalid,false};
}
int ModernAecReference::prepareStaged(uint32_t frames, const hooks::PcmStamp& capture) {
    if (!mProvider) return -ENODEV;
    if (mChanged) return -ESTALE;
    if (!frames || frames > mMono.size() || frames % 480) return -EINVAL;
    if (capture.routeGeneration != mCaptureRoute) return -ESTALE;
    hooks::ReferenceAvailability availability;
    int error = providerResult(mProvider->queryAvailability(&availability));
    if (error) return error;
    if (!availability.epoch || availability.captureRouteGeneration != mCaptureRoute) return -ESTALE;
    if (mHaveAvailability && (availability.mode != mAvailability.mode || availability.epoch != mAvailability.epoch)) {
        mPreflight = {-ESTALE,CaptureDisposition::ContinuityGap,false};
        return -ESTALE; // Mode/selection changes require worker reconstruction before any callback.
    }
    if (availability.mode == hooks::ReferenceMode::NoPlayback) {
        // Authoritative digital idle, not underflow. AEC still executes real native
        // forward PCM; there is no synthetic reverse audio or raw passthrough.
        error = providerResult(mProvider->validateAvailability(availability));
        if (error) return error;
        mPendingAvailability = availability;
        mPendingCapture = capture; mPendingFrames = frames; mPrepared = true;
        return 0; // No echo alignment clock is needed when no playback can be queued.
    }
    if (capture.clock != hooks::ClockDomain::Monotonic ||
        capture.kind != hooks::TimestampKind::HardwareCapture || capture.framePosition < 0 ||
        capture.timeNs <= 0 || capture.uncertaintyNs < 0 || capture.uncertaintyNs > kMaxSourceUncertaintyNs ||
        capture.routeGeneration != mCaptureRoute) return -ESTALE;
    // One real capture period per call. Reject duplicate stamps, gaps or overlap,
    // even when the FMQ client is delayed relative to the capture worker.
    if (mNextFrame >= 0 && (capture.framePosition != mNextFrame ||
        std::abs(capture.timeNs - mNextTimeNs) > capture.uncertaintyNs + mPreviousUncertaintyNs + 20834)) {
        mPreflight = {-ESTALE,CaptureDisposition::ContinuityGap,false};
        return -ESTALE; // Same-route PCM restart/gap, not an engine or format failure.
    }
    hooks::ReferenceFormat snapshot;
    error = providerResult(mProvider->referenceFormat(&snapshot));
    if (error) return error;
    const auto& pcm = snapshot.pcm;
    // Real positional stereo layout identity (AudioChannelLayout::layoutMask=3,
    // L|R=3), not merely "two channels". Never reinterpret capture mono bytes.
    if (pcm.rate != 48000 || pcm.channels != 2 || pcm.layoutTag != 3 || pcm.layout != 3 ||
        (pcm.sample != hooks::SampleFormat::S16LE && pcm.sample != hooks::SampleFormat::Float32LE))
        return -EINVAL;
    if (!snapshot.render.id || !snapshot.render.generation ||
        snapshot.captureRouteGeneration != mCaptureRoute || !snapshot.renderRouteGeneration) return -ESTALE;
    if (mHaveSnapshot && !same(snapshot, mSnapshot)) {
        mPreflight = {-ESTALE,CaptureDisposition::ContinuityGap,false};
        return -ESTALE; // A valid, newly selected render cannot inherit old adaptation.
    }
    hooks::ReferenceRequest request;
    request.pcm = pcm; request.frames = frames; request.reference = snapshot;
    request.capture = capture; request.firstFrameTimeNs = capture.timeNs;
    request.maxAgeNs = 0; request.requireHardwareTiming = true;
    hooks::ReferenceResult result;
    void* destination = pcm.sample == hooks::SampleFormat::S16LE ?
        static_cast<void*>(mStereo16.data()) : static_cast<void*>(mStereoFloat.data());
    const size_t bytes = size_t(frames) * (pcm.sample == hooks::SampleFormat::S16LE ? 4 : 8);
    error = providerResult(mProvider->readReference(request, destination, bytes, &result));
    if (error) return error;
    if (result.frames != frames || result.render != snapshot.render ||
        result.stamp.routeGeneration != snapshot.renderRouteGeneration ||
        result.stamp.clock != hooks::ClockDomain::Monotonic ||
        result.stamp.kind != hooks::TimestampKind::HardwarePresentation ||
        result.stamp.framePosition < 0 || result.stamp.uncertaintyNs < 0 ||
        result.stamp.uncertaintyNs > kMaxSourceUncertaintyNs || !result.discontinuity ||
        std::abs(result.stamp.timeNs - capture.timeNs) > 20834) return -ESTALE;
    if (mHaveSnapshot && result.discontinuity != mDiscontinuity) {
        mPreflight = {-ESTALE,CaptureDisposition::ContinuityGap,false};
        return -ESTALE;
    }
    for (size_t i = 0; i < frames; ++i) {
        float l, r;
        if (pcm.sample == hooks::SampleFormat::S16LE) {
            l = mStereo16[2*i] / 32768.0f; r = mStereo16[2*i+1] / 32768.0f;
        } else { l = mStereoFloat[2*i]; r = mStereoFloat[2*i+1]; }
        if (!std::isfinite(l) || !std::isfinite(r) || std::abs(l) > 1 || std::abs(r) > 1) return -EINVAL;
        mMono[i] = (l * 0.5f) + (r * 0.5f);
    }
    error = providerResult(mProvider->validateAvailability(availability));
    if (error) return error;
    mPendingAvailability = availability;
    mPendingSnapshot = snapshot; mPendingDiscontinuity = result.discontinuity;
    mPendingCapture = capture; mPendingFrames = frames; mPrepared = true;
    return 0;
}
void ModernAecReference::commit() noexcept {
    if (!mPrepared) return;
    mAvailability = mPendingAvailability; mHaveAvailability = true;
    if (needsReference()) {
        mSnapshot = mPendingSnapshot; mDiscontinuity = mPendingDiscontinuity; mHaveSnapshot = true;
        mPreviousUncertaintyNs = mPendingCapture.uncertaintyNs;
        mNextFrame = mPendingCapture.framePosition + mPendingFrames;
        mNextTimeNs = mPendingCapture.timeNs + int64_t(mPendingFrames) * 1000000000 / 48000;
    }
    mPrepared = false;
}
CaptureProcessingResult ModernCaptureProcessor::processResult(NativeBackend& backend, bool aec,
    const hooks::PcmStamp& stamp, void* pcm,uint32_t frames) noexcept {
    if (!pcm || !frames || frames % 480 || frames > mInput.size())
        return {-EINVAL,CaptureDisposition::Invalid,false};
    const float* reference = nullptr;
    auto mode = NativeBackend::AecReferenceMode::Required;
    if (aec) {
        const auto prepared=mReference.preflight(frames,stamp);
        if (prepared.error) return prepared;
        if (mReference.needsReference()) reference=mReference.mono();
        else mode=NativeBackend::AecReferenceMode::NoPlayback;
    }
    const auto* input=static_cast<const int16_t*>(pcm);
    for(size_t i=0;i<frames;++i) mInput[i]=input[i]/32768.0f;
    const auto result=backend.tryProcessPeriod(mInput.data(),mOutput.data(),frames,reference,mode);
    // The owning endpoint validates availability again after the entire AEC->NS
    // transaction before publishing caller PCM; post-callback races are its drop,
    // not a falsely harmless native callback error.
    if(result.error || result.consumed!=frames || result.produced!=frames) {
        mReference.abort();
        return {result.error ? result.error : -EPROTO,
            result.backendEntered ? CaptureDisposition::NativeFailure :
                result.error == -EAGAIN ? CaptureDisposition::ReferencePreflight : CaptureDisposition::Invalid,
            result.backendEntered};
    }
    if (aec) mReference.commit();
    auto* output=static_cast<int16_t*>(pcm);
    for(size_t i=0;i<frames;++i) output[i]=static_cast<int16_t>(
        std::clamp(std::round(mOutput[i]*32768.0f),-32768.0f,32767.0f));
    return {0,CaptureDisposition::Ready,result.backendEntered};
}
} // namespace pbem00::audio::effects
