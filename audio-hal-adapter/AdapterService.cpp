// SPDX-License-Identifier: Apache-2.0
#include "VoiceParameters.h"
#include <aidl/android/media/audio/BnHalAdapterVendorExtension.h>
#include <aidl/qti/audio/core/VString.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/binder_stability.h>
#include <cstdio>
#include <optional>
#include <utility>

#if !defined(BINDER_STABILITY_SUPPORT)
#error "Use genuine platform Binder stability support for this system-side offline artifact"
#endif
#if defined(__ANDROID_VENDOR__) || defined(__ANDROID_PRODUCT__)
#error "Not a vendor/product delivery artifact; never override compilation-unit stability"
#endif
static_assert(__ANDROID_API__ >= 36, "Android 16 minimum required");

namespace {
using VendorParameter = aidl::android::hardware::audio::core::VendorParameter;
using VString = aidl::qti::audio::core::VString;
using Scope = aidl::android::media::audio::IHalAdapterVendorExtension::ParameterScope;
using pbem00::adapter::Result;
ndk::ScopedAStatus status(Result result) {
    if (result == Result::Ok) return ndk::ScopedAStatus::ok();
    return ndk::ScopedAStatus::fromExceptionCode(result == Result::Unsupported ?
        EX_UNSUPPORTED_OPERATION : EX_ILLEGAL_ARGUMENT);
}
ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}
class Adapter final : public aidl::android::media::audio::BnHalAdapterVendorExtension {
  public:
    ndk::ScopedAStatus parseVendorParameterIds(Scope scope, const std::string& raw,
                                               std::vector<std::string>* output) override {
        if (scope != Scope::MODULE) return unsupported();
        return status(pbem00::adapter::parseGet(raw, output));
    }
    ndk::ScopedAStatus parseVendorParameters(Scope scope, const std::string& raw,
        std::vector<VendorParameter>* sync, std::vector<VendorParameter>* async) override {
        if (scope != Scope::MODULE) return unsupported();
        if (!sync || !async || sync == async) return status(Result::Invalid);
        std::vector<pbem00::adapter::Parameter> values;
        const auto result = pbem00::adapter::parseSet(raw, &values);
        if (result != Result::Ok) return status(result);
        std::vector<VendorParameter> completed;
        completed.reserve(values.size());
        for (const auto& value : values) {
            VendorParameter parameter;
            parameter.id = value.id;
            VString payload;
            payload.value = value.value;
            if (parameter.ext.setParcelable(payload) != STATUS_OK)
                return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
            // Verify holder descriptor and structured payload before publishing the batch.
            std::optional<VString> checked;
            if (parameter.ext.getParcelable(&checked) != STATUS_OK || !checked || checked->value != value.value)
                return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
            completed.push_back(std::move(parameter));
        }
        *sync = std::move(completed);
        async->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus processVendorParameters(Scope scope,
        const std::vector<VendorParameter>& parameters, std::string* output) override {
        if (scope != Scope::MODULE) return unsupported();
        if (!output || parameters.empty() || parameters.size() > 2) return status(Result::Invalid);
        std::vector<pbem00::adapter::Parameter> decoded;
        decoded.reserve(parameters.size());
        for (const auto& parameter : parameters) {
            if (!pbem00::adapter::supportedGetId(parameter.id)) return unsupported();
            std::optional<VString> payload;
            if (parameter.ext.getParcelable(&payload) != STATUS_OK || !payload)
                return status(Result::Invalid);
            decoded.push_back({parameter.id, std::move(payload->value)});
        }
        return status(pbem00::adapter::formatGet(decoded, output));
    }
    ndk::ScopedAStatus parseBluetoothA2dpReconfigureOffload(const std::string&,
        std::vector<VendorParameter>*) override { return unsupported(); }
    ndk::ScopedAStatus parseBluetoothLeReconfigureOffload(const std::string&,
        std::vector<VendorParameter>*) override { return unsupported(); }
};
}  // namespace
int main() {
    // Register a system-stability adapter without accessing the hardware HAL.
    if (AIBinder_markSystemStability == nullptr) return 1; // Never silently lose system stability.
    if (!ABinderProcess_setThreadPoolMaxThreadCount(0)) return 1;
    auto service = ndk::SharedRefBase::make<Adapter>();
    const std::string name = std::string(service->descriptor) + "/default";
    const auto registered = AServiceManager_addService(service->asBinder().get(), name.c_str());
    if (registered != EX_NONE) {
        std::fprintf(stderr, "adapter registration failed: %d\n", int(registered));
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;
}
