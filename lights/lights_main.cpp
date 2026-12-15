/*
 * AIDL lights HAL for a single sysfs panel backlight.
 * Prefer known backlight names, then scan /sys/class/backlight for
 * panels whose backlight device is named after the DSI host.
 */

#define LOG_TAG "android.hardware.lights-service.sysfs"

#include <aidl/android/hardware/light/BnLights.h>
#include <aidl/android/hardware/light/HwLight.h>
#include <aidl/android/hardware/light/HwLightEffect.h>
#include <aidl/android/hardware/light/HwLightState.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <dirent.h>

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace aidl {
namespace android {
namespace hardware {
namespace light {

namespace {

const char* kBacklightClassDir = "/sys/class/backlight";
const char* kFixedBacklights[] = {"backlight", "panel0-backlight"};

uint32_t readMaxBrightness(const std::string& dir) {
    std::ifstream f(dir + "/max_brightness");
    std::string s;
    if (std::getline(f, s)) {
        uint32_t v = 0;
        const char* end = s.data() + s.size();
        const auto result = std::from_chars(s.data(), end, v);
        if (result.ec == std::errc{} && result.ptr == end && v > 0) return v;
    }
    return 255;  // Missing or invalid max_brightness.
}

std::vector<std::string> listBacklightDirs() {
    std::vector<std::string> names;
    DIR* d = opendir(kBacklightClassDir);
    if (!d) return names;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        // Only directories that expose a brightness node qualify.
        std::string p = std::string(kBacklightClassDir) + "/" + e->d_name + "/brightness";
        std::ifstream f(p);
        if (f.good()) names.push_back(e->d_name);
    }
    closedir(d);
    return names;
}

// All candidates, fixed names first so ordering is deterministic.
std::vector<std::string> candidateBacklights() {
    std::vector<std::string> names;
    for (const char* n : kFixedBacklights) {
        std::string p = std::string(kBacklightClassDir) + "/" + n + "/brightness";
        std::ifstream f(p);
        if (f.good()) names.push_back(n);
    }
    for (const auto& n : listBacklightDirs()) {
        bool dup = false;
        for (const auto& k : names)
            if (k == n) { dup = true; break; }
        if (!dup) names.push_back(n);
    }
    return names;
}

bool writeInt(const std::string& path, uint32_t value) {
    std::ofstream f(path);
    if (!f.is_open()) {
        ALOGE("open %s failed: %s", path.c_str(), strerror(errno));
        return false;
    }
    f << value;
    f.close();  // A buffered sysfs write can fail at close.
    if (!f) {
        ALOGE("write %s failed: %s", path.c_str(), strerror(errno));
        return false;
    }
    return true;
}

}  // namespace

class Lights : public BnLights {
  public:
    Lights() {
        auto names = candidateBacklights();
        if (names.empty()) {
            ALOGW("no /sys/class/backlight node found yet; HAL reports empty list");
            return;
        }
        // Single physical backlight on this device: expose only the first
        // so framework slider maps 1:1 without multi-light interpolation.
        for (size_t i = 0; i < names.size(); ++i) {
            std::string dir = std::string(kBacklightClassDir) + "/" + names[i];
            ALOGI("backlight candidate %zu: %s max=%u", i, names[i].c_str(),
                  readMaxBrightness(dir));
        }
        mDir = std::string(kBacklightClassDir) + "/" + names[0];
        mMax = readMaxBrightness(mDir);
        ALOGI("using backlight: %s (max=%u)", mDir.c_str(), mMax);

        HwLight l;
        l.id = 0;
        l.ordinal = 0;
        l.type = LightType::BACKLIGHT;
        l.minUpdatePeriodMillis = 0;  // sysfs provides no timing guarantee for effects.
        mLights.push_back(l);
    }

    ndk::ScopedAStatus setLightState(int32_t in_id,
                                     const HwLightState& in_state) override {
        if (mDir.empty() || in_id != 0) {
            ALOGW("setLightState rejected id=%d dir=%s", in_id, mDir.c_str());
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        // ARGB -> brightness per the AIDL contract (alpha ignored).
        int b = ((77 * ((in_state.color >> 16) & 0xff)) +
                 (150 * ((in_state.color >> 8) & 0xff)) +
                 (29 * (in_state.color & 0xff))) >> 8;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        // Scale 0..255 onto the panel's 0..max range; 0 must stay 0.
        const uint32_t v = static_cast<uint32_t>((static_cast<uint64_t>(b) * mMax) / 255);
        if (!writeInt(mDir + "/brightness", v)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_TRANSACTION_FAILED);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getLights(std::vector<HwLight>* out) override {
        *out = mLights;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setLightEffects(const std::vector<HwLightEffect>& effects) override {
        if (effects.empty()) return ndk::ScopedAStatus::ok();
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

  private:
    std::string mDir;
    uint32_t mMax = 255;
    std::vector<HwLight> mLights;
};

}  // namespace light
}  // namespace hardware
}  // namespace android
}  // namespace aidl

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto lights = ndk::SharedRefBase::make<aidl::android::hardware::light::Lights>();
    const std::string instance =
            std::string(aidl::android::hardware::light::ILights::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(),
                                                        instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("AServiceManager_addService failed: %d", status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;  // not reached
}
