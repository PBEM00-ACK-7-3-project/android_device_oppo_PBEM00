/*
 * Copyright 2022 The Android Open Source Project
 * Copyright 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "KernelHciTransport.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/rfkill.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <string>

namespace aidl::android::hardware::bluetooth::kernel {
namespace {
using Clock = std::chrono::steady_clock;
struct HciAddress {
    sa_family_t family;
    uint16_t device;
    uint16_t channel;
};
constexpr uint16_t kNone = 0xffff;
constexpr uint16_t kReadIndexList = 0x0003;
constexpr uint16_t kSetPowered = 0x0005;
uint16_t le16(const uint8_t* p) { return p[0] | (uint16_t(p[1]) << 8); }
void append16(std::vector<uint8_t>* p, uint16_t v) {
    p->push_back(v & 0xff);
    p->push_back(v >> 8);
}
int remaining(Clock::time_point deadline) {
    return std::max(0, int(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count()));
}
std::string resolved(const std::string& path) {
    char buf[PATH_MAX];
    return realpath(path.c_str(), buf) ? std::string(buf) : std::string();
}
std::string text(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char data[80];
    ssize_t n;
    do { n = ::read(fd, data, sizeof(data)); } while (n < 0 && errno == EINTR);
    ::close(fd);
    if (n <= 0) return {};
    std::string value(data, n);
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    return value;
}
int hciSocket() { return socket(AF_BLUETOOTH, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 1); }
}  // namespace

bool validPacket(uint8_t type, const uint8_t* p, size_t size) {
    if (!p) return false;
    size_t header, payload;
    switch (type) {
        case 1: if (size < 3) return false; header = 3; payload = p[2]; break;
        case 2: if (size < 4) return false; header = 4; payload = le16(p + 2); break;
        case 3: if (size < 3) return false; header = 3; payload = p[2]; break;
        case 4: if (size < 2) return false; header = 2; payload = p[1]; break;
        case 5: if (size < 4) return false; header = 4; payload = le16(p + 2) & 0x3fff; break;
        default: return false;
    }
    return size == header + payload;
}

KernelHciTransport::KernelHciTransport() : cancelFd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
KernelHciTransport::~KernelHciTransport() {
    close();
    if (cancelFd_ >= 0) ::close(cancelFd_);
}
void KernelHciTransport::cancel() {
    cancelled_.store(true);
    uint64_t one = 1;
    if (cancelFd_ >= 0) {
        ssize_t n;
        do { n = ::write(cancelFd_, &one, sizeof(one)); } while (n < 0 && errno == EINTR);
    }
}
int KernelHciTransport::wait(int fd, short events, int timeoutMs) {
    auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (cancelled()) return -ECANCELED;
        if (!remaining(deadline)) return -ETIMEDOUT;
        pollfd fds[2] = {{fd, events, 0}, {cancelFd_, POLLIN, 0}};
        int n = poll(fds, 2, remaining(deadline));
        if (cancelled() || (fds[1].revents & POLLIN)) return -ECANCELED;
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        if (n == 0) return -ETIMEDOUT;
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return -EIO;
        if (fds[0].revents & events) return 0;
    }
}
int KernelHciTransport::findRfkill() {
    const auto hci = resolved("/sys/class/bluetooth/hci0");
    if (hci.empty()) return -ENODEV;
    DIR* dir = opendir("/sys/class/rfkill");
    if (!dir) return -errno;
    bool found = false;
    while (auto* entry = readdir(dir)) {
        std::string name(entry->d_name);
        if (name.compare(0, 6, "rfkill") != 0) continue;
        const auto base = std::string("/sys/class/rfkill/") + name;
        const auto path = resolved(base);
        // Kernel hci_register_dev makes this rfkill a direct child of hci0.
        if (path.empty() || path.substr(0, path.find_last_of('/')) != hci ||
            text(base + "/type") != "bluetooth" || text(base + "/name") != "hci0") continue;
        const auto index = text(base + "/index");
        char* end = nullptr;
        errno = 0;
        unsigned long v = strtoul(index.c_str(), &end, 10);
        if (index.empty() || errno || !end || *end || v > UINT32_MAX) continue;
        rfkillIndex_ = static_cast<uint32_t>(v);
        found = true;
        break;
    }
    closedir(dir);
    if (!found) return -ENODEV;
    rfkillFd_ = ::open("/dev/rfkill", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    return rfkillFd_ < 0 ? -errno : 0;
}
int KernelHciTransport::setRfkill(bool blocked) {
    rfkill_event event{};
    event.idx = rfkillIndex_;
    event.type = RFKILL_TYPE_BLUETOOTH;
    event.op = RFKILL_OP_CHANGE;
    event.soft = blocked;
    ssize_t n;
    do { n = ::write(rfkillFd_, &event, sizeof(event)); } while (n < 0 && errno == EINTR);
    if (n != sizeof(event)) return n < 0 ? -errno : -EIO;
    return 0;
}
int KernelHciTransport::mgmtCommand(uint16_t opcode, uint16_t index,
        const std::vector<uint8_t>& payload, std::vector<uint8_t>* response, int timeoutMs) {
    auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    std::vector<uint8_t> command;
    append16(&command, opcode); append16(&command, index); append16(&command, payload.size());
    command.insert(command.end(), payload.begin(), payload.end());
    int rc = wait(mgmtFd_, POLLOUT, remaining(deadline));
    if (rc) return rc;
    ssize_t n;
    do { n = ::send(mgmtFd_, command.data(), command.size(), MSG_NOSIGNAL); } while (n < 0 && errno == EINTR && !cancelled());
    if (n != static_cast<ssize_t>(command.size())) return n < 0 ? -errno : -EIO;
    std::array<uint8_t, 65541> buffer{};
    auto* buf = buffer.data();
    for (;;) {
        rc = wait(mgmtFd_, POLLIN, remaining(deadline));
        if (rc) return rc;
        n = recv(mgmtFd_, buf, buffer.size(), MSG_TRUNC);
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -errno; }
        if (n < 6 || n > static_cast<ssize_t>(buffer.size()) || n != 6 + le16(buf + 4)) return -EPROTO;
        if (le16(buf + 2) != index) continue;
        const auto event = le16(buf);
        if (event != 1 && event != 2) continue;
        if (n < 9) return -EPROTO;
        // Both MGMT command events carry opcode followed by status.
        uint16_t completed = le16(buf + 6);
        uint8_t status = buf[8];
        if (completed != opcode) continue;
        if (status) return status == 0x0a || status == 0x11 ? -EAGAIN : -EIO;
        if (event == 2) continue;
        response->assign(buf + 9, buf + n);
        return 0;
    }
}
int KernelHciTransport::open() {
    if (cancelFd_ < 0) return -EMFILE;
    // One session/transport. Module loading and initial kernel setup may still
    // be running; all userspace readiness waits share this finite deadline.
    auto deadline = Clock::now() + std::chrono::seconds(30);
    int rc;
    while ((rc = findRfkill()) == -ENODEV || rc == -ENOENT) {
        if (!remaining(deadline)) return -ETIMEDOUT;
        rc = wait(-1, 0, std::min(100, remaining(deadline)));
        if (rc != -ETIMEDOUT) return rc;
    }
    if (rc) return rc;
    if (cancelled()) return -ECANCELED;
    rc = setRfkill(false);
    if (rc) return rc;
    unblocked_ = true;
    mgmtFd_ = hciSocket();
    if (mgmtFd_ < 0) return -errno;
    HciAddress address{AF_BLUETOOTH, kNone, 3};
    if (bind(mgmtFd_, reinterpret_cast<sockaddr*>(&address), sizeof(address))) return -errno;
    for (;;) {
        if (cancelled()) return -ECANCELED;
        if (!remaining(deadline)) return -ETIMEDOUT;
        std::vector<uint8_t> result;
        rc = mgmtCommand(kReadIndexList, kNone, {}, &result, std::min(2000, remaining(deadline)));
        if (rc && rc != -EAGAIN && rc != -ETIMEDOUT) return rc;
        bool ready = false;
        if (!rc) {
            if (result.size() < 2 || result.size() != 2u + 2u * le16(result.data())) return -EPROTO;
            for (size_t i = 2; i < result.size(); i += 2) ready |= le16(result.data() + i) == 0;
        }
        if (ready) {
            // USER bind requires DOWN; do not rely on the boot auto-off race.
            rc = mgmtCommand(kSetPowered, 0, {0}, &result, std::min(2000, remaining(deadline)));
            if (!rc) {
                if (result.size() != 4 || (result[0] & 1)) return -EPROTO;
                int fd = hciSocket();
                if (fd < 0) return -errno;
                address = {AF_BLUETOOTH, 0, 1};
                // Kernel bind executes qca setup with its driver timeouts.
                // NON_PERSISTENT_SETUP ensures setup is not skipped on reopen.
                rc = bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ? -errno : 0;
                if (!rc) {
                    std::lock_guard<std::mutex> guard(ioMutex_);
                    if (cancelled()) { ::close(fd); return -ECANCELED; }
                    hciFd_ = fd;
                    return 0;
                }
                ::close(fd);
                if (rc != -EBUSY && rc != -EAGAIN && rc != -ENODEV) return rc;
            } else if (rc != -EAGAIN && rc != -ETIMEDOUT) return rc;
        }
        rc = wait(-1, 0, std::min(100, remaining(deadline)));
        if (rc != -ETIMEDOUT) return rc;
    }
}
int KernelHciTransport::receive(std::vector<uint8_t>* packet) {
    // recvmsg once per datagram: no stream-style header reads that discard the
    // rest of the skb. Keep one reusable buffer, including the H4 type byte.
    for (;;) {
        int rc = wait(hciFd_, POLLIN, 1000);
        if (rc == -ETIMEDOUT) continue;
        if (rc) return rc;
        iovec io{receiveBuffer_.data(), receiveBuffer_.size()};
        msghdr msg{}; msg.msg_iov = &io; msg.msg_iovlen = 1;
        ssize_t n = recvmsg(hciFd_, &msg, 0);
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -errno; }
        if (n == 0) return -ENODEV;
        if ((msg.msg_flags & MSG_TRUNC) || n > static_cast<ssize_t>(receiveBuffer_.size())) return -EMSGSIZE;
        if (receiveBuffer_[0] == 1 || !validPacket(receiveBuffer_[0], receiveBuffer_.data() + 1, n - 1)) return -EPROTO;
        packet->assign(receiveBuffer_.begin(), receiveBuffer_.begin() + n);
        return 0;
    }
}
int KernelHciTransport::send(uint8_t type, const std::vector<uint8_t>& packet) {
    if (!validPacket(type, packet.data(), packet.size())) return -EINVAL;
    std::lock_guard<std::mutex> guard(ioMutex_);
    if (cancelled() || hciFd_ < 0) return -ENOTCONN;
    int rc = wait(hciFd_, POLLOUT, 2000);
    if (rc) return rc;
    iovec io[2] = {{&type, 1}, {const_cast<uint8_t*>(packet.data()), packet.size()}};
    msghdr msg{}; msg.msg_iov = io; msg.msg_iovlen = 2;
    ssize_t n;
    do { n = sendmsg(hciFd_, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR && !cancelled());
    // Never retry a partial datagram as a new HCI packet.
    return n == static_cast<ssize_t>(packet.size() + 1) ? 0 : n < 0 ? -errno : -EIO;
}
void KernelHciTransport::close() {
    std::lock_guard<std::mutex> guard(ioMutex_);
    if (hciFd_ >= 0) { ::close(hciFd_); hciFd_ = -1; }
    if (mgmtFd_ >= 0) { ::close(mgmtFd_); mgmtFd_ = -1; }
    if (unblocked_ && rfkillFd_ >= 0) setRfkill(true);
    unblocked_ = false;
    if (rfkillFd_ >= 0) { ::close(rfkillFd_); rfkillFd_ = -1; }
}
}  // namespace aidl::android::hardware::bluetooth::kernel
