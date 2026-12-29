// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "GadgetUtils.h"

namespace pbem00::usb {

// Owned and accessed exclusively by the controller's single blocking event thread.
class FfsMonitor {
  public:
    struct Events {
        bool changed = false;
        bool lost = false;
        bool failed = false;
    };
    FfsMonitor();
    ~FfsMonitor();
    FfsMonitor(const FfsMonitor&) = delete;
    FfsMonitor& operator=(const FfsMonitor&) = delete;
    int fd() const { return fd_; }
    bool configure(const Paths& paths, const Composition& composition);
    Events consume();
    const std::string& error() const { return error_; }

  private:
    enum class Kind { Parent, Root, Function, Control };
    struct Watch { int descriptor; std::string path; Kind kind; };
    bool refresh();
    bool add(const std::string& path, Kind kind);
    int fd_ = -1;
    Paths paths_;
    std::vector<std::string> names_;
    std::vector<Watch> watches_;
    std::string error_;
};

}  // namespace pbem00::usb
