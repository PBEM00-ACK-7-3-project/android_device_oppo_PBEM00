// SPDX-License-Identifier: Apache-2.0
#include "GadgetController.h"
#include "FfsMonitor.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace pbem00::usb {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct GadgetController::Impl {
    struct PendingSet {
        int64_t functions;
        int64_t transaction;
        Clock::time_point deadline;
        FunctionCallback callback;
    };
    struct PendingReset {
        int64_t transaction;
        Clock::time_point deadline;
        ResetCallback callback;
    };

    ConfigFs config;
    FfsMonitor monitor;
    Logger logger;
    int wakeFd;
    bool initialized;
    std::mutex queueMutex;
    std::deque<std::function<void()>> queue;
    bool stopping = false;
    std::thread worker;
    Composition current;
    bool configured = false;
    bool applied = false;
    bool ready = false;
    bool bindFailed = false;
    Clock::time_point bindAfter = Clock::time_point::min();
    std::optional<PendingSet> pendingSet;
    std::optional<PendingReset> pendingReset;

    Impl(std::shared_ptr<FileOps> files, Paths paths, Logger log)
        : config(std::move(files), std::move(paths)), logger(std::move(log)),
          wakeFd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
          initialized(wakeFd >= 0 && monitor.fd() >= 0) {
        if (initialized) worker = std::thread([this] { run(); });
    }

    ~Impl() {
        if (worker.joinable()) {
            {
                std::lock_guard lock(queueMutex);
                stopping = true;
            }
            wake();
            worker.join();
        }
        if (wakeFd >= 0) ::close(wakeFd);
    }

    void log(const std::string& message) { if (logger) logger(message); }

    void wake() const {
        const uint64_t value = 1;
        ssize_t rc;
        do { rc = ::write(wakeFd, &value, sizeof(value)); } while (rc < 0 && errno == EINTR);
        // EAGAIN means a wakeup is already pending. No endpoint polling fallback.
    }

    void post(std::function<void()> command) {
        {
            std::lock_guard lock(queueMutex);
            queue.push_back(std::move(command));
        }
        wake();
    }

    void finishSet(Result result) {
        if (!pendingSet) return;
        auto pending = std::move(*pendingSet);
        pendingSet.reset();
        if (pending.callback) pending.callback(pending.functions, result, pending.transaction);
    }

    void finishReset(Result result) {
        if (!pendingReset) return;
        auto pending = std::move(*pendingReset);
        pendingReset.reset();
        if (pending.callback) pending.callback(result, pending.transaction);
    }

    bool pullDown() {
        bool wasBound = false;
        if (!config.unbind(&wasBound)) {
            log("UDC unbind failed: " + config.error());
            return false;
        }
        if (wasBound) bindAfter = Clock::now() + 40ms;
        return true;
    }

    void beginSet(int64_t functions, int64_t timeoutMs, int64_t transaction,
                  Clock::time_point arrival, FunctionCallback callback) {
        Composition next;
        // Reject invalid requests without disturbing a working/in-flight mode.
        if (!selectComposition(functions, &next) || timeoutMs < 0) {
            if (callback) callback(functions, timeoutMs < 0 ? Result::Error : Result::Unsupported,
                                   transaction);
            return;
        }
        finishSet(Result::Error);  // A superseded transaction can never finish later.
        finishReset(Result::Error);
        pendingSet = PendingSet{functions, transaction,
                arrival + std::chrono::milliseconds(std::min<int64_t>(timeoutMs, 60000)),
                std::move(callback)};
        current = std::move(next);
        configured = applied = ready = bindFailed = false;
        const bool monitorReset = monitor.configure(config.paths(), Composition{});
        if (!pullDown()) { finishSet(Result::Error); return; }
        if (!monitorReset) {
            log("FFS monitor reset failed: " + monitor.error());
            finishSet(Result::Error);
            return;
        }
        if (!config.clearLinks()) {
            log("ConfigFS teardown failed: " + config.error());
            finishSet(Result::Error);
            return;
        }
        if (functions == function::kNone) {
            // NONE is a successfully applied *unbound* gadget, not an ADB fallback.
            configured = applied = true;
            finishSet(Result::Success);
            return;
        }
        if (!config.prepare(current)) {
            log("ConfigFS prepare failed (check function instances/permissions): " + config.error());
            config.clearLinks();  // Best effort rollback while still unbound.
            finishSet(Result::Error);
            return;
        }
        if (!monitor.configure(config.paths(), current)) {
            log("FFS monitor setup failed: " + monitor.error());
            config.clearLinks();
            finishSet(Result::Error);
            return;
        }
        configured = true;
        // Watches precede this first readiness check, closing the create/check race.
        // timeout=0 means one immediate attempt, never a sleep or unbounded wait.
        if (timeoutMs > 0 && Clock::now() >= pendingSet->deadline) finishSet(Result::Error);
        reconcile(false);
    }

    void beginReset(int64_t transaction, ResetCallback callback) {
        finishReset(Result::Error);
        if (!configured) {
            if (callback) callback(Result::Error, transaction);
            return;
        }
        pendingReset = PendingReset{transaction, Clock::now() + 5s, std::move(callback)};
        applied = false;
        if (!pullDown()) {
            bindFailed = true;
            finishSet(Result::Error);
            finishReset(Result::Error);
            return;
        }
        if (current.functions == function::kNone) {
            applied = true;
            finishReset(Result::Success);
            return;
        }
        // Re-enumerate the *same* descriptors/links, including any ADB combination.
        bindAfter = Clock::now() + 40ms;
        bindFailed = false;
        reconcile(false);
    }

    void reconcile(bool lost) {
        if (!configured || current.functions == function::kNone) return;
        ready = config.endpointsReady(current);
        if (lost || !ready) {
            const bool wasApplied = applied;
            applied = false;
            if (!pullDown()) {
                bindFailed = true;
                finishSet(Result::Error);
                finishReset(Result::Error);
                return;
            }
            // f_fs can have already unregistered the gadget on last close.
            // Preserve a host-visible disconnect interval even if UDC is empty.
            if (lost || wasApplied) bindAfter = std::max(bindAfter, Clock::now() + 40ms);
            if (!ready) return;
        }
        if (applied && config.isBound()) return;
        applied = false;
        if (bindFailed || Clock::now() < bindAfter) return;
        // Check again immediately before and after binding; racing descriptor
        // removal must not result in a SUCCESS/FUNCTIONS_APPLIED report.
        if (!config.endpointsReady(current)) { ready = false; return; }
        if (!config.bind()) {
            log("UDC bind failed: " + config.error());
            bindFailed = true;
            pullDown();
            finishSet(Result::Error);
            finishReset(Result::Error);
            // Retry only on a relevant FFS event or a new set/reset, not a timer loop.
            return;
        }
        if (!config.endpointsReady(current)) {
            ready = false;
            if (!pullDown()) {
                bindFailed = true;
                finishSet(Result::Error);
                finishReset(Result::Error);
            }
            return;
        }
        applied = true;
        finishSet(Result::Success);
        finishReset(Result::Success);
    }

    Snapshot snapshot() {
        const bool actual = applied && configured &&
                (current.functions == function::kNone ? config.isUnbound() :
                 config.isBound() && config.endpointsReady(current));
        if (!actual) applied = false;
        return {current.functions, actual};
    }

    void expire() {
        const auto now = Clock::now();
        if (pendingSet && now >= pendingSet->deadline) finishSet(Result::Error);
        if (pendingReset && now >= pendingReset->deadline) finishReset(Result::Error);
        // Expiry ends a callback, not the current mode's event-driven recovery.
    }

    int waitTimeout() const {
        auto next = Clock::time_point::max();
        if (pendingSet) next = std::min(next, pendingSet->deadline);
        if (pendingReset) next = std::min(next, pendingReset->deadline);
        if (configured && !applied && ready && !bindFailed) next = std::min(next, bindAfter);
        if (next == Clock::time_point::max()) return -1;
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count();
        return static_cast<int>(std::clamp<int64_t>(ms, 0, 60000));
    }

    void monitorError() {
        log("FFS monitor failed: " + monitor.error());
        configured = applied = ready = false;
        pullDown();
        finishSet(Result::Error);
        finishReset(Result::Error);
        monitor.configure(config.paths(), Composition{});
    }

    void run() {
        while (true) {
            std::deque<std::function<void()>> commands;
            {
                std::lock_guard lock(queueMutex);
                if (stopping) break;
                commands.swap(queue);
            }
            expire();
            for (auto& command : commands) command();
            expire();
            if (configured && !applied && ready && !bindFailed && Clock::now() >= bindAfter) {
                reconcile(false);
            }
            pollfd fds[] = {{wakeFd, POLLIN, 0}, {monitor.fd(), POLLIN, 0}};
            const int rc = ::poll(fds, 2, waitTimeout());
            if (rc < 0) {
                if (errno == EINTR) continue;
                log(std::string("poll failed: ") + std::strerror(errno));
                break;
            }
            if ((fds[0].revents & POLLIN) != 0) {
                uint64_t value;
                while (::read(wakeFd, &value, sizeof(value)) < 0 && errno == EINTR) {}
            }
            if ((fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                monitorError();
            } else if ((fds[1].revents & POLLIN) != 0) {
                const auto events = monitor.consume();
                expire();
                if (events.failed) {
                    monitorError();
                } else if (events.changed && configured) {
                    bindFailed = false;
                    reconcile(events.lost);
                }
            }
        }
        finishSet(Result::Error);
        finishReset(Result::Error);
    }
};

