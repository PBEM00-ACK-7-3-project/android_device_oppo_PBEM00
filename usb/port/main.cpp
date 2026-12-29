// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "UsbPortTCPM"
#include "Usb.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <cstdlib>
#include <string>

int main() {
    using pbem00::usb::Usb;
    using aidl::android::hardware::usb::IUsb;
    static_assert(IUsb::version == 4);
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<Usb>();
    if (!service->start()) return EXIT_FAILURE;
    const std::string instance = std::string(IUsb::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("Cannot register %s: %d", instance.c_str(), status);
        return EXIT_FAILURE;
    }
    ALOGI("Registered %s (frozen V4, Linux Type-C/TCPM)", instance.c_str());
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
