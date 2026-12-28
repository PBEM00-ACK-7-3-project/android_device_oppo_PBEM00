// SPDX-License-Identifier: Apache-2.0

#include <aidl/android/hardware/power/BnPower.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace aidl::android::hardware::power {

using ndk::ScopedAStatus;

// Frequency decisions belong to schedutil and MSM devfreq. Do not advertise
// hint sessions, telemetry, or boosts without an implementation behind them.
class Power final : public BnPower {
  public:
    ScopedAStatus getSupportInfo(SupportInfo* info) override {
        // Includes the non-null headroom and compositionData parcelables
        // required by HintManagerService even on devices without ADPF.
        *info = SupportInfo{};
        return ScopedAStatus::ok();
    }

    ScopedAStatus isModeSupported(Mode, bool* supported) override {
        *supported = false;
        return ScopedAStatus::ok();
    }

    ScopedAStatus isBoostSupported(Boost, bool* supported) override {
        *supported = false;
        return ScopedAStatus::ok();
    }

    ScopedAStatus setMode(Mode, bool) override { return ScopedAStatus::ok(); }
    ScopedAStatus setBoost(Boost, int32_t) override { return ScopedAStatus::ok(); }

    ScopedAStatus getHintSessionPreferredRate(int64_t*) override { return unsupported(); }

    ScopedAStatus createHintSession(int32_t, int32_t, const std::vector<int32_t>&, int64_t,
                                    std::shared_ptr<IPowerHintSession>*) override {
        return unsupported();
    }

    ScopedAStatus createHintSessionWithConfig(int32_t, int32_t, const std::vector<int32_t>&,
                                              int64_t, SessionTag, SessionConfig*,
                                              std::shared_ptr<IPowerHintSession>*) override {
        return unsupported();
    }

    ScopedAStatus getSessionChannel(int32_t, int32_t, ChannelConfig*) override {
        return unsupported();
    }

    ScopedAStatus closeSessionChannel(int32_t, int32_t) override { return ScopedAStatus::ok(); }

    ScopedAStatus getCpuHeadroom(const CpuHeadroomParams&, CpuHeadroomResult*) override {
        return unsupported();
    }

    ScopedAStatus getGpuHeadroom(const GpuHeadroomParams&, GpuHeadroomResult*) override {
        return unsupported();
    }

    ScopedAStatus sendCompositionData(const std::vector<CompositionData>&) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus sendCompositionUpdate(const CompositionUpdate&) override {
        return ScopedAStatus::ok();
    }

  private:
    static ScopedAStatus unsupported() {
        return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
};

}  // namespace aidl::android::hardware::power

int main() {
    using aidl::android::hardware::power::Power;
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto power = ndk::SharedRefBase::make<Power>();
    const std::string name = std::string(Power::descriptor) + "/default";
    const auto status = AServiceManager_addService(power->asBinder().get(), name.c_str());
    if (status != STATUS_OK) {
        __android_log_print(ANDROID_LOG_ERROR, "PowerHAL", "Cannot register %s: %d",
                            name.c_str(), status);
        return EXIT_FAILURE;
    }
    __android_log_print(ANDROID_LOG_INFO, "PowerHAL", "Registered %s V%d (kernel governors)",
                        name.c_str(), Power::version);
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
