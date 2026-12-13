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

#include <vector>

#define LOG_TAG "AHAL_ModulePrimary"
#include <Log.h>
#include <Utils.h>

#include "core-impl/Configuration.h"
#include "core-impl/ModulePrimary.h"
#include "core-impl/StreamMmapStub.h"
#include "core-impl/StreamOffloadStub.h"
#include "core-impl/StreamPrimary.h"
#include "core-impl/StreamStub.h"
#include "core-impl/Telephony.h"
#include "BtOffloadController.h"
#include "RoutingMap.h"
#include <aidl/android/media/audio/common/AudioDeviceDescription.h>

using aidl::android::hardware::audio::common::areAllBitPositionFlagsSet;
using aidl::android::hardware::audio::common::hasMmapFlag;
using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::hardware::audio::common::SourceMetadata;
using aidl::android::hardware::audio::core::StreamDescriptor;
using aidl::android::media::audio::common::AudioInputFlags;
using aidl::android::media::audio::common::AudioIoFlags;
using aidl::android::media::audio::common::AudioOffloadInfo;
using aidl::android::media::audio::common::AudioOutputFlags;
using aidl::android::media::audio::common::AudioPort;
using aidl::android::media::audio::common::AudioPortConfig;
using aidl::android::media::audio::common::AudioPortExt;
using aidl::android::media::audio::common::MicrophoneInfo;

