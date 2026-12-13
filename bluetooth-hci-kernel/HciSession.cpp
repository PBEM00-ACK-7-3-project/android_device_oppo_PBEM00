/* Copyright 2026 The LineageOS Project; SPDX-License-Identifier: Apache-2.0 */
#include "HciSession.h"
#include <cerrno>
#include <chrono>

namespace aidl::android::hardware::bluetooth::kernel {
HciSession::HciSession() : worker_(&HciSession::run, this) {}
HciSession::~HciSession() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        if (active_) active_->transport->cancel();
        if (pending_) pending_->transport->cancel();
    }
    changed_.notify_all();
    worker_.join();
}
int HciSession::initialize(std::shared_ptr<HciTransport> transport, Initialized initialized, Received received) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || pending_ || (active_ && !active_->transport->cancelled())) return -EALREADY;
    auto session = std::make_shared<Session>(Session{std::move(transport), std::move(initialized), std::move(received)});
    if (active_) pending_ = std::move(session);
    else active_ = std::move(session);
    changed_.notify_all();
    return 0;
}
void HciSession::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_) active_->transport->cancel();
    if (pending_) pending_->transport->cancel();
}
bool HciSession::waitIdle(int timeoutMs) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return !active_; });
}
int HciSession::send(uint8_t type, const std::vector<uint8_t>& packet) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || !active_->ready) return -ENOTCONN;
        session = active_;
    }
    int rc = session->transport->send(type, packet);
    if (rc && rc != -EINVAL) session->transport->cancel();
    return rc;
}
void HciSession::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return stopping_ || active_; });
        if (stopping_ && !active_) return;
        auto session = active_;
        lock.unlock();
        int rc = session->transport->cancelled() ? -ECANCELED : session->transport->open();
        lock.lock();
        session->ready = !rc && !session->transport->cancelled();
        bool ready = session->ready;
        lock.unlock();
        if (!session->transport->cancelled()) {
            // No lifecycle lock spans a Binder callback, including init failure.
            if (!session->initialized(rc)) session->transport->cancel();
        }
        if (ready && !session->transport->cancelled()) {
            std::vector<uint8_t> packet;
            while (!session->transport->cancelled()) {
                rc = session->transport->receive(&packet);
                if (rc || session->transport->cancelled()) break;
                if (!session->received(packet)) break;
            }
        }
        session->transport->cancel();
        // A write in flight finishes/cancels before descriptors are released.
        session->transport->close();
        lock.lock();
        active_ = std::move(pending_);
        lock.unlock();
        // Release callbacks/death link outside mutex, before waking a new init.
        session.reset();
        lock.lock();
        changed_.notify_all();
    }
}
}  // namespace aidl::android::hardware::bluetooth::kernel
