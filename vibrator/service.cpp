// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "VibratorPBEM00"
#include "Vibrator.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <cstdlib>
#include <string>

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<pbem00::vibrator::Vibrator>();
    const std::string instance = std::string(pbem00::vibrator::Vibrator::descriptor) + "/default";
    const binder_status_t result = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (result != STATUS_OK) {
        ALOGE("Cannot register %s: %d", instance.c_str(), result);
        return EXIT_FAILURE;
    }
    ALOGI("Registered %s (evdev ERM, pmi8998_haptics, frozen AIDL V4)", instance.c_str());
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
