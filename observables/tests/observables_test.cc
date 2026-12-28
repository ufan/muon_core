#include "muon/observables/observables.hh"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/edm/column_schema.hh"
#include "muon/edm/planar_edm.hh"

namespace {

using namespace muon::edm;
using namespace muon::observables;

// Custom future Recon EDM representation (non-Track!) verifying that `Muon::Observables`
// does NOT lock callers into `muon::edm::Track` or fixed output structs.
struct ScatteringKinkRecord {
  static constexpr const char* kTypeName = "muon.edm.test.ScatteringKinkRecord";

  std::uint64_t event_key{0};
  double delta_theta_mrad{0.0};
  double momentum_proxy_gev{0.0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &ScatteringKinkRecord::event_key),
        MakeField("delta_theta_mrad", &ScatteringKinkRecord::delta_theta_mrad),
        MakeField("momentum_proxy_gev", &ScatteringKinkRecord::momentum_proxy_gev));
  }
};

class CustomKinkRmsObservable final : public IObservableCalculator {
 public:
  std::string_view TypeId() const noexcept override { return "test.scattering_kink_rms"; }
  std::string_view Description() const noexcept override {
    return "Custom non-Track observable computing Coulomb scattering kink RMS distribution";
  }

  bool Bind(const BatchSchema& schema, const ObservableContext&, std::string& error_out) override {
    slot_ = schema.FindSlot("recon.kinks");
    if (slot_ == kInvalidSlotId) {
      error_out = "missing recon.kinks column";
      return false;
    }
    Reset();
    return true;
  }

  void Reset() override {
    sum_sq_ = 0.0;
    count_ = 0U;
    bins_.assign(10U, 0.0);
  }

  void Accumulate(const BatchFrame& frame, const ObservableContext&) override {
    if (!frame.SlotWritten(slot_)) return;
    for (const auto& r : frame.ConstColumn<ScatteringKinkRecord>(slot_).rows()) {
      sum_sq_ += r.delta_theta_mrad * r.delta_theta_mrad;
      ++count_;
      const int idx = std::clamp(static_cast<int>(std::abs(r.delta_theta_mrad) / 5.0), 0, 9);
      bins_[static_cast<std::size_t>(idx)] += 1.0;
    }
  }

  bool Finalize(const ObservableContext&,
                std::vector<ObservableArtifact>& artifacts_out,
                std::string&) const override {
    ObservableArtifact art{};
    art.id = "coulomb_kink_spectrum";
    art.kind = "custom_1d";
    art.unit = "mrad";
    art.description = std::string(Description());
    art.producer_type_id = std::string(TypeId());
    art.axes = {ObservableAxisSpec{"abs_kink_mrad", "mrad", 10U, 0.0, 50.0, {}}};
    art.series["counts"] = bins_;
    art.scalars["entries"] = static_cast<double>(count_);
    art.scalars["rms_mrad"] =
        (count_ > 0U) ? std::sqrt(sum_sq_ / static_cast<double>(count_)) : 0.0;
    artifacts_out.push_back(std::move(art));
    return true;
  }

 private:
  SlotId slot_{kInvalidSlotId};
  double sum_sq_{0.0};
  std::uint64_t count_{0U};
  std::vector<double> bins_{};
};

}  // namespace

TEST_CASE("Muon::Observables open-set extensibility over non-Track Recon EDM columns",
          "[observables][extensibility]") {
  RegisterBuiltinEdmColumns();
  ColumnSchemaRegistry::Instance().Register<ScatteringKinkRecord>();
  RegisterBuiltinObservables();

  REQUIRE(ObservableRegistry::Instance().RegisterCalculator(
      "test.scattering_kink_rms", "Custom scattering kink observable",
      []() { return std::make_unique<CustomKinkRmsObservable>(); }));

  BatchSchema schema;
  std::string err;
  const SlotId kink_slot =
      schema.DeclareColumn("recon.kinks", ScatteringKinkRecord::kTypeName, "custom_recon", &err);
  REQUIRE(kink_slot != kInvalidSlotId);

  ObservableSession session;
  REQUIRE(session.Configure({"test.scattering_kink_rms"}, {}, err));
  REQUIRE(session.Bind(schema, err));

  BatchFrame frame(schema);
  auto& col = frame.MutableColumn<ScatteringKinkRecord>(kink_slot);
  col.push_back(ScatteringKinkRecord{1U, 12.0, 1.8});
  col.push_back(ScatteringKinkRecord{2U, -16.0, 1.2});
  frame.CommitSlotWritten(kink_slot);

  session.Accumulate(frame);

  std::vector<ObservableArtifact> artifacts;
  REQUIRE(session.Finalize(artifacts, err));
  REQUIRE(artifacts.size() == 1U);
  CHECK(artifacts[0].id == "coulomb_kink_spectrum");
  CHECK(artifacts[0].scalars.at("entries") == Catch::Approx(2.0));
  // sqrt((144 + 256) / 2) = sqrt(200) = 14.1421356
  CHECK(artifacts[0].scalars.at("rms_mrad") == Catch::Approx(std::sqrt(200.0)).margin(1e-6));

  const auto j = nlohmann::json::parse(FormatObservableArtifactsJson(artifacts));
  CHECK(j["schema"] == "muon.observables.v1");
  CHECK(j["artifacts"].size() == 1U);
}