GadgetController::GadgetController(std::shared_ptr<FileOps> files, Paths paths, Logger logger)
    : impl_(std::make_unique<Impl>(std::move(files), std::move(paths), std::move(logger))) {}
GadgetController::~GadgetController() = default;
bool GadgetController::valid() const { return impl_->initialized; }

void GadgetController::setFunctions(int64_t functions, int64_t timeoutMs, int64_t transaction,
                                   FunctionCallback callback) {
    if (!valid()) { if (callback) callback(functions, Result::Error, transaction); return; }
    const auto arrival = Clock::now();
    impl_->post([p = impl_.get(), functions, timeoutMs, transaction, arrival,
                 callback = std::move(callback)]() mutable {
        p->beginSet(functions, timeoutMs, transaction, arrival, std::move(callback));
    });
}

void GadgetController::getFunctions(int64_t transaction, QueryCallback callback) {
    if (!valid()) { if (callback) callback({}, transaction); return; }
    impl_->post([p = impl_.get(), transaction, callback = std::move(callback)] {
        if (callback) callback(p->snapshot(), transaction);
    });
}

void GadgetController::getSpeed(int64_t transaction, SpeedCallback callback) {
    if (!valid()) { if (callback) callback(Speed::Unknown, transaction); return; }
    impl_->post([p = impl_.get(), transaction, callback = std::move(callback)] {
        const auto speed = p->snapshot().applied ? p->config.speed() : Speed::Unknown;
        if (callback) callback(speed, transaction);
    });
}

void GadgetController::reset(int64_t transaction, ResetCallback callback) {
    if (!valid()) { if (callback) callback(Result::Error, transaction); return; }
    impl_->post([p = impl_.get(), transaction, callback = std::move(callback)]() mutable {
        p->beginReset(transaction, std::move(callback));
    });
}

}  // namespace pbem00::usb
