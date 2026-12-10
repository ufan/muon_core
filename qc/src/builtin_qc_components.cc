#include "muon/qc/qc_component.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/histogram.hpp>

#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"

namespace muon::qc {

namespace {

namespace bh = boost::histogram;
using namespace muon::edm;
using namespace muon::pipeline;

constexpr double kPi = 3.14159265358979323846;

double HistQuantile(const bh::histogram<std::tuple<bh::axis::regular<double>>>& h,
                    double q) noexcept {
  const auto& ax = h.axis(0);
  const std::size_t nbins = static_cast<std::size_t>(ax.size());
  double total = static_cast<double>(h.at(-1)) + static_cast<double>(h.at(static_cast<int>(nbins)));
  for (std::size_t i = 0U; i < nbins; ++i) {
    total += static_cast<double>(h.at(static_cast<int>(i)));
  }
  if (total <= 0.0) return 0.0;
  const double target = std::clamp(q, 0.0, 1.0) * total;
  double cum = static_cast<double>(h.at(-1));
  if (cum >= target) return ax.bin(0).lower();
  for (std::size_t i = 0U; i < nbins; ++i) {
    const double c = static_cast<double>(h.at(static_cast<int>(i)));
    if (cum + c >= target) {
      const double lo = ax.bin(static_cast<int>(i)).lower();
      const double hi = ax.bin(static_cast<int>(i)).upper();
      const double frac = (c > 0.0) ? ((target - cum) / c) : 0.5;
      return lo + std::clamp(frac, 0.0, 1.0) * (hi - lo);
    }
    cum += c;
  }
  return ax.bin(static_cast<int>(nbins - 1U)).upper();
}

ExportedHist1D ExportRegular1D(const bh::histogram<std::tuple<bh::axis::regular<double>>>& h,
                               std::string id,
                               std::string unit,
                               std::string axis_name,
                               double /*sum_x*/,
                               double /*sum_x2*/,
                               std::uint64_t entries) {
  ExportedHist1D out{};
  out.id = std::move(id);
  const auto& ax = h.axis(0);
  const std::size_t nbins = static_cast<std::size_t>(ax.size());
  out.axis.name = std::move(axis_name);
  out.axis.unit = std::move(unit);
  out.axis.n_bins = static_cast<std::uint32_t>(nbins);
  out.axis.min_val = ax.bin(0).lower();
  out.axis.max_val = ax.bin(static_cast<int>(nbins - 1U)).upper();
  out.counts.resize(nbins, 0.0);
  for (std::size_t i = 0U; i < nbins; ++i) {
    out.counts[i] = static_cast<double>(h.at(static_cast<int>(i)));
  }
  out.underflow = static_cast<std::uint64_t>(h.at(-1));
  out.overflow = static_cast<std::uint64_t>(h.at(static_cast<int>(nbins)));
  out.entries = entries;
  return out;
}

ExportedHist2D ExportRegular2D(
    const bh::histogram<std::tuple<bh::axis::regular<double>, bh::axis::regular<double>>>& h,
    std::string id,
    std::string x_unit,
    std::string x_label,
    std::string y_unit,
    std::string y_label,
    std::uint64_t entries) {
  ExportedHist2D out{};
  out.id = std::move(id);
  const auto& ax = h.axis(0);
  const auto& ay = h.axis(1);
  const std::size_t nx = static_cast<std::size_t>(ax.size());
  const std::size_t ny = static_cast<std::size_t>(ay.size());
  out.x_axis.name = std::move(x_label);
  out.x_axis.unit = std::move(x_unit);
  out.x_axis.n_bins = static_cast<std::uint32_t>(nx);
  out.x_axis.min_val = ax.bin(0).lower();
  out.x_axis.max_val = ax.bin(static_cast<int>(nx - 1U)).upper();
  out.y_axis.name = std::move(y_label);
  out.y_axis.unit = std::move(y_unit);
  out.y_axis.n_bins = static_cast<std::uint32_t>(ny);
  out.y_axis.min_val = ay.bin(0).lower();
  out.y_axis.max_val = ay.bin(static_cast<int>(ny - 1U)).upper();
  out.counts.resize(nx * ny, 0.0);
  for (std::size_t iy = 0U; iy < ny; ++iy) {
    for (std::size_t ix = 0U; ix < nx; ++ix) {
      out.counts[iy * nx + ix] =
          static_cast<double>(h.at(static_cast<int>(ix), static_cast<int>(iy)));
    }
  }
  out.entries = entries;
  return out;
}

constexpr std::size_t kPullWindowCap = 10000U;

double ComputeMedianInPlace(std::vector<double>& scratch) noexcept {
  if (scratch.empty()) return 0.0;
  const std::size_t mid = scratch.size() / 2U;
  std::nth_element(scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(mid),
                   scratch.end());
  double m = scratch[mid];
  if ((scratch.size() & 1U) == 0U) {
    m = 0.5 * (m + *std::max_element(scratch.begin(),
                                     scratch.begin() + static_cast<std::ptrdiff_t>(mid)));
  }
  return m;
}

struct PullRingBuffer {
  std::vector<double> buf{};
  std::size_t head{0U};
  std::size_t count{0U};
  std::uint64_t write_seq{0U};

  mutable std::uint64_t evaluated_seq{0U};
  mutable double cached_median{0.0};
  mutable double cached_mad_sigma{1.0};

  void Reset(std::size_t cap = kPullWindowCap) {
    buf.assign(cap, 0.0);
    head = 0U;
    count = 0U;
    write_seq = 0U;
    evaluated_seq = 0U;
    cached_median = 0.0;
    cached_mad_sigma = 1.0;
  }

  [[nodiscard]] bool empty() const noexcept { return count == 0U; }
  [[nodiscard]] std::size_t size() const noexcept { return count; }

  void Push(double val) noexcept {
    if (buf.empty()) return;
    buf[head] = val;
    head = (head + 1U == buf.size()) ? 0U : (head + 1U);
    if (count < buf.size()) ++count;
    ++write_seq;
  }

