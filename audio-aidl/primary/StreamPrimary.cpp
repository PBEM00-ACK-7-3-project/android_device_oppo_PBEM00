/*
 * Copyright (C) 2023 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "AHAL_StreamPrimary"

#include <cstdio>

#include <Log.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <audio_utils/clock.h>
#include <error/Result.h>
#include <error/expected_utils.h>

#include "core-impl/StreamPrimary.h"

#include "RoutingMap.h"
#include "BtOffloadController.h"
#include "effects/hooks/AidlEffectAttachment.h"
#include "effects/hooks/PcmTimeline.h"
#include <time.h>

using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::hardware::audio::common::SourceMetadata;
using aidl::android::media::audio::common::AudioDevice;
using aidl::android::media::audio::common::AudioDeviceAddress;
using aidl::android::media::audio::common::AudioDeviceDescription;
using aidl::android::media::audio::common::AudioDeviceType;
using aidl::android::media::audio::common::AudioOffloadInfo;
using aidl::android::media::audio::common::MicrophoneInfo;
using android::base::GetBoolProperty;

namespace aidl::android::hardware::audio::core {

StreamPrimary::StreamPrimary(StreamContext* context, const Metadata& metadata)
    : StreamAlsaMonoPipe(context, metadata, 3 /*readWriteRetries*/),
      mIsAsynchronous(!!getContext().getAsyncCallback()),
      mStubDriver(getContext()) {
    context->startStreamDataProcessor();
    namespace hooks = ::pbem00::audio::hooks;
    hooks::StreamMetadata stream;
    stream.direction = mIsInput ? hooks::Direction::Capture : hooks::Direction::Playback;
    stream.portConfigId = context->getPortConfigId();
    stream.portId = context->getPortId();
    stream.mixPortHandle = context->getMixPortHandle();
    stream.pcm = hooks::makePcmFormat(context->getFormat(), context->getChannelLayout(), mSampleRate);
    if (mIsInput) {
        const auto& tracks = std::get<SinkMetadata>(metadata).tracks;
        if (!tracks.empty()) {
            stream.captureSource = static_cast<int32_t>(tracks[0].source);
            for (const auto& track : tracks)
                if (static_cast<int32_t>(track.source) != stream.captureSource) stream.captureSource = -1;
        }
    }
    mEffectEndpoint = hooks::StreamEffectRegistry::instance().open(stream, mBufferSizeFrames);
    // Source-defined PBEM00 acoustic rule, not a stream/session heuristic. Full device
    // identities mirror Configuration::createDeviceExt (bottom built-in mic, speaker).
    static std::once_flag referenceRules;
    std::call_once(referenceRules, [] {
        AudioDevice microphone, speaker, earpiece;
        microphone.type.type = AudioDeviceType::IN_MICROPHONE;
        microphone.address = "bottom";
        speaker.type.type = AudioDeviceType::OUT_SPEAKER;
        earpiece.type.type = AudioDeviceType::OUT_SPEAKER_EARPIECE;
        hooks::StreamEffectRegistry::instance().setReferenceRules({
                {"builtin-mic", microphone.toString(), "speaker", speaker.toString()},
                {"builtin-mic-stereo", microphone.toString(), "speaker", speaker.toString()},
                {"builtin-mic", microphone.toString(), "earpiece", earpiece.toString()},
                {"builtin-mic-stereo", microphone.toString(), "earpiece", earpiece.toString()}});
    });
}

StreamPrimary::~StreamPrimary() {
    mCaptureClosing.store(true, std::memory_order_release);
    cleanupWorker();
}
ndk::ScopedAStatus StreamPrimary::prepareToClose() {
    mCaptureClosing.store(true, std::memory_order_release);
    return StreamCommonImpl::prepareToClose();
}
ndk::ScopedAStatus StreamPrimary::close() {
    mCaptureClosing.store(true, std::memory_order_release);
    return StreamCommonImpl::close();
}
bool StreamPrimary::requiresRealCapture() const noexcept {
    return mIsInput && mEffectEndpoint && mEffectEndpoint->hasCaptureProcessors();
}

