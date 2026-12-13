// SPDX-License-Identifier: Apache-2.0
#include "NativeBackend.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef __ANDROID__
#include <android/dlext.h>
#endif
#include <limits>

namespace pbem00::audio::effects {
namespace {
// The audited WebRTC preprocessing blob has eight process-global session slots
// and uses zero as a free sentinel. This lock covers create/release only; PCM
// work never takes it. Each adapter maps its framework session/io to an explicit
// private NONZERO backend session; it does not claim the IDs are interchangeable.
std::mutex gNativeLifecycleMutex;
bool gSessionSlots[8]{};
int validateLibrary(const audio_effect_library_t* api) {
    if (!api || api->tag != AUDIO_EFFECT_LIBRARY_TAG ||
        EFFECT_API_VERSION_MAJOR(api->version) != 3 || !api->create_effect ||
        !api->release_effect || !api->get_descriptor) return -ELIBBAD;
    return 0;
}
bool terminated(const char* p) { return std::memchr(p, 0, EFFECT_STRING_LEN_MAX); }
}
bool sameUuid(const effect_uuid_t& a, const effect_uuid_t& b) {
    return a.timeLow == b.timeLow && a.timeMid == b.timeMid &&
           a.timeHiAndVersion == b.timeHiAndVersion && a.clockSeq == b.clockSeq &&
           std::memcmp(a.node, b.node, sizeof(a.node)) == 0;
}
bool sameDescriptor(const effect_descriptor_t& a, const effect_descriptor_t& b) {
    return sameUuid(a.type, b.type) && sameUuid(a.uuid, b.uuid) &&
           a.apiVersion == b.apiVersion && a.flags == b.flags &&
           a.cpuLoad == b.cpuLoad && a.memoryUsage == b.memoryUsage &&
           terminated(a.name) && terminated(b.name) &&
           terminated(a.implementor) && terminated(b.implementor) &&
           std::strcmp(a.name, b.name) == 0 && std::strcmp(a.implementor, b.implementor) == 0;
}
int validateSpec(const PluginSpec& spec) {
    const auto& d = spec.descriptor;
    if (!spec.path || !terminated(d.name) || !terminated(d.implementor) ||
        d.apiVersion != EFFECT_CONTROL_API_VERSION || !spec.maxFrames ||
        spec.maxFrames > 16384 || spec.drainFrames > 192000 || spec.sampleRates.empty() ||
        spec.channelMasks.empty() || spec.blockRateDivisor > 1000 ||
        (spec.pcmFormat != AUDIO_FORMAT_PCM_16_BIT &&
                                     spec.pcmFormat != AUDIO_FORMAT_PCM_FLOAT)) return -EINVAL;
    if ((d.flags & EFFECT_FLAG_TYPE_MASK) > EFFECT_FLAG_TYPE_POST_PROC ||
        ((d.flags & EFFECT_FLAG_INSERT_MASK) >> EFFECT_FLAG_INSERT_SHIFT) > 3 ||
        ((d.flags & EFFECT_FLAG_VOLUME_MASK) >> EFFECT_FLAG_VOLUME_SHIFT) > 3 ||
        ((d.flags & EFFECT_FLAG_HW_ACC_MASK) >> EFFECT_FLAG_HW_ACC_SHIFT) > 2 ||
        (d.flags & EFFECT_FLAG_DEVICE_MASK) > EFFECT_FLAG_DEVICE_IND ||
        (d.flags & EFFECT_FLAG_AUDIO_MODE_MASK) > EFFECT_FLAG_AUDIO_MODE_IND ||
        (d.flags & EFFECT_FLAG_AUDIO_SOURCE_MASK) > EFFECT_FLAG_AUDIO_SOURCE_IND ||
        (d.flags & EFFECT_FLAG_INPUT_MASK) == EFFECT_FLAG_INPUT_PROVIDER ||
        (d.flags & EFFECT_FLAG_OUTPUT_MASK) == EFFECT_FLAG_OUTPUT_PROVIDER ||
        (d.flags & 0xfe000000u)) return -ENOTSUP;
    // Frozen V3 cannot represent notEligibleForSuspend: reject rather than
    // silently discard the native descriptor's suspend semantics.
    if (d.flags & EFFECT_FLAG_NOT_ELIGIBLE_SUSPEND) return -ENOTSUP;
    if (spec.requiresStreamControl || (d.flags & (EFFECT_FLAG_HW_ACC_MASK | EFFECT_FLAG_NO_PROCESS)))
        return -ENOTSUP; // Descriptor visibility is not a proven hardware transport.
    // Volume-controller negotiation has no representation in VolumeStereo's void reply.
    // Never advertise CTRL/MONITOR as IND, nor silently discard the returned volume.
    if ((d.flags & EFFECT_FLAG_VOLUME_MASK) == EFFECT_FLAG_VOLUME_CTRL ||
        (d.flags & EFFECT_FLAG_VOLUME_MASK) == EFFECT_FLAG_VOLUME_MONITOR) return -ENOTSUP;
    if (spec.typedAcousticEchoCanceler && (spec.typedNoiseSuppression ||
        spec.blockRateDivisor != 100 || !spec.isolateEightGlobalSessions ||
        spec.sampleRates != std::vector<uint32_t>{48000} ||
        spec.channelMasks != std::vector<uint32_t>{0x10} || spec.pcmFormat != AUDIO_FORMAT_PCM_16_BIT))
        return -EINVAL;
    for (auto rate : spec.sampleRates) if (rate < 8000 || rate > 192000) return -EINVAL;
    for (auto mask : spec.channelMasks) {
        const auto bits = mask & 0x3fffffffu;
        if (!bits || (mask & 0xc0000000u) || __builtin_popcount(bits) > 8) return -EINVAL;
    }
    for (size_t i = 0; i < spec.parameters.size(); ++i) {
        if (!spec.parameters[i].valueBytes || spec.parameters[i].valueBytes > 4096) return -EINVAL;
        for (size_t j = 0; j < i; ++j)
            if (spec.parameters[i].id == spec.parameters[j].id) return -EINVAL;
    }
    return 0;
}
int NativeLibrary::load(const PluginSpec& spec, std::shared_ptr<NativeLibrary>* result) {
    if (!result || validateSpec(spec)) return -EINVAL;
    // The absolute library path is owned by the audited manifest, not a Binder caller.
    constexpr char prefix[] = "/vendor/lib64/soundfx/";
    if (std::strncmp(spec.path, prefix, sizeof(prefix) - 1) != 0 ||
        std::strstr(spec.path, "..")) return -EINVAL;
    const int fd = ::open(spec.path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -errno;
    const int hashError = verifyNativeElfSha256(fd, spec.elfSha256);
    if (hashError) { ::close(fd); return hashError; }
    std::lock_guard lifecycle(gNativeLifecycleMutex);
#ifdef __ANDROID__
    android_dlextinfo info{};
    info.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
    info.library_fd = fd;
    void* dl = android_dlopen_ext(spec.path, RTLD_NOW | RTLD_LOCAL, &info);
#else
    // Host tests never take the loader path; only source fake injection is used.
    void* dl = nullptr;
#endif
    if (!dl) { ::close(fd); return -ELIBACC; }
    const auto* api = static_cast<const audio_effect_library_t*>(
        dlsym(dl, AUDIO_EFFECT_LIBRARY_INFO_SYM_AS_STR));
    // The Android linker may reuse an existing SONAME instead of this FD. Check
    // that AELI actually belongs to the same audited inode before any callback.
    Dl_info loaded{};
    struct stat expectedFile{}, loadedFile{};
    const bool sameFile = api && dladdr(api, &loaded) && loaded.dli_fname &&
        fstat(fd, &expectedFile) == 0 && stat(loaded.dli_fname, &loadedFile) == 0 &&
        expectedFile.st_dev == loadedFile.st_dev && expectedFile.st_ino == loadedFile.st_ino;
    ::close(fd);
    if (!sameFile) { dlclose(dl); return -ELIBBAD; }
    if (const int error = validateLibrary(api); error) { dlclose(dl); return error; }
    effect_descriptor_t descriptor{};
    const int error = api->get_descriptor(&spec.descriptor.uuid, &descriptor);
    if (error || !sameDescriptor(descriptor, spec.descriptor)) {
        dlclose(dl);
        return error ? error : -EPROTO;
    }
    *result = std::shared_ptr<NativeLibrary>(new NativeLibrary(dl, api));
    return 0;
}
NativeLibrary::~NativeLibrary() { if (mDl && !mPinned) dlclose(mDl); }
NativeBackend::NativeBackend(PluginSpec spec, std::shared_ptr<NativeLibrary> library)
    : mSpec(std::move(spec)), mLibrary(std::move(library)) {}
NativeBackend::~NativeBackend() { close(); }
int NativeBackend::validateConfig(const NativeConfig& c) const {
    if (validateSpec(mSpec) || !c.channels || c.channels > 8 || !c.frames ||
        c.frames > mSpec.maxFrames || c.channels != static_cast<uint32_t>(__builtin_popcount(c.channelMask)) ||
        std::find(mSpec.sampleRates.begin(), mSpec.sampleRates.end(), c.rate) == mSpec.sampleRates.end() ||
        std::find(mSpec.channelMasks.begin(), mSpec.channelMasks.end(), c.channelMask) == mSpec.channelMasks.end())
        return -EINVAL;
    // No device-session create_effect_3_1 guess: Common provides no device port ID.
    if (c.session == AUDIO_SESSION_DEVICE) return -ENOTSUP;
    if (mSpec.blockRateDivisor && (c.rate % mSpec.blockRateDivisor ||
        c.frames % (c.rate / mSpec.blockRateDivisor))) return -EINVAL;
    if (mSpec.requiresStreamControl || (mSpec.descriptor.flags & EFFECT_FLAG_NO_PROCESS) ||
        (mSpec.descriptor.flags & EFFECT_FLAG_HW_ACC_MASK)) return -ENOTSUP;
    return 0;
}
effect_config_t NativeBackend::makeConfig(const NativeConfig& c) const {
    effect_config_t config{};
    for (auto* p : {&config.inputCfg, &config.outputCfg}) {
        p->samplingRate = c.rate;
        p->channels = c.channelMask;
        p->format = static_cast<uint8_t>(mSpec.pcmFormat);
        p->mask = EFFECT_CONFIG_SMP_RATE | EFFECT_CONFIG_CHANNELS | EFFECT_CONFIG_FORMAT |
                  EFFECT_CONFIG_ACC_MODE;
        p->buffer.frameCount = c.frames;
    }
    config.inputCfg.accessMode = EFFECT_BUFFER_ACCESS_READ;
    config.outputCfg.accessMode = EFFECT_BUFFER_ACCESS_WRITE;
    return config;
}
int NativeBackend::configureReverse(const NativeConfig& c) {
    auto reverse = makeConfig(c);
    reverse.inputCfg.channels = reverse.outputCfg.channels = AUDIO_CHANNEL_OUT_MONO;
    // Modern helper parses an OUTPUT mask but doesn't update APM config; the
    // established forward mono StreamConfig is already exactly what we use.
    return statusCommand(EFFECT_CMD_SET_CONFIG_REVERSE, &reverse, sizeof(reverse));
}
int NativeBackend::statusCommand(uint32_t code, void* data, uint32_t size) {
    int32_t reply = -EPROTO;
    uint32_t replySize = sizeof(reply);
    const int error = (*mHandle)->command(mHandle, code, size, data, &replySize, &reply);
    if (error) return error;
    return replySize == sizeof(reply) ? reply : -EPROTO;
}
int NativeBackend::noReplyCommand(uint32_t code, void* data, uint32_t size) {
    uint32_t replySize = 0;
    const int error = (*mHandle)->command(mHandle, code, size, data, &replySize, nullptr);
    return error ? error : (replySize == 0 ? 0 : -EPROTO);
}
int NativeBackend::release() {
    auto handle = mHandle;
    mHandle = nullptr; // Do not retry an ambiguous failed release, including from destructor.
    mState = State::Closed;
    mDrainFrames = 0;
    if (!handle) return 0;
    std::lock_guard lifecycle(gNativeLifecycleMutex);
    const int error = mLibrary->api()->release_effect(handle);
    if (error) mLibrary->pin();
    // Failed release may leave the original session live: quarantine its slot.
    if (!error && mSessionSlot >= 0) gSessionSlots[mSessionSlot] = false;
    mSessionSlot = -1;
    return error;
}
int NativeBackend::open(const NativeConfig& c) {
    std::lock_guard lock(mMutex);
    return openLocked(c);
}
int NativeBackend::openLocked(const NativeConfig& c) {
    if (mState != State::Closed) return -EBUSY;
    if (!mLibrary) return -ENODEV;
    if (const int error = validateConfig(c); error) return error;
    const size_t samples = static_cast<size_t>(c.frames) * c.channels;
    // Allocate before acquiring the native resource or issuing any command.
    mInput16.resize(samples); mOutput16.resize(samples);
    mInputFloat.resize(samples); mOutputFloat.resize(samples);
    if (mSpec.typedAcousticEchoCanceler) {
        mReverse16.resize(c.rate / mSpec.blockRateDivisor);
        mReverseOutput16.resize(mReverse16.size());
    }
    effect_descriptor_t descriptor{};
    int error = mLibrary->api()->get_descriptor(&mSpec.descriptor.uuid, &descriptor);
    if (error || !sameDescriptor(descriptor, mSpec.descriptor)) return error ? error : -EPROTO;
    {
        std::lock_guard lifecycle(gNativeLifecycleMutex);
        int32_t backendSession = c.session;
        if (mSpec.isolateEightGlobalSessions) {
            for (int i = 0; i < 8; ++i) if (!gSessionSlots[i]) { mSessionSlot = i; break; }
            if (mSessionSlot < 0) return -EAGAIN;
            gSessionSlots[mSessionSlot] = true;
            backendSession = 0x50420000 + mSessionSlot + 1;
        }
        error = mLibrary->api()->create_effect(&mSpec.descriptor.uuid, backendSession, c.ioHandle, &mHandle);
        if (!mHandle && mSessionSlot >= 0) {
            gSessionSlots[mSessionSlot] = false; mSessionSlot = -1;
        }
    }
    if (error) { if (mHandle) release(); return error; }
    if (!mHandle) return -EPROTO;
    if (!*mHandle || !(*mHandle)->command || !(*mHandle)->process || !(*mHandle)->get_descriptor) {
        release(); return -EPROTO;
    }
    error = (*mHandle)->get_descriptor(mHandle, &descriptor);
    if (!error && !sameDescriptor(descriptor, mSpec.descriptor)) error = -EPROTO;
    if (!error) error = statusCommand(EFFECT_CMD_INIT);
    auto config = makeConfig(c);
    if (!error) error = statusCommand(EFFECT_CMD_SET_CONFIG, &config, sizeof(config));
    if (!error && mSpec.typedAcousticEchoCanceler) {
        if (!(*mHandle)->process_reverse) error = -ENOTSUP;
        else error = configureReverse(c);
        // Modern SET_REVERSE only stores a count, so enforce same native mono
        // configuration already established by SET_CONFIG. Never call broken GET_REVERSE.
    }
    if (!error && mSpec.typedAcousticEchoCanceler) {
        // Deliberate adapter initialization, NOT an invented measured default.
        // Reference intervals stay capture-aligned; native delay is applied once.
        uint32_t delay[5] = {0,4,4,0,0}, mobile[5] = {0,4,4,2,0};
        error = statusCommand(EFFECT_CMD_SET_PARAM, delay, sizeof(delay));
        if (!error) error = statusCommand(EFFECT_CMD_SET_PARAM, mobile, sizeof(mobile));
    }
    if (error) { release(); return error; }
    mConfig = c;
    mCommittedNsLevel = 1;
    mCommittedAecDelayUs = 0;
    mState = State::Idle;
    return 0;
}
int NativeBackend::configure(const NativeConfig& c) {
    std::lock_guard lock(mMutex);
    if (mState != State::Idle) return -EBUSY;
    if (c.session != mConfig.session || c.ioHandle != mConfig.ioHandle) return -EINVAL;
    if (const int error = validateConfig(c); error) return error;
    // Preserve old scratch capacity until native SET_CONFIG has committed. A
    // failed smaller reconfiguration must not leave the old configuration with
    // undersized buffers when rollback succeeds.
    const size_t samples = std::max(static_cast<size_t>(c.frames) * c.channels,
                                   static_cast<size_t>(mConfig.frames) * mConfig.channels);
    mInput16.resize(samples); mOutput16.resize(samples);
    mInputFloat.resize(samples); mOutputFloat.resize(samples);
    if (mSpec.typedAcousticEchoCanceler) {
        mReverse16.resize(c.rate / mSpec.blockRateDivisor);
        mReverseOutput16.resize(mReverse16.size());
    }
    auto config = makeConfig(c);
    int error = statusCommand(EFFECT_CMD_SET_CONFIG, &config, sizeof(config));
    if (!error && mSpec.typedAcousticEchoCanceler)
        error = configureReverse(c);
    if (error) {
        auto old = makeConfig(mConfig);
        if (statusCommand(EFFECT_CMD_SET_CONFIG, &old, sizeof(old)) ||
            (mSpec.typedAcousticEchoCanceler &&
             configureReverse(mConfig))) mState = State::Faulted;
        return error;
    }
    mConfig = c;
    return 0;
}
int NativeBackend::start() {
    std::lock_guard lock(mMutex);
    if (mState == State::Active) return 0;
    if (mState != State::Idle) return -EBUSY;
    const int error = statusCommand(EFFECT_CMD_ENABLE);
    if (!error) mState = State::Active;
    else if (statusCommand(EFFECT_CMD_DISABLE)) mState = State::Faulted;
    return error;
}
int NativeBackend::stop() {
    std::lock_guard lock(mMutex);
    if (mState == State::Idle || mState == State::Draining) return 0;
    if (mState != State::Active) return -EBUSY;
    const int error = statusCommand(EFFECT_CMD_DISABLE);
    if (!error) {
        mDrainFrames = mSpec.drainFrames;
        mState = mDrainFrames ? State::Draining : State::Idle;
    } else if (statusCommand(EFFECT_CMD_ENABLE)) mState = State::Faulted;
    return error;
}
int NativeBackend::reset() {
    std::lock_guard lock(mMutex);
    if (mState == State::Closed || !mHandle) return -EBUSY;
    if (mSpec.typedNoiseSuppression || mSpec.typedAcousticEchoCanceler) {
        // The audited preprocessing RESET callbacks do not reset the algorithm. Reconstruct the resource,
        // preserving the committed control value; a no-op RESET isn't a reset.
        const auto savedConfig = mConfig;
        const auto savedLevel = mCommittedNsLevel;
        const auto savedDelay = mCommittedAecDelayUs;
        if (mState == State::Active || mState == State::Faulted) {
            if (const int error = statusCommand(EFFECT_CMD_DISABLE); error) return error;
        }
        int error = release();
        if (!error) error = openLocked(savedConfig);
        if (!error && mSpec.typedNoiseSuppression && savedLevel != 1) {
            uint32_t param[5] = {0, 4, 4, 0, savedLevel};
            error = statusCommand(EFFECT_CMD_SET_PARAM, param, sizeof(param));
        }
        if (!error && mSpec.typedAcousticEchoCanceler) {
            uint32_t param[5] = {0, 4, 4, 0, savedDelay};
            error = statusCommand(EFFECT_CMD_SET_PARAM, param, sizeof(param));
        }
        if (error) { if (mHandle) release(); mState = State::Faulted; return error; }
        mCommittedAecDelayUs = savedDelay;
        mCommittedNsLevel = savedLevel;
        return 0;
    }
    const auto oldState = mState;
    if (oldState == State::Active) {
        if (const int error = statusCommand(EFFECT_CMD_DISABLE); error) return error;
    }
    const int error = noReplyCommand(EFFECT_CMD_RESET);
    if (error) {
        if (oldState == State::Active && statusCommand(EFFECT_CMD_ENABLE)) mState = State::Faulted;
        return error;
    }
    mState = State::Idle;
    mDrainFrames = 0;
    return 0;
}
int NativeBackend::close() {
    std::lock_guard lock(mMutex);
    int disableError = 0;
    if (mHandle && (mState == State::Active || mState == State::Faulted))
        disableError = statusCommand(EFFECT_CMD_DISABLE);
    // Teardown must still release exactly once after a failed disable. Preserve
    // the first native failure instead of claiming a successful cleanup.
    const int releaseError = release();
    return disableError ? disableError : releaseError;
}
int NativeBackend::indication(uint32_t command, uint32_t value) {
    std::lock_guard lock(mMutex);
    if (mState == State::Closed || mState == State::Faulted) return -EBUSY;
    uint32_t required;
    switch (command) {
        case EFFECT_CMD_SET_DEVICE: case EFFECT_CMD_SET_INPUT_DEVICE: required = EFFECT_FLAG_DEVICE_IND; break;
        case EFFECT_CMD_SET_AUDIO_MODE: required = EFFECT_FLAG_AUDIO_MODE_IND; break;
        case EFFECT_CMD_SET_AUDIO_SOURCE: required = EFFECT_FLAG_AUDIO_SOURCE_IND; break;
        default: return -ENOTSUP;
    }
    if (!(mSpec.descriptor.flags & required)) return -ENOTSUP;
    return noReplyCommand(command, &value, sizeof(value));
}
int NativeBackend::volume(float left, float right) {
    std::lock_guard lock(mMutex);
    if (mState == State::Closed || mState == State::Faulted) return -EBUSY;
    if ((mSpec.descriptor.flags & EFFECT_FLAG_VOLUME_MASK) != EFFECT_FLAG_VOLUME_IND) return -ENOTSUP;
    if (!std::isfinite(left) || !std::isfinite(right) || left < 0 || left > 1 || right < 0 || right > 1)
        return -EINVAL;
    if (mConfig.channels != 2 && (mConfig.channels != 1 || left != right)) return -ENOTSUP;
    uint32_t values[2] = {static_cast<uint32_t>(left * (1u << 24)),
                          static_cast<uint32_t>(right * (1u << 24))};
    return noReplyCommand(EFFECT_CMD_SET_VOLUME, values, mConfig.channels * sizeof(uint32_t));
}
int NativeBackend::offload(bool enabled) {
    std::lock_guard lock(mMutex);
    if (mState == State::Closed || mState == State::Faulted) return -EBUSY;
    if (!(mSpec.descriptor.flags & EFFECT_FLAG_OFFLOAD_SUPPORTED)) return -ENOTSUP;
    // Actual offload activation requires the parent's bound stream-control contract.
    if (enabled) return -ENOTSUP;
    effect_offload_param_t value{};
    value.isOffload = false;
    value.ioHandle = mConfig.ioHandle;
    return statusCommand(EFFECT_CMD_OFFLOAD, &value, sizeof(value));
}
const ParameterRule* NativeBackend::rule(uint32_t id) const {
    for (const auto& r : mSpec.parameters) if (r.id == id) return &r;
    return nullptr;
}
int NativeBackend::setVendor(uint32_t id, const std::vector<uint8_t>& value) {
    std::lock_guard lock(mMutex);
    if (mState == State::Closed || mState == State::Faulted) return -EBUSY;
    const auto* r = rule(id);
    if (!r || !r->writable) return -ENOTSUP;
    if (value.size() != r->valueBytes) return -EINVAL;
    uint32_t nsLevel = 0;
    if (mSpec.typedNoiseSuppression) {
        if (id != 0 || value.size() != 4) return -ENOTSUP;
        std::memcpy(&nsLevel, value.data(), 4);
        if (nsLevel > 3) return -EINVAL;
        if (nsLevel == mCommittedNsLevel) return 0; // Avoid allocating/resetting APM adaptation again.
    }
    uint32_t aecValue = 0;
    if (mSpec.typedAcousticEchoCanceler) {
        if ((id != 0 && id != 2) || value.size() != 4) return -ENOTSUP;
        std::memcpy(&aecValue, value.data(), 4);
        if (id == 2 && aecValue) return -ENOTSUP; // Modern AEC3 mobile=true is unsupported.
        if (id == 0 && aecValue > 500000) return -EINVAL; // Bounded adapter policy, not blob validation.
    }
    std::vector<uint32_t> storage((sizeof(effect_param_t) + 4 + value.size() + 3) / 4, 0);
    auto* p = reinterpret_cast<effect_param_t*>(storage.data());
    p->psize = 4; p->vsize = value.size();
    std::memcpy(p->data, &id, 4);
    std::memcpy(p->data + 4, value.data(), value.size());
    int error = statusCommand(EFFECT_CMD_SET_PARAM, p, sizeof(effect_param_t) + 4 + value.size());
    if (mSpec.typedAcousticEchoCanceler) {
        if (!error && id == 0) {
            std::vector<uint8_t> effective;
            error = getVendorLocked(0, &effective);
            if (!error) std::memcpy(&mCommittedAecDelayUs, effective.data(), 4);
        }
        if (error) {
            uint32_t rollback[5] = {0,4,4,id,id == 0 ? mCommittedAecDelayUs : 0};
            if (statusCommand(EFFECT_CMD_SET_PARAM, rollback, sizeof(rollback))) mState = State::Faulted;
        }
    }
    if (mSpec.typedNoiseSuppression) {
        if (!error) mCommittedNsLevel = nsLevel;
        else {
            uint32_t rollback[5] = {0, 4, 4, 0, mCommittedNsLevel};
            if (statusCommand(EFFECT_CMD_SET_PARAM, rollback, sizeof(rollback))) mState = State::Faulted;
        }
    }
    return error;
}
int NativeBackend::getVendor(uint32_t id, std::vector<uint8_t>* value) {
    std::lock_guard lock(mMutex);
    return getVendorLocked(id,value);
}
int NativeBackend::getVendorLocked(uint32_t id, std::vector<uint8_t>* value) {
    if (!value) return -EINVAL;
    if (mState == State::Closed || mState == State::Faulted) return -EBUSY;
    const auto* r = rule(id);
    if (!r) return -ENOTSUP;
    if (mSpec.typedNoiseSuppression) {
        if (id != 0) return -ENOTSUP;
        value->resize(4);
        std::memcpy(value->data(), &mCommittedNsLevel, 4);
        return 0;
    }
    uint32_t request[4] = {0, 4, r->valueBytes, id};
    const uint32_t bytes = sizeof(effect_param_t) + 4 + r->valueBytes;
    std::vector<uint32_t> reply((bytes + 3) / 4, 0);
    auto* p = reinterpret_cast<effect_param_t*>(reply.data());
    p->status = -EPROTO;
    uint32_t replyBytes = bytes;
    const int error = (*mHandle)->command(mHandle, EFFECT_CMD_GET_PARAM, sizeof(request), request,
                                           &replyBytes, p);
    if (error) return error;
    if (replyBytes != bytes || p->psize != 4 || p->vsize != r->valueBytes || reply[3] != id) return -EPROTO;
    if (p->status) return p->status;
    if (mSpec.typedAcousticEchoCanceler && ((id == 2 && reply[4] != 0) ||
        (id == 0 && (reply[4] > 500000 || reply[4] % 1000)))) return -EPROTO;
    value->assign(reinterpret_cast<uint8_t*>(p->data + 4),
                  reinterpret_cast<uint8_t*>(p->data + 4) + r->valueBytes);
    return 0;
}
ProcessResult NativeBackend::process(const float* in, float* out, size_t samples) {
    std::lock_guard lock(mMutex);
    if (mSpec.typedAcousticEchoCanceler) return {-ENOTSUP,0,0};
    return processLocked(in, out, samples);
}
ProcessResult NativeBackend::processPeriod(const float* in, float* out, size_t samples,
                                          const float* monoReference) {
    std::lock_guard lock(mMutex);
    return processPeriodLocked(in,out,samples,monoReference);
}
ProcessResult NativeBackend::tryProcessPeriod(const float* in, float* out, size_t samples,
                                             const float* monoReference, AecReferenceMode mode) noexcept {
    std::unique_lock lock(mMutex,std::try_to_lock);
    if (!lock.owns_lock()) return {-EAGAIN,0,0};
    return processPeriodLocked(in,out,samples,monoReference,mode);
}
ProcessResult NativeBackend::processPeriodLocked(const float* in, float* out, size_t samples,
                                                const float* monoReference, AecReferenceMode mode) {
    if (mState != State::Active && mState != State::Draining) return {-EBUSY, 0, 0};
    if (!in || !out || !samples || samples % mConfig.channels ||
        samples > static_cast<size_t>(mConfig.frames) * mConfig.channels) return {-EINVAL, 0, 0};
    const size_t quantum = mSpec.blockRateDivisor ?
        (mConfig.rate / mSpec.blockRateDivisor) * mConfig.channels : samples;
    if (!quantum || samples % quantum) return {-EINVAL, 0, 0};
    const bool noPlayback = mode == AecReferenceMode::NoPlayback;
    if (noPlayback && (!mSpec.typedAcousticEchoCanceler || monoReference)) return {-EINVAL,0,0};
    if (mSpec.typedAcousticEchoCanceler && !monoReference && !noPlayback) return {-ENODATA,0,0};
    ProcessResult result{0, 0, 0};
    for (size_t offset = 0; offset < samples; offset += quantum) {
        if (mSpec.typedAcousticEchoCanceler && !noPlayback) {
            if (const int error = reverseLocked(monoReference + offset, quantum, &result.backendEntered); error) {
                result.error = error; mState = State::Faulted; break;
            }
        }
        const auto block = processLocked(in + offset, out + offset, quantum);
        result.consumed += block.consumed;
        result.produced += block.produced;
        result.backendEntered = result.backendEntered || block.backendEntered;
        if (block.error) { result.error = block.error; break; }
        if (mState == State::Idle) break; // Successful native end-of-drain.
    }
    return result;
}
int NativeBackend::reverseLocked(const float* reference, size_t samples, bool* entered) {
    if (!reference || !(*mHandle)->process_reverse || mConfig.channels != 1 ||
        samples != mReverse16.size()) return -EINVAL;
    for (size_t i = 0; i < samples; ++i) {
        if (!std::isfinite(reference[i])) return -EINVAL;
        mReverse16[i] = static_cast<int16_t>(std::clamp(std::round(reference[i] * 32768.0f), -32768.0f,32767.0f));
    }
    audio_buffer_t in{}, out{};
    in.frameCount = out.frameCount = samples;
    in.s16 = mReverse16.data(); out.s16 = mReverseOutput16.data();
    *entered = true;
    const int error = (*mHandle)->process_reverse(mHandle, &in, &out);
    if (error) return error; // ENODATA is not success for an independent AEC session.
    return in.frameCount == samples && out.frameCount == samples &&
           in.s16 == mReverse16.data() && out.s16 == mReverseOutput16.data() ? 0 : -EPROTO;
}
ProcessResult NativeBackend::processLocked(const float* in, float* out, size_t samples) {
    if (mState != State::Active && mState != State::Draining) return {-EBUSY, 0, 0};
    if (!in || !out || !samples || samples % mConfig.channels ||
        samples > static_cast<size_t>(mConfig.frames) * mConfig.channels) return {-EINVAL, 0, 0};
    const size_t frames = samples / mConfig.channels;
    if (mSpec.blockRateDivisor && frames != mConfig.rate / mSpec.blockRateDivisor)
        return {-EINVAL, 0, 0};
    if (mState == State::Draining && frames > mDrainFrames) return {-EINVAL, 0, 0};
    for (size_t i = 0; i < samples; ++i) if (!std::isfinite(in[i])) return {-EINVAL, 0, 0};
    audio_buffer_t input{}, output{};
    input.frameCount = output.frameCount = frames;
    if (mSpec.pcmFormat == AUDIO_FORMAT_PCM_16_BIT) {
        for (size_t i = 0; i < samples; ++i)
            mInput16[i] = static_cast<int16_t>(std::clamp(std::round(in[i] * 32768.0f), -32768.0f, 32767.0f));
        std::fill_n(mOutput16.data(), samples, 0);
        input.s16 = mInput16.data(); output.s16 = mOutput16.data();
    } else {
        std::copy_n(in, samples, mInputFloat.data());
        std::fill_n(mOutputFloat.data(), samples, 0.0f);
        input.f32 = mInputFloat.data(); output.f32 = mOutputFloat.data();
    }
    void* inputPointer = input.raw;
    void* outputPointer = output.raw;
    const int error = (*mHandle)->process(mHandle, &input, &output);
    if (error == -ENODATA && mState == State::Draining) {
        mState = State::Idle; mDrainFrames = 0;
        return {0, samples, 0, true};
    }
    if (error || input.raw != inputPointer || output.raw != outputPointer ||
        input.frameCount != frames || output.frameCount != frames) {
        mState = State::Faulted;
        return {error ? error : -EPROTO, 0, 0, true};
    }
    if (mSpec.pcmFormat == AUDIO_FORMAT_PCM_16_BIT) {
        for (size_t i = 0; i < samples; ++i) out[i] = mOutput16[i] / 32768.0f;
    } else {
        for (size_t i = 0; i < samples; ++i) if (!std::isfinite(mOutputFloat[i])) {
            mState = State::Faulted; return {-EPROTO, 0, 0, true};
        }
        std::copy_n(mOutputFloat.data(), samples, out);
    }
    if (mState == State::Draining) {
        mDrainFrames -= frames;
        if (!mDrainFrames) { mState = State::Faulted; return {-ETIMEDOUT, samples, 0, true}; }
    }
    return {0, samples, samples, true};
}
NativeBackend::State NativeBackend::state() const { std::lock_guard lock(mMutex); return mState; }
NativeConfig NativeBackend::config() const { std::lock_guard lock(mMutex); return mConfig; }
size_t NativeBackend::drainRemainingSamples() const {
    std::lock_guard lock(mMutex); return mDrainFrames * mConfig.channels;
}
} // namespace pbem00::audio::effects
