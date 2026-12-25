#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/pipeline/stage.hh"
#include "muon/qc/qc_types.hh"

namespace muon::qc {

struct QcEvalContext {
  const QcProfile* profile{nullptr};
  const muon::conditions::v3::PlanarEffectiveGeometry* eff_geometry{nullptr};
  const muon::conditions::v3::ConditionsSlice* slice{nullptr};
  const muon::pipeline::PipelineTuningConfig* tuning{nullptr};
  std::uint64_t total_events{0U};
  std::uint64_t total_clusters{0U};
  std::uint64_t total_tracks{0U};
};

// Extensible plugin interface for modular scientific Data Quality Control components (ADR-021 §5).
class IQcComponent {
 public:
  virtual ~IQcComponent() = default;

  [[nodiscard]] virtual std::string_view Id() const noexcept = 0;
  [[nodiscard]] virtual std::string_view Description() const noexcept = 0;

  [[nodiscard]] virtual bool Configure(const QcProfile& profile,
                                       const muon::pipeline::ConditionsBundle& conds,
                                       const muon::edm::BatchSchema& schema,
                                       std::string& error_out) = 0;

  virtual void Observe(const muon::edm::BatchFrame& frame) = 0;

  virtual void Evaluate(const QcEvalContext& ctx, QcReport& report_io) const = 0;
};

// Thread-safe registry for built-in and dynamically loaded `IQcComponent` plugins.
class QcComponentRegistry {
 public:
  using FactoryFn = std::function<std::unique_ptr<IQcComponent>()>;

  [[nodiscard]] static QcComponentRegistry& Instance();

  void Register(std::string id, FactoryFn factory);
  [[nodiscard]] std::unique_ptr<IQcComponent> Create(std::string_view id) const;
  [[nodiscard]] std::vector<std::string> ListIds() const;

 private:
  QcComponentRegistry();
};

// Ensures all 8 built-in QC components are registered.
void RegisterBuiltinQcComponents();

}  // namespace muon::qc
