#include "AidlEffectAttachment.h"
#include <aidl/android/media/audio/common/AudioChannelLayout.h>
#include <aidl/android/media/audio/common/AudioFormatDescription.h>
#include <aidl/android/media/audio/common/AudioFormatType.h>
#include <aidl/android/media/audio/common/PcmType.h>

namespace pbem00::audio::hooks {
namespace {
ndk::ScopedAStatus aidlStatus(Status s) {
    switch (s) {
        case Status::Ok: return ndk::ScopedAStatus::ok();
        case Status::Invalid: return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        case Status::Unsupported: return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        default: return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
}
}
AidlEffectAttachmentRegistry& AidlEffectAttachmentRegistry::instance() {
    static AidlEffectAttachmentRegistry registry;
    return registry;
}
EffectKey AidlEffectAttachmentRegistry::find(const ndk::SpAIBinder& binder) {
    std::lock_guard lock(mMutex);
    for (const auto& e : mEntries) if (e.binder.get() == binder.get()) return e.key;
    return {};
}
Status AidlEffectAttachmentRegistry::registerEffect(const std::shared_ptr<AidlEffect>& effect,
                                                   const std::shared_ptr<AttachmentClient>& client) {
    if (!effect || !client) return Status::Invalid;
    const auto binder = effect->asBinder();
    if (!binder.get()) return Status::Invalid;
    std::lock_guard lock(mMutex);
    for (const auto& e : mEntries) if (e.binder.get() == binder.get()) return Status::Busy;
    for (auto& e : mEntries) if (!e.binder.get()) {
        const auto key = StreamEffectRegistry::instance().registerClient(client);
        if (!key.value) return Status::Busy;
        e.binder = binder; e.key = key;
        return Status::Ok;
    }
    return Status::Busy;
}
void AidlEffectAttachmentRegistry::unregisterEffect(const std::shared_ptr<AidlEffect>& effect) {
    if (!effect) return;
    const auto binder = effect->asBinder();
    EffectKey key;
    ndk::SpAIBinder held;
    {
        std::lock_guard lock(mMutex);
        for (auto& e : mEntries) if (e.binder.get() == binder.get()) {
            key = e.key; held = std::move(e.binder); e.key = {};
            break;
        }
    }
    if (key.value) StreamEffectRegistry::instance().unregisterClient(key);
}
ndk::ScopedAStatus AidlEffectAttachmentRegistry::attach(const std::shared_ptr<StreamEndpoint>& stream,
                                                       const std::shared_ptr<AidlEffect>& effect) {
    if (!effect) return aidlStatus(Status::Invalid);
    const auto key = find(effect->asBinder());
    if (!key.value) return aidlStatus(Status::Unsupported);
    return aidlStatus(StreamEffectRegistry::instance().attach(stream, key));
}
ndk::ScopedAStatus AidlEffectAttachmentRegistry::detach(const std::shared_ptr<StreamEndpoint>& stream,
                                                       const std::shared_ptr<AidlEffect>& effect) {
    if (!effect) return aidlStatus(Status::Invalid);
    const auto key = find(effect->asBinder());
    if (!key.value) return aidlStatus(Status::Unsupported);
    return aidlStatus(StreamEffectRegistry::instance().detach(stream, key));
}
PcmFormat makePcmFormat(const ::aidl::android::media::audio::common::AudioFormatDescription& format,
                       const ::aidl::android::media::audio::common::AudioChannelLayout& layout,
                       int32_t rate) {
    using namespace ::aidl::android::media::audio::common;
    PcmFormat result;
    if (format.type != AudioFormatType::PCM || rate <= 0) return result;
    switch (format.pcm) {
        case PcmType::INT_16_BIT: result.sample = SampleFormat::S16LE; break;
        case PcmType::INT_24_BIT: result.sample = SampleFormat::S24PackedLE; break;
        case PcmType::FIXED_Q_8_24: result.sample = SampleFormat::S24In32LE; break;
        case PcmType::INT_32_BIT: result.sample = SampleFormat::S32LE; break;
        case PcmType::FLOAT_32_BIT: result.sample = SampleFormat::Float32LE; break;
        default: return result;
    }
    result.rate = rate;
    result.layoutTag = static_cast<int32_t>(layout.getTag());
    switch (layout.getTag()) {
        case AudioChannelLayout::layoutMask: result.layout = layout.get<AudioChannelLayout::layoutMask>(); break;
        case AudioChannelLayout::indexMask: result.layout = layout.get<AudioChannelLayout::indexMask>(); break;
        case AudioChannelLayout::voiceMask: result.layout = layout.get<AudioChannelLayout::voiceMask>(); break;
        default: return {};
    }
    // Frozen media-common V4 supports these three mask representations. Same
    // semantics as audio/aidl/common/Utils.h without its V5-only Ambisonics APIs.
    result.channels = __builtin_popcount(static_cast<uint32_t>(result.layout) & 0x7fffffffu);
    return result;
}
} // namespace pbem00::audio::hooks
