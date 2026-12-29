// SPDX-License-Identifier: Apache-2.0
#include "GadgetUtils.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

namespace pbem00::usb {

bool selectComposition(int64_t functions, Composition* composition) {
    using namespace function;
    constexpr int64_t known = kAdb | kMtp | kPtp | kMidi | kRndis | kNcm;
    if ((functions & ~known) != 0) return false;
    const int64_t primary = functions & ~kAdb;
    if (primary != 0 && (primary & (primary - 1)) != 0) return false;
    Composition c;
    c.functions = functions;
    const bool adb = (functions & kAdb) != 0;
    switch (primary) {
        case kNone:
            c.productId = "0x4ee7";
            c.description = adb ? "ADB" : "NONE";
            break;
        case kMtp:
            c.productId = adb ? "0x4ee2" : "0x4ee1";
            c.description = "MTP";
            c.instances.emplace_back("ffs.mtp");
            c.ffsNames.emplace_back("mtp");
            c.osDescriptors = true;
            break;
        case kPtp:
            c.productId = adb ? "0x4ee6" : "0x4ee5";
            c.description = "PTP";
            c.instances.emplace_back("ffs.ptp");
            c.ffsNames.emplace_back("ptp");
            c.osDescriptors = true;
            break;
        case kMidi:
            c.productId = adb ? "0x4ee9" : "0x4ee8";
            c.description = "MIDI";
            c.instances.emplace_back("midi.gs5");
            break;
        case kRndis:
            c.productId = adb ? "0x4ee4" : "0x4ee3";
            c.description = "RNDIS";
            c.instances.emplace_back("rndis.gs4");
            c.network = true;
            c.osDescriptors = true;
            break;
        case kNcm:
            c.productId = adb ? "0x4eec" : "0x4eeb";
            c.description = "NCM";
            c.instances.emplace_back("ncm.gs6");
            c.network = true;
            break;
        default:
            return false;
    }
    if (adb) {
        c.instances.emplace_back("ffs.adb");
        c.ffsNames.emplace_back("adb");
        c.osDescriptors = true;
        if (primary != kNone) c.description += "+ADB";
    }
    *composition = std::move(c);
    return true;
}

std::vector<std::string> endpointNames(const std::string& name) {
    if (name == "adb") return {"ep1", "ep2"};
    if (name == "mtp" || name == "ptp") return {"ep1", "ep2", "ep3"};
    return {};
}

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

Speed parseSpeed(const std::string& value) {
    const auto speed = trim(value);
    if (speed == "low-speed") return Speed::Low;
    if (speed == "full-speed") return Speed::Full;
    if (speed == "high-speed") return Speed::High;
    if (speed == "super-speed") return Speed::Super;
    // current_speed does not report lane count; never claim 20 Gb/s from this alone.
    if (speed == "super-speed-plus") return Speed::SuperPlus;
    return Speed::Unknown;
}

bool PosixFiles::fail(const std::string& operation, const std::string& path, int code) {
    error_ = operation + " " + path + ": " + std::strerror(code);
    return false;
}

bool PosixFiles::read(const std::string& path, std::string* value) {
    int fd;
    do { fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return fail("open(read)", path, errno);
    char data[4096];
    ssize_t size;
    do { size = ::read(fd, data, sizeof(data)); } while (size < 0 && errno == EINTR);
    const int saved = errno;
    ::close(fd);
    if (size < 0) return fail("read", path, saved);
    if (size == static_cast<ssize_t>(sizeof(data))) return fail("oversize read", path, EOVERFLOW);
    *value = trim(std::string(data, static_cast<size_t>(size)));
    return true;
}

bool PosixFiles::write(const std::string& path, const std::string& value) {
    // No O_CREAT: a missing kernel attribute must be an error, not a regular file.
    int fd;
    do { fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_TRUNC); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return fail("open(write)", path, errno);
    ssize_t size;
    do { size = ::write(fd, value.data(), value.size()); } while (size < 0 && errno == EINTR);
    const int saved = errno;
    const int closed = ::close(fd);
    if (size < 0) return fail("write", path, saved);
    // Sysfs/configfs attributes require one complete write; do not retry a suffix.
    if (static_cast<size_t>(size) != value.size()) return fail("short write", path, EIO);
    if (closed < 0) return fail("close", path, errno);
    return true;
}

bool PosixFiles::exists(const std::string& path) {
    struct stat st {};
    // Do not follow symlinks planted in place of endpoint/function files.
    return ::lstat(path.c_str(), &st) == 0 && !S_ISLNK(st.st_mode);
}

bool PosixFiles::listLinks(const std::string& directory, std::vector<std::string>* names) {
    DIR* dir = ::opendir(directory.c_str());
    if (!dir) return fail("opendir", directory, errno);
    names->clear();
    int failure = 0;
    while (true) {
        errno = 0;
        const auto* entry = ::readdir(dir);
        if (!entry) { failure = errno; break; }
        if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
        struct stat st {};
        if (::fstatat(::dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            failure = errno;
            break;
        }
        if (S_ISLNK(st.st_mode)) names->emplace_back(entry->d_name);
    }
    ::closedir(dir);
    if (failure) return fail("list symlinks", directory, failure);
    std::sort(names->begin(), names->end());
    return true;
}

bool PosixFiles::link(const std::string& target, const std::string& path) {
    return ::symlink(target.c_str(), path.c_str()) == 0 || fail("symlink", path, errno);
}

bool PosixFiles::unlink(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) < 0) {
        return errno == ENOENT || fail("lstat", path, errno);
    }
    if (!S_ISLNK(st.st_mode)) return fail("refuse non-symlink removal", path, EINVAL);
    return ::unlink(path.c_str()) == 0 || fail("unlink", path, errno);
}

ConfigFs::ConfigFs(std::shared_ptr<FileOps> files, Paths paths)
    : files_(std::move(files)), paths_(std::move(paths)) {}

bool ConfigFs::write(const std::string& relative, const std::string& value) {
    return files_->write(paths_.gadget + "/" + relative, value);
}

bool ConfigFs::unbind(bool* wasBound) {
    std::string udc;
    if (!files_->read(paths_.gadget + "/UDC", &udc)) return false;
    *wasBound = !udc.empty();
    // Mainline can return ENODEV when asked to unbind an already unbound gadget.
    if (!*wasBound) return true;
    // f_fs may auto-unregister between the UDC read and this write. In that
    // case an ENODEV write is harmless, but only accept it after empty readback.
    (void)write("UDC", "\n");
    return isUnbound();
}

bool ConfigFs::clearLinks() {
    if (!write("os_desc/use", "0")) return false;
    if (!files_->unlink(paths_.gadget + "/os_desc/b.1")) return false;
    std::vector<std::string> links;
    const std::string config = paths_.gadget + "/configs/b.1";
    if (!files_->listLinks(config, &links)) return false;
    for (const auto& name : links) {
        if (!files_->unlink(config + "/" + name)) return false;
    }
    return true;
}

bool ConfigFs::prepare(const Composition& c) {
    // Detect an unavailable optional function before changing descriptors/links.
    for (const auto& instance : c.instances) {
        if (!files_->exists(paths_.gadget + "/functions/" + instance)) return false;
    }
    if (!write("idVendor", "0x18d1") || !write("idProduct", c.productId) ||
        !write("bDeviceClass", c.network ? "0xef" : "0x00") ||
        !write("bDeviceSubClass", c.network ? "0x02" : "0x00") ||
        !write("bDeviceProtocol", c.network ? "0x01" : "0x00") ||
        !write("configs/b.1/strings/0x409/configuration", c.description)) return false;
    if ((c.functions & function::kRndis) != 0) {
        // Mainline f_rndis, not downstream gsi.rndis or its nonstandard attributes.
        const std::string rndis = "functions/rndis.gs4/os_desc/interface.rndis/";
        if (!write(rndis + "compatible_id", "RNDIS") ||
            !write(rndis + "sub_compatible_id", "5162001")) return false;
    }
    if (c.osDescriptors) {
        if (!write("os_desc/b_vendor_code", "0x1") || !write("os_desc/qw_sign", "MSFT100") ||
            !files_->link(paths_.gadget + "/configs/b.1", paths_.gadget + "/os_desc/b.1") ||
            !write("os_desc/use", "1")) return false;
    }
    size_t index = 1;
    for (const auto& instance : c.instances) {
        // ConfigFS resolves the target at symlink(2) time relative to process cwd,
        // unlike an ordinary filesystem's link-parent-relative interpretation.
        if (!files_->link(paths_.gadget + "/functions/" + instance,
                          paths_.gadget + "/configs/b.1/function" + std::to_string(index++))) {
            return false;
        }
    }
    return true;
}

bool ConfigFs::bind() {
    if (!isUnbound()) return false;
    return write("UDC", paths_.controller) && isBound();
}

bool ConfigFs::isBound() {
    std::string value;
    return files_->read(paths_.gadget + "/UDC", &value) && value == paths_.controller;
}

bool ConfigFs::isUnbound() {
    std::string value;
    return files_->read(paths_.gadget + "/UDC", &value) && value.empty();
}

bool ConfigFs::endpointsReady(const Composition& composition) {
    for (const auto& name : composition.ffsNames) {
        std::string ready;
        // Mainline creates ep1..N just before setting desc_ready. The read-only
        // per-instance ready attribute closes that race without a property or sleep.
        if (!files_->read(paths_.gadget + "/functions/ffs." + name + "/ready", &ready) ||
            ready != "1") return false;
        for (const auto& ep : endpointNames(name)) {
            if (!files_->exists(paths_.ffs + "/" + name + "/" + ep)) return false;
        }
    }
    return true;
}

Speed ConfigFs::speed() {
    std::string state, speed;
    if (!isBound() || !files_->read(paths_.udc + "/state", &state) ||
        (state != "configured" && state != "addressed" && state != "default" &&
         state != "suspended") || !files_->read(paths_.udc + "/current_speed", &speed)) {
        return Speed::Unknown;
    }
    return parseSpeed(speed);
}

std::string ConfigFs::error() const { return files_->error(); }

}  // namespace pbem00::usb
