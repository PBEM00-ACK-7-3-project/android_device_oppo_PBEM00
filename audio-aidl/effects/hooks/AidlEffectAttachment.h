#pragma once
#include "StreamEffectRegistry.h"
#include <aidl/android/hardware/audio/effect/IEffect.h>
#include <android/binder_auto_utils.h>

namespace pbem00::audio::hooks {
using AidlEffect = ::aidl::android::hardware::audio::effect::IEffect;
// The factory/plugin and core must link the SAME shared hooks DSO in ONE process.
// No session/io-handle inference and no Binder calls on the PCM path.
class AidlEffectAttachmentRegistry {
  public:
    static AidlEffectAttachmentRegistry& instance();
    Status registerEffect(const std::shared_ptr<AidlEffect>&,
                          const std::shared_ptr<AttachmentClient>&);
    void unregisterEffect(const std::shared_ptr<AidlEffect>&);
    ndk::ScopedAStatus attach(const std::shared_ptr<StreamEndpoint>&,
                             const std::shared_ptr<AidlEffect>&);
    ndk::ScopedAStatus detach(const std::shared_ptr<StreamEndpoint>&,
                             const std::shared_ptr<AidlEffect>&);
  private:
    struct Entry { ndk::SpAIBinder binder; EffectKey key; };
    EffectKey find(const ndk::SpAIBinder&);
    std::mutex mMutex;
    std::array<Entry, StreamEffectRegistry::kMaxEffects> mEntries;
};
PcmFormat makePcmFormat(
    const ::aidl::android::media::audio::common::AudioFormatDescription&,
    const ::aidl::android::media::audio::common::AudioChannelLayout&, int32_t sampleRate);
} // namespace pbem00::audio::hooks
