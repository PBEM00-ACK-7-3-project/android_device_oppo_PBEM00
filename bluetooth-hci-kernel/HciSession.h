/* Copyright 2026 The LineageOS Project; SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "KernelHciTransport.h"
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace aidl::android::hardware::bluetooth::kernel {
// Binder-independent session core, also exercised by host fake-transport tests.
class HciSession {
  public:
    using Initialized = std::function<bool(int)>;
    using Received = std::function<bool(const std::vector<uint8_t>&)>;
    HciSession();
    ~HciSession();
    int initialize(std::shared_ptr<HciTransport> transport, Initialized initialized, Received received);
    int send(uint8_t type, const std::vector<uint8_t>& packet);
    // Request cancellation, never wait on a synchronous client callback. The
    // owned worker joins only at destruction and reaps every session itself.
    void close();
    bool waitIdle(int timeoutMs);
  private:
    struct Session {
        std::shared_ptr<HciTransport> transport;
        Initialized initialized;
        Received received;
        bool ready = false;
    };
    void run();
    std::mutex mutex_;
    std::condition_variable changed_;
    std::shared_ptr<Session> active_;
    // At most one reopen queued behind a cancelled generation; no callback
    // waits for the worker that is synchronously calling that same client.
    std::shared_ptr<Session> pending_;
    bool stopping_ = false;
    std::thread worker_;
};
}  // namespace aidl::android::hardware::bluetooth::kernel
