/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

#include <aidl/android/hardware/bluetooth/audio/CodecConfiguration.h>
#include <aidl/android/hardware/bluetooth/audio/PcmConfiguration.h>

namespace aidl::android::hardware::audio::core::pbem00 {

// Register the device provider before publishing the primary module. Hardware
// sessions contain codec configuration and a control port, never a PCM FMQ.
bool registerBluetoothProvider();

class BtOffloadController {
  public:
    static BtOffloadController& getInstance();
    bool init();
    static std::optional<std::vector<uint8_t>> serialize(
            const ::aidl::android::hardware::bluetooth::audio::CodecConfiguration& codec);
    std::optional<::aidl::android::hardware::bluetooth::audio::PcmConfiguration> pcmConfig();
    std::optional<std::vector<uint8_t>> takeEncConfig();
    bool applyEncConfig();
    bool start();
    bool suspend();
    void stop();
    bool isStarted();
    uint64_t generation();
    bool setEnabled(bool enabled);
    int64_t remoteDelayMs();

  private:
    BtOffloadController() = default;
    bool command(bool start);
    std::mutex mCommandLock;
    std::mutex mLock;
    std::condition_variable mCv;
    bool mInitialized = false;
    bool mEnabled = true;
    bool mStarted = false;
    bool mPending = false;
    bool mPendingStart = false;
    bool mResult = false;
    uint64_t mGeneration = 0;
    uint16_t mCookie = 0;
};

}  // namespace aidl::android::hardware::audio::core::pbem00
