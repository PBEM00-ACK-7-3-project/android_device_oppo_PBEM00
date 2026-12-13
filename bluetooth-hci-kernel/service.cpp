/* Copyright 2026 The LineageOS Project; SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "BluetoothHciKernel"
#include "BluetoothHci.h"
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

int main() {
    using aidl::android::hardware::bluetooth::kernel::BluetoothHci;
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<BluetoothHci>();
    std::string instance = std::string(BluetoothHci::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("register %s failed: %d", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;
}
