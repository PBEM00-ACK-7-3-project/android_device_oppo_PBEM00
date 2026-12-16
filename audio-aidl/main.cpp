/*
 * Copyright (C) 2022 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cstdlib>
#include <ctime>
#include <memory>
#include <utility>
#include <vector>

#define LOG_TAG "AHAL_Main"
#include <Log.h>
#include <aidl/android/hardware/audio/core/sounddose/ISoundDose.h>
#include <aidl/android/hardware/bluetooth/audio/IBluetoothAudioProviderFactory.h>
#include <android-base/properties.h>
#include <android/binder_ibinder_platform.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "core-impl/ChildInterface.h"
#include "core-impl/Configuration.h"
#include "core-impl/Config.h"
#include "core-impl/Module.h"
#include "effects/EffectsRegistration.h"

#include "RoutingMap.h"
#include "BtOffloadController.h"

using aidl::android::hardware::audio::core::ChildInterface;
using aidl::android::hardware::audio::core::Module;
using aidl::android::hardware::audio::core::internal::getConfiguration;

namespace {

// These are generated frozen identities, not locally overridden Binder values.
static_assert(aidl::android::hardware::audio::core::IConfig::version == 4);
static_assert(aidl::android::hardware::audio::core::IModule::version == 4);
static_assert(aidl::android::hardware::audio::core::sounddose::ISoundDose::version == 4);
static_assert(aidl::android::hardware::audio::effect::IFactory::version == 4);
static_assert(aidl::android::hardware::bluetooth::audio::IBluetoothAudioProviderFactory::version == 6);

ChildInterface<Module> createModule(const std::string& name,
                                    std::unique_ptr<Module::Configuration>&& config) {
    ChildInterface<Module> result;
    {
        auto moduleType = Module::typeFromString(name);
        if (!moduleType.has_value()) {
            LOG(ERROR) << __func__ << ": module type \"" << name << "\" is not supported";
            return result;
        }
        auto module = Module::createInstance(*moduleType, std::move(config));
        if (module == nullptr) return result;
        result = std::move(module);
    }
    const std::string moduleFqn = std::string().append(Module::descriptor).append("/").append(name);
    binder_status_t status = AServiceManager_addService(result.getBinder(), moduleFqn.c_str());
    if (status != STATUS_OK) {
        LOG(ERROR) << __func__ << ": failed to register service for \"" << moduleFqn << "\"";
        return ChildInterface<Module>();
    }
    return result;
};

}  // namespace

int main() {
    // Random values are used in the implementation.
    std::srand(std::time(nullptr));

    // This is a debug implementation, always enable debug logging.
    android::base::SetMinimumLogSeverity(::android::base::INFO);
    // For more logs, use VERBOSE, however this may hinder performance.
    // android::base::SetMinimumLogSeverity(::android::base::VERBOSE);
    ABinderProcess_setThreadPoolMaxThreadCount(16);
    ABinderProcess_startThreadPool();

    // Guaranteed log for b/210919187 and logd_integration_test
    LOG(INFO) << "Init for Audio AIDL HAL";

    using namespace aidl::android::hardware::audio::core::pbem00;
    if (!RoutingMap::getInstance().load("/vendor/etc/audio/audio_routing_map.xml") ||
        !registerBluetoothProvider() || !BtOffloadController::getInstance().init()) {
        LOG(ERROR) << "Required routing/provider initialization failed";
        return EXIT_FAILURE;
    }

    // DevicesFactoryHalAidl requires IConfig/default before policy startup.
    // Keep this strong reference for the process lifetime and fail closed when
    // the selected vendor calibration files are missing or malformed.
    auto policyConfig = ndk::SharedRefBase::make<aidl::android::hardware::audio::core::Config>();
    if (!policyConfig->isValid()) return EXIT_FAILURE;
    const std::string configName = std::string(policyConfig->descriptor) + "/default";
    if (AServiceManager_addService(policyConfig->asBinder().get(), configName.c_str()) != STATUS_OK) {
        LOG(ERROR) << "Failed to register " << configName;
        return EXIT_FAILURE;
    }

    // Share the existing Binder pool; the factory registers only IFactory/default.
    // Retain it until process exit and never publish audio with missing effects
    // configuration or a failed factory registration.
    std::shared_ptr<aidl::android::hardware::audio::effect::IFactory> effectsFactory;
    const auto effectsStatus = ::pbem00::audio::effects::registerEffectsFactory(
            "/vendor/etc/audio_effects_config.xml", &effectsFactory);
    if (effectsStatus != ::android::OK) {
        LOG(ERROR) << "Required effects factory initialization failed: " << effectsStatus;
        return EXIT_FAILURE;
    }

    // Hand-built PBEM00 module configuration (no xsdc parser in this build)
    std::vector<ChildInterface<Module>> moduleInstances;
    auto configuration = getConfiguration(Module::Type::DEFAULT);
    if (auto instance = createModule("default", std::move(configuration)); instance) {
        moduleInstances.push_back(std::move(instance));
    } else {
        LOG(ERROR) << "failed to create the default module";
        return EXIT_FAILURE;
    }

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
