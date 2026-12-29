// SPDX-License-Identifier: Apache-2.0
#include "TypecPort.h"

#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <sstream>
#include <utility>

namespace pbem00::usb {
namespace {

Result failure(std::string detail, int error = EIO) {
    const Code code = error == EOPNOTSUPP || error == ENOSYS ? Code::NotSupported : Code::Error;
    return {code, error, std::move(detail)};
}

int readSmall(const std::string& path, std::string* value) {
    android::base::unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDONLY | O_CLOEXEC)));
    if (fd < 0) return errno;
    std::array<char, 4097> buffer;
    size_t size = 0;
    while (size < buffer.size()) {
        const ssize_t n = TEMP_FAILURE_RETRY(read(fd.get(), buffer.data() + size, buffer.size() - size));
        if (n < 0) return errno;
        if (n == 0) break;
        size += static_cast<size_t>(n);
    }
    if (size == buffer.size()) return EOVERFLOW;
    value->assign(buffer.data(), size);
    return 0;
}

int store(const std::string& path, const std::string& value) {
    android::base::unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_WRONLY | O_CLOEXEC)));
    if (fd < 0) return errno;
    const ssize_t n = TEMP_FAILURE_RETRY(write(fd.get(), value.data(), value.size()));
    if (n < 0) return errno;
    return static_cast<size_t>(n) == value.size() ? 0 : EIO;
}

int directory(const std::string& path, bool* exists) {
    struct stat st {};
    if (stat(path.c_str(), &st) == 0) {
        *exists = S_ISDIR(st.st_mode);
        return *exists ? 0 : ENOTDIR;
    }
    *exists = false;
    return errno == ENOENT ? 0 : errno;
}

bool validChoices(const Selection& selection, std::initializer_list<std::string_view> allowed) {
    return std::all_of(selection.choices.begin(), selection.choices.end(), [&](const auto& choice) {
        return std::find(allowed.begin(), allowed.end(), choice) != allowed.end();
    });
}

int readSelection(const std::string& path, Selection* selection) {
    std::string text;
    if (const int error = readSmall(path, &text)) return error;
    return parseSelection(text, selection) ? 0 : EINVAL;
}

std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

}  // namespace

bool Selection::has(std::string_view value) const {
    return std::find(choices.begin(), choices.end(), value) != choices.end();
}

bool parseSelection(std::string_view text, Selection* selection) {
    Selection parsed;
    std::istringstream stream{std::string(text)};
    std::string token;
    while (stream >> token) {
        const bool marked = token.front() == '[' && token.back() == ']';
        if (marked) token = token.substr(1, token.size() - 2);
        if (token.empty() || token.find_first_of("[]\0", 0, 3) != std::string::npos || parsed.has(token)) {
            return false;
        }
        if (marked) {
            if (!parsed.current.empty()) return false;
            parsed.current = token;
        }
        parsed.choices.push_back(token);
    }
    if (parsed.current.empty()) {
        if (parsed.choices.size() != 1) return false;
        parsed.current = parsed.choices.front();
    }
    *selection = std::move(parsed);
    return true;
}

bool isPortUevent(std::string_view message) {
    if (message.empty() || message.back() != '\0') return false;
    std::string_view action, subsystem, path;
    while (!message.empty()) {
        const size_t end = message.find('\0');
        if (end == std::string_view::npos) return false;
        const auto field = message.substr(0, end);
        if (field.starts_with("ACTION=")) action = field.substr(7);
        if (field.starts_with("SUBSYSTEM=")) subsystem = field.substr(10);
        if (field.starts_with("DEVPATH=")) path = field.substr(8);
        message.remove_prefix(end + 1);
    }
    if (subsystem != "typec" || (action != "add" && action != "remove" && action != "change")) {
        return false;
    }
    while (!path.empty()) {
        const size_t end = path.find('/');
        const auto component = path.substr(0, end);
        if (component == kPortName || component.starts_with("port0-") || component.starts_with("port0.")) {
            return true;
        }
        if (end == std::string_view::npos) break;
        path.remove_prefix(end + 1);
    }
    return false;
}

TypecPort::TypecPort(std::string root, std::string usbRolePath, Writer writer)
    : mRoot(std::move(root)), mUsbRolePath(std::move(usbRolePath)),
      mWriter(writer ? std::move(writer) : store) {}

