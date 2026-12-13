/* Copyright 2026 The LineageOS Project; SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "HciSession.h"
#include <aidl/android/hardware/bluetooth/BnBluetoothHci.h>

namespace aidl::android::hardware::bluetooth::kernel {
class BluetoothHci final : public BnBluetoothHci {
  public:
    ndk::ScopedAStatus initialize(const std::shared_ptr<IBluetoothHciCallbacks>& callback) override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus sendHciCommand(const std::vector<uint8_t>& packet) override;
    ndk::ScopedAStatus sendAclData(const std::vector<uint8_t>& packet) override;
    ndk::ScopedAStatus sendScoData(const std::vector<uint8_t>& packet) override;
    ndk::ScopedAStatus sendIsoData(const std::vector<uint8_t>& packet) override;
  private:
    ndk::ScopedAStatus send(uint8_t type, const std::vector<uint8_t>& packet);
    HciSession session_;
};
}  // namespace aidl::android::hardware::bluetooth::kernel
