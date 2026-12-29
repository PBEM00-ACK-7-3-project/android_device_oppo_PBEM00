// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pbem00::usb {

// Kept independent of libbinder so the real ConfigFS logic is host-testable.
// UsbGadget.cpp statically checks these values against the frozen AIDL API.
namespace function {
inline constexpr int64_t kNone = 0;
inline constexpr int64_t kAdb = 1;
inline constexpr int64_t kMtp = 4;
inline constexpr int64_t kMidi = 8;
inline constexpr int64_t kPtp = 16;
inline constexpr int64_t kRndis = 32;
inline constexpr int64_t kNcm = 1024;
}  // namespace function

enum class Result { Success, Error, Unsupported };
enum class Speed { Unknown, Low, Full, High, Super, SuperPlus };

struct Paths {
    std::string gadget = "/config/usb_gadget/g1";
    std::string ffs = "/dev/usb-ffs";
    std::string udc = "/sys/class/udc/a600000.ssusb";
    std::string controller = "a600000.ssusb";
};

struct Composition {
    int64_t functions = function::kNone;
    std::string productId;
    std::string description;
    bool network = false;
    bool osDescriptors = false;
    std::vector<std::string> instances;
    // Each entry is an independent FunctionFS mount, not sys.usb.ffs.ready.
    std::vector<std::string> ffsNames;
};

bool selectComposition(int64_t functions, Composition* composition);
std::vector<std::string> endpointNames(const std::string& ffsName);
std::string trim(const std::string& value);
Speed parseSpeed(const std::string& value);

class FileOps {
  public:
    virtual ~FileOps() = default;
    virtual bool read(const std::string& path, std::string* value) = 0;
    virtual bool write(const std::string& path, const std::string& value) = 0;
    virtual bool exists(const std::string& path) = 0;
    virtual bool listLinks(const std::string& directory, std::vector<std::string>* names) = 0;
    virtual bool link(const std::string& target, const std::string& path) = 0;
    // Missing is OK; a non-symlink must never be deleted.
    virtual bool unlink(const std::string& path) = 0;
    virtual std::string error() const = 0;
};

class PosixFiles : public FileOps {
  public:
    bool read(const std::string& path, std::string* value) override;
    bool write(const std::string& path, const std::string& value) override;
    bool exists(const std::string& path) override;
    bool listLinks(const std::string& directory, std::vector<std::string>* names) override;
    bool link(const std::string& target, const std::string& path) override;
    bool unlink(const std::string& path) override;
    std::string error() const override { return error_; }

  protected:
    bool fail(const std::string& operation, const std::string& path, int code);
    std::string error_;
};

class ConfigFs {
  public:
    ConfigFs(std::shared_ptr<FileOps> files, Paths paths);
    bool unbind(bool* wasBound);
    bool clearLinks();
    // Call only after a successful unbind. Function instances are created by init.
    bool prepare(const Composition& composition);
    bool bind();
    bool isBound();
    bool isUnbound();
    bool endpointsReady(const Composition& composition);
    Speed speed();
    std::string error() const;
    const Paths& paths() const { return paths_; }

  private:
    bool write(const std::string& relative, const std::string& value);
    std::shared_ptr<FileOps> files_;
    Paths paths_;
};

}  // namespace pbem00::usb