std::string TypecPort::portPath(const char* attribute) const {
    return mRoot + "/" + kPortName + "/" + attribute;
}

Query TypecPort::queryOnce(bool* raced) const {
    Query query;
    auto& state = query.state;
    bool present = false;
    int error = directory(mRoot + "/" + kPortName, &present);
    if (error || !present) {
        query.result = failure("Type-C port0 is unavailable", error ? error : ENOENT);
        return query;
    }
    const auto partner = mRoot + "/" + kPortName + "-partner";
    if ((error = directory(partner, &state.connected))) {
        query.result = failure("stat " + partner, error);
        return query;
    }
    auto read = [&](const char* node, Selection* selection) {
        const auto path = portPath(node);
        const int rc = readSelection(path, selection);
        if (rc) query.result = failure("read/parse " + path, rc);
        return rc == 0;
    };
    if (!read("data_role", &state.data) || !read("power_role", &state.power) ||
        !read("port_type", &state.type)) return query;
    if (!validChoices(state.data, {"host", "device"}) ||
        !validChoices(state.power, {"source", "sink"}) ||
        !validChoices(state.type, {"dual", "source", "sink"})) {
        query.result = failure("unknown Type-C role token", EINVAL);
        return query;
    }
    const bool drp = state.type.has("dual") || (state.type.has("source") && state.type.has("sink"));
    state.supportedMode = drp ? Mode::Drp : (state.type.current == "source" ? Mode::Dfp : Mode::Ufp);
    state.canChangeMode = drp && state.data.has("host") && state.data.has("device") &&
            access(portPath("port_type").c_str(), W_OK) == 0;

    std::string accessories;
    if (readSmall(portPath("supported_accessory_modes"), &accessories) == 0) {
        std::istringstream tokens(accessories);
        std::string token;
        while (tokens >> token) {
            if (token == "analog_audio") state.audioSupported = true;
            if (token == "debug") state.debugSupported = true;
        }
    }
    if (state.connected) {
        std::string accessory, pd;
        if ((error = readSmall(partner + "/accessory_mode", &accessory)) ||
            (error = readSmall(partner + "/supports_usb_power_delivery", &pd))) {
            query.result = failure("read Type-C partner attributes", error);
        } else {
            accessory = trim(accessory);
            pd = trim(pd);
            if ((pd != "yes" && pd != "no" && pd != "1" && pd != "0") ||
                (accessory != "none" && accessory != "analog_audio" && accessory != "debug")) {
                query.result = failure("unknown Type-C partner attribute", EINVAL);
            } else {
                state.powerRole = state.power.current == "source" ? PowerRole::Source : PowerRole::Sink;
                if (accessory == "none") {
                    state.dataRole = state.data.current == "host" ? DataRole::Host : DataRole::Device;
                    state.mode = state.dataRole == DataRole::Host ? Mode::Dfp : Mode::Ufp;
                    const bool supportsPd = pd == "yes" || pd == "1";
                    state.canChangeDataRole = supportsPd && state.data.has("host") &&
                            state.data.has("device") && access(portPath("data_role").c_str(), W_OK) == 0;
                    state.canChangePowerRole = supportsPd && state.type.current == "dual" &&
                            state.power.has("source") && state.power.has("sink") &&
                            access(portPath("power_role").c_str(), W_OK) == 0;
                    // Observation only: never write USB_ROLE_SWITCH to bypass TCPM.
                    Selection controller;
                    state.usbDataEnabled = !mUsbRolePath.empty() &&
                            readSelection(mUsbRolePath, &controller) == 0 &&
                            controller.current == state.data.current;
                } else {
                    state.mode = accessory == "analog_audio" ? Mode::AudioAccessory : Mode::DebugAccessory;
                    state.canChangeMode = false;
                }
            }
        }
    }
    bool stillConnected = false;
    if ((error = directory(partner, &stillConnected))) {
        query.result = failure("stat " + partner, error);
    } else if (stillConnected != state.connected) {
        *raced = true;
    }
    return query;
}

Query TypecPort::query() const {
    // One bounded retry handles a partner disappearing during the snapshot.
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool raced = false;
        Query result = queryOnce(&raced);
        if (!raced) return result;
    }
    return {failure("Type-C partner changed during snapshot", EAGAIN), {}};
}

