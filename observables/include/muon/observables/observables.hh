#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/component/component_registry.hh"
#include "muon/conditions/v3/exposure.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/pipeline/data_endpoint.hh"

namespace muon::observables {

// Self-describing N-dimensional axis definition for binned/gridded observables.
struct ObservableAxisSpec {
  std::string name{};
  std::string unit{};
  std::size_t bins{0U};
  double min_value{0.0};
  double max_value{0.0};
  // Optional explicit variable-width bin edges (size == bins + 1 when non-empty).
  std::vector<double> bin_edges{};
};

// Open-set, schema-free physical or detector observable product.
// Calculators may emit arbitrary 0D scalars, 1D distributions, 2D angular/spatial grids,
// or multi-series tables without locking callers into a rigid struct hierarchy.
struct ObservableArtifact {
  std::string id{};
  std::string kind{};  // e.g. "scalar_set" | "hist_1d" | "grid_2d" | "series_table" | custom
  std::string unit{};
  std::string description{};
  std::string producer_type_id{};
  std::vector<ObservableAxisSpec> axes{};
  std::map<std::string, std::vector<double>> series{};
  std::map<std::string, double> scalars{};
  std::map<std::string, std::string> attributes{};
};

// Open-set execution context shared across observable calculators.
// Supports optional multi-epoch conditions exposure (`ExposureEpochSummary[]`),
// empirical reference artifacts (e.g. open-sky reference run for R = Phi_obs / Phi_ref),
// and free-form per-calculator parameters.
struct ObservableContext {
  const std::vector<muon::conditions::v3::ExposureEpochSummary>* exposure_epochs{nullptr};
  double fallback_live_seconds{0.0};
  const ObservableArtifact* reference_artifact{nullptr};
  std::unordered_map<std::string, std::string> params{};
};

// Open-set pre-inversion observable calculator interface.
// Implementations inspect `BatchSchema` dynamically at `Bind()` time so future `Recon` outputs
// (3D TPC segments, scattering angles, waveform features, multi-track bundles) and newly mined
// observables integrate without altering core signatures. Tomographic density/image inversion
// requiring external geological/CAD priors stays strictly outside `MuonCore`.
class IObservableCalculator {
 public:
  virtual ~IObservableCalculator() = default;

  [[nodiscard]] virtual std::string_view TypeId() const noexcept = 0;
  [[nodiscard]] virtual std::string_view Description() const noexcept = 0;

  [[nodiscard]] virtual bool Bind(const muon::edm::BatchSchema& schema,
                                  const ObservableContext& ctx,
                                  std::string& error_out) = 0;

  virtual void Reset() = 0;

  virtual void Accumulate(const muon::edm::BatchFrame& frame,
                          const ObservableContext& ctx) = 0;

  [[nodiscard]] virtual bool Finalize(const ObservableContext& ctx,
                                      std::vector<ObservableArtifact>& artifacts_out,
                                      std::string& error_out) const = 0;
};

// Thread-safe `Muon::Component`-backed registry for built-in and dynamic `.so` observable plugins.
class ObservableRegistry {
 public:
  using FactoryFn = std::function<std::unique_ptr<IObservableCalculator>()>;

  [[nodiscard]] static ObservableRegistry& Instance();

  ObservableRegistry(const ObservableRegistry&) = delete;
  ObservableRegistry& operator=(const ObservableRegistry&) = delete;

  bool RegisterCalculator(muon::component::ComponentMeta meta, FactoryFn factory);
  bool RegisterCalculator(std::string type_id, std::string description, FactoryFn factory);

  [[nodiscard]] bool Has(std::string_view type_id) const;
  [[nodiscard]] std::unique_ptr<IObservableCalculator> Create(std::string_view type_id) const;
  [[nodiscard]] std::vector<std::string> ListTypeIds() const;

  [[nodiscard]] bool LoadPlugin(const std::string& so_path, std::string& error_out);

  [[nodiscard]] muon::component::ComponentRegistry<IObservableCalculator>& ComponentRegistry() {
    return components_;
  }

