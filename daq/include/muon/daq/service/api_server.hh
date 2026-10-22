#pragma once

#include <string>

namespace muon::daq {

class IApiServer {
 public:
  virtual ~IApiServer() = default;
  virtual bool Start(const std::string& bind_address) = 0;
  virtual void Stop() = 0;
};

}  // namespace muon::daq
