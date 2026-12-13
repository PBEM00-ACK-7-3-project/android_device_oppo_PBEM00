/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "AHAL_RoutingMap"
#include "RoutingMap.h"
#include "BtOffloadController.h"
#include "alsa/MixerOpen.h"
#include <tinyalsa/asoundlib.h>
#include <tinyxml2.h>
#include <android-base/logging.h>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <cmath>
#include <algorithm>
#include <sstream>

namespace aidl::android::hardware::audio::core::pbem00 {
namespace ad = ::aidl::android::media::audio::common;
namespace {
bool isSco(const std::string& name) { return name == "bt-sco-rx" || name == "bt-sco-tx"; }
bool isBt(const std::string& name) { return isSco(name) || name == "bt-a2dp-offload"; }
constexpr const char* kEncoder = "SLIM_7_RX Encoder Config";
bool parsePositiveList(const char* text, std::vector<int>* result) {
    if (!text) return false;
    std::istringstream stream(text);
    int value;
    while (stream >> value) {
        if (value <= 0 || std::find(result->begin(), result->end(), value) != result->end()) return false;
        result->push_back(value);
    }
    return stream.eof() && !result->empty();
}
bool contains(const std::vector<int>& values, int value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}
}
RoutingMap& RoutingMap::getInstance() { static RoutingMap instance; return instance; }
bool RoutingMap::load(const std::string& path) {
    std::lock_guard lock(mLock);
    if (mLoaded) return true;
    tinyxml2::XMLDocument doc;
    if (doc.LoadFile(path.c_str()) != tinyxml2::XML_SUCCESS) return false;
    const auto* root = doc.FirstChildElement("audioRoutingMap");
    if (!root) return false;
    std::vector<RouteEntry> entries;
    for (auto* dev = root->FirstChildElement("device"); dev; dev = dev->NextSiblingElement("device")) {
        RouteEntry entry;
        const char* name = dev->Attribute("name");
        const char* dir = dev->Attribute("dir");
        if (!name || !*name || !dir || (std::string(dir) != "in" && std::string(dir) != "out")) return false;
        entry.name = name;
        if (std::any_of(entries.begin(), entries.end(), [&](const auto& item) { return item.name == name; }) ||
            dev->QueryIntAttribute("pcm", &entry.pcm) != tinyxml2::XML_SUCCESS || entry.pcm < 0 ||
            (dev->Attribute("card") && dev->QueryIntAttribute("card", &entry.card) != tinyxml2::XML_SUCCESS) ||
            entry.card != 0 || !parsePositiveList(dev->Attribute("rates"), &entry.sampleRates) ||
            !parsePositiveList(dev->Attribute("channels"), &entry.channelCounts)) return false;
        entry.input = std::string(dir) == "in";
        for (auto* ctrl = dev->FirstChildElement("ctrl"); ctrl; ctrl = ctrl->NextSiblingElement("ctrl")) {
            const char* cname = ctrl->Attribute("name");
            const char* value = ctrl->Attribute("value");
            const char* off = ctrl->Attribute("off");
            if (!cname || !*cname || !value || !*value || (off && !*off) ||
                std::any_of(entry.ctrls.begin(), entry.ctrls.end(), [&](const auto& item) { return item.name == cname; })) return false;
            entry.ctrls.push_back({cname, value, off ? off : ""});
        }
        if (entry.ctrls.empty()) return false;
        entries.push_back(std::move(entry));
    }
    if (entries.empty()) return false;
    mEntries = std::move(entries);
    mLoaded = true;
    return true;
}
const RouteEntry* RoutingMap::find(const std::string& name) const {
    for (const auto& entry : mEntries) if (entry.name == name) return &entry;
    return nullptr;
}
bool RoutingMap::ensureMixer(int card) {
    if (mMixer && mMixerCard == card) return true;
    if (mMixer) mixer_close(static_cast<mixer*>(mMixer));
    mMixer = mixer_open(card);
    mMixerCard = card;
    if (!mMixer) LOG(ERROR) << "mixer_open failed for card " << card;
    return mMixer != nullptr;
}
bool RoutingMap::prepareMixer(int card) {
    std::lock_guard lock(mLock);
    if (mMixer && mMixerCard == card) return true;
    if (mMixer) mixer_close(static_cast<mixer*>(mMixer));
    mMixer = alsa::openMixerWithRetry(card);
    mMixerCard = card;
    return mMixer != nullptr;
}
bool RoutingMap::setControl(const std::string& name, const std::string& value) {
    std::lock_guard lock(mLock);
    if (!ensureMixer(0)) return false;
    auto* ctl = mixer_get_ctl_by_name(static_cast<mixer*>(mMixer), name.c_str());
    if (!ctl) { LOG(ERROR) << "Missing required mixer control " << name; return false; }
    if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
        if (mixer_ctl_set_enum_by_string(ctl, value.c_str()) == 0) return true;
    } else {
        char* end = nullptr;
        errno = 0;
        const long number = strtol(value.c_str(), &end, 0);
        if (errno || !end || *end || number < std::numeric_limits<int>::min() ||
            number > std::numeric_limits<int>::max()) return false;
        for (unsigned i = 0; i < mixer_ctl_get_num_values(ctl); ++i) {
            if (mixer_ctl_set_value(ctl, i, number) != 0) {
                LOG(ERROR) << "Set mixer control failed " << name;
                return false;
            }
        }
        return true;
    }
    LOG(ERROR) << "Set mixer enum failed " << name << "=" << value;
    return false;
}
bool RoutingMap::apply(const RouteEntry& entry, bool* rollbackOk) {
    *rollbackOk = true;
    if (!ensureMixer(entry.card)) return false;
    // Snapshot before the first write. MUX enums and signed gains cannot be
    // rolled back by writing a guessed string "0".
    struct Saved { struct mixer_ctl* ctl; std::vector<int> values; };
    std::vector<Saved> saved;
    for (const auto& ctrl : entry.ctrls) {
        auto* ctl = mixer_get_ctl_by_name(static_cast<mixer*>(mMixer), ctrl.name.c_str());
        if (!ctl) return false;
        Saved item{ctl, {}};
        for (unsigned i = 0; i < mixer_ctl_get_num_values(ctl); ++i) {
            // Existing route controls are nonnegative BOOL/INT/ENUM values.
            const int value = mixer_ctl_get_value(ctl, i);
            if (value < 0) return false;
            item.values.push_back(value);
        }
        saved.push_back(std::move(item));
    }
    for (size_t i = 0; i < entry.ctrls.size(); ++i) {
        if (!setControl(entry.ctrls[i].name, entry.ctrls[i].value)) {
            // Include the failing control: multi-value writes can fail midway.
            for (size_t n = i + 1; n > 0; --n) {
                const auto& item = saved[n - 1];
                for (unsigned v = 0; v < item.values.size(); ++v) {
                    if (mixer_ctl_set_value(item.ctl, v, item.values[v]) != 0) {
                        *rollbackOk = false;
                        LOG(ERROR) << "Mixer rollback failed for " << entry.ctrls[n - 1].name;
                    }
                }
            }
            return false;
        }
    }
    return true;
}
bool RoutingMap::revoke(const RouteEntry& entry, const void* excludedOwner) {
    bool ok = true;
    for (auto it = entry.ctrls.rbegin(); it != entry.ctrls.rend(); ++it) {
        if (it->offValue.empty()) continue;  // Calibration values are not connectivity.
        bool used = false;
        for (const auto& [owner, active] : mOwners) {
            if (owner == excludedOwner) continue;
            const auto* route = find(active.name);
            if (route) for (const auto& ctrl : route->ctrls) if (ctrl.name == it->name) used = true;
        }
        if (!used) ok = setControl(it->name, it->offValue) && ok;
    }
    return ok;
}
bool RoutingMap::writeBytes(const std::string& name, const void* data, size_t size) {
    std::lock_guard lock(mLock);
    if (!ensureMixer(0)) return false;
    auto* ctl = mixer_get_ctl_by_name(static_cast<mixer*>(mMixer), name.c_str());
    if (!ctl || mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_BYTE ||
        mixer_ctl_get_num_values(ctl) != size || mixer_ctl_set_array(ctl, data, size) != 0) {
        LOG(ERROR) << "Failed exact-size byte control " << name << " (" << size << ")";
        return false;
    }
    return true;
}
std::string RoutingMap::routeName(const ad::AudioDevice& device) {
    if (device.type.connection == ad::AudioDeviceDescription::CONNECTION_BT_A2DP) {
        switch (device.type.type) {
            case ad::AudioDeviceType::OUT_DEVICE:
            case ad::AudioDeviceType::OUT_HEADPHONE:
            case ad::AudioDeviceType::OUT_SPEAKER: return "bt-a2dp-offload";
            default: return {};
        }
    }
    if (device.type.connection == ad::AudioDeviceDescription::CONNECTION_BT_SCO) {
        switch (device.type.type) {
            case ad::AudioDeviceType::IN_HEADSET: return "bt-sco-tx";
            case ad::AudioDeviceType::OUT_DEVICE:
            case ad::AudioDeviceType::OUT_HEADSET:
            case ad::AudioDeviceType::OUT_CARKIT: return "bt-sco-rx";
            default: return {};
        }
    }
    if (!device.type.connection.empty() &&
        device.type.connection != ad::AudioDeviceDescription::CONNECTION_ANALOG) return {};
    if (device.type.connection == ad::AudioDeviceDescription::CONNECTION_ANALOG &&
        device.type.type != ad::AudioDeviceType::OUT_HEADPHONE &&
        device.type.type != ad::AudioDeviceType::OUT_HEADSET &&
        device.type.type != ad::AudioDeviceType::IN_HEADSET) return {};
    switch (device.type.type) {
        case ad::AudioDeviceType::OUT_SPEAKER_EARPIECE: return "earpiece";
        case ad::AudioDeviceType::OUT_SPEAKER:
        case ad::AudioDeviceType::OUT_SPEAKER_SAFE: return "speaker";
        case ad::AudioDeviceType::OUT_HEADPHONE:
        case ad::AudioDeviceType::OUT_HEADSET: return "headphone";
        case ad::AudioDeviceType::IN_MICROPHONE: return "builtin-mic";
        case ad::AudioDeviceType::IN_MICROPHONE_BACK: return "back-mic";
        case ad::AudioDeviceType::IN_HEADSET: return "headset-mic";
        default: return {};
    }
}
bool RoutingMap::configureSco(bool enabled, int rate, float volume) {
    std::lock_guard lock(mLock);
    if ((rate != 8000 && rate != 16000) || !std::isfinite(volume) || volume < 0 || volume > 1) return false;
    for (const auto& [owner, active] : mOwners) {
        (void)owner;
        if (isSco(active.name) && rate != active.sampleRate) return false;
        if (enabled && active.name == "bt-a2dp-offload") return false;
    }
    mScoEnabled = enabled;
    mScoRate = rate;
    mScoVolume = volume;
    return true;
}
bool RoutingMap::scoReady(int rate) {
    std::lock_guard lock(mLock);
    return mScoEnabled && mScoRate == rate;
}
float RoutingMap::scoVolume() { std::lock_guard lock(mLock); return mScoVolume; }
bool RoutingMap::acquire(const void* owner, const ad::AudioDevice& device, int rate, int channels) {
    std::lock_guard lock(mLock);
    std::string name = routeName(device);
    if ((name == "builtin-mic" || name == "back-mic") && channels == 2) name = "builtin-mic-stereo";
    if (!owner || name.empty()) {
        LOG(ERROR) << "Unsupported primary route (no physical backend)";
        return false;
    }
    if (auto found = mOwners.find(owner); found != mOwners.end()) {
        return !found->second.cleanupPending && found->second.name == name &&
               found->second.sampleRate == rate && found->second.channels == channels;
    }
    const auto* entry = find(name);
    if (!entry || !contains(entry->sampleRates, rate) || !contains(entry->channelCounts, channels)) return false;
    bool sameRoute = false, existingBt = false;
    for (const auto& [other, active] : mOwners) {
        (void)other;
        // A partial cleanup is not an active route to share or overwrite.
        if (active.cleanupPending) return false;
        if (active.name == name && (active.sampleRate != rate || active.channels != channels)) return false;
        sameRoute |= active.name == name;
        existingBt |= isBt(active.name);
        const auto* otherEntry = find(active.name);
        if (otherEntry && otherEntry->input == entry->input) {
            for (const auto& ctrl : entry->ctrls) for (const auto& used : otherEntry->ctrls) {
                if (ctrl.name == used.name && ctrl.value != used.value) return false;
            }
        }
        if (isBt(name) && isBt(active.name) &&
            (isSco(name) != isSco(active.name) || rate != active.sampleRate)) return false;
        // One FE per direction: don't reroute live local audio behind its back.
        const auto* activeEntry = find(active.name);
        if (activeEntry && activeEntry->input == entry->input && activeEntry->pcm == entry->pcm &&
            active.name != name) return false;
    }
    if (isSco(name) && (!mScoEnabled || rate != mScoRate)) return false;
    const bool preparingBt = isBt(name) && !existingBt;
    if (preparingBt) {
        bool ok = setControl("BT SampleRate", std::to_string(rate));
        if (ok && name == "bt-a2dp-offload") {
            ok = setControl("SLIM7_RX ADM Channels", "Two") &&
                 setControl("AFE Input Channels", "Two") &&
                 setControl("AFE Input Bit Format", "S16_LE") &&
                 setControl("AFE Scrambler Mode", "0") &&
                 BtOffloadController::getInstance().applyEncConfig();
        } else if (ok) {
            const uint8_t clear[36] = {};
            ok = writeBytes(kEncoder, clear, sizeof(clear)) &&
                 setControl("SLIM7_RX ADM Channels", "One") &&
                 setControl("AFE Input Channels", "Zero");
        }
        if (!ok) {
            mOwners.emplace(owner, ActiveRoute{name, rate, channels, true});
            return false;
        }
    }
    bool rollbackOk = true;
    if (!sameRoute && !apply(*entry, &rollbackOk)) {
        if (!rollbackOk || preparingBt) mOwners.emplace(owner, ActiveRoute{name, rate, channels, true});
        return false;
    }
    mOwners.emplace(owner, ActiveRoute{name, rate, channels});
    return true;
}
bool RoutingMap::release(const void* owner) {
    std::lock_guard lock(mLock);
    auto found = mOwners.find(owner);
    if (found == mOwners.end()) return true;
    const std::string name = found->second.name;
    const auto* entry = find(name);
    bool ok = entry && revoke(*entry, owner);
    bool btRemains = false;
    for (const auto& [other, active] : mOwners) {
        if (other != owner) btRemains |= isBt(active.name);
    }
    if (isBt(name) && !btRemains) {
        const uint8_t clear[36] = {};
        ok = writeBytes(kEncoder, clear, sizeof(clear)) && ok;
        ok = setControl("AFE Input Channels", "Zero") && ok;
        ok = setControl("SLIM7_RX ADM Channels", "Zero") && ok;
    }
    if (ok) {
        mOwners.erase(found);
    } else {
        found->second.cleanupPending = true;
        LOG(ERROR) << "Route cleanup incomplete; reservation retained for " << name;
    }
    return ok;
}
}  // namespace aidl::android::hardware::audio::core::pbem00
