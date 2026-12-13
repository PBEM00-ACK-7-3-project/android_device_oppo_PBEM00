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

#pragma once

#include <algorithm>
#include <limits>
#include <optional>

#include "core-impl/Module.h"
#include "core-impl/Bluetooth.h"

namespace aidl::android::hardware::audio::core {

class ModulePrimary final : public Module {
  public:
    ModulePrimary(std::unique_ptr<Configuration>&& config)
        : Module(Type::DEFAULT, std::move(config)) {}

    // Native capture NS consumes 10 ms blocks synchronously. Keep the existing
    // minimum latency; align capacity upward, never truncate a caller minimum.
    // maxFrames is additionally bounded by Module's byte limit at allocation.
    static std::optional<int32_t> alignCaptureBufferSizeFrames(
            int64_t requestedFrames, int32_t sampleRateHz,
            int64_t maxFrames = std::numeric_limits<int32_t>::max()) {
        if (requestedFrames <= 0 || sampleRateHz <= 0 || sampleRateHz % 100 != 0 || maxFrames <= 0) return std::nullopt;
        const int64_t quantum = sampleRateHz / 100;
        const int64_t limit = std::min<int64_t>(maxFrames, std::numeric_limits<int32_t>::max());
        if (requestedFrames > limit) return std::nullopt;
        const int64_t extra = (quantum - requestedFrames % quantum) % quantum;
        if (extra > limit - requestedFrames) return std::nullopt;
        return static_cast<int32_t>(requestedFrames + extra);
    }

  protected:
    ndk::ScopedAStatus getBluetooth(std::shared_ptr<IBluetooth>* result) override;
    ndk::ScopedAStatus getBluetoothA2dp(std::shared_ptr<IBluetoothA2dp>* result) override;
    ndk::ScopedAStatus populateConnectedDevicePort(
            ::aidl::android::media::audio::common::AudioPort* port, int32_t nextPortId) override;
    ndk::ScopedAStatus getTelephony(std::shared_ptr<ITelephony>* _aidl_return) override;
    ndk::ScopedAStatus checkAudioPatchEndpointsMatch(
            const std::vector<::aidl::android::media::audio::common::AudioPortConfig*>& sources,
            const std::vector<::aidl::android::media::audio::common::AudioPortConfig*>& sinks) override;

    ndk::ScopedAStatus calculateBufferSizeFrames(
            const ::aidl::android::media::audio::common::AudioFormatDescription& format,
            const ::aidl::android::media::audio::common::AudioIoFlags& flags, int32_t latencyMs,
            int32_t sampleRateHz, int32_t* bufferSizeFrames) override;
    ndk::ScopedAStatus createInputStream(
            StreamContext&& context,
            const ::aidl::android::hardware::audio::common::SinkMetadata& sinkMetadata,
            const std::vector<::aidl::android::media::audio::common::MicrophoneInfo>& microphones,
            std::shared_ptr<StreamIn>* result) override;
    ndk::ScopedAStatus createOutputStream(
            StreamContext&& context,
            const ::aidl::android::hardware::audio::common::SourceMetadata& sourceMetadata,
            const std::optional<::aidl::android::media::audio::common::AudioOffloadInfo>&
                    offloadInfo,
            std::shared_ptr<StreamOut>* result) override;
    ndk::ScopedAStatus createMmapBuffer(
            const ::aidl::android::media::audio::common::AudioPortConfig& portConfig,
            int32_t bufferSizeFrames, int32_t frameSizeBytes, MmapBufferDescriptor* desc) override;
    int32_t getNominalLatencyMs(
            const ::aidl::android::media::audio::common::AudioPortConfig& portConfig) override;

  private:
    ChildInterface<ITelephony> mTelephony;
    ChildInterface<Bluetooth> mBluetooth;
    ChildInterface<BluetoothA2dp> mBluetoothA2dp;
};

}  // namespace aidl::android::hardware::audio::core
