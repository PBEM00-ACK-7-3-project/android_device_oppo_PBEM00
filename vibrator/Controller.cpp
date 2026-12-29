// SPDX-License-Identifier: Apache-2.0
#include "Controller.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <utility>

namespace pbem00::vibrator {

int32_t Plan::durationMs() const {
    int32_t duration = 0;
    for (size_t i = 0; i < size; ++i) duration += steps[i].durationMs;
    return duration;
}

bool validAmplitude(float amplitude) {
    return std::isfinite(amplitude) && amplitude > 0 && amplitude <= 1;
}

uint16_t replayChunkMs(int64_t remainingMs, uint16_t limitMs) {
    if (remainingMs <= 0 || limitMs == 0) return 0;
    return static_cast<uint16_t>(std::min<int64_t>(remainingMs, limitMs));
}

int makeOnPlan(int32_t durationMs, Plan* plan) {
    if (durationMs <= 0) return EINVAL;
    *plan = {};
    plan->steps[0] = {durationMs, 1};
    plan->size = 1;
    plan->amplitudeControlled = true;
    return 0;
}

int makeEffectPlan(Effect effect, Strength strength, Plan* plan) {
    float scale;
    switch (strength) {
        case Strength::Light: scale = 0.6f; break;
        case Strength::Medium: scale = 0.8f; break;
        case Strength::Strong: scale = 1; break;
        default: return EOPNOTSUPP;  // AIDL/VTS: unsupported strength enum.
    }
    *plan = {};
    plan->size = 1;
    // ERM approximations, not hardware primitives or calibrated waveforms.
    // Only predefined effects have a >=35ms pulse; on(1) stays 1ms.
    switch (effect) {
        case Effect::Click: plan->steps[0] = {45, 0.8f * scale}; break;
        case Effect::Tick: plan->steps[0] = {35, 0.65f * scale}; break;
        case Effect::HeavyClick: plan->steps[0] = {65, scale}; break;
        case Effect::Thud: plan->steps[0] = {90, scale}; break;
        case Effect::Pop: plan->steps[0] = {35, 0.9f * scale}; break;
        case Effect::DoubleClick:
            plan->steps = {{{45, 0.8f * scale}, {70, 0}, {45, 0.8f * scale}}};
            plan->size = 3;
            break;
        default: return EOPNOTSUPP;
    }
    return 0;
}

Controller::Controller(std::unique_ptr<Backend> backend, ErrorCallback errorCallback,
                       uint16_t replayLimitMs)
    : backend_(std::move(backend)), errorCallback_(std::move(errorCallback)),
      replayLimitMs_(replayLimitMs == 0 ? kMaxReplayMs : replayLimitMs),
      worker_(&Controller::run, this) {}

Controller::~Controller() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    worker_.join();
}

int Controller::on(int32_t durationMs, Callback callback) {
    Command command(Operation::Start);
    int error = makeOnPlan(durationMs, &command.plan);
    if (error != 0) return error;
    command.callback = std::move(callback);
    return submit(command);
}

int Controller::perform(Effect effect, Strength strength, Callback callback, int32_t* durationMs) {
    *durationMs = 0;
    Command command(Operation::Start);
    int error = makeEffectPlan(effect, strength, &command.plan);
    if (error != 0) return error;
    const int32_t duration = command.plan.durationMs();
    command.callback = std::move(callback);
    error = submit(command);
    if (error == 0) *durationMs = duration;
    return error;
}

int Controller::off() {
    Command command(Operation::Stop);
    return submit(command);
}

int Controller::setAmplitude(float amplitude) {
    if (!validAmplitude(amplitude)) return EINVAL;
    Command command(Operation::Amplitude);
    command.amplitude = amplitude;
    return submit(command);
}

int Controller::submit(Command& command) {
    std::unique_lock lock(mutex_);
    if (stopping_) return ECANCELED;
    // Supports short, reentrant host callbacks without a self-wait deadlock.
    if (std::this_thread::get_id() == worker_.get_id()) {
        lock.unlock();
        execute(command);
        return command.error;
    }
    commands_.push_back(&command);
    changed_.notify_one();
    command.completed.wait(lock, [&command] { return command.done; });
    return command.error;
}

