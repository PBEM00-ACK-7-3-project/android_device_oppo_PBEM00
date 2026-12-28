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

#define LOG_TAG "AHAL_StreamAlsaPcm"
#include <Log.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <poll.h>
#include <sys/eventfd.h>
#include <utils/SystemClock.h>

#include "core-impl/StreamAlsaPcm.h"

namespace aidl::android::hardware::audio::core {
namespace {
constexpr int kMaxNoProgress = 8;  // Includes spurious readiness and signal storms.
constexpr int64_t kNsPerMs = 1000000;
}  // namespace

StreamAlsaPcm::StreamAlsaPcm(StreamContext* context, const Metadata& metadata,
                              int readWriteRetries)
    : StreamAlsaBase(context, metadata, readWriteRetries),
      mCancelFd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {}

StreamAlsaPcm::~StreamAlsaPcm() {
    cancelIo();
    cleanupWorker();
}

void StreamAlsaPcm::cancelIo() noexcept {
    if (mClosing.exchange(true, std::memory_order_acq_rel) || mCancelFd.get() < 0) return;
    // Level-triggered and never drained: cancellation cannot race entry into poll.
    for (int i = 0; i < kMaxNoProgress; ++i) {
        if (eventfd_write(mCancelFd.get(), 1) == 0 || errno != EINTR) return;
    }
}

::android::status_t StreamAlsaPcm::standby() {
    return teardownIo();
}

::android::status_t StreamAlsaPcm::start() {
    if (ioCancelled()) return ::android::DEAD_OBJECT;
    if (!mAlsaDeviceProxies.empty()) return ::android::OK;
    if (!mConfig || mCancelFd.get() < 0 || !mBufferSizeFrames || mBufferSizeFrames > INT_MAX ||
        !mFrameSizeBytes || mSampleRate <= 0) return ::android::NO_INIT;

    // ModulePrimary accepts exactly one device and exposes no async local mix port.
    // Do not partially feed a fan-out or block an async stream if that ever changes.
    const auto devices = getDeviceProfiles();
    if (devices.size() != 1 || getContext().getAsyncCallback()) return ::android::INVALID_OPERATION;
    const auto& device = devices.front();
    if (device.isExternal || device.card < 0 || device.device < 0 ||
        device.direction != (mIsInput ? PCM_IN : PCM_OUT)) return ::android::BAD_VALUE;

    // proxy_open cannot expose XRUNs or make the data wait interruptible.
    alsa::DeviceProxy owner(device);
    auto* proxy = owner.get();
    pcm_config requested{};
    requested.channels = mConfig->channels;
    requested.format = mConfig->format;
    requested.rate = mSampleRate;
    if (!profile_fill_builtin_device_info(owner.getProfile(), &requested, mBufferSizeFrames) ||
        proxy_prepare_from_default_config(proxy, owner.getProfile()) != 0) return ::android::NO_INIT;
    auto& config = proxy->alsa_config;
    if (proxy->frame_size != mFrameSizeBytes) return ::android::BAD_VALUE;
    // Q6ASM constrains both period and ring to multiples of 480 frames. The
    // FMQ burst need not be a multiple; tinyalsa uses the requested ring when
    // calculating availability even after HW_PARAMS refines a period.
    constexpr unsigned kPeriodFrames = 480;
    config.period_size = kPeriodFrames;
    config.period_count = std::clamp<size_t>(mBufferSizeFrames / kPeriodFrames, 2, 8);
    config.start_threshold = mIsInput ? 1 : kPeriodFrames;
    config.stop_threshold = config.period_size * config.period_count;
    proxy->pcm = pcm_open(device.card, device.device,
                          device.direction | PCM_MONOTONIC | PCM_NONBLOCK | PCM_NORESTART, &config);
    if (!proxy->pcm || !pcm_is_ready(proxy->pcm)) {
        LOG(ERROR) << __func__ << ": PCM open failed for " << device.card << ":" << device.device
                   << ": " << (proxy->pcm ? pcm_get_error(proxy->pcm) : "no handle");
        return ::android::NO_INIT;
    }
    const auto* hw = pcm_get_config(proxy->pcm);
    if (!hw || hw->period_size != config.period_size || hw->period_count != config.period_count ||
        hw->rate != requested.rate ||
        hw->format != requested.format || hw->channels != requested.channels ||
        pcm_frames_to_bytes(proxy->pcm, 1) != mFrameSizeBytes || pcm_get_poll_fd(proxy->pcm) < 0)
        return ::android::NO_INIT;
    if (ioCancelled()) return ::android::DEAD_OBJECT;
    if (pcm_prepare(proxy->pcm) != 0) return ::android::NO_INIT;
    if (ioCancelled()) return ::android::DEAD_OBJECT;
    mFirstBurst = true;
    mPrimingFrames = mIsInput ? 0 : hw->start_threshold;
    mAlsaDeviceProxies.push_back(std::move(owner));
    return ::android::OK;
}

::android::status_t StreamAlsaPcm::waitForPcm(int fd, int64_t deadlineNs) const {
    const short ready = mIsInput ? POLLIN : POLLOUT;
    pollfd fds[] = {{fd, ready, 0}, {mCancelFd.get(), POLLIN, 0}};
    for (int i = 0; i < kMaxNoProgress; ++i) {
        if (ioCancelled()) return ::android::DEAD_OBJECT;
        const int64_t left = deadlineNs - ::android::uptimeNanos();
        if (left <= 0) return ::android::TIMED_OUT;
        const int rc = poll(fds, 2, (left + kNsPerMs - 1) / kNsPerMs);
        if (rc < 0 && errno == EINTR) continue;
        if (ioCancelled() || (rc > 0 && fds[1].revents)) return ::android::DEAD_OBJECT;
        if (rc == 0) return ::android::TIMED_OUT;
        if (rc < 0 || (fds[0].revents & (POLLHUP | POLLNVAL))) return ::android::INVALID_OPERATION;
        // POLLERR alone does not distinguish XRUN from disconnect. Let the
        // nonblocking frame ioctl report the actual error with NORESTART set.
        if (fds[0].revents & (ready | POLLERR)) return ::android::OK;
    }
    return ::android::INVALID_OPERATION;
}

::android::status_t StreamAlsaPcm::transfer(void* buffer, size_t frameCount,
                                        size_t* actualFrameCount, int32_t* latencyMs) {
    *actualFrameCount = 0;
    if (ioCancelled()) return ::android::DEAD_OBJECT;
    if (!frameCount) return ::android::OK;
    if (mAlsaDeviceProxies.size() != 1) return ::android::NO_INIT;
    if (!buffer || frameCount > mBufferSizeFrames || frameCount > SIZE_MAX / mFrameSizeBytes)
        return ::android::BAD_VALUE;
    auto* proxy = mAlsaDeviceProxies.front().get();
    auto* pcm = proxy->pcm;
    const auto* hw = pcm_get_config(pcm);
    const int64_t ring = int64_t(hw->period_size) * hw->period_count;
    *latencyMs = std::clamp<int64_t>(ring * 1000 / mSampleRate + proxy->profile->extra_latency_ms,
                                     0, INT_MAX);
    // One deadline for the whole burst, including wakeups, retries and recovery.
    // Allow a ring of scheduling slack plus one period for avail_min rounding.
    const int64_t frames = int64_t(frameCount) + ring + hw->period_size;
    // Cold codec startup can outlast multiple periods. This is a watchdog, not
    // pacing: only the first real burst of an open gets the full allowance.
    constexpr int64_t kMaxWaitNs = 2000 * kNsPerMs;
    const int64_t budget = mFirstBurst ? kMaxWaitNs :
            std::min(kMaxWaitNs, frames * 1000000000 / mSampleRate + kNsPerMs);
    mFirstBurst = false;
    const int64_t deadline = ::android::uptimeNanos() + budget;
    if (!mIsInput) {
        alsa::applyGain(buffer, mGain, frameCount * mFrameSizeBytes, mConfig->format, mConfig->channels);
    }

    size_t done = 0, pending = 0;
    bool wait = false;  // A prepared PCM may need the first transfer to start.
    bool recovered = false;
    int stalls = 0;
    ::android::status_t status = ::android::OK;
    while (done < frameCount) {
        if (wait && (status = waitForPcm(pcm_get_poll_fd(pcm), deadline)) != ::android::OK) break;
        if (ioCancelled()) { status = ::android::DEAD_OBJECT; break; }
        if (::android::uptimeNanos() >= deadline) { status = ::android::TIMED_OUT; break; }
        auto* data = static_cast<char*>(buffer) + done * mFrameSizeBytes;
        if (!mIsInput) {
            // POLLOUT guarantees at least the requested period (tinyalsa's
            // avail_min). Stage once per chunk, not once per short syscall.
            if (!pending) {
                pending = std::min<size_t>(frameCount - done, proxy->alsa_config.period_size);
                if (!mPrimingFrames) beforePcmWrite(0, data, pending);
                else beforePlaybackEnqueue();  // No running clock before start_threshold.
            } else {
                beforePlaybackEnqueue();
            }
        }
        const size_t count = mIsInput ? frameCount - done : pending;
        if (ioCancelled()) { status = ::android::DEAD_OBJECT; break; }
        errno = 0;
        const int n = mIsInput ? pcm_readi(pcm, data, count) : pcm_writei(pcm, data, count);
        // tinyalsa_new returns -1/errno for ioctl failures, or a direct -errno
        // for argument errors. The byte API instead folds short I/O into -EIO.
        const int error = n == -1 ? errno : (n == INT_MIN ? EIO : -n);
        if (n > 0 && size_t(n) <= count) {
            done += n;
            proxy->transferred += n;
            stalls = 0;
            if (!mIsInput) {
                mPrimingFrames -= std::min<size_t>(mPrimingFrames, n);
                pending -= n;
                if (!pending) afterPcmWrite(true);
            }
            // A positive short write leaves part of the already ready chunk.
            // Try its suffix immediately, polling again only if it would block.
            wait = !mIsInput && !pending;
            continue;
        }
        if (n == 0 || (n < 0 && (error == EAGAIN || error == EINTR))) {
            if (++stalls >= kMaxNoProgress) { status = ::android::TIMED_OUT; break; }
            wait = error != EINTR;
            continue;
        }
        status = ::android::INVALID_OPERATION;
        if (n >= 0 || (error != EPIPE && error != ESTRPIPE)) {
            LOG(ERROR) << __func__ << ": PCM I/O failed, rc=" << n << ", errno=" << error
                       << ", input=" << mIsInput << ", accepted=" << done << "/" << frameCount;
            break;
        }
        LOG(WARNING) << __func__ << ": PCM discontinuity " << error << ", input=" << mIsInput
                     << ", accepted=" << done << "/" << frameCount;
        if (pending) { afterPcmWrite(false); pending = 0; }
        onPcmDiscontinuity();
        if (recovered || ioCancelled() || pcm_prepare(pcm) != 0) break;
        if (mIsInput) {
            // Do not stitch two capture epochs together. Primary can expose a
            // genuine short prefix to raw input only, never to preprocessing.
            *actualFrameCount = done;
            return ::android::NOT_ENOUGH_DATA;
        }
        recovered = true;
        mPrimingFrames = hw->start_threshold;
        wait = false;  // Resume at done, never resubmit an accepted prefix.
    }
    if (!mIsInput) *actualFrameCount = done;
    if (done != frameCount || (mIsInput && ioCancelled())) {
        if (status == ::android::TIMED_OUT) {
            LOG(ERROR) << __func__ << ": PCM timeout, input=" << mIsInput << ", accepted="
                       << done << "/" << frameCount;
        }
        if (pending) afterPcmWrite(false);
        onPcmDiscontinuity();
        return ioCancelled() ? ::android::DEAD_OBJECT : status;
    }
    if (mIsInput) {
        afterPcmRead(0, done);
        *actualFrameCount = done;
    }
    return ::android::OK;
}

void StreamAlsaPcm::shutdown() {
    if (teardownIo() != ::android::OK) LOG(ERROR) << __func__ << ": final output PCM stop failed";
}

::android::status_t StreamAlsaPcm::teardownIo() {
    // StreamPrimary holds the same lock as transfer/start. No other PCM writer
    // exists, so there is no cancellation DROP racing a write or subsequent restart.
    const auto generation = mIsInput ? 0 : playbackStopGeneration();
    const bool confirm = !mIsInput && !mAlsaDeviceProxies.empty() && playbackNeedsFinalStop();
    bool stopped = true;
    for (const auto& proxy : mAlsaDeviceProxies) {
        if (proxy_stop(proxy.get()) != 0 && confirm) stopped = false;
    }
    if (confirm) afterPlaybackStopped(generation, stopped);
    mAlsaDeviceProxies.clear();
    return stopped ? ::android::OK : ::android::INVALID_OPERATION;
}

}  // namespace aidl::android::hardware::audio::core
