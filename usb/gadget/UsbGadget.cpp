// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "UsbGadgetConfigFS"
#include "UsbGadget.h"

#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <log/log.h>

namespace pbem00::usb {
namespace gadget = aidl::android::hardware::usb::gadget;
namespace {
static_assert(gadget::IUsbGadget::version == 2);
static_assert(function::kNone == gadget::GadgetFunction::NONE);
static_assert(function::kAdb == gadget::GadgetFunction::ADB);
static_assert(function::kMtp == gadget::GadgetFunction::MTP);
static_assert(function::kPtp == gadget::GadgetFunction::PTP);
static_assert(function::kMidi == gadget::GadgetFunction::MIDI);
static_assert(function::kRndis == gadget::GadgetFunction::RNDIS);
static_assert(function::kNcm == gadget::GadgetFunction::NCM);

gadget::Status toStatus(Result result) {
    switch (result) {
        case Result::Success: return gadget::Status::SUCCESS;
        case Result::Unsupported: return gadget::Status::CONFIGURATION_NOT_SUPPORTED;
        case Result::Error: return gadget::Status::ERROR;
    }
    return gadget::Status::ERROR;
}

gadget::UsbSpeed toSpeed(Speed speed) {
    switch (speed) {
        case Speed::Low: return gadget::UsbSpeed::LOWSPEED;
        case Speed::Full: return gadget::UsbSpeed::FULLSPEED;
        case Speed::High: return gadget::UsbSpeed::HIGHSPEED;
        case Speed::Super: return gadget::UsbSpeed::SUPERSPEED;
        case Speed::SuperPlus: return gadget::UsbSpeed::SUPERSPEED_10Gb;
        case Speed::Unknown: return gadget::UsbSpeed::UNKNOWN;
    }
    return gadget::UsbSpeed::UNKNOWN;
}

void checkCallback(const ndk::ScopedAStatus& status) {
    if (!status.isOk()) ALOGW("USB callback failed: %s", status.getDescription().c_str());
}
}  // namespace

UsbGadget::UsbGadget()
    : controller_(std::make_shared<PosixFiles>(), Paths{},
                  [](const std::string& message) { ALOGE("%s", message.c_str()); }) {}

ndk::ScopedAStatus UsbGadget::setCurrentUsbFunctions(int64_t functions,
        const std::shared_ptr<gadget::IUsbGadgetCallback>& callback, int64_t timeoutMs,
        int64_t transactionId) {
    controller_.setFunctions(functions, timeoutMs, transactionId,
            [callback](int64_t requested, Result result, int64_t transaction) {
                // AIDL set uses SUCCESS, not FUNCTIONS_APPLIED (the latter is get-only).
                if (callback) checkCallback(callback->setCurrentUsbFunctionsCb(
                        requested, toStatus(result), transaction));
            });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbGadget::getCurrentUsbFunctions(
        const std::shared_ptr<gadget::IUsbGadgetCallback>& callback, int64_t transactionId) {
    if (!callback) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    controller_.getFunctions(transactionId, [callback](Snapshot snapshot, int64_t transaction) {
        checkCallback(callback->getCurrentUsbFunctionsCb(snapshot.functions,
                snapshot.applied ? gadget::Status::FUNCTIONS_APPLIED :
                                   gadget::Status::FUNCTIONS_NOT_APPLIED, transaction));
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbGadget::getUsbSpeed(
        const std::shared_ptr<gadget::IUsbGadgetCallback>& callback, int64_t transactionId) {
    if (!callback) return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    controller_.getSpeed(transactionId, [callback](Speed speed, int64_t transaction) {
        checkCallback(callback->getUsbSpeedCb(toSpeed(speed), transaction));
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus UsbGadget::reset(
        const std::shared_ptr<gadget::IUsbGadgetCallback>& callback, int64_t transactionId) {
    controller_.reset(transactionId, [callback](Result result, int64_t transaction) {
        if (callback) checkCallback(callback->resetCb(toStatus(result), transaction));
    });
    return ndk::ScopedAStatus::ok();
}

}  // namespace pbem00::usb
