#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/exposure.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/qc/qc_component.hh"
#include "muon/qc/qc_types.hh"

namespace muon::qc {

// Thread-safe multi-component QC engine usable both offline (`muon-pipe qc`) and online
// (`muon_online_pipe` / `BackboneTelemetrySink`), exporting Boost.Histogram 1D/2D snapshots,
// segmented `ExposureEpochSummary` slices, and self-describing `UsabilityStatus` verdicts (ADR-021).
class QcEngine {
 public:
  QcEngine();
  ~QcEngine();

  QcEngine(const QcEngine&) = delete;
  QcEngine& operator=(const QcEngine&) = delete;

  [[nodiscard]] bool Configure(const QcProfile& profile,
                               std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice,
                               const muon::pipeline::PipelineTuningConfig& tuning,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out);

  // ConditionsBundle overload using bundle.initial_slice + bundle.tuning.
  [[nodiscard]] bool Configure(const QcProfile& profile,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out);

  void Observe(const muon::edm::BatchFrame& frame);

  void SetRunMetadata(std::string run_id,
                      std::string run_dir,
                      std::size_t segments_checked,
                      std::uint64_t geometry_epoch_id);

  // Optional maximum gap (ns) before closing an exposure epoch and opening a new one.
  void SetEpochGapThresholdNs(std::int64_t gap_ns) noexcept;

  // Hot-swaps the active evaluation profile (e.g. field_target <-> open_sky_bench) while
  // preserving accumulated histograms and counters when component sets match.
  void SetProfile(const QcProfile& profile);

  // Optional live detector attitude override [roll_deg, pitch_deg].
  void SetLiveTiltOverrideDeg(std::optional<double> roll_deg, std::optional<double> pitch_deg);

  [[nodiscard]] QcProfile ActiveProfile() const;

  [[nodiscard]] std::vector<muon::conditions::v3::ExposureEpochSummary> BuildExposureEpochs() const;

  [[nodiscard]] QcReport BuildReport() const;

  void Reset();

 private:
  void UpdateExposureEpochLocked(
      const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& frame_slice,
      std::int64_t frame_t0_ns,
      std::int64_t frame_t1_ns);

  mutable std::mutex mu_{};
  QcProfile profile_{};
  muon::pipeline::ConditionsBundle conds_{};
  muon::pipeline::PipelineTuningConfig tuning_{};
  muon::edm::BatchSchema schema_{};
  bool configured_{false};
  std::shared_ptr<const muon::conditions::v3::ConditionsSlice> initial_slice_{};
  std::shared_ptr<const muon::conditions::v3::ConditionsSlice> latest_slice_{};
  std::shared_ptr<const muon::conditions::v3::PlanarEffectiveGeometry> eff_geom_{};
  std::unique_ptr<muon::conditions::v3::IAcceptanceModel> acceptance_model_{};
  std::vector<muon::conditions::v3::ExposureEpochSummary> epochs_{};
  std::string last_regime_key_{};
  std::int64_t epoch_gap_ns_{60'000'000'000LL};
  std::vector<std::unique_ptr<IQcComponent>> components_{};
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId diags_slot_{muon::edm::kInvalidSlotId};
  std::uint64_t total_events_{0U};
  std::uint64_t total_clusters_{0U};
  std::uint64_t total_tracks_{0U};
  std::array<std::uint8_t, 8> observed_adm_gain_f_{};
  std::uint8_t latest_observed_gain_f_{0U};
  std::uint64_t reg0_gain_mismatch_digis_{0U};
  std::string run_id_{};
  std::string run_dir_{};
  std::size_t segments_checked_{0U};
  std::uint64_t geometry_epoch_id_{1U};
  std::optional<double> live_roll_override_deg_{};
  std::optional<double> live_pitch_override_deg_{};
};

// IDataSink adapter feeding pipeline BatchFrames directly into a QcEngine.
class QcCollectorSink final : public muon::pipeline::IDataSink {
 public:
  explicit QcCollectorSink(std::shared_ptr<QcEngine> engine,
                           QcProfile profile,
                           std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice,
                           muon::pipeline::PipelineTuningConfig tuning = {});

  explicit QcCollectorSink(std::shared_ptr<QcEngine> engine,
                           QcProfile profile,
                           muon::pipeline::ConditionsBundle conds);

  [[nodiscard]] std::string_view Name() const noexcept override { return "qc_collector"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string& error_out) override;
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string& error_out) override;
  [[nodiscard]] bool Close(std::string& error_out) override;

 private:
  std::shared_ptr<QcEngine> engine_;
  QcProfile profile_;
  muon::pipeline::ConditionsBundle conds_;
  bool configured_{false};
};

}  // namespace muon::qc
