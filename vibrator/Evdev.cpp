// SPDX-License-Identifier: Apache-2.0
#include "Evdev.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <utility>

namespace pbem00::vibrator {
namespace {

constexpr size_t kBitsPerWord = sizeof(unsigned long) * 8;
template <size_t Count>
bool hasBit(const std::array<unsigned long, Count>& bits, unsigned int bit) {
    return (bits[bit / kBitsPerWord] & (1UL << (bit % kBitsPerWord))) != 0;
}

bool isEventName(const std::string& name) {
    return name.size() > 5 && name.compare(0, 5, "event") == 0 &&
           std::all_of(name.begin() + 5, name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

class PosixInputIo final : public InputIo {
  public:
    int listEvents(std::vector<std::string>* events) override {
        events->clear();
        DIR* directory = opendir("/dev/input");
        if (directory == nullptr) return errno;
        int error;
        for (;;) {
            errno = 0;
            const dirent* entry = readdir(directory);
            if (entry == nullptr) {
                error = errno;
                break;
            }
            if (isEventName(entry->d_name)) events->emplace_back(entry->d_name);
        }
        closedir(directory);
        std::sort(events->begin(), events->end());
        return error;
    }

    int readName(const std::string& event, std::string* name) override {
        const std::string path = "/sys/class/input/" + event + "/device/name";
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return errno;
        char buffer[128];
        ssize_t count;
        do {
            count = ::read(fd, buffer, sizeof(buffer));
        } while (count < 0 && errno == EINTR);
        const int error = count < 0 ? errno : 0;
        ::close(fd);
        if (error != 0) return error;
        if (count == 0 || count == static_cast<ssize_t>(sizeof(buffer))) return EINVAL;
        name->assign(buffer, static_cast<size_t>(count));
        if (!name->empty() && name->back() == '\n') name->pop_back();
        return 0;
    }

    int openEvent(const std::string& event, int* fd) override {
        const std::string path = "/dev/input/" + event;
        const int opened = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (opened < 0) return errno;
        struct stat info {};
        const int result = fstat(opened, &info);
        const int error = result < 0 ? errno : (S_ISCHR(info.st_mode) ? 0 : ENODEV);
        if (error != 0) {
            ::close(opened);
            return error;
        }
        *fd = opened;
        return 0;
    }

    int control(int fd, unsigned long request, uintptr_t argument) override {
        int result;
        do {
            result = ::ioctl(fd, request, argument);
        } while (result < 0 && errno == EINTR);
        return result < 0 ? errno : 0;
    }

    int writeEvent(int fd, const input_event& event) override {
        ssize_t count;
        do {
            count = ::write(fd, &event, sizeof(event));
        } while (count < 0 && errno == EINTR);
        if (count < 0) return errno;
        return count == static_cast<ssize_t>(sizeof(event)) ? 0 : EIO;
    }

    void closeEvent(int fd) override { ::close(fd); }
};

}  // namespace

EvdevBackend::EvdevBackend(std::unique_ptr<InputIo> io)
    : io_(io ? std::move(io) : std::make_unique<PosixInputIo>()) {}

EvdevBackend::~EvdevBackend() {
    disconnect();
}

int EvdevBackend::discover() {
    if (fd_ >= 0) return 0;
    std::vector<std::string> events;
    int error = io_->listEvents(&events);
    if (error != 0) return error;
    int firstError = ENODEV;
    for (const auto& event : events) {
        if (!isEventName(event)) continue;
        std::string name;
        error = io_->readName(event, &name);
        if (error != 0) {
            if (error != ENOENT && error != ENODEV) firstError = error;
            continue;
        }
        if (name != kInputName) continue;
        int fd;
        error = io_->openEvent(event, &fd);
        if (error != 0) {
            firstError = error;
            continue;
        }
        // Recheck after open: sysfs and /dev may have changed during discovery.
        char actualName[128]{};
        error = io_->control(fd, EVIOCGNAME(sizeof(actualName)),
                             reinterpret_cast<uintptr_t>(actualName));
        if (error == 0 && std::string(actualName, strnlen(actualName, sizeof(actualName))) !=
                                  kInputName) {
            error = ENODEV;
        }
        std::array<unsigned long, EV_MAX / kBitsPerWord + 1> eventBits{};
        std::array<unsigned long, FF_MAX / kBitsPerWord + 1> ffBits{};
        if (error == 0) {
            error = io_->control(fd, EVIOCGBIT(0, sizeof(eventBits)),
                                 reinterpret_cast<uintptr_t>(eventBits.data()));
        }
        if (error == 0 && !hasBit(eventBits, EV_FF)) error = EOPNOTSUPP;
        if (error == 0) {
            error = io_->control(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)),
                                 reinterpret_cast<uintptr_t>(ffBits.data()));
        }
        if (error == 0 && (!hasBit(ffBits, FF_RUMBLE) || !hasBit(ffBits, FF_GAIN))) {
            error = EOPNOTSUPP;
        }
        int slots = 0;
        if (error == 0) {
            error = io_->control(fd, EVIOCGEFFECTS, reinterpret_cast<uintptr_t>(&slots));
        }
        if (error == 0 && slots < 1) error = ENOSPC;
        if (error != 0) {
            firstError = error;
            io_->closeEvent(fd);
            continue;
        }
        fd_ = fd;
        effectId_ = -1;
        return 0;
    }
    return firstError;
}

int EvdevBackend::send(uint16_t code, int32_t value) {
    input_event event{};
    event.type = EV_FF;
    event.code = code;
    event.value = value;
    return io_->writeEvent(fd_, event);
}

void EvdevBackend::disconnect() {
    if (fd_ < 0) return;
    if (effectId_ >= 0) {
        // Best effort on every close path, including failed ioctls/writes.
        // evdev's close also flushes this client's effects in the kernel.
        (void)send(static_cast<uint16_t>(effectId_), 0);
        (void)io_->control(fd_, EVIOCRMFF, static_cast<uintptr_t>(effectId_));
    }
    io_->closeEvent(fd_);
    fd_ = -1;
    effectId_ = -1;
}

int EvdevBackend::fail(int error) {
    disconnect();
    return error;
}

int EvdevBackend::setGain(float amplitude) {
    if (!validAmplitude(amplitude)) return EINVAL;
    int error = discover();
    if (error != 0) return error;
    const auto gain = static_cast<int32_t>(std::max<long>(1, std::lround(amplitude * 65535.0f)));
    error = send(FF_GAIN, gain);
    return error == 0 ? 0 : fail(error);
}

int EvdevBackend::play(uint16_t durationMs, float amplitude) {
    if (durationMs == 0 || !validAmplitude(amplitude)) return EINVAL;
    int error = setGain(amplitude);
    if (error != 0) return error;
    ff_effect effect{};
    effect.type = FF_RUMBLE;
    effect.id = static_cast<int16_t>(effectId_);
    effect.replay.length = durationMs;
    effect.u.rumble.strong_magnitude = 0xffff;
    effect.u.rumble.weak_magnitude = 0xffff;
    error = io_->control(fd_, EVIOCSFF, reinterpret_cast<uintptr_t>(&effect));
    if (error != 0) return fail(error);
    if (effect.id < 0) return fail(EIO);
    effectId_ = effect.id;
    error = send(static_cast<uint16_t>(effectId_), 1);
    return error == 0 ? 0 : fail(error);
}

int EvdevBackend::stop() {
    if (fd_ < 0) return 0;
    int error;
    if (effectId_ >= 0) {
        error = send(static_cast<uint16_t>(effectId_), 0);
    } else {
        // An fd opened by idle setGain must not mask a subsequent disconnect.
        int version = 0;
        error = io_->control(fd_, EVIOCGVERSION, reinterpret_cast<uintptr_t>(&version));
    }
    return error == 0 ? 0 : fail(error);
}

}  // namespace pbem00::vibrator
