// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "GadgetController.h"
#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>

namespace pbem00::usb {

class UsbGadget final : public aidl::android::hardware::usb::gadget::BnUsbGadget {
  public:
    UsbGadget();
    bool valid() const { return controller_.valid(); }
    ndk::ScopedAStatus setCurrentUsbFunctions(int64_t functions,
            const std::shared_ptr<aidl::android::hardware::usb::gadget::IUsbGadgetCallback>& callback,
            int64_t timeoutMs, int64_t transactionId) override;
    ndk::ScopedAStatus getCurrentUsbFunctions(
            const std::shared_ptr<aidl::android::hardware::usb::gadget::IUsbGadgetCallback>& callback,
            int64_t transactionId) override;
    ndk::ScopedAStatus getUsbSpeed(
            const std::shared_ptr<aidl::android::hardware::usb::gadget::IUsbGadgetCallback>& callback,
            int64_t transactionId) override;
    ndk::ScopedAStatus reset(
            const std::shared_ptr<aidl::android::hardware::usb::gadget::IUsbGadgetCallback>& callback,
            int64_t transactionId) override;

  private:
    GadgetController controller_;
};

}  // namespace pbem00::usb