Result TypecPort::writeAttribute(const char* attribute, const char* value) {
    const auto path = portPath(attribute);
    const int error = mWriter(path, std::string(value) + "\n");
    return error ? failure("write " + path, error) : Result{};
}

bool TypecPort::matches(const PortState& state, Role role) const {
    if (role == Role::Drp) return state.type.current == "dual";
    if (!state.connected) return false;
    switch (role) {
        case Role::Host: return state.dataRole == DataRole::Host;
        case Role::Device: return state.dataRole == DataRole::Device;
        case Role::Source: return state.powerRole == PowerRole::Source;
        case Role::Sink: return state.powerRole == PowerRole::Sink;
        case Role::Ufp: return state.mode == Mode::Ufp && state.powerRole == PowerRole::Sink;
        case Role::Dfp: return state.mode == Mode::Dfp && state.powerRole == PowerRole::Source;
        default: return false;
    }
}

Result TypecPort::restoreDrp() {
    Result result = writeAttribute("port_type", "dual");
    if (!result.ok()) return result;
    Selection type;
    const int error = readSelection(portPath("port_type"), &type);
    if (error || type.current != "dual") return failure("DRP restore readback", error ? error : EIO);
    mRestoreDrp = false;
    return {};
}

Result TypecPort::restoreDrpIfDisconnected() {
    if (!mRestoreDrp) return {};
    const Query snapshot = query();
    if (!snapshot.result.ok()) return snapshot.result;
    return snapshot.state.connected ? Result{} : restoreDrp();
}

Result TypecPort::switchRole(const std::string& port, Role role, const WaitForChange& wait) {
    if (port != kPortName) return failure("unknown port", EINVAL);
    const char* attribute;
    const char* target;
    bool mode = false;
    switch (role) {
        case Role::Host: attribute = "data_role"; target = "host"; break;
        case Role::Device: attribute = "data_role"; target = "device"; break;
        case Role::Source: attribute = "power_role"; target = "source"; break;
        case Role::Sink: attribute = "power_role"; target = "sink"; break;
        case Role::Ufp: attribute = "port_type"; target = "sink"; mode = true; break;
        case Role::Dfp: attribute = "port_type"; target = "source"; mode = true; break;
        case Role::Drp: attribute = "port_type"; target = "dual"; break;
        default: return {Code::UnrecognizedRole, EINVAL, "invalid role"};
    }
    const Query before = query();
    if (!before.result.ok()) return before.result;
    if (matches(before.state, role)) return {};
    if (!before.state.connected && role != Role::Drp) return failure("port has no partner", ENOTCONN);
    const Selection& supported = mode || role == Role::Drp ? before.state.type :
            (role == Role::Host || role == Role::Device ? before.state.data : before.state.power);
    if (!supported.has(target) ||
        (mode && !before.state.data.has(role == Role::Ufp ? "device" : "host"))) {
        return {Code::NotSupported, EOPNOTSUPP, "role not supported by port"};
    }
    if (mode && before.state.type.current == "dual") mRestoreDrp = true;
    const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    Result result = writeAttribute(attribute, target);
    if (result.ok()) {
        while (true) {
            const Query current = query();
            if (current.result.ok() && matches(current.state, role)) break;
            if (!mode && (!current.result.ok() || !current.state.connected)) {
                result = current.result.ok() ? failure("partner disconnected", ENOTCONN) : current.result;
                break;
            }
            if (!wait || std::chrono::steady_clock::now() >= deadline || !wait(deadline)) {
                // One final snapshot covers the deadline/event-delivery race;
                // it is not a periodic retry and does not extend the deadline.
                const Query final = query();
                if (!final.result.ok() || !matches(final.state, role)) {
                    result = failure("role did not reach requested state", ETIMEDOUT);
                }
                break;
            }
        }
    }
    // TCPM port_type=dual does not reset an attached port. Restore its original
    // DRP policy after a mode swap (including failure), so a forced source/sink
    // does not strand the next cable insertion or disable later PR_SWAPs.
    if (mRestoreDrp) {
        const Result restored = restoreDrp();
        if (!restored.ok() && result.ok()) result = restored;
    }
    return result;
}

}  // namespace pbem00::usb
