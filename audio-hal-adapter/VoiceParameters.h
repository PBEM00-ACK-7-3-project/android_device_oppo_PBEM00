// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pbem00::adapter {
inline constexpr uint32_t kVoiceVsid = 0x11c05000;
inline constexpr uint32_t kVoice2Vsid = 0x11dc5000;
inline constexpr size_t kMaxRequestBytes = 4096;
inline constexpr size_t kMaxResponseValueBytes = 1024;
// Pure translation: no retained call state, HAL calls, or partially committed outputs.
struct Parameter {
    std::string id;
    std::string value;
    bool operator==(const Parameter&) const = default;
};
enum class Result { Ok, Invalid, Unsupported };
Result parseSet(std::string_view raw, std::vector<Parameter>* sync);
Result parseGet(std::string_view raw, std::vector<std::string>* ids);
Result formatGet(const std::vector<Parameter>& parameters, std::string* raw);
bool supportedGetId(std::string_view id);
}  // namespace pbem00::adapter
