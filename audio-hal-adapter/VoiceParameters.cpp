// SPDX-License-Identifier: Apache-2.0
#include "VoiceParameters.h"
#include <limits>
#include <utility>

namespace pbem00::adapter {
namespace {
bool safe(std::string_view raw, size_t maximum) {
    return !raw.empty() && raw.size() <= maximum &&
        raw.find_first_of(std::string_view("\0\r\n", 3)) == std::string_view::npos;
}
bool number(std::string_view raw, uint32_t* value) {
    unsigned base = 10;
    if (raw.size() > 2 && raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) {
        base = 16;
        raw.remove_prefix(2);
    }
    if (raw.empty()) return false;
    uint32_t result = 0;
    for (char ch : raw) {
        unsigned digit;
        if (ch >= '0' && ch <= '9') digit = unsigned(ch - '0');
        else if (base == 16 && ch >= 'a' && ch <= 'f') digit = unsigned(ch - 'a') + 10;
        else if (base == 16 && ch >= 'A' && ch <= 'F') digit = unsigned(ch - 'A') + 10;
        else return false;
        if (digit >= base || result > (std::numeric_limits<uint32_t>::max() - digit) / base)
            return false;
        result = result * base + digit;
    }
    *value = result;
    return true;
}
bool decimal(std::string_view raw, uint32_t* value) {
    if (raw.empty()) return false;
    for (char ch : raw) if (ch < '0' || ch > '9') return false;
    return number(raw, value);
}
bool queryValue(std::string_view id, std::string_view raw) {
    uint32_t value = 0;
    if (id == "audio_mode")
        return decimal(raw, &value) && value <= uint32_t(std::numeric_limits<int32_t>::max());
    // Known stock query grammar: decimal VSID:state, entries, including a trailing comma.
    // Preserve the original value verbatim after validation; never synthesize state.
    bool voice = false, voice2 = false;
    size_t start = 0;
    for (;;) {
        const auto end = raw.find(',', start);
        const auto entry = raw.substr(start, end == raw.npos ? raw.size() - start : end - start);
        const auto colon = entry.find(':');
        uint32_t vsid = 0, state = 0;
        if (colon == entry.npos || !decimal(entry.substr(0, colon), &vsid) ||
            !decimal(entry.substr(colon + 1), &state) || state < 1 || state > 4) return false;
        if (vsid == kVoiceVsid) { if (voice) return false; voice = true; }
        else if (vsid == kVoice2Vsid) { if (voice2) return false; voice2 = true; }
        else return false;
        if (end == raw.npos || end + 1 == raw.size()) break;
        start = end + 1;
    }
    return voice || voice2;
}
}  // namespace
bool supportedGetId(std::string_view id) {
    return id == "audio_mode" || id == "all_call_states";
}
Result parseSet(std::string_view raw, std::vector<Parameter>* sync) {
    if (!sync || !safe(raw, kMaxRequestBytes)) return Result::Invalid;
    uint32_t vsid = 0, state = 0;
    bool haveVsid = false, haveState = false;
    size_t start = 0;
    for (;;) {
        const size_t end = raw.find(';', start);
        const auto token = raw.substr(start, end == raw.npos ? raw.size() - start : end - start);
        const size_t equals = token.find('=');
        if (equals == token.npos || equals == 0 || token.find('=', equals + 1) != token.npos)
            return Result::Invalid;
        const auto key = token.substr(0, equals);
        const auto text = token.substr(equals + 1);
        uint32_t value = 0;
        if (key != "vsid" && key != "call_state") return Result::Unsupported;
        if (!number(text, &value)) return Result::Invalid;
        if (key == "vsid") {
            if (haveVsid || (value != kVoiceVsid && value != kVoice2Vsid)) return Result::Invalid;
            vsid = value; haveVsid = true;
        } else {
            if (haveState || value < 1 || value > 4) return Result::Invalid;
            state = value; haveState = true;
        }
        if (end == raw.npos) break;
        start = end + 1;
    }
    if (!haveVsid || !haveState) return Result::Invalid;
    // Commit one complete canonical batch; never cache or expose a half pair.
    std::vector<Parameter> parsed{{"vsid", std::to_string(vsid)}, {"call_state", std::to_string(state)}};
    *sync = std::move(parsed);
    return Result::Ok;
}
Result parseGet(std::string_view raw, std::vector<std::string>* ids) {
    if (!ids || !safe(raw, kMaxRequestBytes)) return Result::Invalid;
    std::vector<std::string> parsed;
    size_t start = 0;
    for (;;) {
        const size_t end = raw.find(';', start);
        const auto token = raw.substr(start, end == raw.npos ? raw.size() - start : end - start);
        if (token.empty()) return Result::Invalid;
        if (!supportedGetId(token)) return Result::Unsupported;
        for (const auto& id : parsed) if (id == token) return Result::Invalid;
        parsed.emplace_back(token);
        if (end == raw.npos) break;
        start = end + 1;
    }
    *ids = std::move(parsed);
    return Result::Ok;
}
Result formatGet(const std::vector<Parameter>& parameters, std::string* raw) {
    if (!raw || parameters.empty() || parameters.size() > 2) return Result::Invalid;
    std::string formatted;
    for (size_t i = 0; i < parameters.size(); ++i) {
        const auto& p = parameters[i];
        if (!supportedGetId(p.id)) return Result::Unsupported;
        for (size_t j = 0; j < i; ++j) if (parameters[j].id == p.id) return Result::Invalid;
        if (!safe(p.value, kMaxResponseValueBytes) || p.value.find(';') != p.value.npos ||
            p.value.find('=') != p.value.npos || !queryValue(p.id, p.value)) return Result::Invalid;
        if (i) formatted += ';';
        formatted += p.id;
        formatted += '=';
        formatted += p.value; // Real VString value; ':'/',' including trailing comma preserved.
    }
    *raw = std::move(formatted);
    return Result::Ok;
}
}  // namespace pbem00::adapter