 private:
  ObservableRegistry();
  muon::component::ComponentRegistry<IObservableCalculator> components_{
      muon::component::ComponentKind::kUnspecified};
};

// Registers built-in pre-inversion observable calculators:
// - `observables.directional_flux` (2D (kx, ky) exposure, angular flux, R = Phi_obs / Phi_ref, -ln R)
// - `observables.track_distributions` (zenith angle, spatial residuals, cluster charge)
// - `observables.planar_dut_efficiency` (2D spatial pass/trial efficiency map)
void RegisterBuiltinObservables();

// Coordinates a set of `IObservableCalculator` instances across streaming `BatchFrame`s.
class ObservableSession {
 public:
  ObservableSession() = default;

  [[nodiscard]] bool Configure(
      const std::vector<std::string>& calculator_type_ids,
      const std::unordered_map<std::string, ObservableContext>& per_calc_ctx,
      std::string& error_out);

  void AddCalculator(std::unique_ptr<IObservableCalculator> calc, ObservableContext ctx = {});

  [[nodiscard]] bool Bind(const muon::edm::BatchSchema& schema, std::string& error_out);
  void Reset();
  void Accumulate(const muon::edm::BatchFrame& frame);

  void SetExposureEpochs(const std::vector<muon::conditions::v3::ExposureEpochSummary>* epochs);
  void SetFallbackLiveSeconds(double live_seconds) noexcept;

  [[nodiscard]] bool Finalize(std::vector<ObservableArtifact>& artifacts_out,
                              std::string& error_out) const;

 private:
  struct BoundItem {
    std::unique_ptr<IObservableCalculator> calc{};
    ObservableContext ctx{};
  };
  std::vector<BoundItem> items_{};
  const std::vector<muon::conditions::v3::ExposureEpochSummary>* shared_epochs_{nullptr};
  double shared_live_seconds_{0.0};
};

// Pipeline `IDataSink` adapter accumulating open-set observables directly from `CompiledPipeline`.
class ObservableSink final : public muon::pipeline::IDataSink {
 public:
  explicit ObservableSink(std::vector<std::string> calculator_type_ids = {},
                          std::unordered_map<std::string, ObservableContext> per_calc_ctx = {});
  ~ObservableSink() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "ObservableSink"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string& error_out) override;
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string& error_out) override;
  [[nodiscard]] bool Close(std::string& error_out) override;

  [[nodiscard]] ObservableSession& session() noexcept { return session_; }
  [[nodiscard]] const ObservableSession& session() const noexcept { return session_; }

 private:
  std::vector<std::string> requested_ids_{};
  std::unordered_map<std::string, ObservableContext> per_calc_ctx_{};
  ObservableSession session_{};
  mutable std::mutex mu_{};
};

// Convenience configuration for 2D (kx, ky) directional exposure, flux, and relative transmission.
struct DirectionalFluxGridConfig {
  std::size_t bins_kx{24U};
  std::size_t bins_ky{24U};
  double kx_min{-0.6};
  double kx_max{0.6};
  double ky_min{-0.6};
  double ky_max{0.6};
  // Analytical open-sky baseline exponent n in I(theta) ~ cos^n(theta) when no empirical
  // reference artifact is supplied (`reference_artifact == nullptr`).
  double analytical_cos_exponent{2.0};
  double analytical_i0_flux_hz_per_sr{1.0};
  std::array<double, 3> ray_origin_det_mm{0.0, 0.0, 0.0};
};

// Evaluates directional exposure E(kx, ky), differential angular flux Phi(kx, ky),
// relative transmission ratio R(kx, ky) = Phi_obs / Phi_ref +/- sigma_R, and logarithmic
// opacity observable -ln(R) over arbitrary track vectors and multi-epoch ExposureEpochSummary[].
[[nodiscard]] bool ComputeDirectionalFluxArtifact(
    const std::vector<muon::edm::Track>& tracks,
    const std::vector<muon::conditions::v3::ExposureEpochSummary>& epochs,
    const DirectionalFluxGridConfig& cfg,
    const ObservableArtifact* empirical_reference,
    ObservableArtifact& artifact_out,
    std::string& error_out);

// Serializes open-set ObservableArtifact collection into canonical JSON string (nlohmann_json in .cc).
[[nodiscard]] std::string FormatObservableArtifactsJson(
    const std::vector<ObservableArtifact>& artifacts,
    int indent = 2);

}  // namespace muon::observables
