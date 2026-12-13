/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <aidl/android/media/audio/common/AudioDevice.h>

namespace aidl::android::hardware::audio::core::pbem00 {
// offValue is explicit: enum MUXes must never be disconnected with a guessed "0".
struct RouteCtrl { std::string name; std::string value; std::string offValue; };
struct RouteEntry {
    std::string name;
    int card = 0;
    int pcm = 0;
    bool input = false;
    std::vector<int> sampleRates;
    std::vector<int> channelCounts;
    std::vector<RouteCtrl> ctrls;
};
class RoutingMap {
  public:
    static RoutingMap& getInstance();
    bool load(const std::string& path);
    bool loaded() const { return mLoaded; }
    const RouteEntry* find(const std::string& name) const;
    static std::string routeName(
            const ::aidl::android::media::audio::common::AudioDevice& device);
    bool acquire(const void* owner,
                  const ::aidl::android::media::audio::common::AudioDevice& device, int sampleRate, int channels = 1);
    bool release(const void* owner);
    bool writeBytes(const std::string& control, const void* data, size_t size);
    bool configureSco(bool enabled, int sampleRate, float volume);
    bool scoReady(int sampleRate);
    float scoVolume();
    bool setControl(const std::string& control, const std::string& value);
    // Binder setup only; worker acquisition performs a non-sleeping open.
    bool prepareMixer(int card);
  private:
    RoutingMap() = default;
    bool ensureMixer(int card);
    bool apply(const RouteEntry& entry, bool* rollbackOk);
    bool revoke(const RouteEntry& entry, const void* excludedOwner);
    mutable std::recursive_mutex mLock;
    bool mLoaded = false;
    std::vector<RouteEntry> mEntries;
    // A failed cleanup remains a reservation, never a successfully active route.
    struct ActiveRoute { std::string name; int sampleRate; int channels; bool cleanupPending = false; };
    std::map<const void*, ActiveRoute> mOwners;
    bool mScoEnabled = false;
    int mScoRate = 8000;
    float mScoVolume = 1.0f;
    void* mMixer = nullptr;
    int mMixerCard = -1;
};
}  // namespace aidl::android::hardware::audio::core::pbem00
