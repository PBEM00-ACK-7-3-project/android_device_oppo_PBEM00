/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <chrono>
#include <thread>
#include <tinyalsa/mixer.h>

namespace aidl::android::hardware::audio::core::alsa {
// Modules may register card 0 after class hal starts. Bound each failed-open
// attempt to 1.9 seconds; callers retain the ability to retry on a later request.
// A successful, cached mixer never takes this slow path.
inline struct mixer* openMixerWithRetry(int card) {
    for (unsigned attempt = 0; attempt < 20; ++attempt) {
        if (auto* result = mixer_open(card)) return result;
        if (attempt != 19) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return nullptr;
}
}  // namespace aidl::android::hardware::audio::core::alsa
