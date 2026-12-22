#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include <tbb/enumerable_thread_specific.h>

#include "muon/conditions/v3/types.hh"
#include "muon/pipeline/stage.hh"
#include "v3_slice_lookup.hh"

namespace muon::preprocess {

// Two-pass silicon/gas-strip common-mode noise filter (CMS APV25 / ADAS1128 algorithm).
class CommonModeFilter final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  struct IndexedDigi {
    std::uint64_t event_key{0};
    std::uint32_t chip_prefix{0};
    std::uint32_t row_idx{0};
  };

  struct CmScratch {
    std::vector<IndexedDigi> items{};
    std::vector<float> chip_offsets{};
    std::vector<float> vals{};
    std::vector<std::uint64_t> burst_events{};
    std::vector<float> hist_vals{};
  };

  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  muon::conditions::v3::CondSlotId cmap_slot_{muon::conditions::v3::kInvalidCondSlotId};
  detail::EpochChannelMapHolder cmap_cache_{};
  std::unordered_set<std::int32_t> non_tracker_chambers_{};
  std::string mode_{"dense_only"};
  std::size_t min_chip_occupancy_{96U};
  std::size_t min_channels_{32U};
  double outlier_sigma_{3.5};
  double coherent_cm_threshold_adc_{120.0};
  std::size_t coherent_channel_threshold_{48U};
  mutable tbb::enumerable_thread_specific<CmScratch> tls_scratch_{};
};

void RegisterCommonModeFilterStage();

}  // namespace muon::preprocess
