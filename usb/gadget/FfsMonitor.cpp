// SPDX-License-Identifier: Apache-2.0
#include "FfsMonitor.h"

#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace pbem00::usb {
namespace {
constexpr uint32_t kDirectoryMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
        IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT | IN_ONLYDIR | IN_DONT_FOLLOW;
// Only ep0 gets IN_MODIFY: descriptor write completion happens after kernel
// desc_ready becomes true. Watching bulk ep1..N writes would wake on every transfer.
constexpr uint32_t kControlMask = IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF |
        IN_MOVE_SELF | IN_UNMOUNT | IN_ATTRIB | IN_DONT_FOLLOW;
std::string basename(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }
std::string parent(const std::string& path) { return path.substr(0, path.find_last_of('/')); }
}  // namespace

FfsMonitor::FfsMonitor() : fd_(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {}
FfsMonitor::~FfsMonitor() { if (fd_ >= 0) ::close(fd_); }

bool FfsMonitor::configure(const Paths& paths, const Composition& composition) {
    // A new fd also discards queued events from a superseded composition. No old
    // IN_IGNORED event can remove a newly reused watch descriptor.
    if (fd_ >= 0) ::close(fd_);
    fd_ = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    paths_ = paths;
    names_ = composition.ffsNames;
    watches_.clear();
    if (fd_ < 0) {
        error_ = std::string("inotify_init1: ") + std::strerror(errno);
        return false;
    }
    return refresh();
}

bool FfsMonitor::add(const std::string& path, Kind kind) {
    const int wd = ::inotify_add_watch(fd_, path.c_str(),
                                      kind == Kind::Control ? kControlMask : kDirectoryMask);
    if (wd < 0) {
        // Parent/root watches detect later creation. Mounts are provided by init
        // before the HAL starts; descriptor close/reopen needs no remount.
        if (errno == ENOENT || errno == ENOTDIR) return true;
        error_ = "inotify_add_watch " + path + ": " + std::strerror(errno);
        return false;
    }
    auto found = std::find_if(watches_.begin(), watches_.end(),
                              [&](const Watch& w) { return w.path == path; });
    if (found == watches_.end()) {
        watches_.push_back({wd, path, kind});
    } else if (found->descriptor != wd) {
        ::inotify_rm_watch(fd_, found->descriptor);
        *found = {wd, path, kind};
    }
    return true;
}

bool FfsMonitor::refresh() {
    if (names_.empty()) return true;
    if (!add(parent(paths_.ffs), Kind::Parent) || !add(paths_.ffs, Kind::Root)) return false;
    for (const auto& name : names_) {
        if (!add(paths_.ffs + "/" + name, Kind::Function) ||
            !add(paths_.ffs + "/" + name + "/ep0", Kind::Control)) return false;
    }
    return true;
}

FfsMonitor::Events FfsMonitor::consume() {
    Events result;
    alignas(inotify_event) char buffer[4096];
    while (true) {
        const ssize_t count = ::read(fd_, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) break;
            error_ = std::string("read inotify: ") + std::strerror(errno);
            result.failed = true;
            return result;
        }
        if (count == 0) {
            error_ = "unexpected EOF from inotify";
            result.failed = true;
            return result;
        }
        for (size_t offset = 0; offset + sizeof(inotify_event) <= static_cast<size_t>(count);) {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            offset += sizeof(inotify_event) + event->len;
            if ((event->mask & IN_Q_OVERFLOW) != 0) {
                result.changed = result.lost = true;
                continue;
            }
            const auto found = std::find_if(watches_.begin(), watches_.end(),
                                            [&](const Watch& w) { return w.descriptor == event->wd; });
            if (found == watches_.end()) continue;
            const auto kind = found->kind;
            if ((event->mask & IN_IGNORED) != 0) {
                watches_.erase(found);
                result.changed = result.lost = true;
                continue;
            }
            const std::string name = event->len ? event->name : "";
            bool relevant = name.empty();
            if (kind == Kind::Parent) {
                relevant = relevant || name == basename(paths_.ffs);
            } else if (kind == Kind::Root) {
                relevant = relevant || std::find(names_.begin(), names_.end(), name) != names_.end();
            } else if (kind == Kind::Function) {
                const auto endpoints = endpointNames(basename(found->path));
                relevant = relevant || name == "ep0" ||
                        std::find(endpoints.begin(), endpoints.end(), name) != endpoints.end();
            }
            if (!relevant) continue;
            result.changed = true;
            if ((event->mask & (IN_DELETE | IN_MOVED_FROM | IN_DELETE_SELF | IN_MOVE_SELF |
                                IN_UNMOUNT)) != 0 ||
                (kind == Kind::Control && (event->mask & IN_CLOSE_WRITE) != 0)) {
                // Remember loss even if endpoints were recreated before this read.
                result.lost = true;
            }
        }
    }
    if (result.changed && !refresh()) result.failed = true;
    return result;
}

}  // namespace pbem00::usb