::android::status_t StreamPrimary::init(DriverCallbackInterface* callback) {
    RETURN_STATUS_IF_ERROR(mStubDriver.init(callback));
    return StreamAlsaMonoPipe::init(callback);
}

::android::status_t StreamPrimary::drain(StreamDescriptor::DrainMode mode) {
    std::lock_guard lock(mLock);
    return isStubStreamOnWorker() ? mStubDriver.drain(mode) : StreamAlsaBase::drain(mode);
}

::android::status_t StreamPrimary::flush() {
    std::lock_guard lock(mLock);
    if (isStubStreamOnWorker()) return mStubDriver.flush();
    return mDirectBt ? closeAlsa() : StreamAlsaMonoPipe::flush();
}

::android::status_t StreamPrimary::pause() {
    std::lock_guard lock(mLock);
    if (isStubStreamOnWorker()) return mStubDriver.pause();
    return mDirectBt ? closeAlsa() : StreamAlsaMonoPipe::pause();
}

::android::status_t StreamPrimary::closeAlsa() {
    // Stop and close FE before toggling shared SLIMbus controls; kernel rejects
    // encoder changes with EBUSY while either SCO direction owns the BE.
    const auto stopped = teardownIo();
    onPcmDiscontinuity();
    mCaptureTimeline.reset(mSampleRate);
    const bool suspended = !mA2dp || pbem00::BtOffloadController::getInstance().suspend();
    const bool released = pbem00::RoutingMap::getInstance().release(this);
    mDirectBt = false;
    mA2dp = false;
    return stopped == ::android::OK && suspended && released ? ::android::OK : ::android::INVALID_OPERATION;
}

::android::status_t StreamPrimary::standby() {
    std::lock_guard lock(mLock);
    return isStubStreamOnWorker() ? mStubDriver.standby() : closeAlsa();
}

::android::status_t StreamPrimary::start() {
    std::lock_guard lock(mLock);
    return startLocked();
}

::android::status_t StreamPrimary::startLocked() {
    if (mCurrAlsaDeviceId != mAlsaDeviceId) RETURN_STATUS_IF_ERROR(closeAlsa());
    mCurrAlsaDeviceId = mAlsaDeviceId;
    if (isStubStreamOnWorker()) return mStubDriver.start();
    if (!mDevice) return ::android::NO_INIT;
    auto& bt = pbem00::BtOffloadController::getInstance();
    const bool a2dp = mDevice->type.connection == AudioDeviceDescription::CONNECTION_BT_A2DP;
    const bool sco = mDevice->type.connection == AudioDeviceDescription::CONNECTION_BT_SCO;
    if (a2dp && (!bt.isStarted() || mBtGeneration != bt.generation()) && !mAlsaDeviceProxies.empty()) {
        RETURN_STATUS_IF_ERROR(closeAlsa());
    }
    if (!mAlsaDeviceProxies.empty()) return ::android::OK;
    if (a2dp) {
        auto pcm = bt.pcmConfig();
        if (!pcm || pcm->sampleRateHz != mSampleRate || mConfig->channels != 2 ||
            mConfig->format != PCM_FORMAT_S16_LE) return ::android::BAD_VALUE;
    } else if (sco && ((mSampleRate != 8000 && mSampleRate != 16000) ||
                       mConfig->channels != 1 || mConfig->format != PCM_FORMAT_S16_LE)) {
        return ::android::BAD_VALUE;
    }
    if (!pbem00::RoutingMap::getInstance().acquire(this, *mDevice, mSampleRate, mConfig->channels)) {
        return ::android::INVALID_OPERATION;
    }
    mDirectBt = a2dp || sco;
    mA2dp = a2dp;
    mBtGeneration = bt.generation();
    if (a2dp && !bt.start()) {
        closeAlsa();
        return ::android::INVALID_OPERATION;
    }
    mCaptureTimeline.reset(mSampleRate);
    const auto status = mDirectBt ? openDeviceProxies(&mAlsaDeviceProxies)
                                   : StreamAlsaMonoPipe::start();
    if (status != ::android::OK) { closeAlsa(); return status; }
    if (a2dp && (mBtGeneration != bt.generation() || !bt.isStarted())) {
        closeAlsa();
        return ::android::DEAD_OBJECT;
    }
    mStartTimeNs = ::android::uptimeNanos();
    mFramesSinceStart = 0;
    mSkipNextTransfer = false;
    return ::android::OK;
}

