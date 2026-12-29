// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "GadgetUtils.h"

#include <functional>

namespace pbem00::usb {

struct Snapshot {
    int64_t functions = function::kNone;
    bool applied = false;
};

// Binder calls only enqueue work. One event thread owns all ConfigFS state, all
// pending transactions and the inotify watches; it never polls idle endpoints.
class GadgetController {
  public:
    using FunctionCallback = std::function<void(int64_t, Result, int64_t)>;
    using QueryCallback = std::function<void(Snapshot, int64_t)>;
    using SpeedCallback = std::function<void(Speed, int64_t)>;
    using ResetCallback = std::function<void(Result, int64_t)>;
    using Logger = std::function<void(const std::string&)>;

    explicit GadgetController(std::shared_ptr<FileOps> files = std::make_shared<PosixFiles>(),
                              Paths paths = {}, Logger logger = {});
    ~GadgetController();
    GadgetController(const GadgetController&) = delete;
    GadgetController& operator=(const GadgetController&) = delete;
    bool valid() const;
    void setFunctions(int64_t functions, int64_t timeoutMs, int64_t transactionId,
                      FunctionCallback callback);
    void getFunctions(int64_t transactionId, QueryCallback callback);
    void getSpeed(int64_t transactionId, SpeedCallback callback);
    void reset(int64_t transactionId, ResetCallback callback);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pbem00::usb