  void EvaluateCached(std::vector<double>& scratch) const {
    if (count == 0U) {
      cached_median = 0.0;
      cached_mad_sigma = 1.0;
      evaluated_seq = write_seq;
      return;
    }
    if (evaluated_seq == write_seq) {
      return;
    }
    scratch.resize(count);
    std::copy_n(buf.data(), count, scratch.data());
    const double med = ComputeMedianInPlace(scratch);
    double mad_sigma = 1.0;
    if (count >= 4U) {
      for (double& x : scratch) {
        x = std::fabs(x - med);
      }
      mad_sigma = 1.4826 * ComputeMedianInPlace(scratch);
    }
    cached_median = med;
    cached_mad_sigma = mad_sigma;
    evaluated_seq = write_seq;
  }
};

// Regularized upper incomplete gamma Q(a, x) for exact chi2 p-value (a = ndf / 2, x = chi2 / 2).
double Chi2UpperPValue(double chi2, int ndf) noexcept {
  if (ndf <= 0 || chi2 < 0.0 || !std::isfinite(chi2)) return 0.0;
  if (ndf == 1) {
    return std::erfc(std::sqrt(0.5 * chi2));
  }
  if (ndf == 2) {
    return std::exp(-0.5 * chi2);
  }
  // Exact closed form for even ndf = 2k: exp(-x) * sum_{j=0}^{k-1} x^j / j!
  const double x = 0.5 * chi2;
  if ((ndf & 1) == 0) {
    const int k = ndf / 2;
    double term = 1.0;
    double sum = 1.0;
    for (int j = 1; j < k; ++j) {
      term *= x / static_cast<double>(j);
      sum += term;
    }
    return std::clamp(std::exp(-x) * sum, 0.0, 1.0);
  }
  // Odd ndf = 2k + 1: erfc(sqrt(x)) + exp(-x)*sqrt(x/pi) * sum_{j=0}^{k-1} ...
  const double z = std::sqrt(x);
  double p = std::erfc(z);
  const int k = ndf / 2;
  double term = std::exp(-x) * 2.0 * z / std::sqrt(kPi);
  for (int j = 0; j < k; ++j) {
    if (j > 0) term *= (2.0 * x) / static_cast<double>(2 * j + 1);
    p += term;
  }
  return std::clamp(p, 0.0, 1.0);
}

double TagProbeMatchRadiusMm(const muon::conditions::DetectorGeometry* geom,
                             std::size_t layer) noexcept {
  if (geom == nullptr || layer >= geom->layer_count()) return 15.0;
  const auto& lg = geom->layers()[layer];
  const double pitch = std::max(0.05, std::max(lg.x_plane.width_mm, lg.y_plane.width_mm));
  const double min_size = std::max(20.0, std::min(lg.size_x_mm, lg.size_y_mm));
  return std::clamp(10.0 * pitch, 4.0, std::min(15.0, 0.08 * min_size));
}

const SpacePoint* SelectCleanTagPoint(const std::vector<const SpacePoint*>& cands,
                                      const muon::conditions::DetectorGeometry* geom,
                                      std::size_t layer) noexcept {
  if (cands.empty()) return nullptr;
  bool has_charge = false;
  for (const SpacePoint* sp : cands) {
    if (sp != nullptr && (sp->x_charge_fc + sp->y_charge_fc) > 0.0f) {
      has_charge = true;
      break;
    }
  }
  if (!has_charge) {
    return (cands.size() == 1U) ? cands[0] : nullptr;
  }
  double q_mpv = 45.0;
  if (geom != nullptr && layer < geom->layer_count() && geom->layers()[layer].mpv_charge_fc > 0.0) {
    q_mpv = geom->layers()[layer].mpv_charge_fc;
  }
  const SpacePoint* best = nullptr;
  double best_q = 0.0;
  double second_q = 0.0;
  std::size_t clean_count = 0U;
  for (const SpacePoint* sp : cands) {
    if (sp == nullptr) continue;
    const double qx = static_cast<double>(sp->x_charge_fc);
    const double qy = static_cast<double>(sp->y_charge_fc);
    const double qsum = qx + qy;
    if (std::min(qx, qy) < 0.30 * q_mpv || qsum < 0.90 * q_mpv) continue;
    if (qsum > 1e-6 && (std::fabs(qx - qy) / qsum) > 0.65) continue;
    ++clean_count;
    if (qsum > best_q) {
      second_q = best_q;
      best_q = qsum;
      best = sp;
    } else if (qsum > second_q) {
      second_q = qsum;
    }
  }
  if (clean_count == 1U) return best;
  if (clean_count >= 2U && clean_count <= 4U && best_q >= 2.0 * second_q) return best;
  return nullptr;
}

// ---------------------------------------------------------------------------
// 1. ReadoutIntegrityQc
// ---------------------------------------------------------------------------
class ReadoutIntegrityQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "readout_integrity_qc"; }
  std::string_view Description() const noexcept override {
    return "Checks event counts, timestamp monotonicity, and empty readout stalls";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    events_slot_ = schema.FindSlot("events");
    events_seen_ = 0U;
    non_monotonic_ts_ = 0U;
    last_t0_ns_ = 0U;
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (events_slot_ == kInvalidSlotId || !frame.SlotWritten(events_slot_)) return;
    const auto& ev = frame.ConstColumn<EventHeader>(events_slot_);
    for (const auto& e : ev.rows()) {
      ++events_seen_;
      if (last_t0_ns_ > 0U && e.t0_ns > 0U && e.t0_ns + 1000000ULL < last_t0_ns_) {
        ++non_monotonic_ts_;
      }
      if (e.t0_ns > 0U) last_t0_ns_ = e.t0_ns;
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "event_statistics";
    f.observed_value = static_cast<double>(ctx.total_events);
    f.threshold_expr = ">= " + std::to_string(ctx.profile->min_events_qc);
    if (ctx.total_events < ctx.profile->min_events_qc) {
      f.severity = QcSeverity::kInconclusiveLowStats;
      f.message = "Event count below statistical QC floor";
    } else {
      f.severity = QcSeverity::kPass;
      f.message = "Sufficient event statistics for QC";
    }
    report.findings.push_back(std::move(f));

    if (events_seen_ > 0U) {
      const double nm_frac =
          static_cast<double>(non_monotonic_ts_) / static_cast<double>(events_seen_);
      QcCheckFinding ts{};
      ts.component_id = std::string(Id());
      ts.check_id = "timestamp_monotonicity";
      ts.observed_value = nm_frac;
      ts.threshold_expr = "<= 0.05";
      ts.severity = (nm_frac <= 0.05) ? QcSeverity::kPass : QcSeverity::kWarn;
      ts.message = (nm_frac <= 0.05) ? "Event timestamps monotonic"
                                     : "Elevated non-monotonic event timestamps";
      report.findings.push_back(std::move(ts));
    }
  }

 private:
  SlotId events_slot_{kInvalidSlotId};
  std::uint64_t events_seen_{0U};
  std::uint64_t non_monotonic_ts_{0U};
  std::uint64_t last_t0_ns_{0U};
};

// ---------------------------------------------------------------------------
// 2. CalibrationHealthQc
// ---------------------------------------------------------------------------
class CalibrationHealthQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "calibration_health_qc"; }
  std::string_view Description() const noexcept override {
    return "Monitors pedestal fallback fraction and masked channel health";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    digis_slot_ = schema.FindSlot("digis.zs");
    if (digis_slot_ == kInvalidSlotId) digis_slot_ = schema.FindSlot("digis.ped");
    total_digis_ = 0U;
    fallback_digis_ = 0U;
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (digis_slot_ == kInvalidSlotId || !frame.SlotWritten(digis_slot_)) return;
    const auto& dg = frame.ConstColumn<CalibDigi>(digis_slot_);
    for (const auto& d : dg.rows()) {
      ++total_digis_;
      if ((d.flags & kCalibFlagPedFallback) != 0U) ++fallback_digis_;
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    if (total_digis_ == 0U) return;
    const double fb_frac =
        static_cast<double>(fallback_digis_) / static_cast<double>(total_digis_);
    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "pedestal_fallback_fraction";
    f.observed_value = fb_frac;
    f.threshold_expr = "<= " + std::to_string(ctx.profile->max_ped_fallback_fraction);
    if (fb_frac <= ctx.profile->max_ped_fallback_fraction) {
      f.severity = QcSeverity::kPass;
      f.message = "Pedestal calibration active across channels";
    } else if (fb_frac <= 0.15) {
      f.severity = QcSeverity::kWarn;
      f.message = "Elevated pedestal fallback fraction";
    } else {
      f.severity = QcSeverity::kFail;
      f.message = "High pedestal fallback fraction: pedestal recalibration required";
    }
    report.findings.push_back(std::move(f));
  }

 private:
  SlotId digis_slot_{kInvalidSlotId};
  std::uint64_t total_digis_{0U};
  std::uint64_t fallback_digis_{0U};
};

// ---------------------------------------------------------------------------
// 3. StripHealthQc
// ---------------------------------------------------------------------------
class StripHealthQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "strip_health_qc"; }
  std::string_view Description() const noexcept override {
    return "Detects hot strips via maximum per-strip event occupancy";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    hits_slot_ = schema.FindSlot("hits");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    strip_counts_.clear();
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
      const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
      for (const auto& h : hits.rows()) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.layer)) << 24U) |
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.axis)) << 16U) |
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(std::max<int>(0, h.strip)));
        ++strip_counts_[key];
      }
      return;
    }
    if (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
      const auto& cls = frame.ConstColumn<Cluster1D>(clusters_slot_);
      for (const auto& c : cls.rows()) {
        const int strip = std::max(0, static_cast<int>(std::lround(c.centroid_strip)));
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(c.layer)) << 24U) |
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(c.axis)) << 16U) |
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(strip));
        ++strip_counts_[key];
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    std::uint64_t max_c = 0U;
    for (const auto& [_, cnt] : strip_counts_) {
      if (cnt > max_c) max_c = cnt;
    }
    const double denom = static_cast<double>(std::max<std::uint64_t>(1U, ctx.total_events));
    const double top_occ = static_cast<double>(max_c) / denom;
    report.top_strip_occupancy = top_occ;
    report.hot_strip_ok = (top_occ <= ctx.profile->max_top_strip_occupancy);

    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "hot_strip_occupancy";
    f.observed_value = top_occ;
    f.threshold_expr = "<= " + std::to_string(ctx.profile->max_top_strip_occupancy);
    if (ctx.total_events < ctx.profile->min_events_qc) {
      f.severity = QcSeverity::kInconclusiveLowStats;
      f.message = "Insufficient events to judge hot-strip occupancy";
    } else if (report.hot_strip_ok) {
      f.severity = QcSeverity::kPass;
      f.message = "Maximum strip occupancy within limit";
    } else if (top_occ <= 0.35) {
      f.severity = QcSeverity::kWarn;
      f.message = "Elevated top-strip occupancy (hot strip candidate)";
    } else {
      f.severity = QcSeverity::kFail;
      f.message = "Severe hot-strip saturation detected";
    }
    report.findings.push_back(std::move(f));
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
  std::unordered_map<std::uint64_t, std::uint64_t> strip_counts_{};
};

