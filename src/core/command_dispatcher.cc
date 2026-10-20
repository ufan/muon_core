#include "muon/daq/core/command_dispatcher.hh"

namespace muon::daq {

bool CommandDispatcher::BindTransport(ITransport* transport) noexcept {
  transport_ = transport;
  return transport_ != nullptr;
}

bool CommandDispatcher::Dispatch(CommandContext command) {
  if (transport_ == nullptr || current_command_.has_value()) {
    return false;
  }
  if (!transport_->SendCommand(command)) {
    return false;
  }

  current_command_ = command;
  state_machine_.SetCurrentCommand(std::move(command));
  return true;
}

void CommandDispatcher::ClearCurrentCommand() {
  current_command_.reset();
  state_machine_.ClearCurrentCommand();
}

}  // namespace muon::daq
