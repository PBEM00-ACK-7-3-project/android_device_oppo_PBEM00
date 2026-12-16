/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "AHAL_BtOffload"

#include "BtOffloadController.h"
#include "RoutingMap.h"

#include <algorithm>
#include <chrono>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#include <BluetoothAudioProvider.h>
#include <aidl/android/hardware/bluetooth/audio/BnBluetoothAudioProviderFactory.h>
#pragma clang diagnostic pop
#include <BluetoothAudioSessionControl.h>
#include <BluetoothAudioSessionReport.h>

namespace aidl::android::hardware::audio::core::pbem00 {
namespace bc = ::aidl::android::hardware::bluetooth::audio;
namespace {
constexpr auto kSession = bc::SessionType::A2DP_HARDWARE_OFFLOAD_ENCODING_DATAPATH;
constexpr const char* kEncoder = "SLIM_7_RX Encoder Config";

void put32(std::vector<uint8_t>& out, size_t offset, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) out[offset + i] = (value >> (8 * i)) & 0xff;
}
bool oneOf(int value, std::initializer_list<int> values) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

// Codec capabilities and serialization share the same constraints. In
// particular, the stock AAC ABI has no VBR-quality parameter: do not confuse
// its audio object type with the AIDL variableBitRateEnabled flag.
std::vector<bc::AudioCapabilities> capabilities() {
    bc::SbcCapabilities sbc;
    sbc.sampleRateHz = {44100, 48000};
    sbc.channelMode = {bc::SbcChannelMode::MONO, bc::SbcChannelMode::DUAL,
                       bc::SbcChannelMode::STEREO, bc::SbcChannelMode::JOINT_STEREO};
    sbc.blockLength = {4, 8, 12, 16};
    sbc.numSubbands = {4, 8};
    sbc.allocMethod = {bc::SbcAllocMethod::ALLOC_MD_L, bc::SbcAllocMethod::ALLOC_MD_S};
    sbc.bitsPerSample = {16};
    sbc.minBitpool = 2;
    sbc.maxBitpool = 53;
    bc::CodecCapabilities sc;
    sc.codecType = bc::CodecType::SBC;
    sc.capabilities.set<bc::CodecCapabilities::Capabilities::sbcCapabilities>(sbc);
    bc::AacCapabilities aac;
    aac.objectType = {bc::AacObjectType::MPEG2_LC, bc::AacObjectType::MPEG4_LC};
    aac.sampleRateHz = {44100, 48000};
    aac.channelMode = {bc::ChannelMode::MONO, bc::ChannelMode::STEREO};
    aac.variableBitRateSupported = false;
    aac.bitsPerSample = {16};
    bc::CodecCapabilities ac;
    ac.codecType = bc::CodecType::AAC;
    ac.capabilities.set<bc::CodecCapabilities::Capabilities::aacCapabilities>(aac);
    return {bc::AudioCapabilities::make<bc::AudioCapabilities::a2dpCapabilities>(sc),
            bc::AudioCapabilities::make<bc::AudioCapabilities::a2dpCapabilities>(ac)};
}

class OffloadProvider final : public bc::BluetoothAudioProvider {
  public:
    OffloadProvider() { session_type_ = kSession; }
    bool isValid(const bc::SessionType& type) override { return type == kSession; }
    ndk::ScopedAStatus startSession(const std::shared_ptr<bc::IBluetoothAudioPort>& port,
                                    const bc::AudioConfiguration& config,
                                    const std::vector<bc::LatencyMode>& modes,
                                    DataMQDesc* result) override {
        std::lock_guard lock(mProviderLock);
        *result = DataMQDesc();
        if (config.getTag() != bc::AudioConfiguration::a2dpConfig ||
            !BtOffloadController::serialize(config.get<bc::AudioConfiguration::a2dpConfig>())) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (stack_iface_ != nullptr) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        return BluetoothAudioProvider::startSession(port, config, modes, result);
    }
    ndk::ScopedAStatus updateAudioConfiguration(const bc::AudioConfiguration& config) override {
        std::lock_guard lock(mProviderLock);
        if (config.getTag() != bc::AudioConfiguration::a2dpConfig ||
            !BtOffloadController::serialize(config.get<bc::AudioConfiguration::a2dpConfig>())) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        return BluetoothAudioProvider::updateAudioConfiguration(config);
    }
    ndk::ScopedAStatus endSession() override {
        std::lock_guard lock(mProviderLock);
        return BluetoothAudioProvider::endSession();
    }
  private:
    std::mutex mProviderLock;
  protected:
    ndk::ScopedAStatus onSessionReady(DataMQDesc* result) override {
        *result = DataMQDesc();  // Hardware transport is DSP -> SLIMbus -> WCN3990.
        bc::BluetoothAudioSessionReport::OnSessionStarted(kSession, stack_iface_, nullptr,
                                                          *audio_config_, latency_modes_);
        return ndk::ScopedAStatus::ok();
    }
};

class ProviderFactory final : public bc::BnBluetoothAudioProviderFactory {
    const std::shared_ptr<OffloadProvider> mProvider = ndk::SharedRefBase::make<OffloadProvider>();
  public:
    ndk::ScopedAStatus openProvider(bc::SessionType type,
                                    std::shared_ptr<bc::IBluetoothAudioProvider>* result) override {
        *result = nullptr;
        if (type != kSession) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        *result = mProvider;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getProviderCapabilities(bc::SessionType type,
                                               std::vector<bc::AudioCapabilities>* result) override {
        // These V6 sessions use getProviderInfo, not the legacy capability query.
        if (type == bc::SessionType::LE_AUDIO_PERIPHERAL_OFFLOAD_ENCODING_DATAPATH ||
            type == bc::SessionType::LE_AUDIO_PERIPHERAL_OFFLOAD_DECODING_DATAPATH ||
            type == bc::SessionType::LE_AUDIO_BROADCAST_HARDWARE_OFFLOAD_DECODING_DATAPATH) {
            result->clear();
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        *result = type == kSession ? capabilities() : std::vector<bc::AudioCapabilities>{};
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getProviderInfo(bc::SessionType type,
                                      std::optional<bc::IBluetoothAudioProviderFactory::ProviderInfo>* result) override {
        *result = std::nullopt;
        // The stack probes this transaction to select A2DP codec extensibility.
        if (type == kSession) return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_TRANSACTION);
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
};
}  // namespace

bool registerBluetoothProvider() {
    static auto factory = ndk::SharedRefBase::make<ProviderFactory>();
    const std::string name = std::string(bc::IBluetoothAudioProviderFactory::descriptor) + "/default";
    return AServiceManager_addService(factory->asBinder().get(), name.c_str()) == STATUS_OK;
}

std::optional<std::vector<uint8_t>> BtOffloadController::serialize(
        const bc::CodecConfiguration& codec) {
    // CAF kcontrol ABI is NOT sizeof(afe_enc_config): format at 0, codec at 4,
    // eight reserved zero bytes at 28. Explicit LE stores avoid host packing.
    std::vector<uint8_t> out(36, 0);
    if (codec.isScmstEnabled || codec.peerMtu <= 0 || codec.peerMtu > 65535 ||
        codec.encodedAudioBitrate < 0 || codec.encodedAudioBitrate > 0xffffff) return std::nullopt;
    if (codec.codecType == bc::CodecType::SBC &&
        codec.config.getTag() == bc::CodecConfiguration::CodecSpecific::sbcConfig) {
        const auto& s = codec.config.get<bc::CodecConfiguration::CodecSpecific::sbcConfig>();
        if (!oneOf(s.sampleRateHz, {44100, 48000}) || s.bitsPerSample != 16 ||
            !oneOf(s.numSubbands, {4, 8}) || !oneOf(s.blockLength, {4, 8, 12, 16}) ||
            s.minBitpool < 2 || s.maxBitpool > 53 || s.minBitpool > s.maxBitpool) return std::nullopt;
        uint32_t mode, allocation, channels = 2;
        switch (s.channelMode) {
            case bc::SbcChannelMode::MONO: mode = 1; channels = 1; break;
            case bc::SbcChannelMode::STEREO: mode = 2; break;
            case bc::SbcChannelMode::DUAL: mode = 8; break;
            case bc::SbcChannelMode::JOINT_STEREO: mode = 9; break;
            default: return std::nullopt;
        }
        switch (s.allocMethod) {
            case bc::SbcAllocMethod::ALLOC_MD_L: allocation = 0; break;
            case bc::SbcAllocMethod::ALLOC_MD_S: allocation = 1; break;
            default: return std::nullopt;
        }
        auto frameBytes = [&](uint32_t pool) {
            uint32_t bits = s.blockLength * pool;
            if (mode == 1 || mode == 8) bits *= channels;
            if (mode == 9) bits += s.numSubbands;
            return 4u + s.numSubbands * channels / 2 + (bits + 7) / 8;
        };
        auto bitrate = [&](uint32_t pool) {
            return static_cast<uint32_t>(8ULL * frameBytes(pool) * s.sampleRateHz /
                                          (s.numSubbands * s.blockLength));
        };
        // A zero stack bitrate asks us to choose within the negotiated bitpool
        // range. MONO@48k/53 and DUAL/53 exceed the DSP ceiling; select a legal
        // pool instead of advertising the tuple then rejecting its default.
        const uint32_t ceiling = channels == 1 ? 320000u : 512000u;
        uint32_t defaultPool = s.maxBitpool;
        while (defaultPool > static_cast<uint32_t>(s.minBitpool) && bitrate(defaultPool) > ceiling)
            --defaultPool;
        const uint32_t rate = codec.encodedAudioBitrate == 0 ? bitrate(defaultPool)
                                                           : codec.encodedAudioBitrate;
        if (rate < bitrate(s.minBitpool) || rate > bitrate(s.maxBitpool) ||
            rate > (channels == 1 ? 320000u : 512000u) ||
            frameBytes(s.maxBitpool) + 1 > static_cast<uint32_t>(codec.peerMtu)) return std::nullopt;
        put32(out, 0, 0x10bf2);
        put32(out, 4, s.numSubbands);
        put32(out, 8, s.blockLength);
        put32(out, 12, mode);
        put32(out, 16, allocation);
        put32(out, 20, rate);
        put32(out, 24, s.sampleRateHz);
    } else if (codec.codecType == bc::CodecType::AAC &&
               codec.config.getTag() == bc::CodecConfiguration::CodecSpecific::aacConfig) {
        const auto& a = codec.config.get<bc::CodecConfiguration::CodecSpecific::aacConfig>();
        if (!oneOf(a.sampleRateHz, {44100, 48000}) || a.bitsPerSample != 16 ||
            a.variableBitRateEnabled || codec.encodedAudioBitrate <= 0 ||
            (a.objectType != bc::AacObjectType::MPEG2_LC &&
             a.objectType != bc::AacObjectType::MPEG4_LC) ||
            (a.channelMode != bc::ChannelMode::MONO && a.channelMode != bc::ChannelMode::STEREO)) {
            return std::nullopt;
        }
        put32(out, 0, 0x10da6);
        put32(out, 4, codec.encodedAudioBitrate);
        put32(out, 8, 2);  // AAC-LC audio object type, NOT the VBR boolean.
        // packed u16 RAW=3 + u16 channel_cfg
        put32(out, 12, 3u | ((a.channelMode == bc::ChannelMode::MONO ? 1u : 2u) << 16));
        put32(out, 16, a.sampleRateHz);
        put32(out, 20, 0);  // MTU_SIZE=0 (CAF a2dp.c); PEAK_BIT_RATE=1.
        put32(out, 24, codec.peerMtu);  // bytes, never samples per AAC frame.
    } else {
        return std::nullopt;
    }
    return out;
}

BtOffloadController& BtOffloadController::getInstance() {
    static BtOffloadController instance;
    return instance;
}

bool BtOffloadController::init() {
    std::lock_guard commandLock(mCommandLock);
    if (mInitialized) return true;
    // Registering the in-process session observer does not depend on the cached
    // IsAidlAvailable check (which permanently caches an early negative result).
    bc::PortStatusCallbacks cbs{};
    cbs.control_result_cb_ = [this](uint16_t, bool startResponse, bc::BluetoothAudioStatus status) {
        std::lock_guard lock(mLock);
        if (mPending && mPendingStart == startResponse) {
            mResult = status == bc::BluetoothAudioStatus::SUCCESS;
            mStarted = startResponse && mResult;
            mPending = false;
        } else if (!startResponse) {
            mStarted = false;
        }
        mCv.notify_all();
    };
    auto changed = [this](uint16_t) {
        std::lock_guard lock(mLock);
        ++mGeneration;
        mStarted = false;
        mPending = false;
        mResult = false;
        mCv.notify_all();
    };
    cbs.session_changed_cb_ = changed;
    cbs.audio_configuration_changed_cb_ = [this](uint16_t) {
        std::lock_guard lock(mLock);
        ++mGeneration;
        mPending = false;
        mResult = false;
        mCv.notify_all();
    };
    mCookie = bc::BluetoothAudioSessionControl::RegisterControlResultCback(kSession, cbs);
    mInitialized = mCookie != bc::kObserversCookieUndefined;
    return mInitialized;
}

std::optional<std::vector<uint8_t>> BtOffloadController::takeEncConfig() {
    if (!init() || !bc::BluetoothAudioSessionControl::IsSessionReady(kSession)) return std::nullopt;
    auto config = bc::BluetoothAudioSessionControl::GetAudioConfig(kSession);
    if (config.getTag() != bc::AudioConfiguration::a2dpConfig) return std::nullopt;
    return serialize(config.get<bc::AudioConfiguration::a2dpConfig>());
}

std::optional<bc::PcmConfiguration> BtOffloadController::pcmConfig() {
    if (!init() || !bc::BluetoothAudioSessionControl::IsSessionReady(kSession)) return std::nullopt;
    auto config = bc::BluetoothAudioSessionControl::GetAudioConfig(kSession);
    if (config.getTag() != bc::AudioConfiguration::a2dpConfig) return std::nullopt;
    const auto& c = config.get<bc::AudioConfiguration::a2dpConfig>();
    if (!serialize(c)) return std::nullopt;
    int rate = c.codecType == bc::CodecType::SBC
                       ? c.config.get<bc::CodecConfiguration::CodecSpecific::sbcConfig>().sampleRateHz
                       : c.config.get<bc::CodecConfiguration::CodecSpecific::aacConfig>().sampleRateHz;
    return bc::PcmConfiguration{.sampleRateHz = rate, .channelMode = bc::ChannelMode::STEREO,
                                .bitsPerSample = 16, .dataIntervalUs = 0};
}

bool BtOffloadController::applyEncConfig() {
    auto config = takeEncConfig();
    return config && RoutingMap::getInstance().writeBytes(kEncoder, config->data(), config->size());
}

bool BtOffloadController::command(bool startCommand) {
    if (!init()) return false;
    std::lock_guard commandLock(mCommandLock);
    {
        std::lock_guard lock(mLock);
        if (startCommand && !mEnabled) return false;
        if (!startCommand && !mStarted) return true;
        if (startCommand && mStarted) return true;
        mPending = true;
        mPendingStart = startCommand;
        mResult = false;
    }
    // Never hold mLock across session calls: callbacks run under the session
    // mutex on Binder threads, and may arrive synchronously.
    const bool submitted = startCommand ? bc::BluetoothAudioSessionControl::StartStream(kSession)
                                         : bc::BluetoothAudioSessionControl::SuspendStream(kSession);
    std::unique_lock lock(mLock);
    if (!submitted) {
        mPending = false;
        mStarted = false;
        return false;
    }
    if (!mCv.wait_for(lock, std::chrono::milliseconds(4500), [this] { return !mPending; })) {
        mPending = false;
        mStarted = false;
        lock.unlock();
        bc::BluetoothAudioSessionControl::StopStream(kSession);
        return false;
    }
    const bool ok = mResult;
    lock.unlock();
    if (!ok) bc::BluetoothAudioSessionControl::StopStream(kSession);
    return ok;
}
bool BtOffloadController::start() { return command(true); }
bool BtOffloadController::suspend() { return command(false); }
void BtOffloadController::stop() {
    bc::BluetoothAudioSessionControl::StopStream(kSession);
    std::lock_guard lock(mLock);
    mStarted = false;
    mPending = false;
    mCv.notify_all();
}
bool BtOffloadController::isStarted() { std::lock_guard lock(mLock); return mStarted; }
uint64_t BtOffloadController::generation() { std::lock_guard lock(mLock); return mGeneration; }
bool BtOffloadController::setEnabled(bool enabled) {
    if (!enabled && !suspend()) return false;
    std::lock_guard lock(mLock);
    mEnabled = enabled;
    return true;
}
int64_t BtOffloadController::remoteDelayMs() {
    bc::PresentationPosition position;
    return bc::BluetoothAudioSessionControl::GetPresentationPosition(kSession, position)
                   ? std::clamp<int64_t>(position.remoteDeviceAudioDelayNanos / 1000000, 0, 10000) : 0;
}
}  // namespace aidl::android::hardware::audio::core::pbem00