// ---------------------------------------------------------------------------
// 4. PlaneClusterQc (Boost.Histogram cluster_charge, cluster_width, plane_occupancy)
// ---------------------------------------------------------------------------
class PlaneClusterQc final : public IQcComponent {
 public:
  PlaneClusterQc()
      : charge_h_(bh::make_histogram(bh::axis::regular<double>(60, 0.0, 1200.0))),
        width_h_(bh::make_histogram(bh::axis::regular<double>(16, 0.5, 16.5))) {}

  std::string_view Id() const noexcept override { return "plane_cluster_qc"; }
  std::string_view Description() const noexcept override {
    return "Monitors per-plane cluster balance (area-normalized for mixed stacks) and cluster distributions";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    geom_ = conds.geometry;
    n_layers_ = (geom_ && geom_->layer_count() > 0U) ? geom_->layer_count() : 3U;
    plane_counts_.clear();
    for (std::size_t l = 0U; l < n_layers_; ++l) {
      plane_counts_["L" + std::to_string(l) + "X"] = 0U;
      plane_counts_["L" + std::to_string(l) + "Y"] = 0U;
    }
    charge_h_.reset();
    width_h_.reset();
    charge_sum_ = charge_sum2_ = 0.0;
    width_sum_ = width_sum2_ = 0.0;
    entries_ = 0U;
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (clusters_slot_ == kInvalidSlotId || !frame.SlotWritten(clusters_slot_)) return;
    const auto& cls = frame.ConstColumn<Cluster1D>(clusters_slot_);
    for (const auto& c : cls.rows()) {
      if (c.layer >= 0 && (c.axis == 'X' || c.axis == 'Y')) {
        const std::string key = "L" + std::to_string(static_cast<int>(c.layer)) + c.axis;
        ++plane_counts_[key];
      }
      const double q = static_cast<double>(c.total_charge_fc);
      const double w = static_cast<double>(c.hit_count);
      charge_h_(q);
      width_h_(w);
      charge_sum_ += q;
      charge_sum2_ += q * q;
      width_sum_ += w;
      width_sum2_ += w * w;
      ++entries_;
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    report.plane_clusters = plane_counts_;

    double min_rate = std::numeric_limits<double>::max();
    double max_rate = 0.0;
    std::vector<double> occ_bins;
    occ_bins.reserve(n_layers_ * 2U);

    for (std::size_t l = 0U; l < n_layers_; ++l) {
      double area_scale = 1.0;
      if (ctx.profile->area_normalize_plane_balance && geom_ && l < geom_->layer_count()) {
        const auto& lg = geom_->layers()[l];
        const double area_cm2 = (lg.size_x_mm * lg.size_y_mm) / 100.0;
        if (area_cm2 > 1.0) area_scale = area_cm2;
      }
      for (char ax : {'X', 'Y'}) {
        const std::string k = "L" + std::to_string(l) + ax;
        const auto it = plane_counts_.find(k);
        const std::uint64_t cnt = (it != plane_counts_.end()) ? it->second : 0U;
        occ_bins.push_back(static_cast<double>(cnt));
        const double norm = static_cast<double>(cnt) / area_scale;
        min_rate = std::min(min_rate, norm);
        max_rate = std::max(max_rate, norm);
      }
    }

    const double ratio = (max_rate > 0.0) ? (min_rate / max_rate) : 0.0;
    report.plane_min_max_ratio = ratio;
    report.plane_balance_ok = (ratio >= ctx.profile->min_plane_balance_ratio);

    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "plane_balance_ratio";
    f.observed_value = ratio;
    f.threshold_expr = ">= " + std::to_string(ctx.profile->min_plane_balance_ratio);
    if (ctx.total_events < ctx.profile->min_events_qc) {
      f.severity = QcSeverity::kInconclusiveLowStats;
      f.message = "Insufficient events to judge plane balance";
    } else if (ratio >= ctx.profile->min_plane_balance_ratio) {
      f.severity = QcSeverity::kPass;
      f.message = "All detector planes balanced";
    } else if (ratio >= ctx.profile->reject_plane_balance_ratio) {
      f.severity = QcSeverity::kWarn;
      f.message = "Moderate plane cluster imbalance (possible gain sag or partial HV drop)";
    } else {
      f.severity = QcSeverity::kFail;
      f.message = "Severe plane cluster imbalance (dead or HV-off plane suspected)";
    }
    report.findings.push_back(std::move(f));

    report.histograms_1d.push_back(
        ExportRegular1D(charge_h_, "cluster_charge", "fC", "Cluster Charge",
                        charge_sum_, charge_sum2_, entries_));
    report.histograms_1d.push_back(
        ExportRegular1D(width_h_, "cluster_width", "strips", "Cluster Width",
                        width_sum_, width_sum2_, entries_));

    ExportedHist1D occ{};
    occ.id = "plane_occupancy";
    occ.axis.name = "Plane Index (L0X..)";
    occ.axis.unit = "plane_idx";
    occ.axis.n_bins = static_cast<std::uint32_t>(occ_bins.size());
    occ.axis.min_val = 0.0;
    occ.axis.max_val = static_cast<double>(occ_bins.size());
    occ.counts = std::move(occ_bins);
    occ.entries = entries_;
    report.histograms_1d.push_back(std::move(occ));
  }

 private:
  SlotId clusters_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_layers_{3U};
  std::unordered_map<std::string, std::uint64_t> plane_counts_{};
  bh::histogram<std::tuple<bh::axis::regular<double>>> charge_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> width_h_;
  double charge_sum_{0.0};
  double charge_sum2_{0.0};
  double width_sum_{0.0};
  double width_sum2_{0.0};
  std::uint64_t entries_{0U};
};

// ---------------------------------------------------------------------------
// 5. TagAndProbeEfficiencyQc (generalized N-layer sideband-subtracted 4P + 5P)
// ---------------------------------------------------------------------------
class TagAndProbeEfficiencyQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "tag_and_probe_efficiency_qc"; }
  std::string_view Description() const noexcept override {
    return "Unbiased N-layer Tag-and-Probe 2D and single-axis efficiency with accidental sideband subtraction";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    sp_slot_ = schema.FindSlot("spacepoints");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    geom_ = conds.geometry;
    n_layers_ = (geom_ && geom_->layer_count() > 0U) ? geom_->layer_count() : 3U;
    stats_.assign(n_layers_, LayerEffAccum{});
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (n_layers_ < 3U || sp_slot_ == kInvalidSlotId || !frame.SlotWritten(sp_slot_)) return;
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    if (sp_tbl.empty()) return;
    const FlatTable<Cluster1D>* cl_tbl =
        (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_))
            ? &frame.ConstColumn<Cluster1D>(clusters_slot_)
            : nullptr;

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> sp_by_ev;
    for (const auto& sp : sp_tbl.rows()) {
      if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                               kSpacePoint1DProjected)) != 0U) {
        continue;
      }
      if (sp.layer < 0 || static_cast<std::size_t>(sp.layer) >= n_layers_) continue;
      sp_by_ev[sp.event_key].push_back(&sp);
    }
    if (sp_by_ev.empty()) return;

    std::unordered_map<std::uint64_t, std::vector<const Cluster1D*>> cl_by_ev;
    if (cl_tbl != nullptr) {
      for (const auto& c : cl_tbl->rows()) {
        if (c.layer < 0 || static_cast<std::size_t>(c.layer) >= n_layers_) continue;
        if (sp_by_ev.find(c.event_key) == sp_by_ev.end()) continue;
        cl_by_ev[c.event_key].push_back(&c);
      }
    }

    // For each event, evaluate every layer p using clean 1-hit-per-tag-layer combinations on
    // the remaining (N-1) layers.
    for (const auto& [ev_key, sps] : sp_by_ev) {
      std::vector<std::vector<const SpacePoint*>> by_l(n_layers_);
      for (const SpacePoint* p : sps) {
        by_l[static_cast<std::size_t>(p->layer)].push_back(p);
      }

      const auto cl_it = cl_by_ev.find(ev_key);
      const std::vector<const Cluster1D*>* ev_cls =
          (cl_it != cl_by_ev.end()) ? &cl_it->second : nullptr;

      for (std::size_t probe = 0U; probe < n_layers_; ++probe) {
        std::vector<const SpacePoint*> tag_pts;
        tag_pts.reserve(n_layers_ - 1U);
        bool clean_tag = true;
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          if (l == probe) continue;
          const SpacePoint* tag = SelectCleanTagPoint(by_l[l], geom_.get(), l);
          if (tag == nullptr) {
            clean_tag = false;
            break;
          }
          tag_pts.push_back(tag);
        }
        if (!clean_tag || tag_pts.size() < 2U) continue;

        // Fit unweighted line through tag_pts (for N=3, exact 2-point line; for N>3, OLS).
        double sz = 0.0, szz = 0.0, sx = 0.0, szx = 0.0, sy = 0.0, szy = 0.0;
        const double inv_n = 1.0 / static_cast<double>(tag_pts.size());
        for (const SpacePoint* tp : tag_pts) {
          sz += tp->z_mm;
          szz += tp->z_mm * tp->z_mm;
          sx += tp->x_mm;
          szx += tp->z_mm * tp->x_mm;
          sy += tp->y_mm;
          szy += tp->z_mm * tp->y_mm;
        }
        const double z_bar = sz * inv_n;
        const double denom = szz - sz * z_bar;
        if (std::fabs(denom) < 1.0) continue;
        const double kx = (szx - z_bar * sx) / denom;
        const double ky = (szy - z_bar * sy) / denom;
        const double x_bar = sx * inv_n;
        const double y_bar = sy * inv_n;

        // If N > 3, require tag points themselves to be collinear.
        bool tag_collinear = true;
        if (tag_pts.size() >= 3U) {
          double probe_pitch = 1.6;
          if (geom_ && probe < geom_->layer_count()) {
            const auto& lg = geom_->layers()[probe];
            probe_pitch = std::max(0.05, std::max(lg.x_plane.width_mm, lg.y_plane.width_mm));
          }
          const double col_tol = std::clamp(2.5 * probe_pitch, 1.5, 4.0);
          for (const SpacePoint* tp : tag_pts) {
            const double px = x_bar + kx * (tp->z_mm - z_bar);
            const double py = y_bar + ky * (tp->z_mm - z_bar);
            if (std::hypot(tp->x_mm - px, tp->y_mm - py) > col_tol) {
              tag_collinear = false;
              break;
            }
          }
        }
        if (!tag_collinear) continue;

        const double z_probe =
            (geom_ && probe < geom_->layer_count()) ? geom_->layers()[probe].z_mm : 0.0;
        const double pred_x = x_bar + kx * (z_probe - z_bar);
        const double pred_y = y_bar + ky * (z_probe - z_bar);

        // Require predicted impact inside calib_core_box_mm so edge-clipped tracks never bias
        // efficiency downward.
        if (geom_ && probe < geom_->layer_count()) {
          double lx = pred_x;
          double ly = pred_y;
          geom_->GlobalToLocalMm(static_cast<int>(probe), pred_x, pred_y, lx, ly);
          if (!geom_->WithinCalibCoreBox(static_cast<int>(probe), lx, ly)) continue;
        } else {
          if (std::fabs(pred_x) > 170.0 || std::fabs(pred_y) > 170.0) continue;
        }

        auto& acc = stats_[probe];
        ++acc.tags_2d;

        const double match_r = TagProbeMatchRadiusMm(geom_.get(), probe);
        const double sb_in = 2.0 * match_r;
        const double sb_out = 4.0 * match_r;
        bool matched_2d = false;
        bool sideband_2d = false;
        for (const SpacePoint* cand : by_l[probe]) {
          const double dr = std::hypot(cand->x_mm - pred_x, cand->y_mm - pred_y);
          if (dr <= match_r) matched_2d = true;
          if (dr >= sb_in && dr <= sb_out) sideband_2d = true;
        }
        if (matched_2d) ++acc.hits_2d;
        if (sideband_2d) ++acc.sideband_2d;

        // Single-axis (5P) tag-and-probe when clusters are present:
        if (ev_cls != nullptr) {
          bool hit_x = false, sb_x = false;
          bool hit_y = false, sb_y = false;
          double lx_pred = pred_x;
          double ly_pred = pred_y;
          if (geom_ && probe < geom_->layer_count()) {
            geom_->GlobalToLocalMm(static_cast<int>(probe), pred_x, pred_y, lx_pred, ly_pred);
          }
          for (const Cluster1D* c : *ev_cls) {
            if (static_cast<std::size_t>(c->layer) != probe) continue;
            if (c->axis == 'X') {
              const double d = std::fabs(static_cast<double>(c->pos_local_mm) - lx_pred);
              if (d <= match_r) hit_x = true;
              if (d >= sb_in && d <= sb_out) sb_x = true;
            } else if (c->axis == 'Y') {
              const double d = std::fabs(static_cast<double>(c->pos_local_mm) - ly_pred);
              if (d <= match_r) hit_y = true;
              if (d >= sb_in && d <= sb_out) sb_y = true;
            }
          }
          // Tag X using Y matched; tag Y using X matched.
          if (hit_y) {
            ++acc.tags_x;
            if (hit_x) ++acc.hits_x;
            if (sb_x) ++acc.sideband_x;
          }
          if (hit_x) {
            ++acc.tags_y;
            if (hit_y) ++acc.hits_y;
            if (sb_y) ++acc.sideband_y;
          }
        }
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    if (!ctx.profile->enable_tag_and_probe || n_layers_ < 3U) return;

    // Area ratio of signal disk (r<=15) to annulus (30<=r<=60) = 15^2 / (60^2 - 30^2) = 225/2700 = 1/12.
    constexpr double kAreaRatio2D = (15.0 * 15.0) / (60.0 * 60.0 - 30.0 * 30.0);
    // Length ratio of 1D signal window ([-15,15] = 30) to sideband (2*[30,60] = 60) = 0.5.
    constexpr double kLenRatio1D = 0.5;

    double min_net_2d = 1.0;
    std::uint64_t min_tags = std::numeric_limits<std::uint64_t>::max();

    for (std::size_t l = 0U; l < n_layers_; ++l) {
      const auto& acc = stats_[l];
      min_tags = std::min(min_tags, acc.tags_2d);
      const double raw2 = (acc.tags_2d > 0U)
                              ? static_cast<double>(acc.hits_2d) / static_cast<double>(acc.tags_2d)
                              : 0.0;
      const double acc2 =
          (acc.tags_2d > 0U)
              ? std::clamp(kAreaRatio2D * static_cast<double>(acc.sideband_2d) /
                               static_cast<double>(acc.tags_2d),
                           0.0, 0.99)
              : 0.0;
      const double net2 = std::clamp((raw2 - acc2) / std::max(1e-6, 1.0 - acc2), 0.0, 1.0);
      const double err2 = (acc.tags_2d > 0U)
                              ? std::sqrt(std::max(0.0, raw2 * (1.0 - raw2)) /
                                          static_cast<double>(acc.tags_2d))
                              : 0.0;
      if (acc.tags_2d >= ctx.profile->min_tags_efficiency) {
        min_net_2d = std::min(min_net_2d, net2);
      }

      auto emit_axis = [&](char axis, std::uint64_t tags, std::uint64_t hits, std::uint64_t sb) {
        PlaneEfficiencySummary s{};
        s.layer = static_cast<std::int32_t>(l);
        s.axis = axis;
        s.plane_name = "L" + std::to_string(l) + axis;
        s.tags_2d = acc.tags_2d;
        s.raw_eff_2d = raw2;
        s.acc_prob_2d = acc2;
        s.net_eff_2d = net2;
        s.stat_err_2d = err2;
        s.tags_single_axis = tags;
        if (tags > 0U) {
          s.raw_eff_single_axis = static_cast<double>(hits) / static_cast<double>(tags);
          s.acc_prob_single_axis = std::clamp(
              kLenRatio1D * static_cast<double>(sb) / static_cast<double>(tags), 0.0, 0.99);
          s.net_eff_single_axis = std::clamp(
              (s.raw_eff_single_axis - s.acc_prob_single_axis) /
                  std::max(1e-6, 1.0 - s.acc_prob_single_axis),
              0.0, 1.0);
          s.stat_err_single_axis =
              std::sqrt(std::max(0.0, s.raw_eff_single_axis * (1.0 - s.raw_eff_single_axis)) /
                        static_cast<double>(tags));
        }
        report.plane_efficiencies.push_back(std::move(s));
      };
      emit_axis('X', acc.tags_x, acc.hits_x, acc.sideband_x);
      emit_axis('Y', acc.tags_y, acc.hits_y, acc.sideband_y);
    }

    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "min_layer_efficiency_2d";
    f.observed_value = min_net_2d;
    f.threshold_expr = ">= " + std::to_string(ctx.profile->min_eff_2d_science);
    if (min_tags < ctx.profile->min_tags_efficiency) {
      f.severity = QcSeverity::kInconclusiveLowStats;
      f.message = "Insufficient Tag-and-Probe tags to assess layer efficiency";
    } else if (min_net_2d >= ctx.profile->min_eff_2d_science) {
      f.severity = QcSeverity::kPass;
      f.message = "All layers exceed science-grade 2D efficiency";
    } else if (min_net_2d >= ctx.profile->min_eff_2d_degraded) {
      f.severity = QcSeverity::kWarn;
      f.message = "Layer 2D efficiency degraded (usable with caution)";
    } else {
      f.severity = QcSeverity::kFail;
      f.message = "Dead or HV-off detector layer detected by Tag-and-Probe";
    }
    report.findings.push_back(std::move(f));
  }

 private:
  struct LayerEffAccum {
    std::uint64_t tags_2d{0U};
    std::uint64_t hits_2d{0U};
    std::uint64_t sideband_2d{0U};
    std::uint64_t tags_x{0U};
    std::uint64_t hits_x{0U};
    std::uint64_t sideband_x{0U};
    std::uint64_t tags_y{0U};
    std::uint64_t hits_y{0U};
    std::uint64_t sideband_y{0U};
  };

  SlotId sp_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_layers_{3U};
  std::vector<LayerEffAccum> stats_{};
};

