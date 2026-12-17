#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/qc/qc_component.hh"
#include "muon/qc/qc_types.hh"

namespace muon::qc {

// Thread-safe multi-component QC engine usable both offline (`muon-pipe qc`) and online
// (`muon_online_pipe` / `BackboneTelemetrySink`), exporting Boost.Histogram 1D/2D snapshots
// and self-describing `UsabilityStatus` verdicts (ADR-021).
class QcEngine {
 public:
  QcEngine();
  ~QcEngine();

  QcEngine(const QcEngine&) = delete;
  QcEngine& operator=(const QcEngine&) = delete;

  [[nodiscard]] bool Configure(const QcProfile& profile,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out);

  void Observe(const muon::edm::BatchFrame& frame);

  void SetRunMetadata(std::string run_id,
                      std::string run_dir,
                      std::size_t segments_checked,
                      std::uint64_t geometry_epoch_id);

  // Hot-swaps the active evaluation profile (e.g. field_target <-> open_sky_bench) while
  // preserving accumulated histograms and counters when component sets match.
  void SetProfile(const QcProfile& profile);

  // Optional live detector attitude override [roll_deg, pitch_deg] from active
  // station_extrinsics IOV (supersedes static DetectorGeometry site_rotation_deg).
  void SetLiveTiltOverrideDeg(std::optional<double> roll_deg, std::optional<double> pitch_deg);

  [[nodiscard]] QcProfile ActiveProfile() const;

  [[nodiscard]] QcReport BuildReport() const;

  void Reset();

 private:
  mutable std::mutex mu_{};
  QcProfile profile_{};
  muon::pipeline::ConditionsBundle conds_{};
  muon::edm::BatchSchema schema_{};
  bool configured_{false};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::vector<std::unique_ptr<IQcComponent>> components_{};
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  std::uint64_t total_events_{0U};
  std::uint64_t total_clusters_{0U};
  std::uint64_t total_tracks_{0U};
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
