#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <tbb/enumerable_thread_specific.h>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Two-pass silicon/gas-strip common-mode noise filter (CMS APV25 / ADAS1128 algorithm):
//   Pass 1: unclipped chip median m0 = median(s_i) across all unmasked channels on (event, chip)
//           when chip occupancy >= required_occupancy (tracks >3.5*sigma CM jumps without clipping).
//   Pass 2: signal-clipped baseline mean CM = mean_{i : |s_i - m0| <= outlier_sigma * sigma_i}(s_i),
//           achieving sigma/sqrt(N) baseline estimator variance while rejecting MIP signal strips.
// Defaults to mode="dense_only" (min_chip_occupancy=96) so sparse hardware-zero-suppressed 0x0B
// cosmic frames are untouched unless a coherent high-multiplicity burst hits the chip.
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
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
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