// ---------------------------------------------------------------------------
// 6. TrackingStatisticalQc (RMSE Boost.Histogram + studentized pulls + chi2 p-value)
// ---------------------------------------------------------------------------
class TrackingStatisticalQc final : public IQcComponent {
 public:
  TrackingStatisticalQc()
      : rmse_fine_h_(bh::make_histogram(bh::axis::regular<double>(500, 0.0, 10.0))),
        rmse_export_h_(bh::make_histogram(bh::axis::regular<double>(50, 0.0, 5.0))),
        chi2_h_(bh::make_histogram(bh::axis::regular<double>(200, 0.0, 20.0))),
        chi2_full_h_(bh::make_histogram(bh::axis::regular<double>(200, 0.0, 20.0))),
        pval_h_(bh::make_histogram(bh::axis::regular<double>(10, 0.0, 1.0))) {}

  std::string_view Id() const noexcept override { return "tracking_statistical_qc"; }
  std::string_view Description() const noexcept override {
    return "Evaluates full-plane fraction, RMSE quantiles, studentized pulls, and chi2 p-value uniformity";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == kInvalidSlotId) tracks_slot_ = schema.FindSlot("tracks.world");
    sp_slot_ = schema.FindSlot("spacepoints");
    geom_ = conds.geometry;
    n_layers_ = (geom_ && geom_->layer_count() > 0U) ? geom_->layer_count() : 3U;
    tracks_full_ = 0U;
    tracks_missing_ = 0U;
    rmse_fine_h_.reset();
    rmse_export_h_.reset();
    chi2_h_.reset();
    chi2_full_h_.reset();
    pval_h_.reset();
    rmse_sum_ = rmse_sum2_ = 0.0;
    rmse_entries_ = 0U;
    chi2_full_entries_ = 0U;
    pval_entries_ = 0U;
    pulls_x_.assign(n_layers_, PullRingBuffer{});
    pulls_y_.assign(n_layers_, PullRingBuffer{});
    for (std::size_t l = 0U; l < n_layers_; ++l) {
      pulls_x_[l].Reset(kPullWindowCap);
      pulls_y_[l].Reset(kPullWindowCap);
    }
    pull_scratch_.clear();
    pull_scratch_.reserve(kPullWindowCap);
    best_sp_scratch_.assign(n_layers_, nullptr);
    best_d2_scratch_.assign(n_layers_, 25.0);
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (tracks_slot_ == kInvalidSlotId || !frame.SlotWritten(tracks_slot_)) return;
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    if (tr_tbl.empty()) return;
    const FlatTable<SpacePoint>* sp_tbl =
        (sp_slot_ != kInvalidSlotId && frame.SlotWritten(sp_slot_))
            ? &frame.ConstColumn<SpacePoint>(sp_slot_)
            : nullptr;

