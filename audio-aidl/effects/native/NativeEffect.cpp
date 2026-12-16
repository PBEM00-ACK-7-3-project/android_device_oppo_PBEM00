// SPDX-License-Identifier: Apache-2.0
#include "NativeEffect.h"
#include "NativeFmqProcess.h"
#include "ModernAecReference.h"
#include "../hooks/AidlEffectAttachment.h"

#include <aidl/android/hardware/audio/effect/DefaultExtension.h>
#include <fmq/AidlMessageQueue.h>
#include <fmq/EventFlag.h>
#include <media/AidlConversionCppNdk.h>
#include <system/audio_effects/aidl_effects_utils.h>
#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cmath>
#include <cstring>
#include <optional>
#include <pthread.h>
#include <unordered_map>

namespace pbem00::audio::effects {
namespace {
using EventFlag = ::android::hardware::EventFlag;
using Flavor = ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using DataMQ = ::android::AidlMessageQueue<float, Flavor>;
using StatusMQ = ::android::AidlMessageQueue<ae::IEffect::Status, Flavor>;
ndk::ScopedAStatus errorStatus(int error) {
    if (!error) return ndk::ScopedAStatus::ok();
    if (error == -EINVAL || error == -EPROTO)
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    if (error == -EBUSY) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    if (error == -ENOTSUP || error == -ENOENT)
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    return ndk::ScopedAStatus::fromServiceSpecificError(error);
}
ac::AudioUuid toAidl(const effect_uuid_t& uuid) {
    ac::AudioUuid result;
    result.timeLow = static_cast<int32_t>(uuid.timeLow);
    result.timeMid = uuid.timeMid;
    result.timeHiAndVersion = uuid.timeHiAndVersion;
    result.clockSeq = uuid.clockSeq;
    result.node.assign(std::begin(uuid.node), std::end(uuid.node));
    return result;
}
const PluginSpec* findSpec(const ac::AudioUuid& uuid) {
    for (const auto& spec : nativePluginManifest())
        if (toAidl(spec.descriptor.uuid) == uuid && validateSpec(spec) == 0) return &spec;
    return nullptr;
}
uint32_t readLe(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
void appendLe(std::vector<uint8_t>* out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out->push_back(static_cast<uint8_t>(value >> (i * 8)));
}
int descriptorFor(const PluginSpec& spec, ae::Descriptor* result) {
    if (!result || validateSpec(spec)) return -EINVAL;
    ae::Descriptor d;
    const auto& native = spec.descriptor;
    auto& common = d.common;
    common.id.type = toAidl(native.type);
    common.id.uuid = toAidl(native.uuid);
    common.cpuLoad = native.cpuLoad;
    common.memoryUsage = native.memoryUsage;
    common.name = native.name;
    common.implementor = native.implementor;
    auto& flags = common.flags;
    flags.type = static_cast<ae::Flags::Type>((native.flags & EFFECT_FLAG_TYPE_MASK) >> EFFECT_FLAG_TYPE_SHIFT);
    flags.insert = static_cast<ae::Flags::Insert>((native.flags & EFFECT_FLAG_INSERT_MASK) >> EFFECT_FLAG_INSERT_SHIFT);
    flags.volume = static_cast<ae::Flags::Volume>((native.flags & EFFECT_FLAG_VOLUME_MASK) >> EFFECT_FLAG_VOLUME_SHIFT);
    flags.hwAcceleratorMode = static_cast<ae::Flags::HardwareAccelerator>(
        (native.flags & EFFECT_FLAG_HW_ACC_MASK) >> EFFECT_FLAG_HW_ACC_SHIFT);
    flags.offloadIndication = native.flags & EFFECT_FLAG_OFFLOAD_SUPPORTED;
    flags.deviceIndication = native.flags & EFFECT_FLAG_DEVICE_IND;
    flags.audioModeIndication = native.flags & EFFECT_FLAG_AUDIO_MODE_IND;
    flags.audioSourceIndication = native.flags & EFFECT_FLAG_AUDIO_SOURCE_IND;
    flags.bypass = native.flags & EFFECT_FLAG_NO_PROCESS;
    flags.notEligibleForSuspend = native.flags & EFFECT_FLAG_NOT_ELIGIBLE_SUSPEND;
    if (spec.typedNoiseSuppression) {
        ae::Range::NoiseSuppressionRange range;
        range.min = ae::NoiseSuppression::make<ae::NoiseSuppression::level>(ae::NoiseSuppression::Level::LOW);
        range.max = ae::NoiseSuppression::make<ae::NoiseSuppression::level>(ae::NoiseSuppression::Level::VERY_HIGH);
        d.capability.range.set<ae::Range::noiseSuppression>(std::vector<ae::Range::NoiseSuppressionRange>{range});
    }
    if (spec.typedAcousticEchoCanceler) {
        ae::Range::AcousticEchoCancelerRange delay, mobile;
        delay.min = ae::AcousticEchoCanceler::make<ae::AcousticEchoCanceler::echoDelayUs>(0);
        delay.max = ae::AcousticEchoCanceler::make<ae::AcousticEchoCanceler::echoDelayUs>(500000);
        mobile.min = mobile.max = ae::AcousticEchoCanceler::make<ae::AcousticEchoCanceler::mobileMode>(false);
        d.capability.range.set<ae::Range::acousticEchoCanceler>(
            std::vector<ae::Range::AcousticEchoCancelerRange>{delay,mobile});
    }
    if (!spec.typedNoiseSuppression && !spec.typedAcousticEchoCanceler) {
        ae::DefaultExtension capability;
        appendLe(&capability.bytes, kVendorCapabilityMagic);
        appendLe(&capability.bytes, spec.parameters.size());
        for (const auto& r : spec.parameters) {
            appendLe(&capability.bytes, r.id); appendLe(&capability.bytes, r.valueBytes);
            appendLe(&capability.bytes, r.writable);
        }
        if (d.capability.vendorExtension.extension.setParcelable(capability) != STATUS_OK) return -EIO;
    }
    *result = std::move(d);
    return 0;
}
int convertCommon(const ae::Parameter::Common& common, const PluginSpec& spec, NativeConfig* config) {
    const auto& in = common.input;
    const auto& out = common.output;
    auto floatPcm = [](const ac::AudioFormatDescription& format) {
        return format.type == ac::AudioFormatType::PCM && format.pcm == ac::PcmType::FLOAT_32_BIT &&
               format.encoding.empty();
    };
    if (!config || !floatPcm(in.base.format) || !floatPcm(out.base.format) ||
        in.base.sampleRate != out.base.sampleRate || in.base.sampleRate <= 0 ||
        in.base.channelMask != out.base.channelMask || in.frameCount <= 0 ||
        in.frameCount != out.frameCount || in.frameCount > spec.maxFrames) return -EINVAL;
    const bool isInput = (spec.descriptor.flags & EFFECT_FLAG_TYPE_MASK) == EFFECT_FLAG_TYPE_PRE_PROC;
    const auto mask = ::aidl::android::aidl2legacy_AudioChannelLayout_audio_channel_mask_t(
        in.base.channelMask, isInput);
    if (!mask.has_value()) return -EINVAL;
    const uint32_t channels = __builtin_popcount(static_cast<uint32_t>(*mask));
    if (!channels || channels > 8) return -EINVAL;
    *config = {common.session, common.ioHandle, static_cast<uint32_t>(in.base.sampleRate),
               static_cast<uint32_t>(*mask), channels, static_cast<uint32_t>(in.frameCount)};
    return 0;
}
struct Queues {
    std::unique_ptr<StatusMQ> status;
    std::unique_ptr<DataMQ> input, output;
    EventFlag* event = nullptr;
    std::vector<float> in, out;
    ~Queues() { if (event) EventFlag::deleteEventFlag(&event); }
    int create(const NativeConfig& c) {
        const size_t samples = static_cast<size_t>(c.frames) * c.channels;
        status = std::make_unique<StatusMQ>(1, true);
        input = std::make_unique<DataMQ>(samples);
        output = std::make_unique<DataMQ>(samples);
        if (!status->isValid() || !input->isValid() || !output->isValid()) return -ENOMEM;
        if (EventFlag::createEventFlag(status->getEventFlagWord(), &event) != ::android::OK || !event)
            return -EIO;
        in.resize(samples); out.resize(samples);
        return 0;
    }
    void duplicate(ae::IEffect::OpenEffectReturn* result) {
        result->statusMQ = status->dupeDesc();
        result->inputDataMQ = input->dupeDesc();
        result->outputDataMQ = output->dupeDesc();
    }
    bool publish(const ae::IEffect::Status& value) {
        // Preflighted single producer; use FMQ's own notification bits so the
        // real EffectHalAidl::readBlocking wakes. The 1ns bound prevents a
        // malicious/stalled consumer from blocking lifecycle locks.
        return status->writeBlocking(&value, 1, 1 /* timeout ns */);
    }
    void discard() {
        // The server owns only the input read pointer. Status/output queues
        // belong to their client consumer; never drain them from this side.
        const auto inCount = input->availableToRead();
        if (inCount <= in.size()) input->read(in.data(), inCount);
        // Server is output producer; never mutate client's read pointer. RESET
        // doesn't silently consume output already owned by the client.
    }
};
class NativeEffect final : public ae::BnEffect {
  public:
    NativeEffect(PluginSpec spec, std::shared_ptr<NativeLibrary> library, ae::Descriptor descriptor)
        : mSpec(std::move(spec)), mBackend(mSpec, std::move(library)), mDescriptor(std::move(descriptor)) {}
    ~NativeEffect() override { shutdown(); }
    ::pbem00::audio::hooks::Status onAttach(const ::pbem00::audio::hooks::StreamMetadata& metadata,
        std::shared_ptr<::pbem00::audio::hooks::ReferenceProvider> provider) {
        namespace hooks = ::pbem00::audio::hooks;
        std::lock_guard work(mWorkMutex);
        if (mDestroyed) return hooks::Status::Closed;
        if (mSpec.requiresStreamControl || (mSpec.descriptor.flags & EFFECT_FLAG_HW_ACC_MASK))
            return hooks::Status::Unsupported;
        const bool capture = (mSpec.descriptor.flags & EFFECT_FLAG_TYPE_MASK) == EFFECT_FLAG_TYPE_PRE_PROC;
        if (capture != (metadata.direction == hooks::Direction::Capture)) return hooks::Status::FormatMismatch;
        if (std::find(mSpec.sampleRates.begin(), mSpec.sampleRates.end(), metadata.pcm.rate) == mSpec.sampleRates.end() ||
            !metadata.pcm.channels || metadata.pcm.channels > 8) return hooks::Status::FormatMismatch;
        if ((mSpec.typedNoiseSuppression || mSpec.typedAcousticEchoCanceler) && (metadata.pcm.channels != 1 ||
            metadata.pcm.sample != hooks::SampleFormat::S16LE)) return hooks::Status::FormatMismatch;
        if (mQueues && (metadata.pcm.rate != static_cast<uint32_t>(mCommon.input.base.sampleRate) ||
            metadata.pcm.channels != mBackend.config().channels)) return hooks::Status::FormatMismatch;
        if (mAttached && mAttached->key != metadata.key) return hooks::Status::Busy;
        if (mSpec.typedAcousticEchoCanceler && mCaptureProcessor.reference().bind(metadata, std::move(provider)))
            return hooks::Status::FormatMismatch;
        if ((mNeedsReconstruct || mHasProcessed) && mQueues) {
            const bool active = mState == ae::State::PROCESSING;
            int error = mBackend.reset();
            if (!error && active) error = mBackend.start();
            if (error) { mFault = true; return hooks::Status::BackendFailure; }
            mNeedsReconstruct = false; mFault = false;
            mCaptureProcessor.reference().reset();
        }
        mAttached = metadata;
        mHasProcessed=false; publishRecoveryIdentity();
        mCondition.notify_one();
        return hooks::Status::Ok; // Stream-owned processing; AEC needs exact causal stamp.
    }
    ::pbem00::audio::hooks::CaptureStage captureStage() const noexcept {
        using Stage = ::pbem00::audio::hooks::CaptureStage;
        return mSpec.typedAcousticEchoCanceler ? Stage::Aec : mSpec.typedNoiseSuppression ? Stage::Ns : Stage::None;
    }
    void requestCaptureRecovery(::pbem00::audio::hooks::StreamKey key) noexcept {
        // No optional metadata read or control lock on RT. The even epoch is
        // a coherent key/run publication; every STOP/detach/route/close invalidates it.
        if (mRecovery.request(key)) mCondition.notify_one();
    }
    ::pbem00::audio::hooks::CaptureResult processCapture(::pbem00::audio::hooks::StreamKey key,
        const ::pbem00::audio::hooks::PcmStamp& stamp,
        const ::pbem00::audio::hooks::PcmFormat& format, void* pcm, uint32_t frames) noexcept {
        namespace hooks = ::pbem00::audio::hooks;
        std::unique_lock work(mWorkMutex,std::try_to_lock);
        if (!work.owns_lock()) return {hooks::Status::ReferenceWarmup,false};
        if (mDestroyed || !mQueues || !mAttached || mAttached->key != key) return {hooks::Status::Closed,false};
        if (mState == ae::State::IDLE && !mFault) return {hooks::Status::Ok,false}; // Disabled, not processed.
        if (mState != ae::State::PROCESSING || mFault || mNeedsReconstruct)
            return {hooks::Status::BackendFailure,false};
        if (mRecovery.pending()) return {hooks::Status::ReferenceWarmup,false};
        if (!pcm || format != mAttached->pcm || format.sample != hooks::SampleFormat::S16LE ||
            format.rate != 48000 || format.channels != 1 || !frames || frames % 480 ||
            frames > mCaptureProcessor.capacity() ||
            (mSpec.typedAcousticEchoCanceler && stamp.routeGeneration != mAttached->routeGeneration))
            return {hooks::Status::FormatMismatch,false};
        const auto result = mCaptureProcessor.processResult(mBackend,mSpec.typedAcousticEchoCanceler,stamp,pcm,frames);
        if (!result.error) {
            if (!mHasProcessed && result.backendEntered) { mHasProcessed = true; publishRecoveryIdentity(); }
            return {hooks::Status::Ok,result.backendEntered};
        }
        // No errno-based native failure masking: a callback may have changed
        // adaptation despite returning -EAGAIN/-ENODATA with zero consumed PCM.
        if (result.backendEntered || result.disposition == CaptureDisposition::NativeFailure) {
            mHasProcessed = mHasProcessed || result.backendEntered; mFault = true;
            return {hooks::Status::BackendFailure,result.backendEntered};
        }
        if (result.disposition == CaptureDisposition::ReferencePreflight ||
            (result.disposition == CaptureDisposition::ContinuityGap && mHasProcessed)) {
            if (mHasProcessed) requestCaptureRecovery(key);
            return {hooks::Status::ReferenceWarmup,false};
        }
        return {result.disposition == CaptureDisposition::Unsupported ? hooks::Status::Unsupported :
            result.disposition == CaptureDisposition::ContinuityGap ? hooks::Status::Discontinuity :
            hooks::Status::FormatMismatch,false};
    }
    void onDetach(::pbem00::audio::hooks::StreamKey key) {
        std::lock_guard work(mWorkMutex);
        if (mAttached && mAttached->key == key) {
            mCaptureProcessor.reference().detach(key); mAttached.reset(); mNeedsReconstruct = true;
            mHasProcessed=false; publishRecoveryIdentity();
            if (mState == ae::State::PROCESSING) mFault = true;
            mCondition.notify_one();
        }
    }
    void onStreamChanged(const ::pbem00::audio::hooks::StreamMetadata& metadata) {
        std::lock_guard work(mWorkMutex);
        if (!mAttached || mAttached->key != metadata.key) return;
        const bool changed = mAttached->pcm != metadata.pcm ||
            mAttached->routeGeneration != metadata.routeGeneration ||
            mAttached->route != metadata.route || mAttached->device != metadata.device;
        if (changed) {
            mCaptureProcessor.reference().changed(metadata); mNeedsReconstruct = true;
            // Route/control callbacks run off RT. Reconstruct while preserving
            // the public state and committed controls, never old adaptation on a new route.
            const bool active = mState == ae::State::PROCESSING;
            int error = mQueues ? mBackend.reset() : 0;
            if (!error && active) error = mBackend.start();
            if (error) mFault = true;
            else { mNeedsReconstruct = false; mFault = false; mCaptureProcessor.reference().reset(); }
        }
        mAttached = metadata;
        if (changed) { mHasProcessed=false; publishRecoveryIdentity(); }
    }
    ndk::ScopedAStatus open(const ae::Parameter::Common& common,
        const std::optional<ae::Parameter::Specific>& specific, OpenEffectReturn* result) override {
        if (!result) return errorStatus(-EINVAL);
        std::lock_guard api(mApiMutex);
        std::lock_guard work(mWorkMutex);
        if (mDestroyed) return errorStatus(-EBUSY);
        if (mQueues) { mQueues->duplicate(result); return ndk::ScopedAStatus::ok(); }
        NativeConfig config{};
        if (int error = convertCommon(common, mSpec, &config); error) return errorStatus(error);
        if (mAttached && (mAttached->pcm.rate != config.rate || mAttached->pcm.channels != config.channels))
            return errorStatus(-EINVAL);
        // Validate vendor payload BEFORE native create. No unsupported open-specific ACK.
        if (specific) {
            uint32_t id;
            std::vector<uint8_t> value;
            if (int error = decodeSpecific(*specific, &id, &value); error) return errorStatus(error);
        }
        auto queues = std::make_unique<Queues>();
        if (int error = queues->create(config); error) return errorStatus(error);
        mCaptureProcessor.configure(config.frames);
        if (int error = mBackend.open(config); error) return errorStatus(error);
        mNeedsReconstruct = false;
        if (specific) {
            if (int error = setSpecific(*specific); error) { mBackend.close(); return errorStatus(error); }
        }
        mQueues = std::move(queues);
        mCommon = common;
        // Source-verified NsInit default. Never call the blob's empty GET stub.
        if (!specific) mNsLevel = ae::NoiseSuppression::Level::MEDIUM;
        mExit = false;
        const int error = pthread_create(&mThread, nullptr, workerEntry, this);
        if (error) {
            mBackend.close(); mQueues.reset(); return errorStatus(-error);
        }
        mJoinable = true;
        mState = ae::State::IDLE;
        mFault = false; mHasProcessed=false; publishRecoveryIdentity();
        mQueues->duplicate(result);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus close() override {
        std::lock_guard api(mApiMutex);
        {
            std::lock_guard work(mWorkMutex);
            if (!mQueues) return ndk::ScopedAStatus::ok();
            if (!mFault && (mState == ae::State::PROCESSING || mState == ae::State::DRAINING))
                return errorStatus(-EBUSY);
        }
        return errorStatus(shutdownLocked());
    }
    int shutdown() {
        std::lock_guard api(mApiMutex);
        { std::lock_guard work(mWorkMutex); mDestroyed = true; }
        return shutdownLocked();
    }
    ndk::ScopedAStatus getDescriptor(ae::Descriptor* result) override {
        if (!result) return errorStatus(-EINVAL);
        *result = mDescriptor;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getState(ae::State* result) override {
        if (!result) return errorStatus(-EINVAL);
        std::lock_guard work(mWorkMutex);
        *result = mState;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus command(ae::CommandId command) override {
        std::lock_guard api(mApiMutex);
        std::lock_guard work(mWorkMutex);
        if (!mQueues) return errorStatus(-EBUSY);
        // Preflight wake before native mutation. On wake failure there is no
        // successful lifecycle transition to roll back.
        if (mQueues->event->wake(ae::kEventFlagDataMqNotEmpty) != ::android::OK)
            return errorStatus(-EIO);
        int error;
        switch (command) {
            case ae::CommandId::START:
                if (mNeedsReconstruct && mState == ae::State::IDLE) {
                    if (const int resetError = mBackend.reset(); resetError) return errorStatus(resetError);
                    mNeedsReconstruct = false; mFault = false; mCaptureProcessor.reference().reset();
                }
                if (mFault) return errorStatus(-EIO);
                if (mSpec.typedAcousticEchoCanceler && !mCaptureProcessor.reference().bound()) return errorStatus(-ENOTSUP);
                if (mAttached && (mAttached->pcm.rate != static_cast<uint32_t>(mCommon.input.base.sampleRate) ||
                    mAttached->pcm.channels != mBackend.config().channels ||
                    mAttached->pcm.sample != ::pbem00::audio::hooks::SampleFormat::S16LE))
                    return errorStatus(-EINVAL);
                if (mState == ae::State::PROCESSING) return ndk::ScopedAStatus::ok();
                error = mBackend.start();
                if (!error) { mState = ae::State::PROCESSING; mCaptureProcessor.reference().reset(); }
                break;
            case ae::CommandId::STOP:
                error = mBackend.stop();
                if (!error) {
                    mState = mBackend.state() == NativeBackend::State::Draining ? ae::State::DRAINING : ae::State::IDLE;
                    // A stopped stream may change reference mode before START.
                    // Reconstruct off RT then, never reuse adaptation after losing its mode key.
                    if (mHasProcessed && (mSpec.typedNoiseSuppression || mSpec.typedAcousticEchoCanceler))
                        mNeedsReconstruct = true;
                    mCaptureProcessor.reference().reset();
                }
                break;
            case ae::CommandId::RESET:
                error = mBackend.reset();
                if (!error) {
                    mState = ae::State::IDLE; mFault = false; mNeedsReconstruct = false;
                    mCaptureProcessor.reference().reset();
                    mQueues->discard();
                    mDataInvalid = true;
                    if (mQueues->event->wake(ae::kEventFlagDataMqUpdate) != ::android::OK) {
                        mFault = true; return errorStatus(-EIO);
                    }
                }
                break;
            default: return errorStatus(-EINVAL);
        }
        if (error) {
            if (mBackend.state() == NativeBackend::State::Faulted) mFault = true;
            return errorStatus(error); // No successful transition on error.
        }
        mHasProcessed=false; publishRecoveryIdentity();
        mCondition.notify_one();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus reopen(OpenEffectReturn* result) override {
        if (!result) return errorStatus(-EINVAL);
        std::lock_guard api(mApiMutex);
        std::lock_guard work(mWorkMutex);
        if (!mQueues) return errorStatus(-EBUSY);
        // Status queue/event remain stable for the whole open lifetime.
        if (mDataInvalid) {
            const auto config = mBackend.config();
            const size_t samples = static_cast<size_t>(config.frames) * config.channels;
            auto input = std::make_unique<DataMQ>(samples);
            auto output = std::make_unique<DataMQ>(samples);
            if (!input->isValid() || !output->isValid()) return errorStatus(-ENOMEM);
            mQueues->input = std::move(input); mQueues->output = std::move(output);
            mQueues->in.resize(samples); mQueues->out.resize(samples);
            mDataInvalid = false;
            mCondition.notify_one();
        }
        mQueues->duplicate(result);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setParameter(const ae::Parameter& param) override {
        std::lock_guard api(mApiMutex);
        std::lock_guard work(mWorkMutex);
        if (!mQueues || mFault) return errorStatus(-EBUSY);
        int error = -ENOTSUP;
        switch (param.getTag()) {
            case ae::Parameter::common: {
                const auto& common = param.get<ae::Parameter::common>();
                NativeConfig config{};
                error = convertCommon(common, mSpec, &config);
                if (!error && mAttached && (mAttached->pcm.rate != config.rate ||
                    mAttached->pcm.channels != config.channels)) error = -EINVAL;
                if (!error) error = mBackend.configure(config);
                if (error && mBackend.state() == NativeBackend::State::Faulted) mFault = true;
                if (!error) {
                    mCommon = common;
                    mCaptureProcessor.configure(config.frames);
                    mDataInvalid = true;
                    if (mQueues->event->wake(ae::kEventFlagDataMqUpdate) != ::android::OK) {
                        mFault = true; return errorStatus(-EIO);
                    }
                }
                break;
            }
            case ae::Parameter::deviceDescription: {
                const auto& devices = param.get<ae::Parameter::deviceDescription>();
                if (devices.empty() || devices.size() > 8) return errorStatus(-EINVAL);
                uint32_t mask = 0;
                const bool capture = (mSpec.descriptor.flags & EFFECT_FLAG_TYPE_MASK) == EFFECT_FLAG_TYPE_PRE_PROC;
                for (const auto& device : devices) {
                    const auto converted = ::aidl::android::aidl2legacy_AudioDeviceDescription_audio_devices_t(device);
                    if (!converted.has_value()) return errorStatus(-EINVAL);
                    const auto value = static_cast<uint32_t>(*converted);
                    if (bool(value & AUDIO_DEVICE_BIT_IN) != capture) return errorStatus(-EINVAL);
                    mask |= value;
                }
                error = mBackend.indication(capture ? EFFECT_CMD_SET_INPUT_DEVICE : EFFECT_CMD_SET_DEVICE, mask);
                if (!error) mDevices = devices;
                break;
            }
            case ae::Parameter::mode: {
                const auto mode = param.get<ae::Parameter::mode>();
                const auto converted = ::aidl::android::aidl2legacy_AudioMode_audio_mode_t(mode);
                if (!converted.has_value()) return errorStatus(-EINVAL);
                error = mBackend.indication(EFFECT_CMD_SET_AUDIO_MODE, *converted);
                if (!error) mMode = mode;
                break;
            }
            case ae::Parameter::source: {
                const auto source = param.get<ae::Parameter::source>();
                const auto converted = ::aidl::android::aidl2legacy_AudioSource_audio_source_t(source);
                if (!converted.has_value()) return errorStatus(-EINVAL);
                error = mBackend.indication(EFFECT_CMD_SET_AUDIO_SOURCE, *converted);
                if (!error) mSource = source;
                break;
            }
            case ae::Parameter::volumeStereo: {
                const auto volume = param.get<ae::Parameter::volumeStereo>();
                error = mBackend.volume(volume.left, volume.right);
                if (!error) mVolume = volume;
                break;
            }
            case ae::Parameter::offload:
                error = mBackend.offload(param.get<ae::Parameter::offload>());
                if (!error) mOffload = param.get<ae::Parameter::offload>();
                break;
            case ae::Parameter::specific: error = setSpecific(param.get<ae::Parameter::specific>()); break;
            default: return errorStatus(-ENOTSUP);
        }
        if (mBackend.state() == NativeBackend::State::Faulted) mFault = true;
        return errorStatus(error);
    }
    ndk::ScopedAStatus getParameter(const ae::Parameter::Id& id, ae::Parameter* result) override {
        if (!result) return errorStatus(-EINVAL);
        std::lock_guard api(mApiMutex);
        std::lock_guard work(mWorkMutex);
        if (!mQueues || mFault) return errorStatus(-EBUSY);
        if (id.getTag() == ae::Parameter::Id::commonTag) {
            switch (id.get<ae::Parameter::Id::commonTag>()) {
                case ae::Parameter::common: result->set<ae::Parameter::common>(mCommon); break;
                case ae::Parameter::deviceDescription:
                    if (!mDevices) return errorStatus(-ENOTSUP);
                    result->set<ae::Parameter::deviceDescription>(*mDevices); break;
                case ae::Parameter::mode:
                    if (!mMode) return errorStatus(-ENOTSUP);
                    result->set<ae::Parameter::mode>(*mMode); break;
                case ae::Parameter::source:
                    if (!mSource) return errorStatus(-ENOTSUP);
                    result->set<ae::Parameter::source>(*mSource); break;
                case ae::Parameter::volumeStereo:
                    if (!mVolume) return errorStatus(-ENOTSUP);
                    result->set<ae::Parameter::volumeStereo>(*mVolume); break;
                case ae::Parameter::offload:
                    if (!mOffload) return errorStatus(-ENOTSUP);
                    result->set<ae::Parameter::offload>(*mOffload); break;
                default: return errorStatus(-ENOTSUP);
            }
            return ndk::ScopedAStatus::ok();
        }
        if (mSpec.typedAcousticEchoCanceler && id.getTag() == ae::Parameter::Id::acousticEchoCancelerTag) {
            const auto& aec = id.get<ae::Parameter::Id::acousticEchoCancelerTag>();
            if (aec.getTag() != ae::AcousticEchoCanceler::Id::commonTag) return errorStatus(-ENOTSUP);
            const auto tag = aec.get<ae::AcousticEchoCanceler::Id::commonTag>();
            if (tag != ae::AcousticEchoCanceler::echoDelayUs && tag != ae::AcousticEchoCanceler::mobileMode)
                return errorStatus(-ENOTSUP);
            std::vector<uint8_t> value;
            if (const int error = mBackend.getVendor(tag == ae::AcousticEchoCanceler::echoDelayUs ? 0 : 2, &value); error)
                return errorStatus(error);
            ae::AcousticEchoCanceler parameter;
            if (tag == ae::AcousticEchoCanceler::echoDelayUs)
                parameter.set<ae::AcousticEchoCanceler::echoDelayUs>(static_cast<int32_t>(readLe(value.data())));
            else parameter.set<ae::AcousticEchoCanceler::mobileMode>(false);
            result->set<ae::Parameter::specific>(ae::Parameter::Specific::make<ae::Parameter::Specific::acousticEchoCanceler>(parameter));
            return ndk::ScopedAStatus::ok();
        }
        if (mSpec.typedNoiseSuppression && id.getTag() == ae::Parameter::Id::noiseSuppressionTag) {
            const auto& ns = id.get<ae::Parameter::Id::noiseSuppressionTag>();
            if (ns.getTag() != ae::NoiseSuppression::Id::commonTag) return errorStatus(-ENOTSUP);
            if (ns.get<ae::NoiseSuppression::Id::commonTag>() == ae::NoiseSuppression::type) {
                result->set<ae::Parameter::specific>(ae::Parameter::Specific::make<ae::Parameter::Specific::noiseSuppression>(
                    ae::NoiseSuppression::make<ae::NoiseSuppression::type>(ae::NoiseSuppression::Type::SINGLE_CHANNEL)));
                return ndk::ScopedAStatus::ok();
            }
            if (ns.get<ae::NoiseSuppression::Id::commonTag>() != ae::NoiseSuppression::level)
                return errorStatus(-ENOTSUP);
            // This is the committed adapter control value, not an asserted DSP readback.
            result->set<ae::Parameter::specific>(ae::Parameter::Specific::make<ae::Parameter::Specific::noiseSuppression>(
                ae::NoiseSuppression::make<ae::NoiseSuppression::level>(mNsLevel)));
            return ndk::ScopedAStatus::ok();
        }
        if (mSpec.typedNoiseSuppression || mSpec.typedAcousticEchoCanceler || id.getTag() != ae::Parameter::Id::vendorEffectTag)
            return errorStatus(-ENOTSUP);
        uint32_t parameterId;
        std::vector<uint8_t> value;
        int error = decodeVendor(id.get<ae::Parameter::Id::vendorEffectTag>(), false, &parameterId, &value);
        if (!error) error = mBackend.getVendor(parameterId, &value);
        if (error) return errorStatus(error);
        ae::DefaultExtension payload;
        appendLe(&payload.bytes, kVendorPayloadMagic); appendLe(&payload.bytes, parameterId);
        appendLe(&payload.bytes, value.size());
        payload.bytes.insert(payload.bytes.end(), value.begin(), value.end());
        ae::VendorExtension vendor;
        if (vendor.extension.setParcelable(payload) != STATUS_OK) return errorStatus(-EIO);
        result->set<ae::Parameter::specific>(ae::Parameter::Specific::make<ae::Parameter::Specific::vendorEffect>(vendor));
        return ndk::ScopedAStatus::ok();
    }
  private:
    void publishRecoveryIdentity() {
        mRecovery.publish(mAttached ? mAttached->key : hooks::StreamKey{},
            !mExit && !mDestroyed && mQueues && mAttached && !mFault && mHasProcessed &&
            mState == ae::State::PROCESSING);
    }
    void recoverCaptureLocked() {
        if (!mRecovery.take() || !mAttached || !mQueues || mExit ||
            mDestroyed || mState!=ae::State::PROCESSING || mFault || !mHasProcessed) return;
        // Existing worker only, never RT. mWorkMutex serializes this commit with
        // STOP/detach/route/close: stale tokens cannot reset/restart a new run.
        mHasProcessed=false; publishRecoveryIdentity();
        if (mCaptureProcessor.recover(mBackend)) { mFault=true; return; }
        // Unprimed again: missing-reference bursts cannot trigger repeated resets.
    }
    int decodeSpecific(const ae::Parameter::Specific& specific, uint32_t* id, std::vector<uint8_t>* value) {
        if (mSpec.typedNoiseSuppression) {
            if (specific.getTag() != ae::Parameter::Specific::noiseSuppression) return -ENOTSUP;
            const auto& ns = specific.get<ae::Parameter::Specific::noiseSuppression>();
            if (ns.getTag() != ae::NoiseSuppression::level) return -ENOTSUP;
            const auto level = static_cast<int32_t>(ns.get<ae::NoiseSuppression::level>());
            if (level < 0 || level > 3) return -EINVAL;
            *id = 0;
            value->clear(); appendLe(value, static_cast<uint32_t>(level));
            return 0;
        }
        if (mSpec.typedAcousticEchoCanceler) {
            if (specific.getTag() != ae::Parameter::Specific::acousticEchoCanceler) return -ENOTSUP;
            const auto& aec = specific.get<ae::Parameter::Specific::acousticEchoCanceler>();
            uint32_t v;
            if (aec.getTag() == ae::AcousticEchoCanceler::echoDelayUs) {
                const int32_t delay = aec.get<ae::AcousticEchoCanceler::echoDelayUs>();
                if (delay < 0 || delay > 500000) return -EINVAL;
                *id = 0; v = delay;
            } else if (aec.getTag() == ae::AcousticEchoCanceler::mobileMode) {
                if (aec.get<ae::AcousticEchoCanceler::mobileMode>()) return -ENOTSUP;
                *id = 2; v = 0;
            } else return -ENOTSUP;
            value->clear(); appendLe(value, v); return 0;
        }
        if (specific.getTag() != ae::Parameter::Specific::vendorEffect) return -ENOTSUP;
        return decodeVendor(specific.get<ae::Parameter::Specific::vendorEffect>(), true, id, value);
    }
    int decodeVendor(const ae::VendorExtension& vendor, bool set, uint32_t* id, std::vector<uint8_t>* value) {
        std::optional<ae::DefaultExtension> payload;
        if (vendor.extension.getParcelable(&payload) != STATUS_OK || !payload) return -EINVAL;
        const auto& bytes = payload->bytes;
        if (bytes.size() < 12 || bytes.size() > 4108 || readLe(bytes.data()) != kVendorPayloadMagic) return -EINVAL;
        *id = readLe(bytes.data() + 4);
        const auto size = readLe(bytes.data() + 8);
        const ParameterRule* rule = nullptr;
        for (const auto& r : mSpec.parameters) if (r.id == *id) rule = &r;
        if (!rule || (set && !rule->writable)) return -ENOTSUP;
        if (size != rule->valueBytes || bytes.size() != (set ? size + 12 : 12)) return -EINVAL;
        value->assign(bytes.begin() + 12, bytes.end());
        return 0;
    }
    int setSpecific(const ae::Parameter::Specific& specific) {
        uint32_t id;
        std::vector<uint8_t> value;
        int error = decodeSpecific(specific, &id, &value);
        if (!error) error = mBackend.setVendor(id, value);
        if (!error && mSpec.typedNoiseSuppression)
            mNsLevel = static_cast<ae::NoiseSuppression::Level>(readLe(value.data()));
        return error;
    }
    int shutdownLocked() {
        {
            std::lock_guard work(mWorkMutex);
            mExit = true; mHasProcessed=false; publishRecoveryIdentity();
            mCondition.notify_one();
            if (mQueues) mQueues->event->wake(ae::kEventFlagDataMqNotEmpty);
        }
        // No API/control lock is ever acquired by worker. Never join under work lock.
        if (mJoinable) { pthread_join(mThread, nullptr); mJoinable = false; }
        std::lock_guard work(mWorkMutex);
        const int error = mBackend.close();
        mQueues.reset(); mState = ae::State::INIT; mDataInvalid = false; mFault = false;
        mDevices.reset(); mMode.reset(); mSource.reset(); mVolume.reset(); mOffload.reset();
        return error;
    }
    static void* workerEntry(void* self) { static_cast<NativeEffect*>(self)->worker(); return nullptr; }
    void worker() {
        pthread_setname_np(pthread_self(), "audio-effect");
        for (;;) {
            EventFlag* event;
            {
                std::unique_lock work(mWorkMutex);
                mCondition.wait(work, [&] {
                    return mExit || mRecovery.pending() || (!mDataInvalid &&
                        (mState == ae::State::PROCESSING || mState == ae::State::DRAINING));
                });
                if (mExit) return;
                recoverCaptureLocked();
                event = mQueues->event;
            }
            uint32_t flags = 0;
            // Bounded wait also observes shutdown if wake fails. Never unbounded
            // writeBlocking while holding lifecycle locks (a stalled client must not hang close).
            const auto waitError = event->wait(ae::kEventFlagDataMqNotEmpty, &flags, 50000000, true);
            std::lock_guard work(mWorkMutex);
            if (mExit) return;
            recoverCaptureLocked();
            if (waitError != ::android::OK || !(flags & ae::kEventFlagDataMqNotEmpty)) continue;
            if (mDataInvalid || (mState != ae::State::PROCESSING && mState != ae::State::DRAINING)) continue;
            if (mFault) {
                // A failed stream must respond to a subsequent real client
                // transaction too, not leave readBlocking stuck forever.
                if (mQueues->input->availableToRead() && mQueues->status->availableToWrite()) {
                    ae::IEffect::Status s{STATUS_INVALID_OPERATION, 0, 0};
                    mQueues->publish(s);
                }
                continue;
            }
            processOnce();
        }
    }
    void processOnce() {
        if (mAttached) {
            // PRE_PROC data is synchronously processed in its actual capture
            // stream. Reject framework FMQ data rather than processing twice.
            if (mQueues->input->availableToRead() && mQueues->status->availableToWrite()) {
                ae::IEffect::Status status{STATUS_INVALID_OPERATION,0,0};
                mQueues->publish(status);
            }
            return;
        }
        if (mSpec.typedAcousticEchoCanceler) {
            if (mQueues->input->availableToRead() && mQueues->status->availableToWrite()) {
                ae::IEffect::Status status{STATUS_INVALID_OPERATION,0,0}; mQueues->publish(status);
            }
            return; // No latest-stamp substitution for an unassociated FMQ period.
        }
        if (!mQueues->status->availableToWrite()) return; // Don't consume input without status space.
        const auto result = processFmq(mBackend, *mQueues->input, *mQueues->output,
            mQueues->in.data(), mQueues->out.data(), mQueues->in.size(), mSpec.blockRateDivisor);
        if (!result.transaction) return; // A lifecycle wake isn't an audio request.
        binder_status_t statusCode = STATUS_OK;
        if (result.error == -EINVAL) statusCode = STATUS_BAD_VALUE;
        else if (result.error == -ENODATA || result.error == -ENOSPC) statusCode = STATUS_NOT_ENOUGH_DATA;
        else if (result.error) statusCode = STATUS_INVALID_OPERATION;
        ae::IEffect::Status status{statusCode, static_cast<int32_t>(result.consumed),
                                  static_cast<int32_t>(result.produced)};
        if (!mQueues->publish(status) || result.error) mFault = true;
        if (mBackend.state() == NativeBackend::State::Idle && mState == ae::State::DRAINING)
            mState = ae::State::IDLE;
    }
    PluginSpec mSpec;
    NativeBackend mBackend;
    ModernCaptureProcessor mCaptureProcessor;
    bool mNeedsReconstruct = false, mHasProcessed = false;
    CaptureRecoveryQueue mRecovery;
    const ae::Descriptor mDescriptor;
    std::mutex mApiMutex, mWorkMutex;
    std::condition_variable mCondition;
    std::unique_ptr<Queues> mQueues;
    pthread_t mThread{};
    bool mJoinable = false, mExit = false, mFault = false, mDataInvalid = false, mDestroyed = false;
    ae::State mState = ae::State::INIT;
    ae::Parameter::Common mCommon;
    std::optional<std::vector<ac::AudioDeviceDescription>> mDevices;
    std::optional<ac::AudioMode> mMode;
    std::optional<ac::AudioSource> mSource;
    std::optional<ae::Parameter::VolumeStereo> mVolume;
    std::optional<bool> mOffload;
    ae::NoiseSuppression::Level mNsLevel = ae::NoiseSuppression::Level::MEDIUM;
    std::optional<::pbem00::audio::hooks::StreamMetadata> mAttached;
};
class NativeAttachmentClient final : public ::pbem00::audio::hooks::AttachmentClient {
  public:
    explicit NativeAttachmentClient(std::weak_ptr<NativeEffect> effect) : mEffect(std::move(effect)) {}
    ::pbem00::audio::hooks::Status onAttach(const ::pbem00::audio::hooks::StreamMetadata& metadata,
        std::shared_ptr<::pbem00::audio::hooks::ReferenceProvider> provider) override {
        if (auto effect = mEffect.lock()) return effect->onAttach(metadata, std::move(provider));
        return ::pbem00::audio::hooks::Status::Closed;
    }
    ::pbem00::audio::hooks::CaptureStage captureStage() const noexcept override {
        if (auto effect = mEffect.lock()) return effect->captureStage();
        return ::pbem00::audio::hooks::CaptureStage::None;
    }
    ::pbem00::audio::hooks::CaptureResult processCapture(::pbem00::audio::hooks::StreamKey key,
        const ::pbem00::audio::hooks::PcmStamp& stamp,
        const ::pbem00::audio::hooks::PcmFormat& format, void* pcm,uint32_t frames) noexcept override {
        if (auto effect = mEffect.lock()) return effect->processCapture(key,stamp,format,pcm,frames);
        return {::pbem00::audio::hooks::Status::Closed,false};
    }
    void requestCaptureRecovery(::pbem00::audio::hooks::StreamKey key) noexcept override {
        if (auto effect = mEffect.lock()) effect->requestCaptureRecovery(key);
    }
    void onDetach(::pbem00::audio::hooks::StreamKey key) override {
        if (auto effect = mEffect.lock()) effect->onDetach(key);
    }
    void onStreamChanged(const ::pbem00::audio::hooks::StreamMetadata& metadata) override {
        if (auto effect = mEffect.lock()) effect->onStreamChanged(metadata);
    }
  private:
    std::weak_ptr<NativeEffect> mEffect;
};
std::mutex gInstancesMutex;
std::unordered_map<ae::IEffect*, std::weak_ptr<NativeEffect>> gInstances;
} // namespace
std::vector<ac::AudioUuid> querySupportedNativeEffects() {
    std::vector<ac::AudioUuid> result;
    for (const auto& spec : nativePluginManifest()) if (!validateSpec(spec)) result.push_back(toAidl(spec.descriptor.uuid));
    return result;
}
bool isSupportedNativeEffect(const ac::AudioUuid& uuid) { return findSpec(uuid); }
} // namespace pbem00::audio::effects

extern "C" binder_exception_t queryEffect(const pbem00::audio::effects::ac::AudioUuid* uuid,
                                          pbem00::audio::effects::ae::Descriptor* result) {
    using namespace pbem00::audio::effects;
    if (!uuid || !result) return EX_ILLEGAL_ARGUMENT;
    const auto* spec = findSpec(*uuid);
    if (!spec) return EX_ILLEGAL_ARGUMENT;
    std::shared_ptr<NativeLibrary> library;
    if (NativeLibrary::load(*spec, &library)) return EX_UNSUPPORTED_OPERATION;
    return descriptorFor(*spec, result) ? EX_UNSUPPORTED_OPERATION : EX_NONE;
}
extern "C" binder_exception_t createEffect(const pbem00::audio::effects::ac::AudioUuid* uuid,
    std::shared_ptr<pbem00::audio::effects::ae::IEffect>* result) {
    using namespace pbem00::audio::effects;
    if (!uuid || !result) return EX_ILLEGAL_ARGUMENT;
    const auto* spec = findSpec(*uuid);
    if (!spec) return EX_ILLEGAL_ARGUMENT;
    std::shared_ptr<NativeLibrary> library;
    if (NativeLibrary::load(*spec, &library)) return EX_UNSUPPORTED_OPERATION;
    ae::Descriptor descriptor;
    if (descriptorFor(*spec, &descriptor)) return EX_UNSUPPORTED_OPERATION;
    auto instance = ndk::SharedRefBase::make<NativeEffect>(*spec, std::move(library), std::move(descriptor));
    const auto attachment = std::make_shared<NativeAttachmentClient>(instance);
    if (::pbem00::audio::hooks::AidlEffectAttachmentRegistry::instance().registerEffect(instance, attachment) !=
        ::pbem00::audio::hooks::Status::Ok) return EX_UNSUPPORTED_OPERATION;
    {
        std::lock_guard lock(gInstancesMutex);
        for (auto it = gInstances.begin(); it != gInstances.end();)
            if (it->second.expired()) it = gInstances.erase(it); else ++it;
        gInstances[instance.get()] = instance;
    }
    *result = std::move(instance);
    return EX_NONE;
}
extern "C" binder_exception_t destroyEffect(
    const std::shared_ptr<pbem00::audio::effects::ae::IEffect>& instance) {
    using namespace pbem00::audio::effects;
    if (!instance) return EX_ILLEGAL_ARGUMENT;
    std::shared_ptr<NativeEffect> effect;
    {
        std::lock_guard lock(gInstancesMutex);
        const auto it = gInstances.find(instance.get());
        if (it == gInstances.end() || !(effect = it->second.lock())) return EX_ILLEGAL_ARGUMENT;
    }
    ::pbem00::audio::hooks::AidlEffectAttachmentRegistry::instance().unregisterEffect(instance);
    const int error = effect->shutdown();
    return error ? EX_UNSUPPORTED_OPERATION : EX_NONE;
}