::android::status_t StreamPrimary::transfer(void* buffer, size_t frameCount,
                                            size_t* actualFrameCount, int32_t* latencyMs) {
    std::lock_guard lock(mLock);
    *actualFrameCount = 0;
    mDeliveredCaptureStamp = {};
    const bool realCapture = requiresRealCapture();
    if (realCapture && captureCancelled()) return ::android::DEAD_OBJECT;
    if (mAlsaDeviceId != kStubDeviceId && mAlsaDeviceProxies.empty()) RETURN_STATUS_IF_ERROR(startLocked());
    if (isStubStreamOnWorker()) {
        if (realCapture) return ::android::INVALID_OPERATION; // Never feed simulated capture to preprocessing.
        return mStubDriver.transfer(buffer, frameCount, actualFrameCount, latencyMs);
    }
    // Route callbacks run without mLock. Do not enqueue into a newly selected PCM
    // until its exact journal binding/generation has been published by control.
    if (!mIsInput && mEffectEndpoint && !mReferenceRouteGeneration.load(std::memory_order_acquire))
        return ::android::WOULD_BLOCK;
    if (mDirectBt) {
        auto& bt = pbem00::BtOffloadController::getInstance();
        if (mA2dp && (!bt.isStarted() || mBtGeneration != bt.generation())) {
            closeAlsa();
            return ::android::DEAD_OBJECT;
        }
        if (!mA2dp && !pbem00::RoutingMap::getInstance().scoReady(mSampleRate)) {
            closeAlsa();
            return ::android::INVALID_OPERATION;
        }
        if (mAlsaDeviceProxies.empty()) return ::android::NO_INIT;
        const size_t bytes = frameCount * mFrameSizeBytes;
        auto* proxy = mAlsaDeviceProxies[0].get();
        if (!mIsInput) alsa::applyGain(buffer, mGain * (mA2dp ? 1.0f : pbem00::RoutingMap::getInstance().scoVolume()),
                                           bytes, mConfig->format, mConfig->channels);
        if (!mIsInput) beforePcmWrite(0, buffer, frameCount);
        const int rc = mIsInput ? proxy_read_with_retries(proxy, buffer, bytes, mReadWriteRetries)
                                : proxy_write_with_retries(proxy, buffer, bytes, mReadWriteRetries);
        if (!mIsInput) afterPcmWrite(rc == 0);
        if (rc != 0) { onPcmDiscontinuity(); return ::android::INVALID_OPERATION; }
        if (mIsInput) {
            afterPcmRead(0, frameCount); afterCaptureDelivered(frameCount);
            if (realCapture) {
                const auto processed = mEffectEndpoint->processCapture(buffer, frameCount, mDeliveredCaptureStamp);
                if (processed != ::pbem00::audio::hooks::Status::Ok)
                    return processed == ::pbem00::audio::hooks::Status::ReferenceWarmup ?
                            ::android::WOULD_BLOCK : ::android::INVALID_OPERATION;
            }
        }
        *actualFrameCount = frameCount;
        *latencyMs = proxy_get_latency(proxy) + (mA2dp ? bt.remoteDelayMs() : 0);
        return ::android::OK;
    }
    // Preserve the existing primary/USB-emulator behavior outside Bluetooth.
    if (realCapture) mSkipNextTransfer = false;
    if (!mSkipNextTransfer) {
        const auto transferred = StreamAlsaMonoPipe::transfer(buffer, frameCount, actualFrameCount, latencyMs);
        if (transferred != ::android::OK) {
            if (realCapture) { *actualFrameCount = 0; mEffectEndpoint->captureDropped(); }
            // Only the bounded real-capture gather's shortage is retryable.
            return realCapture && transferred == ::android::NOT_ENOUGH_DATA ?
                    ::android::WOULD_BLOCK : transferred;
        }
    } else {
        *actualFrameCount = frameCount;
        onPcmDiscontinuity();
        if (mIsInput) memset(buffer, 0, frameCount * mFrameSizeBytes);
        mSkipNextTransfer = false;
    }
    if (realCapture) {
        const auto processed = *actualFrameCount == frameCount ?
                mEffectEndpoint->processCapture(buffer, *actualFrameCount, mDeliveredCaptureStamp) :
                ::pbem00::audio::hooks::Status::Invalid;
        if (processed != ::pbem00::audio::hooks::Status::Ok) {
            *actualFrameCount = 0;
            mEffectEndpoint->captureDropped();
            return processed == ::pbem00::audio::hooks::Status::ReferenceWarmup ?
                    ::android::WOULD_BLOCK : ::android::INVALID_OPERATION;
        }
        // The real gather already follows the PCM producer. Do not synthesize
        // a catch-up/silence period or apply the emulator's extra pacing.
        return ::android::OK;
    }
    if (!mIsAsynchronous) {
        const long duration = *actualFrameCount * MICROS_PER_SECOND / mSampleRate;
        const auto elapsed = (::android::uptimeNanos() - mStartTimeNs) / NANOS_PER_MICROSECOND;
        mFramesSinceStart += *actualFrameCount;
        const long offset = mFramesSinceStart * MICROS_PER_SECOND / mSampleRate - elapsed;
        if (offset > 0) usleep(std::min(offset, duration));
        else mSkipNextTransfer = true;
    }
    return ::android::OK;
}

