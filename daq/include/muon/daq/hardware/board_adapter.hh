#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "muon/daq/types/common.hh"

namespace muon::daq {

enum class WorkflowKind {
  kInitialize,
  kConfigureFull,
  kStartFresh,
  kStartRearmVolatile,
  kStop,
  kRecover,
};

struct WorkflowStepProgress {
  std::string substate;
  std::size_t step_index{0};
  std::size_t step_total{0};
};

struct CommandTransaction {
  std::uint64_t transaction_id{0};
  std::uint64_t connection_epoch{0};
  TimePoint issued_at{};
  TimePoint deadline{};
  std::size_t decode_error_retries{0};
  std::size_t max_decode_error_retries{2};
};

class IWorkflowCallbacks {
 public:
  virtual ~IWorkflowCallbacks() = default;
  virtual void OnStepProgress(const WorkflowStepProgress& progress) = 0;
  virtual void OnWorkflowSucceeded() = 0;
  virtual void OnWorkflowFailed(std::string_view reason) = 0;
  virtual void OnWorkflowTimeout(std::string_view step_name) = 0;
};

class IBoardWorkflow {
 public:
  virtual ~IBoardWorkflow() = default;
  [[nodiscard]] virtual WorkflowKind kind() const noexcept = 0;
  virtual void Start(IWorkflowCallbacks& callbacks) = 0;
  virtual void Cancel() noexcept = 0;
};

struct DemuxFrameMeta {
  std::uint16_t frame_index{0};
  std::uint32_t device_timestamp_ticks{0};
  bool crc_ok{true};
  bool index_gap{false};
};

class IDemuxSink {
 public:
  virtual ~IDemuxSink() = default;
  virtual void OnControlStatusBytes(ByteSpan frame, TimePoint observed_at) = 0;
  virtual void OnAcquisitionFrame(ByteSpan frame,
                                  const DemuxFrameMeta& meta,
                                  TimePoint observed_at) = 0;
};

// Zero-allocation Level-1 wire stream demuxer (daq:ADR-009, core:ADR-001).
// Separates control/status responses from acquisition frames and validates outer
// transport continuity without decoding inner front-end/chip hits.
class IStreamDemuxer {
 public:
  virtual ~IStreamDemuxer() = default;
  virtual void Reset() noexcept = 0;
  virtual void IngestChunk(ByteSpan chunk, TimePoint observed_at, IDemuxSink& sink) = 0;
};

// Hardware target adapter boundary (daq:ADR-007, daq:ADR-008).
// Encapsulates target-specific wire opcodes, framing, alignment constraints,
// and multi-step asynchronous workflows behind the 9-state host lifecycle.
class IBoardAdapter {
 public:
  virtual ~IBoardAdapter() = default;
  [[nodiscard]] virtual std::string_view target_id() const noexcept = 0;
  [[nodiscard]] virtual BoardCapabilities capabilities() const noexcept = 0;
  [[nodiscard]] virtual std::unique_ptr<IStreamDemuxer> CreateDemuxer() = 0;
  [[nodiscard]] virtual std::unique_ptr<IBoardWorkflow> CreateWorkflow(WorkflowKind kind) = 0;
};

}  // namespace muon::daq
