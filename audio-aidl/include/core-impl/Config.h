/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <string>
#include <vector>
#include <aidl/android/hardware/audio/core/BnConfig.h>

namespace aidl::android::hardware::audio::core {
// Load the product's standard volume XML once before publishing IConfig.
// Malformed configuration never becomes a successful empty policy response.
class Config : public BnConfig {
  public:
    Config();
    bool isValid() const { return mValid; }
    static bool parseEngineConfig(
            const std::vector<std::string>& files,
            ::aidl::android::media::audio::common::AudioHalEngineConfig* result);

  private:
    ndk::ScopedAStatus getSurroundSoundConfig(SurroundSoundConfig* result) override;
    ndk::ScopedAStatus getEngineConfig(
            ::aidl::android::media::audio::common::AudioHalEngineConfig* result) override;
    bool mValid = false;
    ::aidl::android::media::audio::common::AudioHalEngineConfig mEngineConfig;
};
}  // namespace aidl::android::hardware::audio::core