::android::status_t StreamPrimary::refinePosition(StreamDescriptor::Position* position) {
    std::lock_guard lock(mLock);
    return mDirectBt ? StreamAlsaBase::refinePosition(position) : ::android::OK;
}

void StreamPrimary::shutdown() {
    std::lock_guard lock(mLock);
    if (closeAlsa() != ::android::OK)
        LOG(ERROR) << __func__ << ": PCM stop or route/power release failed";
    mStubDriver.shutdown();
}

ndk::ScopedAStatus StreamPrimary::setConnectedDevices(const ConnectedDevices& devices) {
    if (devices.size() > 1) return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    // Wait on this Binder setup request, not while holding the stream lock
    // needed by its real-time worker. Nothing is mutated on validation failure.
    const bool stub = devices.empty() || useStubStream(mIsInput, devices[0]);
    auto deviceId = stub ? kStubDeviceId : getCardAndDeviceId(devices);
    if (!devices.empty()) {
        const std::string name = pbem00::RoutingMap::routeName(devices[0]);
        if (!name.empty()) {
            const auto* route = pbem00::RoutingMap::getInstance().find(name);
            if (!route || !pbem00::RoutingMap::getInstance().prepareMixer(route->card))
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
            deviceId = {route->card, route->pcm};
        }
    }
    std::unique_lock lock(mLock);
    ::android::base::ScopedLockAssertion lockAssertion(mLock);
    const bool routeChanged = mAlsaDeviceId != deviceId ||
            bool(mDevice) != !devices.empty() || (mDevice && !devices.empty() && *mDevice != devices[0]);
    if (routeChanged && mDevice) {
        // Retain old generation through final post-join stop; zeroing it first would
        // discard the only authoritative idle proof for the retiring exact route.
        if (closeAlsa() != ::android::OK) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (routeChanged) mReferenceRouteGeneration.store(0, std::memory_order_release);
    mDevice = devices.empty() ? std::nullopt : std::make_optional(devices[0]);
    mAlsaDeviceId = deviceId;
    if (mDevice) {
        if (auto processor = getContext().getStreamDataProcessor().lock()) processor->setAudioDevice(*mDevice);
    }
    lock.unlock();  // setIsConnected and effect lifecycle callbacks must not hold mLock.
    if (routeChanged && mEffectEndpoint) {
        auto metadata = mEffectEndpoint->metadata();
        metadata.route = devices.empty() ? "" : pbem00::RoutingMap::routeName(devices[0]);
        if (metadata.route == "builtin-mic" && mConfig && mConfig->channels == 2)
            metadata.route = "builtin-mic-stereo";
        metadata.device = devices.empty() ? "" : devices[0].toString();
        metadata.pcmCard = stub ? -1 : deviceId.first;
        metadata.pcmDevice = stub ? -1 : deviceId.second;
        ::pbem00::audio::hooks::StreamEffectRegistry::instance().update(mEffectEndpoint, metadata);
        mReferenceRouteGeneration.store(mEffectEndpoint->metadata().routeGeneration,
                                         std::memory_order_release);
    }
    return StreamAlsaMonoPipe::setConnectedDevices(devices);
}

::pbem00::audio::hooks::PcmStamp StreamPrimary::pcmStamp(size_t idx, size_t frames,
                                                        bool capture) noexcept {
    namespace hooks = ::pbem00::audio::hooks;
    hooks::PcmStamp stamp;
    const auto generation = mReferenceRouteGeneration.load(std::memory_order_acquire);
    if (!generation || idx != 0 || mAlsaDeviceProxies.size() != 1 || !mConfig || mSampleRate <= 0)
        return stamp;
    auto* proxy = mAlsaDeviceProxies[idx].get();
    if (proxy->alsa_config.rate != static_cast<unsigned>(mSampleRate) ||
        proxy->alsa_config.channels != mConfig->channels ||
        proxy->alsa_config.format != mConfig->format || proxy->frame_size != mFrameSizeBytes)
        return stamp; // Never label a negotiated conversion as exact primary PCM.
    unsigned available = 0;
    timespec ts{};
    const auto begin = ::android::uptimeNanos();
    // This proxy is created by libalsautilsv2 and this query is linked to
    // libtinyalsav2, using external/tinyalsa_new headers. Never old tinyalsa.
    const int result = pcm_get_htimestamp(proxy->pcm, &available, &ts);
    const uint64_t elapsed = ::android::uptimeNanos() - begin;
    const uint32_t kernelFrames = proxy->alsa_config.period_size * proxy->alsa_config.period_count;
    if (result != 0 || (ts.tv_sec == 0 && ts.tv_nsec == 0) ||
        hooks::firstFrameStamp(capture, mSampleRate, proxy->transferred, available,
                              kernelFrames, frames, audio_utils_ns_from_timespec(&ts), generation,
                              int64_t(proxy->alsa_config.period_size) * 1000000000 / mSampleRate + elapsed,
                              &stamp) != hooks::Status::Ok) {
        return {};
    }
    return stamp;
}
void StreamPrimary::beforePlaybackEnqueue() noexcept {
    if (mEffectEndpoint) mEffectEndpoint->playbackMayPlay(
            mReferenceRouteGeneration.load(std::memory_order_acquire));
}
uint64_t StreamPrimary::playbackStopGeneration() const noexcept {
    return mReferenceRouteGeneration.load(std::memory_order_acquire);
}
bool StreamPrimary::playbackNeedsFinalStop() const noexcept {
    if (!mEffectEndpoint) return true;
    const auto state = mEffectEndpoint->playbackState();
    return state != ::pbem00::audio::hooks::PlaybackState::NeverSubmitted &&
            state != ::pbem00::audio::hooks::PlaybackState::StoppedConfirmed;
}
void StreamPrimary::afterPlaybackStopped(uint64_t generation, bool success) noexcept {
    if (mEffectEndpoint) mEffectEndpoint->playbackStopped(generation, success);
}
void StreamPrimary::beforePcmWrite(size_t idx, const void* data, size_t frames) noexcept {
    beforePlaybackEnqueue(); // Direct PCM paths have no earlier MonoPipe boundary.
    mReferenceStaged = false;
    if (!mEffectEndpoint) return;
    const auto stamp = pcmStamp(idx, frames, false);
    mReferenceStaged = mEffectEndpoint->stageRender(data, frames, stamp) ==
                       ::pbem00::audio::hooks::Status::Ok;
}
void StreamPrimary::afterPcmWrite(bool success) noexcept {
    if (!mEffectEndpoint) return;
    if (mReferenceStaged) mEffectEndpoint->commitRender(success);
    else mEffectEndpoint->discontinuity();
    mReferenceStaged = false;
}
void StreamPrimary::afterPcmRead(size_t idx, size_t frames) noexcept {
    mCaptureTimeline.produced(frames, pcmStamp(idx, frames, true));
}
void StreamPrimary::afterCaptureDelivered(size_t frames) noexcept {
    if (!mEffectEndpoint) return;
    ::pbem00::audio::hooks::PcmStamp stamp;
    mDeliveredCaptureStamp = {};
    if (mCaptureTimeline.consumed(frames, &stamp) == ::pbem00::audio::hooks::Status::Ok) {
        mDeliveredCaptureStamp = stamp;
        mEffectEndpoint->captureStamp(stamp);
    } else {
        // Real samples may be valid for independent NS even when timestamp
        // metadata was unavailable. Preserve route identity, never invent clock/time.
        mDeliveredCaptureStamp.routeGeneration = mReferenceRouteGeneration.load(std::memory_order_acquire);
        mEffectEndpoint->discontinuity();
    }
}
void StreamPrimary::onPcmDiscontinuity() noexcept {
    if (!mEffectEndpoint) return;
    if (mIsInput) mEffectEndpoint->captureDropped();
    else mEffectEndpoint->discontinuity();
}

std::vector<alsa::DeviceProfile> StreamPrimary::getDeviceProfiles() {
    return {alsa::DeviceProfile{.card = mCurrAlsaDeviceId.first,
                                .device = mCurrAlsaDeviceId.second,
                                .direction = mIsInput ? PCM_IN : PCM_OUT,
                                .isExternal = false}};
}

bool StreamPrimary::isStubStream() {
    std::lock_guard l(mLock);
    return mAlsaDeviceId == kStubDeviceId;
}

bool StreamPrimary::isBluetoothStream() {
    std::lock_guard lock(mLock);
    return mDevice && (mDevice->type.connection == AudioDeviceDescription::CONNECTION_BT_SCO ||
                       mDevice->type.connection == AudioDeviceDescription::CONNECTION_BT_A2DP);
}

// static
StreamPrimary::AlsaDeviceId StreamPrimary::getCardAndDeviceId(
        const std::vector<AudioDevice>& devices) {
    if (devices.empty() || devices[0].address.getTag() != AudioDeviceAddress::id) {
        return kDefaultCardAndDeviceId;
    }
    std::string deviceAddress = devices[0].address.get<AudioDeviceAddress::id>();
    AlsaDeviceId cardAndDeviceId;
    if (const size_t suffixPos = deviceAddress.rfind("CARD_");
        suffixPos == std::string::npos ||
        sscanf(deviceAddress.c_str() + suffixPos, "CARD_%d_DEV_%d", &cardAndDeviceId.first,
               &cardAndDeviceId.second) != 2) {
        return kDefaultCardAndDeviceId;
    }
    LOG(DEBUG) << __func__ << ": parsed with card id " << cardAndDeviceId.first << ", device id "
               << cardAndDeviceId.second;
    return cardAndDeviceId;
}

// static
bool StreamPrimary::useStubStream(
        bool isInput, const ::aidl::android::media::audio::common::AudioDevice& device) {
    static const bool kSimulateInput =
            GetBoolProperty("ro.boot.audio.tinyalsa.simulate_input", false);
    static const bool kSimulateOutput =
            GetBoolProperty("ro.boot.audio.tinyalsa.ignore_output", false);
    if (isInput) {
        return kSimulateInput || device.type.type == AudioDeviceType::IN_TELEPHONY_RX ||
               device.type.type == AudioDeviceType::IN_FM_TUNER ||
               device.type.connection == "bus" /* legacy address compatibility */;
    }
    return kSimulateOutput || device.type.type == AudioDeviceType::OUT_TELEPHONY_TX ||
           device.type.connection == "bus" /* legacy address compatibility */;
}

StreamInPrimary::StreamInPrimary(StreamContext&& context, const SinkMetadata& sinkMetadata,
                                 const std::vector<MicrophoneInfo>& microphones)
    : StreamIn(std::move(context), microphones),
      StreamPrimary(&mContextInstance, sinkMetadata),
      StreamInHwGainHelper(&mContextInstance) {}

ndk::ScopedAStatus StreamInPrimary::getHwGain(std::vector<float>* _aidl_return) {
    if (isStubStream() || isBluetoothStream()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (mHwGains.empty()) {
        float gain;
        RETURN_STATUS_IF_ERROR(primary::PrimaryMixer::getInstance().getMicGain(&gain));
        _aidl_return->resize(mChannelCount, gain);
        RETURN_STATUS_IF_ERROR(setHwGainImpl(*_aidl_return));
    }
    return getHwGainImpl(_aidl_return);
}

ndk::ScopedAStatus StreamInPrimary::setHwGain(const std::vector<float>& in_channelGains) {
    if (isStubStream() || isBluetoothStream()) {
        LOG(DEBUG) << __func__ << ": gains " << ::android::internal::ToString(in_channelGains);
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    auto currentGains = mHwGains;
    RETURN_STATUS_IF_ERROR(setHwGainImpl(in_channelGains));
    if (in_channelGains.size() < 1) {
        LOG(FATAL) << __func__ << ": unexpected gain vector size: " << in_channelGains.size();
    }
    if (auto status = primary::PrimaryMixer::getInstance().setMicGain(in_channelGains[0]);
        !status.isOk()) {
        mHwGains = currentGains;
        return status;
    }
    float gain;
    RETURN_STATUS_IF_ERROR(primary::PrimaryMixer::getInstance().getMicGain(&gain));
    // Due to rounding errors, round trip conversions between percents and indexed values may not
    // match.
    if (gain != in_channelGains[0]) {
        LOG(WARNING) << __func__ << ": unmatched gain: set: " << in_channelGains[0]
                     << ", from mixer: " << gain;
    }
    return ndk::ScopedAStatus::ok();
}

StreamOutPrimary::StreamOutPrimary(StreamContext&& context, const SourceMetadata& sourceMetadata,
                                   const std::optional<AudioOffloadInfo>& offloadInfo)
    : StreamOut(std::move(context), offloadInfo),
      StreamPrimary(&mContextInstance, sourceMetadata),
      StreamOutHwVolumeHelper(&mContextInstance) {}

ndk::ScopedAStatus StreamOutPrimary::getHwVolume(std::vector<float>* _aidl_return) {
    if (isStubStream() || isBluetoothStream()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (mHwVolumes.empty()) {
        RETURN_STATUS_IF_ERROR(primary::PrimaryMixer::getInstance().getVolumes(_aidl_return));
        _aidl_return->resize(mChannelCount);
        RETURN_STATUS_IF_ERROR(setHwVolumeImpl(*_aidl_return));
    }
    return getHwVolumeImpl(_aidl_return);
}

ndk::ScopedAStatus StreamOutPrimary::setHwVolume(const std::vector<float>& in_channelVolumes) {
    if (isStubStream() || isBluetoothStream()) {
        LOG(DEBUG) << __func__ << ": volumes " << ::android::internal::ToString(in_channelVolumes);
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    auto currentVolumes = mHwVolumes;
    RETURN_STATUS_IF_ERROR(setHwVolumeImpl(in_channelVolumes));
    if (auto status = primary::PrimaryMixer::getInstance().setVolumes(in_channelVolumes);
        !status.isOk()) {
        mHwVolumes = currentVolumes;
        return status;
    }
    std::vector<float> volumes;
    RETURN_STATUS_IF_ERROR(primary::PrimaryMixer::getInstance().getVolumes(&volumes));
    // Due to rounding errors, round trip conversions between percents and indexed values may not
    // match.
    if (volumes != in_channelVolumes) {
        LOG(WARNING) << __func__ << ": unmatched volumes: set: "
                     << ::android::internal::ToString(in_channelVolumes)
                     << ", from mixer: " << ::android::internal::ToString(volumes);
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::audio::core
