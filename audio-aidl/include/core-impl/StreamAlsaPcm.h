/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <atomic>

#include <android-base/unique_fd.h>

#include "StreamAlsaBase.h"

namespace aidl::android::hardware::audio::core {

// One synchronous local PCM per stream.
// The FMQ worker is the sole PCM owner; the kernel ring supplies backpressure.
class StreamAlsaPcm : public StreamAlsaBase {
  public:
    StreamAlsaPcm(StreamContext* context, const Metadata& metadata, int readWriteRetries);
    ~StreamAlsaPcm();

    ::android::status_t standby() override;
    ::android::status_t start() override;
    ::android::status_t transfer(void* buffer, size_t frameCount, size_t* actualFrameCount,
                                 int32_t* latencyMs) override;
    void shutdown() override;

  protected:
    // Binder must be able to interrupt poll without taking the stream/route lock.
    void cancelIo() noexcept;
    bool ioCancelled() const noexcept { return mClosing.load(std::memory_order_acquire); }
    ::android::status_t teardownIo();  // Caller excludes all transfer/start operations.

    virtual void beforePlaybackEnqueue() noexcept {}
    virtual uint64_t playbackStopGeneration() const noexcept { return 0; }
    virtual bool playbackNeedsFinalStop() const noexcept { return true; }
    virtual void afterPlaybackStopped(uint64_t, bool) noexcept {}
    virtual void beforePcmWrite(size_t, const void*, size_t) noexcept {}
    virtual void afterPcmWrite(bool) noexcept {}
    virtual void afterPcmRead(size_t, size_t) noexcept {}
    virtual void onPcmDiscontinuity() noexcept {}

  private:
    ::android::status_t waitForPcm(int fd, int64_t deadlineNs) const;
    // Per stream, never recycled on route switch or standby. Close is terminal.
    const ::android::base::unique_fd mCancelFd;
    std::atomic<bool> mClosing{false};
    bool mFirstBurst = false;  // Only a new local PCM open arms the startup budget.
    size_t mPrimingFrames = 0;  // Worker only; before the playback start threshold.
};

}  // namespace aidl::android::hardware::audio::core