void Controller::finish(Command& command, int error) {
    std::lock_guard lock(mutex_);
    command.error = error;
    command.done = true;
    command.completed.notify_one();
}

int Controller::cancel(Callback* callback) {
    active_ = false;
    *callback = std::exchange(callback_, {});
    return backend_ ? backend_->stop() : ENODEV;
}

void Controller::execute(Command& command) {
    int error = 0;
    Callback completed;
    switch (command.operation) {
        case Operation::Start:
            error = cancel(&completed);
            if (error == 0) {
                plan_ = command.plan;
                step_ = 0;
                error = beginStep();
                if (error == 0) {
                    active_ = true;
                    callback_ = std::move(command.callback);
                } else {
                    // Rejected starts do not acquire a completion callback.
                    const int stopError = backend_->stop();
                    if (stopError != 0) reportError(stopError);
                }
            }
            break;
        case Operation::Stop:
            error = cancel(&completed);
            onAmplitude_ = 1;
            break;
        case Operation::Amplitude:
            // setAmplitude must not change a predefined perform() effect.
            // Its cached value still applies to the next ordinary on().
            if (!active_ || plan_.amplitudeControlled) {
                error = backend_ ? backend_->setGain(command.amplitude) : ENODEV;
            }
            if (error == 0) {
                onAmplitude_ = command.amplitude;
            } else if (active_) {
                const int stopError = cancel(&completed);
                if (stopError != 0) reportError(stopError);
            }
            break;
    }
    // State is committed before notification. No mutex is held while invoking
    // client code, and a canceled request cannot retain a deadline callback.
    if (completed) completed();
    finish(command, error);
}

int Controller::beginStep() {
    stepEnd_ = Clock::now() + std::chrono::milliseconds(plan_.steps[step_].durationMs);
    return beginChunk();
}

int Controller::beginChunk() {
    const auto now = Clock::now();
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(stepEnd_ - now).count();
    const uint16_t chunk = replayChunkMs(remaining, replayLimitMs_);
    if (chunk == 0) {
        deadline_ = now;
        return 0;
    }
    const Step& step = plan_.steps[step_];
    const int error = step.amplitude == 0 ? backend_->stop()
                                        : backend_->play(chunk, plan_.amplitudeControlled
                                                                       ? onAmplitude_
                                                                       : step.amplitude);
    // Include backend upload latency in the requested pulse, but never shorten
    // its completion deadline. Gain-only changes never touch either timestamp.
    deadline_ = std::min(stepEnd_, now + std::chrono::milliseconds(chunk));
    return error;
}

void Controller::reportError(int error) {
    if (errorCallback_) errorCallback_(error);
}

void Controller::advance() {
    int error = 0;
    if (Clock::now() < stepEnd_) {
        error = beginChunk();
        if (error == 0) return;
    } else if (++step_ < plan_.size) {
        error = beginStep();
        if (error == 0) return;
    }
    Callback completed;
    const int stopError = cancel(&completed);
    if (error != 0) reportError(error);
    if (stopError != 0) reportError(stopError);
    // AIDL only has onComplete, not an asynchronous error callback. A failed
    // continuation is canceled here; the errno is logged, never fake success.
    if (completed) completed();
}

void Controller::run() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (!commands_.empty()) {
            Command* command = commands_.front();
            commands_.pop_front();
            lock.unlock();
            execute(*command);
            lock.lock();
        } else if (!active_) {
            changed_.wait(lock, [this] { return stopping_ || !commands_.empty(); });
        } else if (!changed_.wait_until(lock, deadline_, [this] {
                       return stopping_ || !commands_.empty();
                   })) {
            lock.unlock();
            advance();
            lock.lock();
        }
    }
    std::deque<Command*> abandoned;
    abandoned.swap(commands_);
    lock.unlock();
    Callback completed;
    const int error = cancel(&completed);
    if (error != 0) reportError(error);
    if (completed) completed();
    for (Command* command : abandoned) finish(*command, ECANCELED);
}

}  // namespace pbem00::vibrator