    bool need_sp_index = false;
    if (sp_tbl != nullptr && !sp_tbl->empty()) {
      for (const auto& tr : tr_tbl.rows()) {
        if (tr.frame_id == kTrackFrameDetector &&
            tr.n_layers_x >= n_layers_ && tr.n_layers_y >= n_layers_) {
          need_sp_index = true;
          break;
        }
      }
    }

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> sp_by_ev;
    if (need_sp_index) {
      for (const auto& sp : sp_tbl->rows()) {
        if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
        if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                                 kSpacePoint1DProjected)) != 0U) {
          continue;
        }
        if (sp.layer < 0 || static_cast<std::size_t>(sp.layer) >= n_layers_) continue;
        sp_by_ev[sp.event_key].push_back(&sp);
      }
    }

    for (const auto& tr : tr_tbl.rows()) {
      const bool is_full = (tr.n_layers_x >= n_layers_ && tr.n_layers_y >= n_layers_);
      if (is_full) {
        ++tracks_full_;
      } else {
        ++tracks_missing_;
      }
      const double rmse = std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
      rmse_fine_h_(rmse);
      rmse_export_h_(rmse);
      rmse_sum_ += rmse;
      rmse_sum2_ += rmse * rmse;
      ++rmse_entries_;

      if (tr.ndf > 0U && std::isfinite(tr.chi2)) {
        if (is_full) {
          chi2_full_h_(tr.chi2);
          ++chi2_full_entries_;
        }
        chi2_h_(tr.chi2);
        const double p = Chi2UpperPValue(tr.chi2, static_cast<int>(tr.ndf));
        pval_h_(std::clamp(p, 0.0, 0.999999));
        ++pval_entries_;
      }

      // Compute algebraic studentized pulls on the exact 1-per-layer closest 2D inlier SpacePoint
      // for full-plane tracks (matching RansacWeightedTrackFitter's best_2d selection) into
      // independent per-(layer, axis) sliding ring buffers.
      if (is_full && need_sp_index && tr.frame_id == kTrackFrameDetector) {
        const auto it = sp_by_ev.find(tr.event_key);
        if (it == sp_by_ev.end()) continue;
        std::fill(best_sp_scratch_.begin(), best_sp_scratch_.end(), nullptr);
        std::fill(best_d2_scratch_.begin(), best_d2_scratch_.end(), 25.0);  // 5.0 mm road^2
        for (const SpacePoint* sp : it->second) {
          const std::size_t l = static_cast<std::size_t>(sp->layer);
          const double dz = sp->z_mm - tr.ref_z_mm;
          const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
          const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
          const double d2 = rx * rx + ry * ry;
          if (d2 < best_d2_scratch_[l]) {
            best_d2_scratch_[l] = d2;
            best_sp_scratch_[l] = sp;
          }
        }
        bool all_found = true;
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          if (best_sp_scratch_[l] == nullptr) {
            all_found = false;
            break;
          }
        }
        if (!all_found) continue;
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          const SpacePoint* sp = best_sp_scratch_[l];
          const double dz = sp->z_mm - tr.ref_z_mm;
          const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
          const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
          const double var_fit_x =
              tr.cov_x0_x0 + 2.0 * dz * tr.cov_x0_kx + dz * dz * tr.cov_kx_kx;
          const double var_fit_y =
              tr.cov_y0_y0 + 2.0 * dz * tr.cov_y0_ky + dz * dz * tr.cov_ky_ky;
          double drift_broad = 0.58;
          double mcs_sigma = 0.15;
          if (geom_ && l < geom_->layer_count()) {
            const auto& lg = geom_->layers()[l];
            if (lg.drift_broadening_mm_per_slope > 0.0) {
              drift_broad = lg.drift_broadening_mm_per_slope;
            } else if (lg.drift_gap_mm > 0.0) {
              drift_broad = 0.116 * lg.drift_gap_mm;
            }
            if (lg.mcs_sigma_mm >= 0.0) mcs_sigma = lg.mcs_sigma_mm;
          }
          const double eff_var_x =
              static_cast<double>(sp->cov_xx) + mcs_sigma * mcs_sigma +
              tr.kx * tr.kx * (static_cast<double>(sp->cov_zz) + drift_broad * drift_broad) -
              2.0 * tr.kx * static_cast<double>(sp->cov_xz);
          const double eff_var_y =
              static_cast<double>(sp->cov_yy) + mcs_sigma * mcs_sigma +
              tr.ky * tr.ky * (static_cast<double>(sp->cov_zz) + drift_broad * drift_broad) -
              2.0 * tr.ky * static_cast<double>(sp->cov_yz);
          const double v_res_x = eff_var_x - var_fit_x;
          const double v_res_y = eff_var_y - var_fit_y;
          if (v_res_x > 1e-4) pulls_x_[l].Push(rx / std::sqrt(v_res_x));
          if (v_res_y > 1e-4) pulls_y_[l].Push(ry / std::sqrt(v_res_y));
        }
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    report.tracks_full_planes = tracks_full_;
    report.tracks_missing_plane = tracks_missing_;
    const std::uint64_t n_tr = tracks_full_ + tracks_missing_;
    report.full_plane_fraction =
        (n_tr > 0U) ? static_cast<double>(tracks_full_) / static_cast<double>(n_tr) : 0.0;
    report.rmse_p50_mm = (rmse_entries_ > 0U) ? HistQuantile(rmse_fine_h_, 0.50) : 0.0;
    report.rmse_p90_mm = (rmse_entries_ > 0U) ? HistQuantile(rmse_fine_h_, 0.90) : 0.0;
    report.rmse_p99_mm = (rmse_entries_ > 0U) ? HistQuantile(rmse_fine_h_, 0.99) : 0.0;
    report.chi2_median = (chi2_full_entries_ > 0U)
                             ? HistQuantile(chi2_full_h_, 0.50)
                             : ((pval_entries_ > 0U) ? HistQuantile(chi2_h_, 0.50) : 0.0);

    double pval_tvd = 0.0;
    if (pval_entries_ > 0U) {
      const double expected = 0.1;
      for (int i = 0; i < 10; ++i) {
        const double obs =
            static_cast<double>(pval_h_.at(i)) / static_cast<double>(pval_entries_);
        pval_tvd += 0.5 * std::fabs(obs - expected);
      }
    }
    report.chi2_pvalue_tvd = pval_tvd;
    report.six_plane_fraction_ok =
        (report.full_plane_fraction >= ctx.profile->min_full_plane_fraction);

    // Full-plane fraction check:
    {
      QcCheckFinding f{};
      f.component_id = std::string(Id());
      f.check_id = "full_plane_fraction";
      f.observed_value = report.full_plane_fraction;
      f.threshold_expr = ">= " + std::to_string(ctx.profile->min_full_plane_fraction);
      if (n_tr < ctx.profile->min_tracks_qc) {
        f.severity = QcSeverity::kInconclusiveLowStats;
        f.message = "Insufficient tracks to judge full-plane fraction";
      } else if (report.full_plane_fraction >= ctx.profile->min_full_plane_fraction) {
        f.severity = QcSeverity::kPass;
        f.message = "Full-plane track fraction healthy";
      } else if (report.full_plane_fraction >= ctx.profile->reject_full_plane_fraction) {
        f.severity = QcSeverity::kWarn;
        f.message = "Reduced full-plane track fraction";
      } else {
        f.severity = QcSeverity::kFail;
        f.message = "Critically low full-plane track fraction (dead plane or severe inefficiency)";
      }
      report.findings.push_back(std::move(f));
    }

    // RMSE p90 check:
    {
      QcCheckFinding f{};
      f.component_id = std::string(Id());
      f.check_id = "rmse_p90_mm";
      f.observed_value = report.rmse_p90_mm;
      f.threshold_expr = "<= " + std::to_string(ctx.profile->max_rmse_p90_mm);
      if (n_tr < ctx.profile->min_tracks_qc) {
        f.severity = QcSeverity::kInconclusiveLowStats;
        f.message = "Insufficient tracks for RMSE p90 check";
      } else if (report.rmse_p90_mm <= ctx.profile->max_rmse_p90_mm) {
        f.severity = QcSeverity::kPass;
        f.message = "Track RMSE p90 within specification";
      } else {
        f.severity = QcSeverity::kWarn;
        f.message = "Track RMSE p90 elevated";
      }
      report.findings.push_back(std::move(f));
    }

    // Populate layer pull summaries and check pull statistics:
    if (report.layer_pulls.size() < n_layers_) {
      report.layer_pulls.resize(n_layers_);
      for (std::size_t l = 0U; l < n_layers_; ++l) {
        report.layer_pulls[l].layer = static_cast<std::int32_t>(l);
      }
    }
    double max_abs_pull_mean = 0.0;
    double worst_pull_sigma_dev = 0.0;
    double worst_pull_sigma = 1.0;
    std::uint64_t min_pull_n = std::numeric_limits<std::uint64_t>::max();
    for (std::size_t l = 0U; l < n_layers_; ++l) {
      auto& lp = report.layer_pulls[l];
      lp.entries_x = pulls_x_[l].size();
      lp.entries_y = pulls_y_[l].size();
      min_pull_n = std::min({min_pull_n, lp.entries_x, lp.entries_y});
      if (!pulls_x_[l].empty()) {
        pulls_x_[l].EvaluateCached(pull_scratch_);
        lp.pull_mean_x = pulls_x_[l].cached_median;
        lp.pull_mad_sigma_x = pulls_x_[l].cached_mad_sigma;
        max_abs_pull_mean = std::max(max_abs_pull_mean, std::fabs(lp.pull_mean_x));
        const double dev = std::fabs(lp.pull_mad_sigma_x - 1.0);
        if (dev > worst_pull_sigma_dev) {
          worst_pull_sigma_dev = dev;
          worst_pull_sigma = lp.pull_mad_sigma_x;
        }
      }
      if (!pulls_y_[l].empty()) {
        pulls_y_[l].EvaluateCached(pull_scratch_);
        lp.pull_mean_y = pulls_y_[l].cached_median;
        lp.pull_mad_sigma_y = pulls_y_[l].cached_mad_sigma;
        max_abs_pull_mean = std::max(max_abs_pull_mean, std::fabs(lp.pull_mean_y));
        const double dev = std::fabs(lp.pull_mad_sigma_y - 1.0);
        if (dev > worst_pull_sigma_dev) {
          worst_pull_sigma_dev = dev;
          worst_pull_sigma = lp.pull_mad_sigma_y;
        }
      }
    }

    if (ctx.profile->enable_pull_and_alignment_qc && min_pull_n >= ctx.profile->min_tracks_qc) {
      QcCheckFinding pm{};
      pm.component_id = std::string(Id());
      pm.check_id = "pull_mean";
      pm.observed_value = max_abs_pull_mean;
      pm.threshold_expr = "|mean| <= " + std::to_string(ctx.profile->max_abs_pull_mean);
      pm.severity = (max_abs_pull_mean <= ctx.profile->max_abs_pull_mean) ? QcSeverity::kPass
                                                                          : QcSeverity::kWarn;
      pm.message = (pm.severity == QcSeverity::kPass)
                       ? "Studentized pull centers unbiased"
                       : "Studentized pull bias detected (alignment shift suspected)";
      report.findings.push_back(std::move(pm));

      QcCheckFinding ps{};
      ps.component_id = std::string(Id());
      ps.check_id = "pull_mad_sigma";
      ps.observed_value = worst_pull_sigma;
      ps.threshold_expr = "[" + std::to_string(ctx.profile->min_pull_mad_sigma) + ", " +
                          std::to_string(ctx.profile->max_pull_mad_sigma) + "]";
      const bool sigma_ok = (worst_pull_sigma >= ctx.profile->min_pull_mad_sigma &&
                             worst_pull_sigma <= ctx.profile->max_pull_mad_sigma);
      ps.severity = sigma_ok ? QcSeverity::kPass : QcSeverity::kWarn;
      ps.message = sigma_ok ? "Studentized pull width consistent with unit normal"
                            : "Studentized pull width outside nominal uncertainty band";
      report.findings.push_back(std::move(ps));
    }

    report.histograms_1d.push_back(
        ExportRegular1D(rmse_export_h_, "rmse", "mm", "Track RMSE",
                        rmse_sum_, rmse_sum2_, rmse_entries_));
  }

 private:
  SlotId tracks_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_layers_{3U};
  std::uint64_t tracks_full_{0U};
  std::uint64_t tracks_missing_{0U};
  bh::histogram<std::tuple<bh::axis::regular<double>>> rmse_fine_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> rmse_export_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> chi2_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> chi2_full_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> pval_h_;
  double rmse_sum_{0.0};
  double rmse_sum2_{0.0};
  std::uint64_t rmse_entries_{0U};
  std::uint64_t chi2_full_entries_{0U};
  std::uint64_t pval_entries_{0U};
  std::vector<PullRingBuffer> pulls_x_{};
  std::vector<PullRingBuffer> pulls_y_{};
  mutable std::vector<double> pull_scratch_{};
  std::vector<const SpacePoint*> best_sp_scratch_{};
  std::vector<double> best_d2_scratch_{};
};

