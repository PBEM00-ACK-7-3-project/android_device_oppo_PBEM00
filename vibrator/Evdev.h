// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Controller.h"

#include <linux/input.h>

#include <memory>
#include <string>
#include <vector>

namespace pbem00::vibrator {

// Tiny syscall boundary for host tests. Even discovering names must not open
// arbitrary input nodes: names come from sysfs before openEvent is permitted.
class InputIo {
  public:
    virtual ~InputIo() = default;
    virtual int listEvents(std::vector<std::string>* events) = 0;
    virtual int readName(const std::string& event, std::string* name) = 0;
    virtual int openEvent(const std::string& event, int* fd) = 0;
    virtual int control(int fd, unsigned long request, uintptr_t argument) = 0;
    virtual int writeEvent(int fd, const input_event& event) = 0;
    virtual void closeEvent(int fd) = 0;
};

class EvdevBackend final : public Backend {
  public:
    // Deliberate exact allowlist. Change only with board/kernel evidence; never
    // fall back to the first input node with EV_FF or a broad substring match.
    static constexpr const char* kInputName = "pmi8998_haptics";

    explicit EvdevBackend(std::unique_ptr<InputIo> io = {});
    ~EvdevBackend() override;
    int play(uint16_t durationMs, float amplitude) override;
    int stop() override;
    int setGain(float amplitude) override;

  private:
    int discover();
    int fail(int error);
    int send(uint16_t code, int32_t value);
    void disconnect();

    std::unique_ptr<InputIo> io_;
    int fd_ = -1;
    int effectId_ = -1;
};

}  // namespace pbem00::vibrator
