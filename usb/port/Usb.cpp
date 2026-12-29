// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "UsbPortTCPM"
#include "Usb.h"

#include <linux/netlink.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

namespace pbem00::usb {
namespace {
using aidl_usb::Status;

Status statusOf(Code code) {
    switch (code) {
        case Code::Success: return Status::SUCCESS;
        case Code::NotSupported: return Status::NOT_SUPPORTED;
        case Code::UnrecognizedRole: return Status::UNRECOGNIZED_ROLE;
        default: return Status::ERROR;
    }
}

Status unsupported(const std::string& port) {
    return port == kPortName ? Status::NOT_SUPPORTED : Status::ERROR;
}

aidl_usb::PortMode modeOf(Mode mode) {
    switch (mode) {
        case Mode::Ufp: return aidl_usb::PortMode::UFP;
        case Mode::Dfp: return aidl_usb::PortMode::DFP;
        case Mode::Drp: return aidl_usb::PortMode::DRP;
        case Mode::AudioAccessory: return aidl_usb::PortMode::AUDIO_ACCESSORY;
        case Mode::DebugAccessory: return aidl_usb::PortMode::DEBUG_ACCESSORY;
        default: return aidl_usb::PortMode::NONE;
    }
}

aidl_usb::PortStatus portStatus(const PortState& state) {
    aidl_usb::PortStatus port;
    port.portName = kPortName;
    port.currentDataRole = state.dataRole == DataRole::Host ? aidl_usb::PortDataRole::HOST :
            (state.dataRole == DataRole::Device ? aidl_usb::PortDataRole::DEVICE : aidl_usb::PortDataRole::NONE);
    port.currentPowerRole = state.powerRole == PowerRole::Source ? aidl_usb::PortPowerRole::SOURCE :
            (state.powerRole == PowerRole::Sink ? aidl_usb::PortPowerRole::SINK : aidl_usb::PortPowerRole::NONE);
    port.currentMode = modeOf(state.mode);
    port.canChangeMode = state.canChangeMode;
    port.canChangeDataRole = state.canChangeDataRole;
    port.canChangePowerRole = state.canChangePowerRole;
    port.supportedModes = {modeOf(state.supportedMode)};
    if (state.audioSupported) port.supportedModes.push_back(aidl_usb::PortMode::AUDIO_ACCESSORY);
    if (state.debugSupported) port.supportedModes.push_back(aidl_usb::PortMode::DEBUG_ACCESSORY);
    port.supportedContaminantProtectionModes = {aidl_usb::ContaminantProtectionMode::NONE};
    port.supportsEnableContaminantPresenceProtection = false;
    port.contaminantProtectionStatus = aidl_usb::ContaminantProtectionStatus::NONE;
    port.supportsEnableContaminantPresenceDetection = false;
    port.contaminantDetectionStatus = aidl_usb::ContaminantDetectionStatus::NOT_SUPPORTED;
    port.usbDataStatus = {state.usbDataEnabled ? aidl_usb::UsbDataStatus::ENABLED : aidl_usb::UsbDataStatus::UNKNOWN};
    port.powerTransferLimited = false;
    port.powerBrickStatus = state.connected ? aidl_usb::PowerBrickStatus::UNKNOWN :
                                             aidl_usb::PowerBrickStatus::NOT_CONNECTED;
    // No BC1.2, power-profile, cable, altmode, orientation, or compliance
    // claims without matching hardware evidence. Nullable V4 fields stay null.
    return port;
}

std::optional<Role> roleOf(const aidl_usb::PortRole& role) {
    using aidl_usb::PortRole;
    switch (role.getTag()) {
        case PortRole::dataRole:
            switch (role.get<PortRole::dataRole>()) {
                case aidl_usb::PortDataRole::HOST: return Role::Host;
                case aidl_usb::PortDataRole::DEVICE: return Role::Device;
                default: return {};
            }
        case PortRole::powerRole:
            switch (role.get<PortRole::powerRole>()) {
                case aidl_usb::PortPowerRole::SOURCE: return Role::Source;
                case aidl_usb::PortPowerRole::SINK: return Role::Sink;
                default: return {};
            }
        case PortRole::mode:
            switch (role.get<PortRole::mode>()) {
                case aidl_usb::PortMode::UFP: return Role::Ufp;
                case aidl_usb::PortMode::DFP: return Role::Dfp;
                case aidl_usb::PortMode::DRP: return Role::Drp;
                default: return {};
            }
    }
    return {};
}
}  // namespace

Usb::~Usb() {
    {
        std::lock_guard lock(mEventMutex);
        mStopping.store(true);
    }
    mEventCv.notify_all();
    if (mWake >= 0) {
        const uint64_t wake = 1;
        (void)TEMP_FAILURE_RETRY(write(mWake.get(), &wake, sizeof(wake)));
    }
    // Never join under the callback/event/operation lock.
    if (mThread.joinable()) mThread.join();
}

bool Usb::start() {
    if (mThread.joinable()) return false;
    mNetlink.reset(socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                          NETLINK_KOBJECT_UEVENT));
    mWake.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (mNetlink < 0 || mWake < 0) {
        ALOGE("uevent/eventfd creation failed: %s", strerror(errno));
        return false;
    }
    const int receiveBuffer = 64 * 1024;
    const int passCredentials = 1;
    if (setsockopt(mNetlink.get(), SOL_SOCKET, SO_RCVBUF, &receiveBuffer, sizeof(receiveBuffer)) ||
        setsockopt(mNetlink.get(), SOL_SOCKET, SO_PASSCRED, &passCredentials, sizeof(passCredentials))) {
        ALOGE("uevent socket options failed: %s", strerror(errno));
        return false;
    }
    sockaddr_nl address{};
    address.nl_family = AF_NETLINK;
    address.nl_groups = 1;  // Kernel multicast only, not udev's userspace group.
    if (bind(mNetlink.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address))) {
        ALOGE("uevent bind failed: %s", strerror(errno));
        return false;
    }
    mThread = std::thread(&Usb::eventLoop, this);
    return true;
}

