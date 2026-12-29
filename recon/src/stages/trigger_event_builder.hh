#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <unordered_set>
#include <vector>

#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Ordered M:1 sliding-window trigger event builder assembling Cluster1Ds into
// EventDepot frames while deduplicating/retiring closed event keys so lagging ADMs
// never emit duplicate EventHeader entries.
class TriggerEventBuilder final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool ProcessWindowed(const muon::edm::FrameLease& in_lease,
                                     std::vector<muon::edm::FrameLease>& out_leases,
                                     muon::pipeline::StageExecContext& ctx,
                                     std::string& error_out) override;

  [[nodiscard]] bool FlushWindowed(std::vector<muon::edm::FrameLease>& out_leases,
                                   muon::pipeline::StageExecContext& ctx,
                                   std::string& error_out) override;

 private:
  struct OpenEvent {
    std::uint64_t event_key{0};
    std::uint32_t trigger_id{0};
    std::uint64_t t0_ns{0};
    std::uint64_t first_seen_wall_ns{0};
    std::uint64_t batch_timestamp_ns{0};
    std::uint32_t exposure_epoch_idx{0};
    bool has_clusters{false};
    std::shared_ptr<const void> slice_opaque{};
    std::vector<muon::edm::Cluster1D> clusters{};
    std::vector<muon::edm::ChipDiag> diags{};
  };

  [[nodiscard]] bool EmitEventBatches(std::vector<OpenEvent>& newly_ready,
                                      bool flush_partial,
                                      std::vector<muon::edm::FrameLease>& out_leases,
                                      muon::pipeline::StageExecContext& ctx,
                                      std::string& error_out);

  void MarkRetired(std::uint64_t event_key);

  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId diags_in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId ev_clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId ev_diags_slot_{muon::edm::kInvalidSlotId};
  std::size_t open_cluster_events_{0U};
  bool saw_input_diags_{false};
  std::unordered_set<std::int32_t> dut_chambers_{};
  std::unordered_set<std::int32_t> disabled_chambers_{};
  bool has_explicit_expected_layers_{false};
  std::size_t window_triggers_{256U};
  std::size_t events_per_frame_{16U};
  std::size_t expected_layers_{3U};
  std::size_t burst_plane_cluster_threshold_{20U};
  std::size_t burst_plane_strip_threshold_{64U};
  std::size_t burst_min_saturated_planes_{3U};
  std::size_t burst_total_cluster_threshold_{96U};
  double tick_ns_{8.0};
  std::size_t max_retired_keys_{8192U};
  std::map<std::uint64_t, OpenEvent> open_events_{};
  std::deque<std::uint64_t> open_order_{};
  std::unordered_set<std::uint64_t> retired_set_{};
  std::deque<std::uint64_t> retired_fifo_{};
  std::deque<OpenEvent> buffered_events_{};
  std::uint64_t emitted_batches_{0U};
  std::uint64_t last_input_timestamp_ns_{0U};
  std::uint64_t max_open_dwell_ns_{500'000'000ULL};
  std::uint64_t last_emit_wall_ns_{0U};
  std::string last_run_id_{};
};

void RegisterTriggerEventBuilderStage();

}  // namespace muon::recon
