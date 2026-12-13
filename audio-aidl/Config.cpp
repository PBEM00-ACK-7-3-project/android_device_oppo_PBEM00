/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "AHAL_Config"
#include "core-impl/Config.h"

#include <charconv>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <map>
#include <sys/stat.h>
#include <set>
#include <string_view>
#include <system/audio.h>
#include <tinyxml2.h>
#include <android-base/logging.h>
#include <media/stagefright/foundation/MediaDefs.h>

namespace aidl::android::hardware::audio::core {
namespace ac = ::aidl::android::media::audio::common;
namespace {
using Curve = ac::AudioHalVolumeCurve;
using Point = Curve::CurvePoint;
struct RawCurve { std::string reference; std::vector<Point> points; };
struct RawVolume { std::string stream; Curve::DeviceCategory category; RawCurve curve; };

bool number(std::string_view text, int* result) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return false;
    text.remove_prefix(first);
    text.remove_suffix(text.size() - text.find_last_not_of(" \t\r\n") - 1);
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), *result);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}
bool attributesAllowed(const tinyxml2::XMLElement* element,
                       std::initializer_list<std::string_view> allowed) {
    for (auto* attribute = element->FirstAttribute(); attribute; attribute = attribute->Next()) {
        bool found = false;
        for (const auto name : allowed) found |= name == attribute->Name();
        if (!found) return false;
    }
    return true;
}
bool readCurve(const tinyxml2::XMLElement* element, RawCurve* result) {
    if (const char* ref = element->Attribute("ref")) {
        if (!*ref) return false;
        result->reference = ref;
    }
    int previousIndex = -1, previousDb = std::numeric_limits<int>::min();
    for (auto* p = element->FirstChildElement(); p; p = p->NextSiblingElement()) {
        if (std::string_view(p->Name()) != "point" || !p->GetText() ||
            !attributesAllowed(p, {}) || p->FirstChildElement() || result->points.size() >= 101) return false;
        const std::string_view text(p->GetText());
        const auto comma = text.find(',');
        int index, attenuation;
        if (comma == std::string_view::npos || !number(text.substr(0, comma), &index) ||
            !number(text.substr(comma + 1), &attenuation) || index < 0 || index > 100 ||
            index <= previousIndex || attenuation > 0 || attenuation < previousDb) return false;
        result->points.push_back(Point{.index = static_cast<int8_t>(index), .attenuationMb = attenuation});
        previousIndex = index;
        previousDb = attenuation;
    }
    return result->reference.empty() ? result->points.size() >= 2 : result->points.empty();
}
bool category(const char* text, Curve::DeviceCategory* result) {
    if (!text) return false;
    static const std::map<std::string, Curve::DeviceCategory> values = {
        {"DEVICE_CATEGORY_HEADSET", Curve::DeviceCategory::HEADSET},
        {"DEVICE_CATEGORY_SPEAKER", Curve::DeviceCategory::SPEAKER},
        {"DEVICE_CATEGORY_EARPIECE", Curve::DeviceCategory::EARPIECE},
        {"DEVICE_CATEGORY_EXT_MEDIA", Curve::DeviceCategory::EXT_MEDIA},
        {"DEVICE_CATEGORY_HEARING_AID", Curve::DeviceCategory::HEARING_AID}};
    const auto found = values.find(text);
    if (found == values.end()) return false;
    *result = found->second;
    return true;
}
class VolumeReader {
  public:
    std::map<std::string, RawCurve> references;
    std::vector<RawVolume> volumes;
    bool load(const std::string& path, unsigned depth = 0, const std::string& boundary = {}) {
        if (depth > 16 || mLoaded.size() + mLoading.size() >= 64) return false;
        char* resolved = realpath(path.c_str(), nullptr);
        if (!resolved) return false;
        const std::string file(resolved);
        free(resolved);
        if (!boundary.empty() && file.compare(0, boundary.size(), boundary) != 0) return false;
        if (mLoading.count(file)) return false;
        if (mLoaded.count(file)) return true;
        struct stat info {};
        if (stat(file.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
            info.st_size <= 0 || info.st_size > 1024 * 1024) return false;
        mLoading.insert(file);
        tinyxml2::XMLDocument doc;
        if (doc.LoadFile(file.c_str()) != tinyxml2::XML_SUCCESS || doc.Error()) return false;
        const auto* root = doc.RootElement();
        if (!root || std::string_view(root->Name()) != "volumes" ||
            !attributesAllowed(root, {"xmlns:xi"})) return false;
        if (const char* ns = root->Attribute("xmlns:xi"); ns &&
            std::string_view(ns) != "http://www.w3.org/2001/XInclude") return false;
        for (auto* node = doc.FirstChild(); node; node = node->NextSibling()) {
            if (node->ToUnknown() || (node->ToElement() && node != root)) return false;
        }
        const auto directory = file.substr(0, file.rfind('/') + 1);
        const auto& includeBoundary = boundary.empty() ? directory : boundary;
        for (auto* element = root->FirstChildElement(); element; element = element->NextSiblingElement()) {
            const std::string_view name(element->Name());
            if (name == "xi:include" || name == "include") {
                const char* href = element->Attribute("href");
                // Vendor configuration includes are relative XML, never URLs or
                // paths escaping the selected directory.
                if (!href || !*href || href[0] == '/' ||
                    !attributesAllowed(element, {"href", "parse"}) || element->FirstChildElement() ||
                    (element->Attribute("parse") && std::string_view(element->Attribute("parse")) != "xml") ||
                    std::string_view(href).find(':') != std::string_view::npos ||
                    std::string_view(href).find('\\') != std::string_view::npos ||
                    std::string_view(href).find("..") != std::string_view::npos ||
                    !load(directory + href, depth + 1, includeBoundary)) return false;
            } else if (name == "reference") {
                const char* key = element->Attribute("name");
                RawCurve raw;
                if (!attributesAllowed(element, {"name", "ref"}) || !key || !*key ||
                    !readCurve(element, &raw) || !references.emplace(key, std::move(raw)).second) return false;
            } else if (name == "volume") {
                RawVolume volume;
                const char* stream = element->Attribute("stream");
                audio_stream_type_t parsed;
                if (!attributesAllowed(element, {"stream", "deviceCategory", "ref"}) ||
                    !stream || !audio_stream_type_from_string(stream, &parsed) ||
                    !category(element->Attribute("deviceCategory"), &volume.category) ||
                    !readCurve(element, &volume.curve)) return false;
                volume.stream = stream;
                volumes.push_back(std::move(volume));
            } else return false;
        }
        mLoading.erase(file);
        mLoaded.insert(file);
        return true;
    }
    bool resolve(const RawCurve& raw, std::vector<Point>* points, std::set<std::string> visiting = {}) const {
        if (raw.reference.empty()) { *points = raw.points; return !points->empty(); }
        if (visiting.size() >= 64 || !visiting.insert(raw.reference).second) return false;
        const auto found = references.find(raw.reference);
        return found != references.end() && resolve(found->second, points, std::move(visiting));
    }
  private:
    std::set<std::string> mLoading, mLoaded;
};
}  // namespace

