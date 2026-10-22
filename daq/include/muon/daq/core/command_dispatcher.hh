#pragma once

#include <optional>

#include "muon/daq/core/device_state_machine.hh"
#include "muon/daq/types/common.hh"

namespace muon::daq {

class ITransport {
 public:
  virtual ~ITransport() = default;
  virtual bool Open() = 0;
  virtual void Close() = 0;
  virtual bool SendCommand(const CommandContext& command) = 0;
};

class CommandDispatcher {
 public:
  explicit CommandDispatcher(DeviceStateMachine& state_machine) : state_machine_(state_machine) {}

  bool BindTransport(ITransport* transport) noexcept;
  bool Dispatch(CommandContext command);
  std::optional<CommandContext> current_command() const { return current_command_; }
  void ClearCurrentCommand();

 private:
  DeviceStateMachine& state_machine_;
  ITransport* transport_{nullptr};
  std::optional<CommandContext> current_command_;
};

}  // namespace muon::daq