Usb::Callback Usb::callback() {
    std::lock_guard lock(mCallbackMutex);
    return mCallback;
}

void Usb::checkCallback(const Callback& cb, const ndk::ScopedAStatus& status) {
    if (status.isOk()) return;
    ALOGW("USB callback failed: %s", status.getDescription().c_str());
    if (status.getStatus() == STATUS_DEAD_OBJECT) {
        std::lock_guard lock(mCallbackMutex);
        // An obsolete callback's death must not erase its replacement.
        if (mCallback == cb) mCallback.reset();
    }
}

ndk::ScopedAStatus Usb::setCallback(const Callback& cb) {
    {
        std::lock_guard lock(mCallbackMutex);
        mCallback = cb;
    }
    // The single event thread has service lifetime, not callback lifetime.
    // Snapshot strong refs permit replacement/null cleanup without UAF, joins
    // under locks, or binder calls under locks. An in-flight call may finish.
    if (cb) publish(cb);
    return ndk::ScopedAStatus::ok();
}

Status Usb::publish(const Callback& cb) {
    const Query snapshot = mPort.query();
    std::vector<aidl_usb::PortStatus> ports;
    if (snapshot.result.ok()) ports.push_back(portStatus(snapshot.state));
    else ALOGE("port query: %s (errno %d)", snapshot.result.detail.c_str(), snapshot.result.error);
    const Status status = statusOf(snapshot.result.code);
    if (cb) checkCallback(cb, cb->notifyPortStatusChange(ports, status));
    return status;
}

