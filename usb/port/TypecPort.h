// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pbem00::usb {

inline constexpr char kPortName[] = "port0";

enum class Code { Success, Error, NotSupported, UnrecognizedRole };
enum class DataRole { None, Host, Device };
enum class PowerRole { None, Source, Sink };
enum class Mode { None, Ufp, Dfp, Drp, AudioAccessory, DebugAccessory };
enum class Role { Host, Device, Source, Sink, Ufp, Dfp, Drp };

struct Result {
    Code code = Code::Success;
    int error = 0;
    std::string detail;
    bool ok() const { return code == Code::Success; }
};

struct Selection {
    std::string current;
    std::vector<std::string> choices;
    bool has(std::string_view value) const;
};

// A multi-choice value must contain exactly one [selected] token. A single
// fixed value may be unbracketed. Malformed/ambiguous input is never guessed.
bool parseSelection(std::string_view text, Selection* selection);
bool isPortUevent(std::string_view message);

struct PortState {
    bool connected = false;
    DataRole dataRole = DataRole::None;
    PowerRole powerRole = PowerRole::None;
    Mode mode = Mode::None;
    Mode supportedMode = Mode::None;
    bool canChangeMode = false;
    bool canChangeDataRole = false;
    bool canChangePowerRole = false;
    bool audioSupported = false;
    bool debugSupported = false;
    bool usbDataEnabled = false;
    Selection data;
    Selection power;
    Selection type;
};

struct Query {
    Result result;
    PortState state;
};

class TypecPort {
  public:
    using Deadline = std::chrono::steady_clock::time_point;
    // Wait for a NEW event, or return false at the fixed deadline/shutdown.
    // The caller captures its event generation BEFORE calling switchRole.
    using WaitForChange = std::function<bool(Deadline)>;
    // Test seam: emulate a sysfs store (return errno, not -1). Real stores use
    // one write without O_CREAT/O_TRUNC; regular files are not sysfs stores.
    using Writer = std::function<int(const std::string&, const std::string&)>;

    explicit TypecPort(std::string root = "/sys/class/typec",
                       std::string usbRolePath =
                               "/sys/class/usb_role/a600000.ssusb-role-switch/role",
                       Writer writer = {});
    Query query() const;
    // Serialize these two mutating methods externally. query() is reentrant.
    Result switchRole(const std::string& port, Role role, const WaitForChange& wait = {});
    Result restoreDrpIfDisconnected();

  private:
    Query queryOnce(bool* raced) const;
    Result writeAttribute(const char* attribute, const char* value);
    Result restoreDrp();
    bool matches(const PortState& state, Role role) const;
    std::string portPath(const char* attribute) const;

    const std::string mRoot;
    const std::string mUsbRolePath;
    const Writer mWriter;
    bool mRestoreDrp = false;  // Only undo a fixed mode selected by this HAL.
};

}  // namespace pbem00::usb