// ---------------------------------------------------------------------------
// 7. AlignmentResidualQc (Boost.Histogram accumulators::mean<double> profiles)
// ---------------------------------------------------------------------------
class AlignmentResidualQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "alignment_residual_qc"; }
  std::string_view Description() const noexcept override {
    return "Detects post-pose-shift or shock mechanical alignment drift via residual profiles";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == kInvalidSlotId) tracks_slot_ = schema.FindSlot("tracks.world");
    sp_slot_ = schema.FindSlot("spacepoints");
    geom_ = conds.geometry;
    n_layers_ = (geom_ && geom_->layer_count() > 0U) ? geom_->layer_count() : 3U;
    profiles_.clear();
    profiles_.reserve(n_layers_);
    for (std::size_t l = 0U; l < n_layers_; ++l) {
      double half_x = 200.0;
      double half_y = 200.0;
      if (geom_ && l < geom_->layer_count()) {
        const auto& lg = geom_->layers()[l];
        if (lg.size_x_mm > 1.0) half_x = 0.5 * lg.size_x_mm;
        if (lg.size_y_mm > 1.0) half_y = 0.5 * lg.size_y_mm;
      }
      LayerProf p;
      p.res_x_vs_y = bh::make_histogram_with(bh::dense_storage<bh::accumulators::mean<double>>(),
                                             bh::axis::regular<double>(8, -half_y, half_y));
      p.res_y_vs_x = bh::make_histogram_with(bh::dense_storage<bh::accumulators::mean<double>>(),
                                             bh::axis::regular<double>(8, -half_x, half_x));
      profiles_.push_back(std::move(p));
    }
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (tracks_slot_ == kInvalidSlotId || sp_slot_ == kInvalidSlotId ||
        !frame.SlotWritten(tracks_slot_) || !frame.SlotWritten(sp_slot_)) {
      return;
    }
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    if (tr_tbl.empty() || sp_tbl.empty()) return;

    bool has_full_det_track = false;
    for (const auto& tr : tr_tbl.rows()) {
      if (tr.frame_id == kTrackFrameDetector &&
          tr.n_layers_x >= n_layers_ && tr.n_layers_y >= n_layers_) {
        has_full_det_track = true;
        break;
      }
    }
    if (!has_full_det_track) return;

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> sp_by_ev;
    for (const auto& sp : sp_tbl.rows()) {
      if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                               kSpacePoint1DProjected)) != 0U) {
        continue;
      }
      if (sp.layer < 0 || static_cast<std::size_t>(sp.layer) >= n_layers_) continue;
      sp_by_ev[sp.event_key].push_back(&sp);
    }

    for (const auto& tr : tr_tbl.rows()) {
      if (tr.frame_id != kTrackFrameDetector) continue;
      if (tr.n_layers_x < n_layers_ || tr.n_layers_y < n_layers_) continue;
      const auto it = sp_by_ev.find(tr.event_key);
      if (it == sp_by_ev.end()) continue;
      std::vector<const SpacePoint*> best_sp(n_layers_, nullptr);
      std::vector<double> best_d2(n_layers_, 25.0);
      for (const SpacePoint* sp : it->second) {
        const std::size_t l = static_cast<std::size_t>(sp->layer);
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
        const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
        const double d2 = rx * rx + ry * ry;
        if (d2 < best_d2[l]) {
          best_d2[l] = d2;
          best_sp[l] = sp;
        }
      }
      bool all_found = true;
      for (std::size_t l = 0U; l < n_layers_; ++l) {
        if (best_sp[l] == nullptr) {
          all_found = false;
          break;
        }
      }
      if (!all_found) continue;
      for (std::size_t l = 0U; l < n_layers_; ++l) {
        const SpacePoint* sp = best_sp[l];
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
        const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
        auto& lp = profiles_[l];
        lp.res_x_mean(rx);
        lp.res_y_mean(ry);
        lp.res_x_vs_y(sp->y_mm, bh::sample(rx));
        lp.res_y_vs_x(sp->x_mm, bh::sample(ry));
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    if (!ctx.profile->enable_pull_and_alignment_qc) return;
    if (report.layer_pulls.size() < n_layers_) {
      report.layer_pulls.resize(n_layers_);
      for (std::size_t l = 0U; l < n_layers_; ++l) {
        report.layer_pulls[l].layer = static_cast<std::int32_t>(l);
      }
    }

    double max_abs_res = 0.0;
    std::uint64_t min_cnt = std::numeric_limits<std::uint64_t>::max();
    for (std::size_t l = 0U; l < n_layers_; ++l) {
      const auto& lp = profiles_[l];
      const std::uint64_t n = static_cast<std::uint64_t>(lp.res_x_mean.count());
      min_cnt = std::min(min_cnt, n);
      if (n == 0U) continue;
      const double mx = lp.res_x_mean.value();
      const double my = lp.res_y_mean.value();
      report.layer_pulls[l].res_mean_x_mm = mx;
      report.layer_pulls[l].res_mean_y_mm = my;
      max_abs_res = std::max({max_abs_res, std::fabs(mx), std::fabs(my)});

      // Estimate rotational shear d(res_x)/dy across populated profile bins.
      double sy = 0.0, syy = 0.0, sr = 0.0, syr = 0.0;
      int nb = 0;
      const auto& ax = lp.res_x_vs_y.axis(0);
      for (int i = 0; i < ax.size(); ++i) {
        const auto& cell = lp.res_x_vs_y.at(i);
        if (cell.count() < 5) continue;
        const double yc = 0.5 * (ax.bin(i).lower() + ax.bin(i).upper());
        const double rc = cell.value();
        sy += yc;
        syy += yc * yc;
        sr += rc;
        syr += yc * rc;
        ++nb;
      }
      if (nb >= 3) {
        const double denom = syy - (sy * sy) / static_cast<double>(nb);
        if (denom > 100.0) {
          report.layer_pulls[l].rot_shear_x_per_m =
              1000.0 * ((syr - sy * sr / static_cast<double>(nb)) / denom);
        }
      }
    }

    if (min_cnt < ctx.profile->min_tracks_qc) return;
    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "align_residual_mean";
    f.observed_value = max_abs_res;
    f.threshold_expr = "<= " + std::to_string(ctx.profile->max_abs_align_residual_mm) + " mm";
    if (max_abs_res <= ctx.profile->max_abs_align_residual_mm) {
      f.severity = QcSeverity::kPass;
      f.message = "Layer residual means within mechanical alignment tolerance";
    } else {
      f.severity = QcSeverity::kFail;
      f.message = "Layer alignment residual drift exceeds tolerance (recalibration needed)";
    }
    report.findings.push_back(std::move(f));
  }

 private:
  using ProfileHist =
      bh::histogram<std::tuple<bh::axis::regular<double>>,
                    bh::dense_storage<bh::accumulators::mean<double>>>;
  struct LayerProf {
    bh::accumulators::mean<double> res_x_mean{};
    bh::accumulators::mean<double> res_y_mean{};
    ProfileHist res_x_vs_y{};
    ProfileHist res_y_vs_x{};
  };

  SlotId tracks_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_layers_{3U};
  std::vector<LayerProf> profiles_{};
};

