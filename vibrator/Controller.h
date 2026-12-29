// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace pbem00::vibrator {

// All backend operations return zero or a positive errno. Only the worker uses
// the backend, including during cancellation and destruction.
class Backend {
  public:
    virtual ~Backend() = default;
    virtual int play(uint16_t durationMs, float amplitude) = 0;
    virtual int stop() = 0;
    virtual int setGain(float amplitude) = 0;
};

enum class Effect { Click, Tick, HeavyClick, DoubleClick, Thud, Pop };
enum class Strength { Light, Medium, Strong };

struct Step {
    int32_t durationMs = 0;
    float amplitude = 0;  // Zero denotes a silent gap, never a gain request.
};

struct Plan {
    std::array<Step, 3> steps{};
    size_t size = 0;
    bool amplitudeControlled = false;
    int32_t durationMs() const;
};

constexpr uint16_t kMaxReplayMs = 65535;
bool validAmplitude(float amplitude);
uint16_t replayChunkMs(int64_t remainingMs, uint16_t limitMs = kMaxReplayMs);
int makeOnPlan(int32_t durationMs, Plan* plan);
int makeEffectPlan(Effect effect, Strength strength, Plan* plan);

// One persistent, event-driven thread owns playback. Commands are synchronous
// so ioctl failures reach the caller; callbacks run on that thread WITHOUT any
// queue/hardware lock. A callback must be short (AIDL onComplete is oneway).
class Controller {
  public:
    using Callback = std::function<void()>;
    using ErrorCallback = std::function<void(int)>;

    // A smaller replay limit is useful for testing rollover without a 65s wait.
    explicit Controller(std::unique_ptr<Backend> backend, ErrorCallback errorCallback = {},
                        uint16_t replayLimitMs = kMaxReplayMs);
    ~Controller();
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    int on(int32_t durationMs, Callback callback = {});
    int perform(Effect effect, Strength strength, Callback callback, int32_t* durationMs);
    int off();
    int setAmplitude(float amplitude);

  private:
    using Clock = std::chrono::steady_clock;
    enum class Operation { Start, Stop, Amplitude };
    struct Command {
        explicit Command(Operation operation) : operation(operation) {}
        Operation operation;
        Plan plan;
        Callback callback;
        float amplitude = 1;
        int error = 0;
        bool done = false;
        std::condition_variable completed;
    };

    int submit(Command& command);
    void finish(Command& command, int error);
    void execute(Command& command);
    void run();
    int beginStep();
    int beginChunk();
    void advance();
    int cancel(Callback* callback);
    void reportError(int error);

    std::unique_ptr<Backend> backend_;
    const ErrorCallback errorCallback_;
    const uint16_t replayLimitMs_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Command*> commands_;
    bool stopping_ = false;

    // Playback state below is exclusively worker-owned, not shared with callers.
    bool active_ = false;
    float onAmplitude_ = 1;
    Plan plan_;
    size_t step_ = 0;
    Clock::time_point stepEnd_{};
    Clock::time_point deadline_{};
    Callback callback_;
    std::thread worker_;
};

}  // namespace pbem00::vibrator
