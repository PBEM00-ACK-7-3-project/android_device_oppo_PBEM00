// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <hardware/audio_effect.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pbem00::audio::effects {

// All fields must come from source or static analysis of the exact shipped plugin.
// No probing of arbitrary UUIDs, guessed PCM support, or pointer-bearing parameters.
struct ParameterRule {
    uint32_t id;
    uint32_t valueBytes;
    bool writable;
};
struct PluginSpec {
    const char* path;
    effect_descriptor_t descriptor;
    uint32_t pcmFormat;
    std::vector<uint32_t> sampleRates;
    std::vector<uint32_t> channelMasks;
    std::vector<ParameterRule> parameters;
    uint32_t maxFrames;
    uint32_t drainFrames; // 0 means source-verified immediate disable; not an unknown tail.
    bool requiresStreamControl;
    // Source-verified fixed native block: e.g. 100 => exactly rate/100 frames.
    uint32_t blockRateDivisor = 0;
    bool isolateEightGlobalSessions = false;
    bool typedNoiseSuppression = false;
    const char* elfSha256 = nullptr; // Mandatory for production dlopen; tests inject source fake ABI.
    bool typedAcousticEchoCanceler = false;
};

bool sameUuid(const effect_uuid_t&, const effect_uuid_t&);
bool sameDescriptor(const effect_descriptor_t&, const effect_descriptor_t&);
int validateSpec(const PluginSpec&);
// Reads an already-open regular file with bounded stack buffers; no execution.
int verifyNativeElfSha256(int fd, const char* expected);

class NativeLibrary final {
  public:
    static int load(const PluginSpec&, std::shared_ptr<NativeLibrary>*);
    ~NativeLibrary();
    const audio_effect_library_t* api() const { return mApi; }
    void pin() { mPinned = true; } // A failed release has ambiguous ownership: never dlclose it.
  private:
    NativeLibrary(void* dl, const audio_effect_library_t* api) : mDl(dl), mApi(api) {}
    void* mDl;
    const audio_effect_library_t* mApi;
    std::atomic<bool> mPinned{false};
};

struct NativeConfig {
    int32_t session;
    int32_t ioHandle;
    uint32_t rate;
    uint32_t channelMask;
    uint32_t channels;
    uint32_t frames;
    bool operator==(const NativeConfig&) const = default;
};
struct ProcessResult {
    int error;
    size_t consumed; // samples, not frames
    size_t produced;
    // Set immediately before a native callback, even if it then fails with
    // zero consumed/produced. Preflight and a failed try-lock leave this false.
    bool backendEntered = false;
};

class NativeBackend final {
  public:
    // NoPlayback is admitted only by the device-owned provider's validated idle
    // snapshot, never inferred from missing reference bytes or a null pointer.
    enum class AecReferenceMode { Required, NoPlayback };
    enum class State { Closed, Idle, Active, Draining, Faulted };
    NativeBackend(PluginSpec, std::shared_ptr<NativeLibrary>);
    ~NativeBackend();
    NativeBackend(const NativeBackend&) = delete;
    NativeBackend& operator=(const NativeBackend&) = delete;
    int open(const NativeConfig&);
    int configure(const NativeConfig&); // Idle only; preserves session/io identity.
    int start();
    int stop();
    int reset();
    int close(); // release called exactly once, including failed release.
    int indication(uint32_t command, uint32_t value);
    int volume(float left, float right);
    int offload(bool);
    int setVendor(uint32_t id, const std::vector<uint8_t>& value);
    int getVendor(uint32_t id, std::vector<uint8_t>* value);
    ProcessResult process(const float* in, float* out, size_t samples);
    ProcessResult processPeriod(const float* in, float* out, size_t samples,
                                const float* monoReference = nullptr);
    ProcessResult tryProcessPeriod(const float* in, float* out, size_t samples,
                                   const float* monoReference = nullptr,
                                   AecReferenceMode = AecReferenceMode::Required) noexcept;
    State state() const;
    NativeConfig config() const;
    size_t drainRemainingSamples() const;
  private:
    ProcessResult processPeriodLocked(const float*, float*, size_t, const float*,
                                     AecReferenceMode = AecReferenceMode::Required);
    int reverseLocked(const float*, size_t, bool* entered);
    ProcessResult processLocked(const float*, float*, size_t);
    int openLocked(const NativeConfig&);
    int validateConfig(const NativeConfig&) const;
    effect_config_t makeConfig(const NativeConfig&) const;
    int configureReverse(const NativeConfig&);
    int statusCommand(uint32_t, void* = nullptr, uint32_t = 0);
    int noReplyCommand(uint32_t, void* = nullptr, uint32_t = 0);
    int release();
    int getVendorLocked(uint32_t, std::vector<uint8_t>*);
    const ParameterRule* rule(uint32_t) const;
    PluginSpec mSpec;
    std::shared_ptr<NativeLibrary> mLibrary;
    mutable std::mutex mMutex;
    effect_handle_t mHandle = nullptr;
    State mState = State::Closed;
    NativeConfig mConfig{};
    std::vector<int16_t> mInput16, mOutput16;
    std::vector<float> mInputFloat, mOutputFloat;
    size_t mDrainFrames = 0;
    int mSessionSlot = -1;
    uint32_t mCommittedNsLevel = 1;
    uint32_t mCommittedAecDelayUs = 0;
    std::vector<int16_t> mReverse16, mReverseOutput16;
};

// Only explicit audited modern algorithm profiles belong here; no arbitrary plugins.
const std::vector<PluginSpec>& nativePluginManifest();
} // namespace pbem00::audio::effects
