/*
 * Copyright 2022 The Android Open Source Project
 * Copyright 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 * Linux MGMT/USER-channel mechanism adapted from hardware/interfaces/bluetooth/
 * aidl/default/net_bluetooth_mgmt.cpp. No UART or vendor power-device fallback.
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace aidl::android::hardware::bluetooth::kernel {

// One complete HCI packet, excluding its H4 type. Never synthesizes packets.
bool validPacket(uint8_t type, const uint8_t* data, size_t size);

class HciTransport {
  public:
    virtual ~HciTransport() = default;
    virtual int open() = 0;
    virtual int receive(std::vector<uint8_t>* packet) = 0;
    virtual int send(uint8_t type, const std::vector<uint8_t>& packet) = 0;
    virtual void cancel() = 0;
    virtual bool cancelled() const = 0;
    virtual void close() = 0;
};

class KernelHciTransport final : public HciTransport {
  public:
    KernelHciTransport();
    ~KernelHciTransport() override;
    KernelHciTransport(const KernelHciTransport&) = delete;
    KernelHciTransport& operator=(const KernelHciTransport&) = delete;
    int open() override;
    int receive(std::vector<uint8_t>* packet) override;
    int send(uint8_t type, const std::vector<uint8_t>& packet) override;
    void cancel() override;
    bool cancelled() const override { return cancelled_.load(); }
    // Worker alone closes descriptors; send and teardown serialize on ioMutex_.
    void close() override;

  private:
    friend struct TransportTestPeer;
    int wait(int fd, short events, int timeoutMs);
    int findRfkill();
    int setRfkill(bool blocked);
    int mgmtCommand(uint16_t opcode, uint16_t index, const std::vector<uint8_t>& payload,
                    std::vector<uint8_t>* response, int timeoutMs);
    std::atomic<bool> cancelled_{false};
    int cancelFd_ = -1;
    int hciFd_ = -1;
    int mgmtFd_ = -1;
    int rfkillFd_ = -1;
    uint32_t rfkillIndex_ = 0;
    bool unblocked_ = false;
    std::mutex ioMutex_;
    std::array<uint8_t, 1 + 4 + 65535> receiveBuffer_;
};
}  // namespace aidl::android::hardware::bluetooth::kernel
