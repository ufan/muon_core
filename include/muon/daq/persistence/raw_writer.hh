#pragma once

#include <string>

#include "muon/daq/types/common.hh"

namespace muon::daq {

class IRawWriter {
 public:
  virtual ~IRawWriter() = default;
  virtual bool Open(const std::string& run_id) = 0;
  virtual bool Write(const RawFrameChunk& chunk) = 0;
  virtual void Close() = 0;
};

}  // namespace muon::daq
