/* Copyright 2026 The LineageOS Project; SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "BluetoothHciKernel"
#include "BluetoothHci.h"
#include <aidl/android/hardware/bluetooth/IBluetoothHciCallbacks.h>
#include <aidl/android/hardware/bluetooth/Status.h>
#include <android/binder_ibinder.h>
#include <log/log.h>
#include <cerrno>
#include <cstring>

namespace aidl::android::hardware::bluetooth::kernel {
namespace {
// Each death cookie refers only to its transport, never to the service or a
// reused generation. onUnlinked is its sole deleter, including link failures.
struct DeathCookie { std::weak_ptr<HciTransport> transport; };
struct Client {
    explicit Client(std::shared_ptr<IBluetoothHciCallbacks> cb) : callback(std::move(cb)) {
        recipient = AIBinder_DeathRecipient_new([](void* ptr) {
            auto* cookie = static_cast<DeathCookie*>(ptr);
            if (auto transport = cookie->transport.lock()) transport->cancel();
        });
        AIBinder_DeathRecipient_setOnUnlinked(recipient, [](void* ptr) { delete static_cast<DeathCookie*>(ptr); });
    }
    ~Client() { AIBinder_DeathRecipient_delete(recipient); }
    bool link(const std::shared_ptr<HciTransport>& transport) {
        auto binder = callback->asBinder();
        if (!AIBinder_isRemote(binder.get())) return true;
        return AIBinder_linkToDeath(binder.get(), recipient, new DeathCookie{transport}) == STATUS_OK;
    }
    std::shared_ptr<IBluetoothHciCallbacks> callback;
    AIBinder_DeathRecipient* recipient;
};
}
ndk::ScopedAStatus BluetoothHci::initialize(const std::shared_ptr<IBluetoothHciCallbacks>& cb) {
    if (!cb) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    auto transport = std::make_shared<KernelHciTransport>();
    auto client = std::make_shared<Client>(cb);
    // Register before opening; a dead client must never leave USER claimed.
    if (!client->link(transport)) return ndk::ScopedAStatus::fromStatus(STATUS_DEAD_OBJECT);
    int rc = session_.initialize(transport,
        [client](int result) {
            if (result) ALOGE("hci0 initialization failed: %s (%d)", strerror(-result), result);
            auto status = result ? Status::UNABLE_TO_OPEN_INTERFACE : Status::SUCCESS;
            return client->callback->initializationComplete(status).isOk();
        },
        [client](const std::vector<uint8_t>& raw) {
            std::vector<uint8_t> packet(raw.begin() + 1, raw.end());
            switch (raw[0]) {
                case 2: return client->callback->aclDataReceived(packet).isOk();
                case 3: return client->callback->scoDataReceived(packet).isOk();
                case 4: return client->callback->hciEventReceived(packet).isOk();
                case 5: return client->callback->isoDataReceived(packet).isOk();
                default: return false;
            }
        });
    if (rc == -EALREADY) {
        // Do not close or replace the existing client, and never fall through.
        return cb->initializationComplete(Status::ALREADY_INITIALIZED);
    }
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus BluetoothHci::close() {
    session_.close();
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus BluetoothHci::send(uint8_t type, const std::vector<uint8_t>& packet) {
    int rc = session_.send(type, packet);
    if (!rc) return ndk::ScopedAStatus::ok();
    if (rc == -EINVAL) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    ALOGE("hci0 transmit failed: %s (%d)", strerror(-rc), rc);
    return ndk::ScopedAStatus::fromServiceSpecificError(-rc);
}
ndk::ScopedAStatus BluetoothHci::sendHciCommand(const std::vector<uint8_t>& p) { return send(1, p); }
ndk::ScopedAStatus BluetoothHci::sendAclData(const std::vector<uint8_t>& p) { return send(2, p); }
ndk::ScopedAStatus BluetoothHci::sendScoData(const std::vector<uint8_t>& p) { return send(3, p); }
// Generic framing only: no LE/ISO feature or offload capability is advertised.
ndk::ScopedAStatus BluetoothHci::sendIsoData(const std::vector<uint8_t>& p) { return send(5, p); }
}  // namespace aidl::android::hardware::bluetooth::kernel
