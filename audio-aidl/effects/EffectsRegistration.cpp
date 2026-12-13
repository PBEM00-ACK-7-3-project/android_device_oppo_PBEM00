// SPDX-License-Identifier: Apache-2.0
#include "EffectsRegistration.h"
#include "effectFactory-impl/EffectFactory.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <unistd.h>

namespace pbem00::audio::effects {
android::status_t registerEffectsFactory(
        const std::string& configPath,
        std::shared_ptr<aidl::android::hardware::audio::effect::IFactory>* retainedFactory) {
    if (!retainedFactory || *retainedFactory || configPath.empty()) return android::BAD_VALUE;
    if (access(configPath.c_str(), R_OK) != 0) return android::NAME_NOT_FOUND;
    auto factory = ndk::SharedRefBase::make<aidl::android::hardware::audio::effect::Factory>(configPath);
    const auto validation = factory->validate();
    if (!validation.isOk()) {
        LOG(ERROR) << "Effects factory not registered: " << validation.getDescription();
        return android::NO_INIT;
    }
    const std::string name = std::string(factory->descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(factory->asBinder().get(), name.c_str());
    if (status != STATUS_OK) return status;
    *retainedFactory = std::move(factory);
    return android::OK;
}
}  // namespace pbem00::audio::effects