// ---------------------------------------------------------------------------
// 8. AngularExposureQc (exact DetectorGeometry aperture + theta/phi/sky/impact)
// ---------------------------------------------------------------------------
class AngularExposureQc final : public IQcComponent {
 public:
  AngularExposureQc()
      : theta_h_(bh::make_histogram(bh::axis::regular<double>(30, 0.0, 90.0))),
        phi_h_(bh::make_histogram(bh::axis::regular<double>(36, -180.0, 180.0))),
        sky_h_(bh::make_histogram(bh::axis::regular<double>(24, -1.0, 1.0),
                                  bh::axis::regular<double>(24, -1.0, 1.0))),
        impact_h_(bh::make_histogram(bh::axis::regular<double>(24, -220.0, 220.0),
                                     bh::axis::regular<double>(24, -220.0, 220.0))) {}

  std::string_view Id() const noexcept override { return "angular_exposure_qc"; }
  std::string_view Description() const noexcept override {
    return "Evaluates zenith/azimuth angular acceptance against exact DetectorGeometry aperture and exports physics histograms";
  }

  bool Configure(const QcProfile& /*profile*/,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    tracks_slot_ = schema.FindSlot("tracks.world");
    if (tracks_slot_ == kInvalidSlotId) tracks_slot_ = schema.FindSlot("tracks");
    geom_ = conds.geometry;
    double max_half = 200.0;
    if (geom_ && geom_->layer_count() > 0U) {
      double mh = 0.0;
      for (const auto& lg : geom_->layers()) {
        mh = std::max({mh, 0.5 * lg.size_x_mm, 0.5 * lg.size_y_mm});
      }
      if (mh > 1.0) max_half = mh;
    }
    const double bound = 1.1 * max_half;
    impact_h_ = bh::make_histogram(bh::axis::regular<double>(24, -bound, bound),
                                   bh::axis::regular<double>(24, -bound, bound));
    theta_h_.reset();
    phi_h_.reset();
    sky_h_.reset();
    theta_sum_ = theta_sum2_ = 0.0;
    phi_sum_ = phi_sum2_ = 0.0;
    entries_ = 0U;
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (tracks_slot_ == kInvalidSlotId || !frame.SlotWritten(tracks_slot_)) return;
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    for (const auto& tr : tr_tbl.rows()) {
      const double th = tr.theta_deg;
      const double ph = tr.phi_deg;
      theta_h_(th);
      phi_h_(ph);
      sky_h_(tr.kx, tr.ky);
      impact_h_(tr.x0_mm, tr.y0_mm);
      theta_sum_ += th;
      theta_sum2_ += th * th;
      phi_sum_ += ph;
      phi_sum2_ += ph * ph;
      ++entries_;
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    report.theta_p50_deg = (entries_ > 0U) ? HistQuantile(theta_h_, 0.50) : 0.0;

    // Exact DetectorGeometry 2D (theta, phi) overlapping-rectangle aperture integration:
    // H = z_max - z_min, overlap_x = max(0, W_x - H*|tan(theta)*cos(phi)|), etc.
    double wx = 400.0;
    double wy = 400.0;
    double height_mm = 300.0;
    if (geom_ && geom_->layer_count() >= 2U) {
      double z_min = geom_->layers()[0].z_mm;
      double z_max = geom_->layers()[0].z_mm;
      double min_sx = geom_->layers()[0].size_x_mm;
      double min_sy = geom_->layers()[0].size_y_mm;
      for (const auto& lg : geom_->layers()) {
        z_min = std::min(z_min, lg.z_mm);
        z_max = std::max(z_max, lg.z_mm);
        min_sx = std::min(min_sx, lg.size_x_mm);
        min_sy = std::min(min_sy, lg.size_y_mm);
      }
      if (z_max - z_min > 1.0) height_mm = z_max - z_min;
      if (min_sx > 1.0) wx = min_sx;
      if (min_sy > 1.0) wy = min_sy;
    }

    constexpr int kBins = 18;  // 0..90 deg in 5 deg bins for TVD stability
    std::array<double, kBins> obs_p{};
    std::array<double, kBins> exp_p{};
    double obs_tot = 0.0;
    double exp_tot = 0.0;
    for (int i = 0; i < 30; ++i) {
      const double c = static_cast<double>(theta_h_.at(i));
      const int b = std::min(kBins - 1, (i * 3) / 5);
      obs_p[static_cast<std::size_t>(b)] += c;
      obs_tot += c;
    }
    for (int b = 0; b < kBins; ++b) {
      const double th_deg = (static_cast<double>(b) + 0.5) * 5.0;
      const double th = th_deg * kPi / 180.0;
      const double tan_th = std::tan(th);
      double area_avg = 0.0;
      constexpr int kPhiSteps = 16;
      for (int p = 0; p < kPhiSteps; ++p) {
        const double ph = (static_cast<double>(p) + 0.5) * (0.5 * kPi / kPhiSteps);
        const double ox = std::max(0.0, wx - height_mm * std::fabs(tan_th * std::cos(ph)));
        const double oy = std::max(0.0, wy - height_mm * std::fabs(tan_th * std::sin(ph)));
        area_avg += ox * oy;
      }
      area_avg /= static_cast<double>(kPhiSteps);
      const double w = std::pow(std::cos(th), 2.0) * std::sin(th) * area_avg;
      exp_p[static_cast<std::size_t>(b)] = w;
      exp_tot += w;
    }

    double tvd = 0.0;
    if (obs_tot > 0.0 && exp_tot > 0.0) {
      for (int b = 0; b < kBins; ++b) {
        tvd += 0.5 * std::fabs(obs_p[static_cast<std::size_t>(b)] / obs_tot -
                               exp_p[static_cast<std::size_t>(b)] / exp_tot);
      }
    }
    report.angular_tvd_vs_cos2 = tvd;
    report.angular_tvd_ok =
        (!ctx.profile->enable_angular_tvd_check || tvd <= ctx.profile->max_angular_tvd_vs_cos2);

    if (ctx.profile->enable_angular_tvd_check) {
      QcCheckFinding f{};
      f.component_id = std::string(Id());
      f.check_id = "angular_tvd_vs_cos2";
      f.observed_value = tvd;
      f.threshold_expr = "<= " + std::to_string(ctx.profile->max_angular_tvd_vs_cos2);
      if (entries_ < ctx.profile->min_tracks_qc) {
        f.severity = QcSeverity::kInconclusiveLowStats;
        f.message = "Insufficient tracks for angular spectrum TVD";
      } else if (tvd <= ctx.profile->max_angular_tvd_vs_cos2) {
        f.severity = QcSeverity::kPass;
        f.message = "Zenith distribution matches cos^2(theta) geometric acceptance";
      } else if (tvd <= ctx.profile->reject_angular_tvd_vs_cos2) {
        f.severity = QcSeverity::kWarn;
        f.message = "Moderate angular spectrum deviation from open-sky acceptance";
      } else {
        f.severity = QcSeverity::kFail;
        f.message = "Severe angular spectrum distortion";
      }
      report.findings.push_back(std::move(f));
    }

    report.histograms_1d.push_back(
        ExportRegular1D(theta_h_, "theta", "deg", "Zenith Angle",
                        theta_sum_, theta_sum2_, entries_));
    report.histograms_1d.push_back(
        ExportRegular1D(phi_h_, "phi", "deg", "Azimuth Angle",
                        phi_sum_, phi_sum2_, entries_));
    report.histograms_2d.push_back(
        ExportRegular2D(sky_h_, "sky", "rad", "kx", "rad", "ky", entries_));
    report.histograms_2d.push_back(
        ExportRegular2D(impact_h_, "impact", "mm", "x0", "mm", "y0", entries_));
  }

 private:
  SlotId tracks_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  bh::histogram<std::tuple<bh::axis::regular<double>>> theta_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> phi_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>, bh::axis::regular<double>>> sky_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>, bh::axis::regular<double>>> impact_h_;
  double theta_sum_{0.0};
  double theta_sum2_{0.0};
  double phi_sum_{0.0};
  double phi_sum2_{0.0};
  std::uint64_t entries_{0U};
};

}  // namespace

void RegisterBuiltinQcComponents() {
  static std::once_flag once;
  std::call_once(once, [] {
    auto& reg = QcComponentRegistry::Instance();
    reg.Register("readout_integrity_qc", [] { return std::make_unique<ReadoutIntegrityQc>(); });
    reg.Register("calibration_health_qc", [] { return std::make_unique<CalibrationHealthQc>(); });
    reg.Register("strip_health_qc", [] { return std::make_unique<StripHealthQc>(); });
    reg.Register("plane_cluster_qc", [] { return std::make_unique<PlaneClusterQc>(); });
    reg.Register("tag_and_probe_efficiency_qc",
                 [] { return std::make_unique<TagAndProbeEfficiencyQc>(); });
    reg.Register("tracking_statistical_qc",
                 [] { return std::make_unique<TrackingStatisticalQc>(); });
    reg.Register("alignment_residual_qc", [] { return std::make_unique<AlignmentResidualQc>(); });
    reg.Register("angular_exposure_qc", [] { return std::make_unique<AngularExposureQc>(); });
  });
}

}  // namespace muon::qc