TEST_CASE("Muon::Observables built-in directional flux, empirical transmission, and distributions",
          "[observables][builtin]") {
  RegisterBuiltinEdmColumns();
  RegisterBuiltinObservables();

  BatchSchema schema;
  std::string err;
  const SlotId tr_slot = schema.DeclareColumn("tracks", Track::kTypeName, "recon", &err);
  const SlotId sp_slot = schema.DeclareColumn("spacepoints", SpacePoint::kTypeName, "recon", &err);
  const SlotId cl_slot = schema.DeclareColumn("clusters", Cluster1D::kTypeName, "recon", &err);
  REQUIRE(tr_slot != kInvalidSlotId);
  REQUIRE(sp_slot != kInvalidSlotId);
  REQUIRE(cl_slot != kInvalidSlotId);

  ObservableSink sink;
  REQUIRE(sink.Open(schema, err));
  sink.session().SetFallbackLiveSeconds(10.0);

  BatchFrame frame(schema);
  auto& tracks = frame.MutableColumn<Track>(tr_slot);
  auto& sps = frame.MutableColumn<SpacePoint>(sp_slot);
  auto& cls = frame.MutableColumn<Cluster1D>(cl_slot);

  for (std::uint64_t i = 0; i < 40U; ++i) {
    Track tr{};
    tr.event_key = i + 1U;
    tr.ref_z_mm = 0.0;
    tr.x0_mm = 10.0;
    tr.y0_mm = -15.0;
    tr.kx = 0.05;
    tr.ky = -0.05;
    tr.theta_deg = std::atan(std::hypot(tr.kx, tr.ky)) * (180.0 / 3.14159265358979323846);
    tr.n_layers_x = 3;
    tr.n_layers_y = 3;
    tr.ndf = 2;
    tracks.push_back(tr);

    SpacePoint sp{};
    sp.event_key = tr.event_key;
    sp.z_mm = 150.0;
    sp.x_mm = tr.x0_mm + tr.kx * 150.0 + 0.12;
    sp.y_mm = tr.y0_mm + tr.ky * 150.0 - 0.08;
    sp.charge_fc = 46.0f;
    sps.push_back(sp);

    Cluster1D cl{};
    cl.event_key = tr.event_key;
    cl.total_charge_fc = 46.0f;
    cls.push_back(cl);
  }
  frame.CommitSlotWritten(tr_slot);
  frame.CommitSlotWritten(sp_slot);
  frame.CommitSlotWritten(cl_slot);

  REQUIRE(sink.Consume(frame, err));
  REQUIRE(sink.Close(err));

  std::vector<ObservableArtifact> arts;
  REQUIRE(sink.session().Finalize(arts, err));
  // directional_flux + (zenith, residuals, charge) + dut_efficiency_2d = 5 artifacts
  REQUIRE(arts.size() == 5U);

  const ObservableArtifact* flux_art = nullptr;
  const ObservableArtifact* chg_art = nullptr;
  const ObservableArtifact* dut_art = nullptr;
  for (const auto& a : arts) {
    if (a.id == "directional_flux") flux_art = &a;
    if (a.id == "cluster_charge") chg_art = &a;
    if (a.id == "dut_efficiency_2d") dut_art = &a;
  }
  REQUIRE(flux_art != nullptr);
  REQUIRE(chg_art != nullptr);
  REQUIRE(dut_art != nullptr);
  CHECK(flux_art->scalars.at("total_tracks") == Catch::Approx(40.0));
  CHECK(chg_art->scalars.at("entries") == Catch::Approx(40.0));
  CHECK(dut_art->scalars.at("mean_efficiency") == Catch::Approx(1.0));

  // Verify empirical self-ratio gives R = 1.000 across occupied bin.
  std::vector<muon::conditions::v3::ExposureEpochSummary> epochs(1);
  epochs[0].valid_live_seconds = 10.0;
  ObservableArtifact ratio_art;
  DirectionalFluxGridConfig gcfg{};
  REQUIRE(ComputeDirectionalFluxArtifact(tracks.rows(), epochs, gcfg, flux_art, ratio_art, err));
  double max_r = 0.0;
  for (double r : ratio_art.series.at("transmission_ratio")) {
    max_r = std::max(max_r, r);
  }
  CHECK(max_r == Catch::Approx(1.0).margin(1e-9));
}
