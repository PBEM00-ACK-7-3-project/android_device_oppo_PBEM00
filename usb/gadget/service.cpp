// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "UsbGadgetConfigFS"
#include "UsbGadget.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <cstdlib>

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<pbem00::usb::UsbGadget>();
    if (!service->valid()) {
        ALOGE("Cannot initialize USB gadget event thread");
        return EXIT_FAILURE;
    }
    const std::string instance = std::string(pbem00::usb::UsbGadget::descriptor) + "/default";
    if (AServiceManager_addService(service->asBinder().get(), instance.c_str()) != STATUS_OK) {
        ALOGE("Cannot register %s", instance.c_str());
        return EXIT_FAILURE;
    }
    ALOGI("Registered %s (ConfigFS, a600000.ssusb, frozen AIDL V2)", instance.c_str());
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