ndk::ScopedAStatus Usb::queryPortStatus(int64_t id) {
    const auto cb = callback();
    const Status status = publish(cb);
    if (cb) checkCallback(cb, cb->notifyQueryPortStatus(kPortName, status, id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::switchRole(const std::string& port, const aidl_usb::PortRole& requested,
                                  int64_t id) {
    const auto cb = callback();
    const auto role = roleOf(requested);
    Result result{Code::UnrecognizedRole, EINVAL, "unrecognized requested role"};
    if (role) {
        std::unique_lock operation(mOperationMutex);
        uint64_t generation;
        {
            std::lock_guard lock(mEventMutex);
            generation = mGeneration;
        }
        const auto wait = [&](TypecPort::Deadline deadline) {
            std::unique_lock lock(mEventMutex);
            const bool changed = mEventCv.wait_until(lock, deadline, [&] {
                return mStopping.load() || mGeneration != generation;
            });
            generation = mGeneration;
            return changed && !mStopping.load();
        };
        result = mPort.switchRole(port, *role, wait);
    }
    if (!result.ok()) ALOGW("role switch: %s (errno %d)", result.detail.c_str(), result.error);
    if (cb) checkCallback(cb, cb->notifyRoleSwitchStatus(port, requested, statusOf(result.code), id));
    publish(cb);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::enableUsbData(const std::string& port, bool enable, int64_t id) {
    const auto cb = callback();
    if (cb) checkCallback(cb, cb->notifyEnableUsbDataStatus(port, enable, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::enableUsbDataWhileDocked(const std::string& port, int64_t id) {
    const auto cb = callback();
    if (cb) checkCallback(cb, cb->notifyEnableUsbDataWhileDockedStatus(port, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::enableContaminantPresenceDetection(const std::string& port, bool enable,
                                                         int64_t id) {
    const auto cb = callback();
    if (cb) checkCallback(cb, cb->notifyContaminantEnabledStatus(port, enable, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::limitPowerTransfer(const std::string& port, bool limit, int64_t id) {
    const auto cb = callback();
    if (cb) checkCallback(cb, cb->notifyLimitPowerTransferStatus(port, limit, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::resetUsbPort(const std::string& port, int64_t id) {
    const auto cb = callback();
    if (cb) checkCallback(cb, cb->notifyResetUsbPortStatus(port, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Usb::queryStaticPortInformation(const std::string& port, int64_t id) {
    const auto cb = callback();
    aidl_usb::StaticPortInformation info;
    info.portName = port;
    if (cb) checkCallback(cb, cb->notifyQueryStaticPortInformation(port, info, unsupported(port), id));
    return ndk::ScopedAStatus::ok();
}

void Usb::portChanged() {
    {
        std::lock_guard lock(mEventMutex);
        ++mGeneration;
    }
    mEventCv.notify_all();
    {
        std::unique_lock operation(mOperationMutex, std::try_to_lock);
        if (operation.owns_lock()) {
            const Result result = mPort.restoreDrpIfDisconnected();
            if (!result.ok()) ALOGW("DRP cleanup: %s (errno %d)", result.detail.c_str(), result.error);
        }
    }
    const auto cb = callback();
    if (cb) publish(cb);
}

void Usb::eventLoop() {
    std::array<pollfd, 2> descriptors{{{mWake.get(), POLLIN, 0}, {mNetlink.get(), POLLIN, 0}}};
    while (!mStopping.load()) {
        const int count = TEMP_FAILURE_RETRY(poll(descriptors.data(), descriptors.size(), -1));
        if (count < 0) break;
        if (mStopping.load() || descriptors[0].revents & POLLIN) return;
        if ((descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            (descriptors[1].revents & (POLLHUP | POLLNVAL))) break;
        // Netlink ENOBUFS may appear as POLLERR; recvmsg consumes it and resyncs.
        bool changed = false;
        // Bound each drain and coalesce the usual add/change burst into one read.
        for (int batch = 0; batch < 32; ++batch) {
            std::array<char, 8192> data;
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(ucred))]{};
            sockaddr_nl sender{};
            iovec iov{data.data(), data.size()};
            msghdr message{};
            message.msg_name = &sender;
            message.msg_namelen = sizeof(sender);
            message.msg_iov = &iov;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof(control);
            const ssize_t n = TEMP_FAILURE_RETRY(recvmsg(mNetlink.get(), &message, MSG_DONTWAIT));
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == ENOBUFS) { changed = true; continue; }
                ALOGE("uevent receive failed: %s", strerror(errno));
                std::abort();  // Let init restart instead of silently losing port updates.
            }
            bool kernel = false;
            for (auto* cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
                if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS &&
                    cmsg->cmsg_len >= CMSG_LEN(sizeof(ucred))) {
                    ucred credentials{};
                    memcpy(&credentials, CMSG_DATA(cmsg), sizeof(credentials));
                    kernel = credentials.pid == 0 && credentials.uid == 0 && credentials.gid == 0;
                }
            }
            if (!kernel || sender.nl_family != AF_NETLINK || sender.nl_pid != 0 ||
                message.msg_flags & MSG_CTRUNC) continue;
            if (message.msg_flags & MSG_TRUNC) changed = true;  // Trusted overflow: resnapshot.
            else if (n > 0 && isPortUevent(std::string_view(data.data(), static_cast<size_t>(n)))) changed = true;
        }
        if (changed) portChanged();
    }
    if (!mStopping.load()) {
        ALOGE("uevent poll failed: %s", strerror(errno));
        std::abort();
    }
}

}  // namespace pbem00::usb
