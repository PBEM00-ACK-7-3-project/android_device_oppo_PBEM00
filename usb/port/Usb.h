// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "TypecPort.h"

#include <aidl/android/hardware/usb/BnUsb.h>
#include <android-base/unique_fd.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace pbem00::usb {
namespace aidl_usb = ::aidl::android::hardware::usb;

class Usb final : public aidl_usb::BnUsb {
  public:
    ~Usb() override;
    bool start();

    ndk::ScopedAStatus setCallback(const std::shared_ptr<aidl_usb::IUsbCallback>& callback) override;
    ndk::ScopedAStatus queryPortStatus(int64_t transactionId) override;
    ndk::ScopedAStatus switchRole(const std::string& port, const aidl_usb::PortRole& role,
                                 int64_t transactionId) override;
    ndk::ScopedAStatus enableUsbData(const std::string& port, bool enable, int64_t id) override;
    ndk::ScopedAStatus enableUsbDataWhileDocked(const std::string& port, int64_t id) override;
    ndk::ScopedAStatus enableContaminantPresenceDetection(const std::string& port, bool enable,
                                                        int64_t id) override;
    ndk::ScopedAStatus limitPowerTransfer(const std::string& port, bool limit, int64_t id) override;
    ndk::ScopedAStatus resetUsbPort(const std::string& port, int64_t id) override;
    ndk::ScopedAStatus queryStaticPortInformation(const std::string& port, int64_t id) override;

  private:
    using Callback = std::shared_ptr<aidl_usb::IUsbCallback>;
    Callback callback();
    void checkCallback(const Callback& cb, const ndk::ScopedAStatus& status);
    aidl_usb::Status publish(const Callback& cb);
    void eventLoop();
    void portChanged();

    TypecPort mPort;
    std::mutex mCallbackMutex;
    Callback mCallback;
    std::mutex mOperationMutex;
    std::mutex mEventMutex;
    std::condition_variable mEventCv;
    uint64_t mGeneration = 0;
    std::atomic<bool> mStopping{false};
    android::base::unique_fd mNetlink;
    android::base::unique_fd mWake;
    std::thread mThread;
};

}  // namespace pbem00::usb
