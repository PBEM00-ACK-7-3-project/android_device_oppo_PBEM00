// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "NativeBackend.h"
#include <cerrno>

namespace pbem00::audio::effects {
struct FmqResult {
    int error = 0;
    size_t consumed = 0; // actual committed queue elements, not native frames
    size_t produced = 0;
    bool transaction = false;
};
// Queue abstraction is instantiated with real Android DataMQ in NativeEffect.
// Host tests substitute only queue storage; the transaction and native backend
// below are the production implementation. Caller preflights status queue space.
template <typename Queue>
FmqResult processFmq(NativeBackend& backend, Queue& input, Queue& output,
                     float* in, float* out, size_t capacity, uint32_t blockRateDivisor,
                     const float* monoReference = nullptr) {
    const size_t samples = input.availableToRead();
    if (!samples) return {};
    const auto config = backend.config();
    const size_t quantum = blockRateDivisor ?
        (config.rate / blockRateDivisor) * config.channels : config.channels;
    if (!config.channels || !quantum || samples > capacity || samples % quantum ||
        (blockRateDivisor && samples != capacity))
        return {-EINVAL, 0, 0, true};
    if (output.availableToWrite() < samples) return {-ENOSPC, 0, 0, true};
    typename Queue::MemTransaction transaction;
    if (!input.beginRead(samples, &transaction) || !transaction.copyFrom(in, 0, samples))
        return {-ENODATA, 0, 0, true};
    const auto native = backend.processPeriod(in, out, samples, monoReference);
    FmqResult result{native.error, 0, 0, true};
    if (native.consumed > samples || native.produced > samples)
        return {-EPROTO, 0, 0, true};
    if (native.consumed) {
        if (!input.commitRead(native.consumed)) return {-ENODATA, 0, 0, true};
        result.consumed = native.consumed;
    }
    // On failed native periods do not publish a partially processed prefix as
    // valid audio. Consumed still records already-committed successful blocks.
    if (!native.error && native.produced) {
        if (!output.write(out, native.produced)) result.error = -ENODATA;
        else result.produced = native.produced;
    }
    return result;
}
} // namespace pbem00::audio::effects