namespace aidl::android::hardware::audio::core {
namespace {
bool hasUnimplementedMixBackend(const Module::Configuration& config, const StreamContext& context) {
    const auto active = std::find_if(config.portConfigs.begin(), config.portConfigs.end(),
            [&](const auto& item) { return item.id == context.getPortConfigId(); });
    if (active == config.portConfigs.end()) return false;
    const auto port = std::find_if(config.ports.begin(), config.ports.end(),
            [&](const auto& item) { return item.id == active->portId; });
    return port != config.ports.end() && (port->name == internal::kPortNameTelephonyTx ||
            port->name == "telephony_rx" || port->name == "fm_tuner");
}
}  // namespace

ndk::ScopedAStatus ModulePrimary::getBluetooth(std::shared_ptr<IBluetooth>* result) {
    if (!mBluetooth) mBluetooth = ndk::SharedRefBase::make<Bluetooth>();
    *result = mBluetooth.getInstance();
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus ModulePrimary::getBluetoothA2dp(std::shared_ptr<IBluetoothA2dp>* result) {
    if (!mBluetoothA2dp) mBluetoothA2dp = ndk::SharedRefBase::make<BluetoothA2dp>();
    *result = mBluetoothA2dp.getInstance();
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus ModulePrimary::populateConnectedDevicePort(AudioPort* port, int32_t) {
    using namespace ::aidl::android::media::audio::common;
    if (port->ext.getTag() != AudioPortExt::device) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    const auto& connection = port->ext.get<AudioPortExt::device>().device.type.connection;
    if (connection == AudioDeviceDescription::CONNECTION_BT_A2DP) {
        auto pcm = pbem00::BtOffloadController::getInstance().pcmConfig();
        if (!pcm) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        port->profiles = {AudioProfile{
                .format = AudioFormatDescription{.type = AudioFormatType::PCM, .pcm = PcmType::INT_16_BIT},
                .channelMasks = {AudioChannelLayout::make<AudioChannelLayout::layoutMask>(AudioChannelLayout::LAYOUT_STEREO)},
                .sampleRates = {pcm->sampleRateHz}}};
        return ndk::ScopedAStatus::ok();
    }
    if (connection == AudioDeviceDescription::CONNECTION_BT_SCO ||
        connection == AudioDeviceDescription::CONNECTION_ANALOG) return ndk::ScopedAStatus::ok();
    return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
}

ndk::ScopedAStatus ModulePrimary::checkAudioPatchEndpointsMatch(
        const std::vector<AudioPortConfig*>& sources, const std::vector<AudioPortConfig*>& sinks) {
    using namespace ::aidl::android::media::audio::common;
    // Primary owns actual local and classic BT endpoints only. In particular,
    // device-to-device modem/FM patches cannot be acknowledged by a PCM stub.
    if (sources.size() != 1 || sinks.size() != 1) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    const bool input = sources[0]->ext.getTag() == AudioPortExt::device;
    const auto* device = input ? sources[0] : sinks[0];
    const auto* mix = input ? sinks[0] : sources[0];
    if (device->ext.getTag() != AudioPortExt::device || mix->ext.getTag() != AudioPortExt::mix) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    std::string name = pbem00::RoutingMap::routeName(device->ext.get<AudioPortExt::device>().device);
    if (name.empty()) {
        LOG(ERROR) << "No physical primary backend for " << device->ext.get<AudioPortExt::device>().device.toString();
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (!mix->format || !mix->sampleRate || !mix->channelMask || !mix->flags ||
        mix->format->type != AudioFormatType::PCM || mix->format->pcm != PcmType::INT_16_BIT ||
        mix->flags->getTag() != (input ? AudioIoFlags::input : AudioIoFlags::output) ||
        mix->channelMask->getTag() != AudioChannelLayout::layoutMask) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const auto mask = mix->channelMask->get<AudioChannelLayout::layoutMask>();
    const int channels = mask == AudioChannelLayout::LAYOUT_MONO ? 1 :
                         mask == AudioChannelLayout::LAYOUT_STEREO ? 2 : 0;
    if ((name == "builtin-mic" || name == "back-mic") && channels == 2) name = "builtin-mic-stereo";
    const auto* entry = pbem00::RoutingMap::getInstance().find(name);
    if (!entry) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    if (entry->input != input ||
        std::find(entry->sampleRates.begin(), entry->sampleRates.end(), mix->sampleRate->value) == entry->sampleRates.end() ||
        std::find(entry->channelCounts.begin(), entry->channelCounts.end(), channels) == entry->channelCounts.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    // A concrete device config must agree with the stream. Zero-valued initial
    // dynamic device configs remain valid until the framework negotiates them.
    if ((device->sampleRate && device->sampleRate->value != 0 && device->sampleRate != mix->sampleRate) ||
        (device->format && device->format->type != AudioFormatType::DEFAULT && device->format != mix->format) ||
        (device->channelMask && device->channelMask->getTag() != AudioChannelLayout::none && device->channelMask != mix->channelMask)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModulePrimary::getTelephony(std::shared_ptr<ITelephony>* _aidl_return) {
    if (!mTelephony) {
        mTelephony = ndk::SharedRefBase::make<Telephony>();
    }
    *_aidl_return = mTelephony.getInstance();
    LOG(DEBUG) << __func__
               << ": returning instance of ITelephony: " << _aidl_return->get()->asBinder().get();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModulePrimary::calculateBufferSizeFrames(
        const ::aidl::android::media::audio::common::AudioFormatDescription& format,
        const ::aidl::android::media::audio::common::AudioIoFlags& flags, int32_t latencyMs,
        int32_t sampleRateHz, int32_t* bufferSizeFrames) {
    if (flags.getTag() == AudioIoFlags::input && sampleRateHz == 48000 &&
        format.type == ::aidl::android::media::audio::common::AudioFormatType::PCM &&
        format.pcm == ::aidl::android::media::audio::common::PcmType::INT_16_BIT) {
        if (latencyMs <= 0 || sampleRateHz <= 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        // Reproduce the existing PCM minimum without int32 overflow, then round
        // to whole native-NS blocks. 4096 -> 4320 at 48 kHz, not a 10 ms latency claim.
        int64_t minimum = (static_cast<int64_t>(sampleRateHz) * latencyMs / 1000 + 15) / 16 * 16;
        if (sampleRateHz >= 44100 && minimum > 512) {
            int64_t power = 1;
            while (power < minimum && power <= std::numeric_limits<int32_t>::max()) power *= 2;
            minimum = power;
        }
        const auto aligned = alignCaptureBufferSizeFrames(minimum, sampleRateHz);
        if (!aligned) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        *bufferSizeFrames = *aligned;
        return ndk::ScopedAStatus::ok();
    }
    if ((format.type != ::aidl::android::media::audio::common::AudioFormatType::PCM &&
         StreamOffloadStub::getSupportedEncodings().count(format.encoding)) ||
        common::isPcmOffload(format, flags)) {
        *bufferSizeFrames = sampleRateHz / 2;  // 1/2 of a second.
        return ndk::ScopedAStatus::ok();
    }
    return Module::calculateBufferSizeFrames(format, flags, latencyMs, sampleRateHz,
                                             bufferSizeFrames);
}

ndk::ScopedAStatus ModulePrimary::createInputStream(StreamContext&& context,
                                                    const SinkMetadata& sinkMetadata,
                                                    const std::vector<MicrophoneInfo>& microphones,
                                                    std::shared_ptr<StreamIn>* result) {
    if (hasUnimplementedMixBackend(getConfig(), context)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (context.isMmap()) {
        // "Stub" is used because there is no support for MMAP audio I/O on CVD.
        return createStreamInstance<StreamInMmapStub>(result, std::move(context), sinkMetadata,
                                                      microphones);
    }
    return createStreamInstance<StreamInPrimary>(result, std::move(context), sinkMetadata,
                                                 microphones);
}

ndk::ScopedAStatus ModulePrimary::createOutputStream(
        StreamContext&& context, const SourceMetadata& sourceMetadata,
        const std::optional<AudioOffloadInfo>& offloadInfo, std::shared_ptr<StreamOut>* result) {
    if (hasUnimplementedMixBackend(getConfig(), context)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (context.isMmap()) {
        // "Stub" is used because there is no support for MMAP audio I/O on CVD.
        return createStreamInstance<StreamOutMmapStub>(result, std::move(context), sourceMetadata,
                                                       offloadInfo);
    } else if (areAllBitPositionFlagsSet(
                       context.getFlags().get<AudioIoFlags::output>(),
                       {AudioOutputFlags::COMPRESS_OFFLOAD, AudioOutputFlags::NON_BLOCKING})) {
        // "Stub" is used because there is no actual decoder. The stream just
        // extracts the clip duration from the media file header and simulates
        // playback over time.
        if (context.getSampleRate() <= 0) {
            LOG(ERROR) << __func__
                       << ": Invalid sample rate for offload stream: " << context.getSampleRate();
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        return createStreamInstance<StreamOutOffloadStub>(result, std::move(context),
                                                          sourceMetadata, offloadInfo);
    }

    const auto& activeConfigs = getConfig().portConfigs;
    int32_t handle = context.getMixPortHandle();
    auto it = std::find_if(activeConfigs.begin(), activeConfigs.end(), [&](const auto& config) {
        return config.ext.getTag() == AudioPortExt::Tag::mix &&
               config.ext.template get<AudioPortExt::Tag::mix>().handle == handle;
    });
    if (it != activeConfigs.end()) {
        int32_t portId = it->portId;
        auto& ports = getConfig().ports;
        auto foundPort = findById(ports, portId);
        if (foundPort != ports.end() && foundPort->name == internal::kPortNameTelephonyTx) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
    }

    return createStreamInstance<StreamOutPrimary>(result, std::move(context), sourceMetadata,
                                                  offloadInfo);
}

ndk::ScopedAStatus ModulePrimary::createMmapBuffer(const AudioPortConfig& portConfig,
                                                   int32_t bufferSizeFrames, int32_t frameSizeBytes,
                                                   MmapBufferDescriptor* desc) {
    const size_t bufferSizeBytes = static_cast<size_t>(bufferSizeFrames) * frameSizeBytes;
    // The actual mmap buffer for I/O is created after the stream exits standby, via
    // 'IStreamCommon.createMmapBuffer'. But we must return a valid file descriptor here because
    // 'MmapBufferDescriptor' can not contain a "null" fd.
    const std::string regionName =
            std::string("mmap-sim-o-") +
            std::to_string(portConfig.ext.get<AudioPortExt::Tag::mix>().handle);
    int fd = ashmem_create_region(regionName.c_str(), bufferSizeBytes);
    if (fd < 0) {
        PLOG(ERROR) << __func__ << ": failed to create shared memory region of " << bufferSizeBytes
                    << " bytes";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    desc->sharedMemory.fd = ndk::ScopedFileDescriptor(fd);
    desc->sharedMemory.size = bufferSizeBytes;
    desc->burstSizeFrames = bufferSizeFrames / 4;
    desc->flags = 1 << MmapBufferDescriptor::FLAG_INDEX_APPLICATION_SHAREABLE;
    LOG(DEBUG) << __func__ << ": " << desc->toString();
    return ndk::ScopedAStatus::ok();
}

int32_t ModulePrimary::getNominalLatencyMs(const AudioPortConfig& portConfig) {
    static constexpr int32_t kLowLatencyMs = 10;
    // 85 ms is chosen considering 4096 frames @ 48 kHz. This is the value which allows
    // the virtual Android device implementation to pass CTS. Hardware implementations
    // should have significantly lower latency.
    static constexpr int32_t kStandardLatencyMs = 85;
    return hasMmapFlag(portConfig.flags.value()) ? kLowLatencyMs : kStandardLatencyMs;
}

}  // namespace aidl::android::hardware::audio::core