bool Config::parseEngineConfig(const std::vector<std::string>& files, ac::AudioHalEngineConfig* result) {
    if (!result || files.empty()) return false;
    VolumeReader reader;
    for (const auto& file : files) if (!reader.load(file)) return false;
    if (reader.volumes.empty()) return false;
    // Validate unused definitions too, rather than masking a broken reference.
    for (const auto& [name, raw] : reader.references) {
        (void)name;
        std::vector<Point> points;
        if (!reader.resolve(raw, &points)) return false;
    }
    std::map<std::string, ac::AudioHalVolumeGroup> groups;
    for (const auto& volume : reader.volumes) {
        auto& group = groups[volume.stream];
        group.name = volume.stream;
        audio_stream_type_t stream;
        if (!audio_stream_type_from_string(volume.stream.c_str(), &stream)) return false;
        group.minIndex = stream < AUDIO_STREAM_PUBLIC_CNT ? ac::AudioHalVolumeGroup::INDEX_DEFERRED_TO_AUDIO_SERVICE : 0;
        group.maxIndex = stream < AUDIO_STREAM_PUBLIC_CNT ? ac::AudioHalVolumeGroup::INDEX_DEFERRED_TO_AUDIO_SERVICE : 100;
        for (const auto& curve : group.volumeCurves) if (curve.deviceCategory == volume.category) return false;
        Curve curve;
        curve.deviceCategory = volume.category;
        if (!reader.resolve(volume.curve, &curve.curvePoints)) return false;
        group.volumeCurves.push_back(std::move(curve));
    }
    ac::AudioHalEngineConfig config;
    // Empty strategies select Android's default engine strategies; volumeGroups
    // are mandatory and retain the real vendor curves above. CAP stays absent.
    for (auto& [name, group] : groups) { (void)name; config.volumeGroups.push_back(std::move(group)); }
    *result = std::move(config);
    return true;
}

Config::Config() {
    mValid = parseEngineConfig({"/vendor/etc/default_volume_tables.xml", "/vendor/etc/audio_policy_volumes.xml"}, &mEngineConfig);
    if (!mValid) LOG(ERROR) << "Required product volume configuration failed to parse";
}
ndk::ScopedAStatus Config::getEngineConfig(ac::AudioHalEngineConfig* result) {
    if (!mValid) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    *result = mEngineConfig;
    return ndk::ScopedAStatus::ok();
}
ndk::ScopedAStatus Config::getSurroundSoundConfig(SurroundSoundConfig* result) {
    // AOSP's default settings format families, not output-port capabilities.
    // Actual PCM/encoded port profiles remain independently constrained.
#define ENCODED_FORMAT(format) ac::AudioFormatDescription{.encoding = ::android::format}
#define SIMPLE_FORMAT(format) SurroundSoundConfig::SurroundFormatFamily{.primaryFormat = ENCODED_FORMAT(format)}
    static const SurroundSoundConfig config{.formatFamilies = {
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_AC3), SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_EAC3),
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DTS), SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DTS_HD),
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DTS_HD_MA), SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DTS_UHD_P1),
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DTS_UHD_P2), SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_DOLBY_TRUEHD),
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_EAC3_JOC),
        SurroundSoundConfig::SurroundFormatFamily{.primaryFormat = ENCODED_FORMAT(MEDIA_MIMETYPE_AUDIO_AAC_LC),
            .subFormats = {ENCODED_FORMAT(MEDIA_MIMETYPE_AUDIO_AAC_HE_V1), ENCODED_FORMAT(MEDIA_MIMETYPE_AUDIO_AAC_HE_V2),
                           ENCODED_FORMAT(MEDIA_MIMETYPE_AUDIO_AAC_ELD), ENCODED_FORMAT(MEDIA_MIMETYPE_AUDIO_AAC_XHE)}},
        SIMPLE_FORMAT(MEDIA_MIMETYPE_AUDIO_AC4)}};
#undef SIMPLE_FORMAT
#undef ENCODED_FORMAT
    *result = config;
    return ndk::ScopedAStatus::ok();
}
}  // namespace aidl::android::hardware::audio::core
