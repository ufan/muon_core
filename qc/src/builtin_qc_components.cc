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
#include <nlohmann/json.hpp>

#include "muon/conditions/conditions_store.hh"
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
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    digis_slot_ = schema.FindSlot("digis.zs");
    if (digis_slot_ == kInvalidSlotId) digis_slot_ = schema.FindSlot("digis.ped");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    has_pedestal_source_ = !conds.pedestal_csv_path.empty();
    if (!has_pedestal_source_ && conds.conditions_store != nullptr &&
        conds.conditions_store->IsOpen()) {
      std::optional<muon::conditions::IovRecord> before_iov;
      std::optional<muon::conditions::IovRecord> after_iov;
      std::string iov_err;
      if (conds.conditions_store->ResolveBracketedIovsAt("pedestal", "default", 0, before_iov,
                                                         after_iov, iov_err)) {
        has_pedestal_source_ = before_iov.has_value() || after_iov.has_value();
      }
    }
    total_digis_ = 0U;
    fallback_digis_ = 0U;
    total_clusters_ = 0U;
    fallback_clusters_ = 0U;
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (digis_slot_ != kInvalidSlotId && frame.SlotWritten(digis_slot_)) {
      const auto& dg = frame.ConstColumn<CalibDigi>(digis_slot_);
      for (const auto& d : dg.rows()) {
        ++total_digis_;
        if ((d.flags & kCalibFlagPedFallback) != 0U) ++fallback_digis_;
      }
      return;
    }
    if (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
      const auto& cls = frame.ConstColumn<Cluster1D>(clusters_slot_);
      for (const auto& c : cls.rows()) {
        ++total_clusters_;
        if ((c.calib_flags & kCalibFlagPedFallback) != 0U) ++fallback_clusters_;
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    const bool from_digis = (total_digis_ > 0U);
    const std::uint64_t total = from_digis ? total_digis_ : total_clusters_;
    const std::uint64_t fallback = from_digis ? fallback_digis_ : fallback_clusters_;
    if (total == 0U) return;
    const double fb_frac = static_cast<double>(fallback) / static_cast<double>(total);
    QcCheckFinding f{};
    f.component_id = std::string(Id());
    f.check_id = "pedestal_fallback_fraction";
    f.observed_value = fb_frac;
    f.threshold_expr = "<= " + std::to_string(ctx.profile->max_ped_fallback_fraction);
    if (fb_frac <= ctx.profile->max_ped_fallback_fraction) {
      f.severity = QcSeverity::kPass;
      f.message = "Pedestal calibration active across channels";
    } else if (!from_digis && !has_pedestal_source_ && fb_frac > 0.99) {
      f.severity = QcSeverity::kInfo;
      f.message = "No pedestal calibration source configured; operating in hardware-ZS fallback mode";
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
  SlotId clusters_slot_{kInvalidSlotId};
  bool has_pedestal_source_{false};
  std::uint64_t total_digis_{0U};
  std::uint64_t fallback_digis_{0U};
  std::uint64_t total_clusters_{0U};
  std::uint64_t fallback_clusters_{0U};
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
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    hits_slot_ = schema.FindSlot("hits");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    geom_ = conds.geometry;
    cmap_ = conds.channel_map;
    strip_counts_.clear();
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
      const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
      for (const auto& h : hits.rows()) {
        if (geom_ && !geom_->IsTrackerLayer(h.layer)) continue;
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
        if (geom_ && !geom_->IsTrackerLayer(c.layer)) continue;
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
    const double denom = static_cast<double>(std::max<std::uint64_t>(1U, ctx.total_events));
    std::vector<HotStripEntry> hot_list;
    for (const auto& [key, cnt] : strip_counts_) {
      if (cnt > max_c) max_c = cnt;
      const double occ = static_cast<double>(cnt) / denom;
      if (occ > ctx.profile->max_top_strip_occupancy) {
        HotStripEntry e{};
        e.layer = static_cast<std::int8_t>((key >> 24U) & 0xFFU);
        e.axis = static_cast<char>((key >> 16U) & 0xFFU);
        e.strip = static_cast<std::int32_t>(key & 0xFFFFU);
        e.count = cnt;
        e.occupancy = occ;
        if (cmap_) {
          for (const auto& cm : cmap_->PlaneChannels(e.layer, e.axis)) {
            if (cm.strip == e.strip) {
              e.adm = cm.adm;
              e.chip = cm.chip;
              e.ch = cm.ch;
              break;
            }
          }
        }
        hot_list.push_back(e);
      }
    }
    std::sort(hot_list.begin(), hot_list.end(),
              [](const HotStripEntry& a, const HotStripEntry& b) noexcept {
                if (a.occupancy != b.occupancy) return a.occupancy > b.occupancy;
                if (a.layer != b.layer) return a.layer < b.layer;
                if (a.axis != b.axis) return a.axis < b.axis;
                return a.strip < b.strip;
              });
    if (hot_list.size() > 256U) {
      hot_list.resize(256U);
    }
    report.hot_strips = std::move(hot_list);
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
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::unordered_map<std::uint64_t, std::uint64_t> strip_counts_{};
};

// ---------------------------------------------------------------------------
// 4. PlaneClusterQc (Boost.Histogram cluster_charge, cluster_width, plane_occupancy)
// ---------------------------------------------------------------------------
class PlaneClusterQc final : public IQcComponent {
 public:
  PlaneClusterQc()
      : charge_h_(bh::make_histogram(bh::axis::regular<double>(60, 0.0, 1200.0))),
        charge_300_h_(bh::make_histogram(bh::axis::regular<double>(60, 0.0, 300.0))),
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
    charge_300_h_.reset();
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
      charge_300_h_(q);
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

    double min_area_cm2 = std::numeric_limits<double>::max();
    if (ctx.profile->area_normalize_plane_balance && geom_ && geom_->layer_count() > 0U) {
      for (const auto& lg : geom_->layers()) {
        if (lg.role != muon::conditions::LayerRole::kTracker) continue;
        const double a = (lg.size_x_mm * lg.size_y_mm) / 100.0;
        if (a > 1.0) min_area_cm2 = std::min(min_area_cm2, a);
      }
    }

    for (std::size_t l = 0U; l < n_layers_; ++l) {
      const bool is_dut = geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l));
      double area_scale = 1.0;
      if (ctx.profile->area_normalize_plane_balance && geom_ && l < geom_->layer_count()) {
        const auto& lg = geom_->layers()[l];
        const double area_cm2 = (lg.size_x_mm * lg.size_y_mm) / 100.0;
        // Effective illuminated overlap area: a larger chamber shadowed by a smaller trigger
        // telescope receives triggered muons over the smaller overlap aperture, not its full area.
        const double eff_area =
            (min_area_cm2 < std::numeric_limits<double>::max())
                ? std::min(area_cm2, min_area_cm2)
                : area_cm2;
        if (eff_area > 1.0) area_scale = eff_area;
      }
      for (char ax : {'X', 'Y'}) {
        const std::string k = "L" + std::to_string(l) + ax;
        const auto it = plane_counts_.find(k);
        const std::uint64_t cnt = (it != plane_counts_.end()) ? it->second : 0U;
        occ_bins.push_back(static_cast<double>(cnt));
        if (is_dut) continue;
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
        ExportRegular1D(charge_300_h_, "cluster_charge_raw_300", "fC", "Raw All-Cluster Charge",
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
  bh::histogram<std::tuple<bh::axis::regular<double>>> charge_300_h_;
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
        if (geom_ && geom_->IsDisabledLayer(static_cast<std::int8_t>(probe))) continue;
        std::vector<const SpacePoint*> tag_pts;
        tag_pts.reserve(n_layers_ - 1U);
        bool clean_tag = true;
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          if (l == probe) continue;
          // Tag strictly on active tracker layers (exclude DUT and disabled layers).
          if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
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
            (geom_ && probe < geom_->layer_count())
                ? (geom_->layers()[probe].z_mm + geom_->layers()[probe].alignment_params[2])
                : 0.0;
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
    std::size_t evaluated_layers = 0U;

    for (std::size_t l = 0U; l < n_layers_; ++l) {
      if (geom_ && geom_->IsDisabledLayer(static_cast<std::int8_t>(l))) continue;
      const bool is_dut = geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l));
      const auto& acc = stats_[l];
      if (!is_dut) {
        min_tags = std::min(min_tags, acc.tags_2d);
      }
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
      if (!is_dut && acc.tags_2d >= ctx.profile->min_tags_efficiency) {
        min_net_2d = std::min(min_net_2d, net2);
        ++evaluated_layers;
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
    // Never let low tag counts on other layers mask a statistically significant dead/degraded layer
    // (when one layer dies, tags on the remaining two layers drop sharply while the dead layer
    // itself still has plenty of tags from the two healthy layers).
    if (evaluated_layers > 0U && min_net_2d < ctx.profile->min_eff_2d_degraded) {
      f.severity = QcSeverity::kFail;
      f.message = "Dead or HV-off detector layer detected by Tag-and-Probe";
    } else if (evaluated_layers > 0U && min_net_2d < ctx.profile->min_eff_2d_science) {
      f.severity = QcSeverity::kWarn;
      f.message = "Layer 2D efficiency degraded (usable with caution)";
    } else if (min_tags < ctx.profile->min_tags_efficiency) {
      f.severity = QcSeverity::kInconclusiveLowStats;
      f.message = "Insufficient Tag-and-Probe tags to assess layer efficiency";
    } else {
      f.severity = QcSeverity::kPass;
      f.message = "All layers exceed science-grade 2D efficiency";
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
        ontrack_charge_h_(bh::make_histogram(bh::axis::regular<double>(60, 0.0, 300.0))),
        ontrack_1d_charge_h_(bh::make_histogram(bh::axis::regular<double>(60, 0.0, 300.0))),
        pull_export_h_(bh::make_histogram(bh::axis::regular<double>(60, -6.0, 6.0))),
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
    has_dut_ = (geom_ && geom_->HasDutLayers());
    n_ref_layers_ = has_dut_ ? geom_->TrackerLayerCount() : n_layers_;
    tracks_full_ = 0U;
    tracks_missing_ = 0U;
    tracks_tier1_tight_ = 0U;
    tracks_tier2_mva_ = 0U;
    tracks_tier2_guarded_ = 0U;
    rmse_fine_h_.reset();
    rmse_export_h_.reset();
    ontrack_charge_h_.reset();
    ontrack_1d_charge_h_.reset();
    pull_export_h_.reset();
    chi2_h_.reset();
    chi2_full_h_.reset();
    pval_h_.reset();
    rmse_sum_ = rmse_sum2_ = 0.0;
    rmse_entries_ = 0U;
    ontrack_q_sum_ = ontrack_q_sum2_ = 0.0;
    ontrack_q_entries_ = 0U;
    ontrack_1d_q_sum_ = ontrack_1d_q_sum2_ = 0.0;
    ontrack_1d_q_entries_ = 0U;
    ontrack_adc_clip_entries_ = 0U;
    pull_export_sum_ = pull_export_sum2_ = 0.0;
    pull_export_entries_ = 0U;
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
        if (tr.frame_id == kTrackFrameDetector) {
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
      const bool is_full = (tr.n_layers_x >= n_ref_layers_ && tr.n_layers_y >= n_ref_layers_);
      if (is_full) {
        ++tracks_full_;
      } else {
        ++tracks_missing_;
      }
      if (TrackPassesTier1Tight(tr.quality_flags)) {
        ++tracks_tier1_tight_;
      }
      if (TrackPassesTier2Mva(tr.quality_flags)) {
        ++tracks_tier2_mva_;
      }
      if (TrackPassesGuardedMva(tr.quality_flags)) {
        ++tracks_tier2_guarded_;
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

      // Match closest 2D inlier SpacePoint per layer for detector-frame tracks to populate
      // on-track path-length-normalized cluster charge dQ*cos(theta), ADAS1128 rail-clipping
      // statistics, and (for full-plane tracks) algebraic studentized pulls.
      if (need_sp_index && tr.frame_id == kTrackFrameDetector) {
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

        if (!is_full) continue;
        bool all_found = true;
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
          if (best_sp_scratch_[l] == nullptr) {
            all_found = false;
            break;
          }
        }
        if (!all_found) continue;
        const double cos_theta = 1.0 / std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
        for (std::size_t l = 0U; l < n_layers_; ++l) {
          if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
          const SpacePoint* sp = best_sp_scratch_[l];
          // Restrict on-track 2D avalanche MIP charge & pulls strictly to full-plane tracks inside
          // calib_core_box_mm (matching CosmicTrackAligner & LayerParameterTuner T2/T3) so perimeter
          // drift-field distortion, 5-of-6 noise rescues, and edge crosstalk never contaminate QC.
          if (geom_) {
            double lx = sp->x_mm;
            double ly = sp->y_mm;
            geom_->GlobalToLocalMm(sp->layer, sp->x_mm, sp->y_mm, lx, ly);
            if (!geom_->WithinCalibCoreBox(sp->layer, lx, ly)) continue;
          }

          double qx_raw = static_cast<double>(sp->x_charge_fc);
          double qy_raw = static_cast<double>(sp->y_charge_fc);
          if (qx_raw <= 0.0 && qy_raw <= 0.0 && sp->charge_fc > 0.0f) {
            qx_raw = 0.5 * static_cast<double>(sp->charge_fc);
            qy_raw = 0.5 * static_cast<double>(sp->charge_fc);
          }
          if (std::isfinite(qx_raw) && std::isfinite(qy_raw) && qx_raw > 0.0 && qy_raw > 0.0) {
            const double min_axis_q = ((qx_raw + qy_raw) > 12.0) ? 5.0 : 0.0;
            if (qx_raw > min_axis_q && qy_raw > min_axis_q) {
              // 2D SpacePoint per-plane-equivalent avalanche charge 0.5*(Qx+Qy)*cos(theta):
              // cancels orthogonal X/Y strip-pad geometric charge-sharing anti-correlation
              // (f_X + f_Y = 1) identically, yielding a clean unimodal Landau/Moyal MIP curve.
              const double dq_2d_mean = 0.5 * (qx_raw + qy_raw) * cos_theta;
              ontrack_charge_h_(dq_2d_mean);
              ontrack_q_sum_ += dq_2d_mean;
              ontrack_q_sum2_ += dq_2d_mean * dq_2d_mean;
              ++ontrack_q_entries_;
            }
          }
          auto record_1d_plane_q = [&](double q_raw, char axis) {
            if (!(q_raw > 0.0) || !std::isfinite(q_raw)) return;
            const double dq_1d = q_raw * cos_theta;
            ontrack_1d_charge_h_(dq_1d);
            ontrack_1d_q_sum_ += dq_1d;
            ontrack_1d_q_sum2_ += dq_1d * dq_1d;
            ++ontrack_1d_q_entries_;
            double fc_per_adc = 0.00475914;
            if (geom_) {
              if (const auto* pg = geom_->Plane(sp->layer, axis);
                  pg != nullptr && pg->fc_per_adc() > 0.0) {
                fc_per_adc = pg->fc_per_adc();
              }
            }
            const double q_rail = 16384.0 * fc_per_adc;
            if (q_rail > 5.0 &&
                (std::fabs(q_raw - q_rail) <= 0.04 * q_rail ||
                 std::fabs(q_raw - 2.0 * q_rail) <= 0.03 * q_rail)) {
              ++ontrack_adc_clip_entries_;
            }
          };
          record_1d_plane_q(qx_raw, 'X');
          record_1d_plane_q(qy_raw, 'Y');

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
          if (v_res_x > 1e-4) {
            const double px = rx / std::sqrt(v_res_x);
            pulls_x_[l].Push(px);
            pull_export_h_(px);
            pull_export_sum_ += px;
            pull_export_sum2_ += px * px;
            ++pull_export_entries_;
          }
          if (v_res_y > 1e-4) {
            const double py = ry / std::sqrt(v_res_y);
            pulls_y_[l].Push(py);
            pull_export_h_(py);
            pull_export_sum_ += py;
            pull_export_sum2_ += py * py;
            ++pull_export_entries_;
          }
        }
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    report.tracks_full_planes = tracks_full_;
    report.tracks_missing_plane = tracks_missing_;
    report.tracks_tier1_tight = tracks_tier1_tight_;
    report.tracks_tier2_mva = tracks_tier2_mva_;
    report.tracks_tier2_guarded = tracks_tier2_guarded_;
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
      if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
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

    report.on_track_charge_entries = ontrack_1d_q_entries_;
    report.on_track_adc_clip_entries = ontrack_adc_clip_entries_;
    report.on_track_adc_clip_fraction =
        (ontrack_1d_q_entries_ > 0U)
            ? static_cast<double>(ontrack_adc_clip_entries_) /
                  static_cast<double>(ontrack_1d_q_entries_)
            : 0.0;

    // Estimate 2D gas-avalanche Landau MPV from smoothed histogram mode (or quantile fallback).
    double est_mpv_fc = 0.0;
    if (ontrack_q_entries_ > 0U) {
      const auto& qax = ontrack_charge_h_.axis(0);
      const int nqb = qax.size();
      int best_bi = -1;
      double best_sm = 0.0;
      for (int bi = 1; bi + 1 < nqb; ++bi) {
        const double sm = 0.25 * static_cast<double>(ontrack_charge_h_.at(bi - 1)) +
                          0.50 * static_cast<double>(ontrack_charge_h_.at(bi)) +
                          0.25 * static_cast<double>(ontrack_charge_h_.at(bi + 1));
        if (sm > best_sm) {
          best_sm = sm;
          best_bi = bi;
        }
      }
      if (ontrack_q_entries_ >= 60U && best_bi >= 1 && best_sm >= 5.0) {
        const double bw = qax.bin(best_bi).upper() - qax.bin(best_bi).lower();
        const double yl = static_cast<double>(ontrack_charge_h_.at(best_bi - 1));
        const double yc = static_cast<double>(ontrack_charge_h_.at(best_bi));
        const double yr = static_cast<double>(ontrack_charge_h_.at(best_bi + 1));
        const double denom = yl - 2.0 * yc + yr;
        const double shift =
            (std::fabs(denom) > 1e-6 && denom < 0.0)
                ? std::clamp(0.5 * (yl - yr) / denom, -0.5, 0.5)
                : 0.0;
        est_mpv_fc = 0.5 * (qax.bin(best_bi).lower() + qax.bin(best_bi).upper()) + shift * bw;
      } else {
        est_mpv_fc = 0.82 * HistQuantile(ontrack_charge_h_, 0.50);
      }
    }
    report.on_track_charge_mpv_fc = est_mpv_fc;

    if (n_tr >= ctx.profile->min_tracks_qc && ontrack_q_entries_ >= ctx.profile->min_tracks_qc &&
        ctx.profile->min_ontrack_charge_mpv_fc > 0.0) {
      QcCheckFinding qf{};
      qf.component_id = std::string(Id());
      qf.check_id = "on_track_charge_mpv_fc";
      qf.observed_value = est_mpv_fc;
      qf.threshold_expr = "[" + std::to_string(ctx.profile->min_ontrack_charge_mpv_fc) + ", " +
                          std::to_string(ctx.profile->max_ontrack_charge_mpv_fc) + "] fC";
      const bool mpv_ok = (est_mpv_fc >= ctx.profile->min_ontrack_charge_mpv_fc &&
                           est_mpv_fc <= ctx.profile->max_ontrack_charge_mpv_fc);
      qf.severity = mpv_ok ? QcSeverity::kPass : QcSeverity::kWarn;
      qf.message = mpv_ok ? "2D gas-avalanche MIP charge MPV within nominal gain window"
                          : "2D gas-avalanche MIP charge MPV outside nominal gain window";
      report.findings.push_back(std::move(qf));
    }

    report.histograms_1d.push_back(
        ExportRegular1D(rmse_export_h_, "rmse", "mm", "Track RMSE",
                        rmse_sum_, rmse_sum2_, rmse_entries_));
    report.histograms_1d.push_back(
        ExportRegular1D(ontrack_charge_h_, "cluster_charge_ontrack", "fC",
                        "On-Track 2D Avalanche 0.5(Qx+Qy)*cos(theta)",
                        ontrack_q_sum_, ontrack_q_sum2_, ontrack_q_entries_));
    report.histograms_1d.push_back(
        ExportRegular1D(ontrack_1d_charge_h_, "cluster_charge_1d_ontrack", "fC",
                        "On-Track 1D Plane dQ*cos(theta)",
                        ontrack_1d_q_sum_, ontrack_1d_q_sum2_, ontrack_1d_q_entries_));
    report.histograms_1d.push_back(
        ExportRegular1D(pull_export_h_, "track_pull", "sigma",
                        "Studentized Track Residual Pull",
                        pull_export_sum_, pull_export_sum2_, pull_export_entries_));
  }

 private:
  SlotId tracks_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_layers_{3U};
  std::size_t n_ref_layers_{3U};
  bool has_dut_{false};
  std::uint64_t tracks_full_{0U};
  std::uint64_t tracks_missing_{0U};
  std::uint64_t tracks_tier1_tight_{0U};
  std::uint64_t tracks_tier2_mva_{0U};
  std::uint64_t tracks_tier2_guarded_{0U};
  bh::histogram<std::tuple<bh::axis::regular<double>>> rmse_fine_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> rmse_export_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> ontrack_charge_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> ontrack_1d_charge_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> pull_export_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> chi2_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> chi2_full_h_;
  bh::histogram<std::tuple<bh::axis::regular<double>>> pval_h_;
  double rmse_sum_{0.0};
  double rmse_sum2_{0.0};
  std::uint64_t rmse_entries_{0U};
  double ontrack_q_sum_{0.0};
  double ontrack_q_sum2_{0.0};
  std::uint64_t ontrack_q_entries_{0U};
  double ontrack_1d_q_sum_{0.0};
  double ontrack_1d_q_sum2_{0.0};
  std::uint64_t ontrack_1d_q_entries_{0U};
  std::uint64_t ontrack_adc_clip_entries_{0U};
  double pull_export_sum_{0.0};
  double pull_export_sum2_{0.0};
  std::uint64_t pull_export_entries_{0U};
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
    has_dut_ = (geom_ && geom_->HasDutLayers());
    n_ref_layers_ = has_dut_ ? geom_->TrackerLayerCount() : n_layers_;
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
          tr.n_layers_x >= n_ref_layers_ && tr.n_layers_y >= n_ref_layers_) {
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
      if (tr.n_layers_x < n_ref_layers_ || tr.n_layers_y < n_ref_layers_) continue;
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
        if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
        if (best_sp[l] == nullptr) {
          all_found = false;
          break;
        }
      }
      if (!all_found) continue;
      for (std::size_t l = 0U; l < n_layers_; ++l) {
        if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
        const SpacePoint* sp = best_sp[l];
        if (geom_) {
          double lx = sp->x_mm;
          double ly = sp->y_mm;
          geom_->GlobalToLocalMm(sp->layer, sp->x_mm, sp->y_mm, lx, ly);
          if (!geom_->WithinCalibCoreBox(sp->layer, lx, ly)) continue;
        }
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
      if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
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
  std::size_t n_ref_layers_{3U};
  bool has_dut_{false};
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
    conds_store_ = conds.conditions_store;
    has_iov_rot_ = false;
    iov_rot_resolved_from_ts_ = false;
    iov_rot_deg_ = {0.0, 0.0, 0.0};
    if (conds_store_ && conds_store_->IsOpen()) {
      (void)TryResolveExtrinsicsRotAt(std::numeric_limits<std::int64_t>::max() / 2,
                                      iov_rot_deg_, has_iov_rot_);
    }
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
      if (!iov_rot_resolved_from_ts_ && conds_store_ && conds_store_->IsOpen()) {
        const std::uint64_t ts = (tr.t0_ns > 0U) ? tr.t0_ns : frame.timestamp_ns();
        if (ts > 0U) {
          std::array<double, 3> rot{0.0, 0.0, 0.0};
          bool found = false;
          if (TryResolveExtrinsicsRotAt(static_cast<std::int64_t>(ts), rot, found) && found) {
            iov_rot_deg_ = rot;
            has_iov_rot_ = true;
          }
          iov_rot_resolved_from_ts_ = true;
        }
      }
      // Fold undirected cosmic-ray zenith > 90 deg (e.g. 90-deg vertical pose) into [0, 90] deg.
      const double th = (tr.theta_deg > 90.0) ? (180.0 - tr.theta_deg) : tr.theta_deg;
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
      double z_min = std::numeric_limits<double>::max();
      double z_max = std::numeric_limits<double>::lowest();
      double min_sx = std::numeric_limits<double>::max();
      double min_sy = std::numeric_limits<double>::max();
      for (const auto& lg : geom_->layers()) {
        if (lg.role != muon::conditions::LayerRole::kTracker) continue;
        z_min = std::min(z_min, lg.z_mm);
        z_max = std::max(z_max, lg.z_mm);
        min_sx = std::min(min_sx, lg.size_x_mm);
        min_sy = std::min(min_sy, lg.size_y_mm);
      }
      if (z_max > z_min && z_max - z_min > 1.0) height_mm = z_max - z_min;
      if (min_sx < std::numeric_limits<double>::max() && min_sx > 1.0) wx = min_sx;
      if (min_sy < std::numeric_limits<double>::max() && min_sy > 1.0) wy = min_sy;
    }

    constexpr int kBins = 15;  // 0..90 deg in exact 6 deg bins (2x 3-deg bins, zero aliasing)
    std::array<double, kBins> obs_p{};
    std::array<double, kBins> exp_p{};
    double obs_tot = 0.0;
    double exp_tot = 0.0;
    for (int i = 0; i < 30; ++i) {
      const double c = static_cast<double>(theta_h_.at(i));
      const int b = std::min(kBins - 1, i / 2);
      obs_p[static_cast<std::size_t>(b)] += c;
      obs_tot += c;
    }
    // Precedence matches SiteFrameTransformer:
    //   1) station_extrinsics IOV in conditions.db (highest)
    //   2) DetectorGeometry::site_rotation_deg() (CLI --mount-rotation / TOML mount_rotation_deg > system.json)
    const std::array<double, 3> rot_deg =
        has_iov_rot_ ? iov_rot_deg_
                     : (geom_ ? geom_->site_rotation_deg() : std::array<double, 3>{{0.0, 0.0, 0.0}});
    auto rotate_to_world = [&](double& x, double& y, double& z) noexcept {
      const double to_rad = kPi / 180.0;
      if (rot_deg[0] != 0.0) {
        const double a = rot_deg[0] * to_rad;
        const double c = std::cos(a);
        const double s = std::sin(a);
        const double ny = c * y - s * z;
        const double nz = s * y + c * z;
        y = ny;
        z = nz;
      }
      if (rot_deg[1] != 0.0) {
        const double a = rot_deg[1] * to_rad;
        const double c = std::cos(a);
        const double s = std::sin(a);
        const double nx = c * x + s * z;
        const double nz = -s * x + c * z;
        x = nx;
        z = nz;
      }
      if (rot_deg[2] != 0.0) {
        const double a = rot_deg[2] * to_rad;
        const double c = std::cos(a);
        const double s = std::sin(a);
        const double nx = c * x - s * y;
        const double ny = s * x + c * y;
        x = nx;
        y = ny;
      }
    };

    // Integrate over detector-local (theta_loc, phi_loc) and project into world zenith bins
    // using resolved mounting rotation so tilted (e.g. 30-35 deg) and vertical (90 deg) stations
    // are compared against their exact rotated cos^2(theta_world) acceptance.
    constexpr int kThSteps = 90;
    constexpr int kPhiSteps = 72;
    const double dth = (0.5 * kPi) / static_cast<double>(kThSteps);
    const double dph = (2.0 * kPi) / static_cast<double>(kPhiSteps);
    for (int t = 0; t < kThSteps; ++t) {
      const double th_loc = (static_cast<double>(t) + 0.5) * dth;
      const double sin_th = std::sin(th_loc);
      const double cos_th = std::cos(th_loc);
      const double tan_th = sin_th / std::max(1e-9, cos_th);
      for (int p = 0; p < kPhiSteps; ++p) {
        const double ph_loc = (static_cast<double>(p) + 0.5) * dph;
        const double cos_ph = std::cos(ph_loc);
        const double sin_ph = std::sin(ph_loc);
        const double ox = std::max(0.0, wx - height_mm * std::fabs(tan_th * cos_ph));
        const double oy = std::max(0.0, wy - height_mm * std::fabs(tan_th * sin_ph));
        const double area = ox * oy;
        if (area <= 0.0) continue;

        double ux = sin_th * cos_ph;
        double uy = sin_th * sin_ph;
        double uz = cos_th;
        rotate_to_world(ux, uy, uz);
        const double cos_th_world = std::clamp(std::fabs(uz), 0.0, 1.0);
        const double th_world_deg = std::acos(cos_th_world) * (180.0 / kPi);
        const int b = std::clamp(static_cast<int>(th_world_deg / 6.0), 0, kBins - 1);
        const double w = (cos_th_world * cos_th_world) * (area * cos_th) * sin_th * dth * dph;
        exp_p[static_cast<std::size_t>(b)] += w;
        exp_tot += w;
      }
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
  bool TryResolveExtrinsicsRotAt(std::int64_t ts_ns,
                                 std::array<double, 3>& rot_deg_out,
                                 bool& found_out) const {
    found_out = false;
    if (!conds_store_ || !conds_store_->IsOpen()) return true;
    std::optional<muon::conditions::IovRecord> iov;
    std::string qerr;
    if (!conds_store_->ResolveIovAt("station_extrinsics", "default", ts_ns, iov, qerr) ||
        !iov.has_value()) {
      return false;
    }
    muon::conditions::BlobRecord blob;
    if (!conds_store_->GetBlob(iov->blob_sha256, blob, qerr)) {
      return false;
    }
    try {
      const auto j = nlohmann::json::parse(blob.bytes);
      if (j.contains("site_pose_6dof") && j["site_pose_6dof"].is_object()) {
        const auto& p = j["site_pose_6dof"];
        rot_deg_out = {
            p.value("roll_deg", 0.0),
            p.value("pitch_deg", 0.0),
            p.value("yaw_deg", 0.0),
        };
        found_out = true;
        return true;
      }
      if (j.contains("site_rotation_deg") && j["site_rotation_deg"].is_array() &&
          j["site_rotation_deg"].size() == 3U) {
        rot_deg_out = {
            j["site_rotation_deg"][0].get<double>(),
            j["site_rotation_deg"][1].get<double>(),
            j["site_rotation_deg"][2].get<double>(),
        };
        found_out = true;
        return true;
      }
    } catch (...) {
    }
    return false;
  }

  SlotId tracks_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::shared_ptr<muon::conditions::SqliteConditionsStore> conds_store_{};
  bool has_iov_rot_{false};
  bool iov_rot_resolved_from_ts_{false};
  std::array<double, 3> iov_rot_deg_{{0.0, 0.0, 0.0}};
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

// ---------------------------------------------------------------------------
// 9. DutCalibrationQc (Unbiased Reference-Telescope + DUT Characterization)
// ---------------------------------------------------------------------------
class DutCalibrationQc final : public IQcComponent {
 public:
  std::string_view Id() const noexcept override { return "dut_calibration_qc"; }
  std::string_view Description() const noexcept override {
    return "Unbiased reference-telescope DUT characterization: sideband-subtracted 2D/1D efficiency, deconvolved intrinsic spatial resolution, Landau MPV, 2D uniformity & dead/hot strips";
  }

  bool Configure(const QcProfile& profile,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& /*error_out*/) override {
    tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == kInvalidSlotId) tracks_slot_ = schema.FindSlot("tracks.world");
    sp_slot_ = schema.FindSlot("spacepoints");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    geom_ = conds.geometry;
    dut_match_radius_override_mm_ = profile.dut_match_radius_mm;
    duts_.clear();

    if (!geom_ || !geom_->HasDutLayers()) {
      return true;
    }
    n_tracker_layers_ = geom_->TrackerLayerCount();
    const auto dut_indices = geom_->DutLayerIndices();
    duts_.reserve(dut_indices.size());
    for (std::int8_t dl : dut_indices) {
      const auto* lg = geom_->Layer(dl);
      if (lg == nullptr) continue;
      DutAccum da{};
      da.layer = dl;
      da.variant_id = lg->variant_id;
      da.z_mm = lg->z_mm + lg->alignment_params[2];
      da.n_strips_x = std::max<std::uint32_t>(1U, lg->n_strips_x);
      da.n_strips_y = std::max<std::uint32_t>(1U, lg->n_strips_y);
      if (!geom_->ComputeTrackerIlluminatedBox(dl, da.illum_box)) {
        da.illum_box = lg->fiducial_box_mm;
      }
      da.expected_strip_x.assign(da.n_strips_x, 0U);
      da.hit_strip_x.assign(da.n_strips_x, 0U);
      da.total_strip_x.assign(da.n_strips_x, 0U);
      da.expected_strip_y.assign(da.n_strips_y, 0U);
      da.hit_strip_y.assign(da.n_strips_y, 0U);
      da.total_strip_y.assign(da.n_strips_y, 0U);
      da.res_x.Reset(kPullWindowCap);
      da.res_y.Reset(kPullWindowCap);
      duts_.push_back(std::move(da));
    }
    return true;
  }

  void Observe(const BatchFrame& frame) override {
    if (duts_.empty()) return;
    const FlatTable<Cluster1D>* cl_tbl =
        (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_))
            ? &frame.ConstColumn<Cluster1D>(clusters_slot_)
            : nullptr;

    // Track per-strip total cluster counts on DUT layers for hot-strip detection.
    if (cl_tbl != nullptr) {
      for (const auto& c : cl_tbl->rows()) {
        for (auto& da : duts_) {
          if (c.layer != da.layer) continue;
          const int s = static_cast<int>(std::lround(c.centroid_strip));
          if (c.axis == 'X' && s >= 0 && static_cast<std::uint32_t>(s) < da.n_strips_x) {
            ++da.total_strip_x[static_cast<std::size_t>(s)];
          } else if (c.axis == 'Y' && s >= 0 && static_cast<std::uint32_t>(s) < da.n_strips_y) {
            ++da.total_strip_y[static_cast<std::size_t>(s)];
          }
        }
      }
    }

    if (tracks_slot_ == kInvalidSlotId || !frame.SlotWritten(tracks_slot_)) return;
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    if (tr_tbl.empty()) return;

    const FlatTable<SpacePoint>* sp_tbl =
        (sp_slot_ != kInvalidSlotId && frame.SlotWritten(sp_slot_))
            ? &frame.ConstColumn<SpacePoint>(sp_slot_)
            : nullptr;

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> dut_sp_by_ev;
    if (sp_tbl != nullptr) {
      for (const auto& sp : sp_tbl->rows()) {
        if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
        if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                                 kSpacePoint1DProjected)) != 0U) {
          continue;
        }
        if (geom_->IsDutLayer(sp.layer)) {
          dut_sp_by_ev[sp.event_key].push_back(&sp);
          for (auto& da : duts_) {
            if (da.layer == sp.layer) {
              da.z_mm = sp.z_mm;
            }
          }
        }
      }
    }

    std::unordered_map<std::uint64_t, std::vector<const Cluster1D*>> dut_cl_by_ev;
    if (cl_tbl != nullptr) {
      for (const auto& c : cl_tbl->rows()) {
        if (geom_->IsDutLayer(c.layer)) {
          dut_cl_by_ev[c.event_key].push_back(&c);
        }
      }
    }

    for (const auto& tr : tr_tbl.rows()) {
      if (tr.frame_id != kTrackFrameDetector) continue;
      if (!IsTrackFullPlane(tr.quality_flags)) continue;
      if (tr.n_layers_x < n_tracker_layers_ || tr.n_layers_y < n_tracker_layers_) continue;

      const double sec_theta = std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
      const auto sp_it = dut_sp_by_ev.find(tr.event_key);
      const auto cl_it = dut_cl_by_ev.find(tr.event_key);

      for (auto& da : duts_) {
        const double dz = da.z_mm - tr.ref_z_mm;
        const double pred_x = tr.x0_mm + tr.kx * dz;
        const double pred_y = tr.y0_mm + tr.ky * dz;
        double lx_pred = pred_x;
        double ly_pred = pred_y;
        geom_->GlobalToLocalMm(da.layer, pred_x, pred_y, lx_pred, ly_pred);

        // Require extrapolated impact strictly inside intersection of tracker-projected
        // illumination cone and DUT fiducial_box_mm.
        if (!da.illum_box.Contains(lx_pred, ly_pred) ||
            !geom_->WithinFiducialHitRange(da.layer, lx_pred, ly_pred)) {
          continue;
        }

        ++da.fiducial_tracks;

        // 2D uniformity bin index
        const double span_x = std::max(1.0, da.illum_box.max_x_mm - da.illum_box.min_x_mm);
        const double span_y = std::max(1.0, da.illum_box.max_y_mm - da.illum_box.min_y_mm);
        const int bx = std::clamp(
            static_cast<int>(std::floor((lx_pred - da.illum_box.min_x_mm) / span_x * kGridN)),
            0, kGridN - 1);
        const int by = std::clamp(
            static_cast<int>(std::floor((ly_pred - da.illum_box.min_y_mm) / span_y * kGridN)),
            0, kGridN - 1);
        const std::size_t cell_idx = static_cast<std::size_t>(by * kGridN + bx);
        ++da.grid_expected[cell_idx];

        // Predicted strip indices for dead-strip map
        const auto* px_plane = geom_->Plane(da.layer, 'X');
        const auto* py_plane = geom_->Plane(da.layer, 'Y');
        int pred_sx = -1;
        int pred_sy = -1;
        if (px_plane != nullptr && px_plane->width_mm > 0.0) {
          const double signed_x = px_plane->is_pos ? lx_pred : -lx_pred;
          pred_sx = static_cast<int>(std::lround((signed_x - px_plane->offset_mm) / px_plane->width_mm));
          if (pred_sx >= 0 && static_cast<std::uint32_t>(pred_sx) < da.n_strips_x) {
            ++da.expected_strip_x[static_cast<std::size_t>(pred_sx)];
          }
        }
        if (py_plane != nullptr && py_plane->width_mm > 0.0) {
          const double signed_y = py_plane->is_pos ? ly_pred : -ly_pred;
          pred_sy = static_cast<int>(std::lround((signed_y - py_plane->offset_mm) / py_plane->width_mm));
          if (pred_sy >= 0 && static_cast<std::uint32_t>(pred_sy) < da.n_strips_y) {
            ++da.expected_strip_y[static_cast<std::size_t>(pred_sy)];
          }
        }

        const double match_r =
            (dut_match_radius_override_mm_ > 0.0)
                ? dut_match_radius_override_mm_
                : TagProbeMatchRadiusMm(geom_.get(), static_cast<std::size_t>(da.layer));
        const double sb_in = 2.0 * match_r;
        const double sb_out = 4.0 * match_r;

        // 2D SpacePoint matching + unbiased residual & telescope extrapolation covariance
        const SpacePoint* best_sp = nullptr;
        double best_dr = match_r + 1.0;
        bool sb_2d = false;
        if (sp_it != dut_sp_by_ev.end()) {
          for (const SpacePoint* sp : sp_it->second) {
            if (sp->layer != da.layer) continue;
            const double dz_sp = sp->z_mm - tr.ref_z_mm;
            const double px_sp = tr.x0_mm + tr.kx * dz_sp;
            const double py_sp = tr.y0_mm + tr.ky * dz_sp;
            const double dr = std::hypot(sp->x_mm - px_sp, sp->y_mm - py_sp);
            if (dr <= match_r && dr < best_dr) {
              best_dr = dr;
              best_sp = sp;
            }
            if (dr >= sb_in && dr <= sb_out) {
              sb_2d = true;
            }
          }
        }
        if (best_sp != nullptr) {
          ++da.matched_2d;
          ++da.grid_matched[cell_idx];
          const double dz_sp = best_sp->z_mm - tr.ref_z_mm;
          const double rx = best_sp->x_mm - (tr.x0_mm + tr.kx * dz_sp);
          const double ry = best_sp->y_mm - (tr.y0_mm + tr.ky * dz_sp);
          da.res_x.Push(rx);
          da.res_y.Push(ry);
          const double var_tele_x =
              std::max(0.0, tr.cov_x0_x0 + 2.0 * dz_sp * tr.cov_x0_kx + dz_sp * dz_sp * tr.cov_kx_kx);
          const double var_tele_y =
              std::max(0.0, tr.cov_y0_y0 + 2.0 * dz_sp * tr.cov_y0_ky + dz_sp * dz_sp * tr.cov_ky_ky);
          da.sum_var_tele_x += var_tele_x;
          da.sum_var_tele_y += var_tele_y;
          ++da.n_var_tele;
        }
        if (sb_2d) {
          ++da.sideband_2d;
        }

        // 1D X/Y cluster matching, multiplicity, and normal-incidence Landau charge
        const Cluster1D* best_cx = nullptr;
        const Cluster1D* best_cy = nullptr;
        double best_dx = match_r + 1.0;
        double best_dy = match_r + 1.0;
        bool sb_x = false;
        bool sb_y = false;
        if (cl_it != dut_cl_by_ev.end()) {
          for (const Cluster1D* c : cl_it->second) {
            if (c->layer != da.layer) continue;
            if (c->axis == 'X') {
              const double d = std::fabs(static_cast<double>(c->pos_local_mm) - lx_pred);
              if (d <= match_r && d < best_dx) {
                best_dx = d;
                best_cx = c;
              }
              if (d >= sb_in && d <= sb_out) sb_x = true;
            } else if (c->axis == 'Y') {
              const double d = std::fabs(static_cast<double>(c->pos_local_mm) - ly_pred);
              if (d <= match_r && d < best_dy) {
                best_dy = d;
                best_cy = c;
              }
              if (d >= sb_in && d <= sb_out) sb_y = true;
            }
          }
        }
        if (best_cx != nullptr) {
          ++da.matched_x;
          da.sum_width_x += static_cast<double>(best_cx->strip_count);
          if (best_cx->total_charge_fc > 2.0f && da.charges_x.size() < 20000U) {
            da.charges_x.push_back(static_cast<double>(best_cx->total_charge_fc) / sec_theta);
          }
          if (pred_sx >= 0 && static_cast<std::uint32_t>(pred_sx) < da.n_strips_x) {
            ++da.hit_strip_x[static_cast<std::size_t>(pred_sx)];
          }
        }
        if (sb_x) ++da.sideband_x;
        if (best_cy != nullptr) {
          ++da.matched_y;
          da.sum_width_y += static_cast<double>(best_cy->strip_count);
          if (best_cy->total_charge_fc > 2.0f && da.charges_y.size() < 20000U) {
            da.charges_y.push_back(static_cast<double>(best_cy->total_charge_fc) / sec_theta);
          }
          if (pred_sy >= 0 && static_cast<std::uint32_t>(pred_sy) < da.n_strips_y) {
            ++da.hit_strip_y[static_cast<std::size_t>(pred_sy)];
          }
        }
        if (sb_y) ++da.sideband_y;
      }
    }
  }

  void Evaluate(const QcEvalContext& ctx, QcReport& report) const override {
    if (duts_.empty() || !ctx.profile->enable_dut_calibration_qc) return;

    constexpr double kAreaRatio2D = 1.0 / (4.0 * 4.0 - 2.0 * 2.0);  // 1/12
    constexpr double kLenRatio1D = 0.5;
    std::vector<double> scratch;

    for (const auto& da : duts_) {
      DutCalibrationSummary s{};
      s.layer = static_cast<std::int32_t>(da.layer);
      s.variant_id = da.variant_id;
      s.fiducial_tracks = da.fiducial_tracks;
      s.matched_2d = da.matched_2d;
      s.sideband_2d = da.sideband_2d;
      s.matched_x = da.matched_x;
      s.sideband_x = da.sideband_x;
      s.matched_y = da.matched_y;
      s.sideband_y = da.sideband_y;

      if (da.fiducial_tracks > 0U) {
        const double nf = static_cast<double>(da.fiducial_tracks);
        s.raw_eff_2d = static_cast<double>(da.matched_2d) / nf;
        s.acc_prob_2d = std::clamp(kAreaRatio2D * static_cast<double>(da.sideband_2d) / nf, 0.0, 0.99);
        s.eff_2d = std::clamp((s.raw_eff_2d - s.acc_prob_2d) / std::max(1e-6, 1.0 - s.acc_prob_2d), 0.0, 1.0);
        s.eff_2d_err = std::sqrt(std::max(0.0, s.raw_eff_2d * (1.0 - s.raw_eff_2d)) / nf);

        const double raw_x = static_cast<double>(da.matched_x) / nf;
        const double acc_x = std::clamp(kLenRatio1D * static_cast<double>(da.sideband_x) / nf, 0.0, 0.99);
        s.eff_x = std::clamp((raw_x - acc_x) / std::max(1e-6, 1.0 - acc_x), 0.0, 1.0);
        s.eff_x_err = std::sqrt(std::max(0.0, raw_x * (1.0 - raw_x)) / nf);

        const double raw_y = static_cast<double>(da.matched_y) / nf;
        const double acc_y = std::clamp(kLenRatio1D * static_cast<double>(da.sideband_y) / nf, 0.0, 0.99);
        s.eff_y = std::clamp((raw_y - acc_y) / std::max(1e-6, 1.0 - acc_y), 0.0, 1.0);
        s.eff_y_err = std::sqrt(std::max(0.0, raw_y * (1.0 - raw_y)) / nf);
      }

      if (!da.res_x.empty()) {
        da.res_x.EvaluateCached(scratch);
        s.res_mean_x_mm = da.res_x.cached_median;
        s.sigma_res_x_mm = da.res_x.cached_mad_sigma;
      }
      if (!da.res_y.empty()) {
        da.res_y.EvaluateCached(scratch);
        s.res_mean_y_mm = da.res_y.cached_median;
        s.sigma_res_y_mm = da.res_y.cached_mad_sigma;
      }
      if (da.n_var_tele > 0U) {
        const double mean_vx = da.sum_var_tele_x / static_cast<double>(da.n_var_tele);
        const double mean_vy = da.sum_var_tele_y / static_cast<double>(da.n_var_tele);
        s.sigma_tele_x_mm = std::sqrt(std::max(0.0, mean_vx));
        s.sigma_tele_y_mm = std::sqrt(std::max(0.0, mean_vy));
        s.sigma_dut_x_mm = std::sqrt(std::max(0.0, s.sigma_res_x_mm * s.sigma_res_x_mm - mean_vx));
        s.sigma_dut_y_mm = std::sqrt(std::max(0.0, s.sigma_res_y_mm * s.sigma_res_y_mm - mean_vy));
      }

      if (da.matched_x > 0U) {
        s.mean_cluster_width_x = da.sum_width_x / static_cast<double>(da.matched_x);
      }
      if (da.matched_y > 0U) {
        s.mean_cluster_width_y = da.sum_width_y / static_cast<double>(da.matched_y);
      }
      if (da.charges_x.size() >= 10U) {
        scratch = da.charges_x;
        s.mpv_charge_x_fc = ComputeMedianInPlace(scratch) / 1.18;
      }
      if (da.charges_y.size() >= 10U) {
        scratch = da.charges_y;
        s.mpv_charge_y_fc = ComputeMedianInPlace(scratch) / 1.18;
      }

      // 2D spatial uniformity across illuminated cells with >= 10 expected tracks
      std::vector<double> cell_effs;
      ExportedHist2D eff_map{};
      eff_map.id = "dut_L" + std::to_string(s.layer) + "_eff_2d";
      eff_map.x_axis = {"DUT Local X", "mm", static_cast<std::uint32_t>(kGridN),
                        da.illum_box.min_x_mm, da.illum_box.max_x_mm, false, false};
      eff_map.y_axis = {"DUT Local Y", "mm", static_cast<std::uint32_t>(kGridN),
                        da.illum_box.min_y_mm, da.illum_box.max_y_mm, false, false};
      eff_map.counts.assign(static_cast<std::size_t>(kGridN * kGridN), 0.0);
      eff_map.entries = da.fiducial_tracks;
      for (std::size_t i = 0U; i < static_cast<std::size_t>(kGridN * kGridN); ++i) {
        if (da.grid_expected[i] > 0U) {
          const double e = static_cast<double>(da.grid_matched[i]) /
                           static_cast<double>(da.grid_expected[i]);
          eff_map.counts[i] = e;
          if (da.grid_expected[i] >= 10U) {
            cell_effs.push_back(e);
          }
        }
      }
      report.histograms_2d.push_back(std::move(eff_map));
      if (!cell_effs.empty()) {
        double sum_e = 0.0;
        double min_e = 1.0;
        for (double e : cell_effs) {
          sum_e += e;
          min_e = std::min(min_e, e);
        }
        const double mean_e = sum_e / static_cast<double>(cell_effs.size());
        double var_e = 0.0;
        for (double e : cell_effs) {
          var_e += (e - mean_e) * (e - mean_e);
        }
        var_e /= static_cast<double>(cell_effs.size());
        s.uniformity_2d_min_cell_eff = min_e;
        s.uniformity_2d_cv = (mean_e > 1e-6) ? (std::sqrt(var_e) / mean_e) : 0.0;
      }

      // Dead & hot strips on DUT
      const double ev_denom = static_cast<double>(std::max<std::uint64_t>(1U, ctx.total_events));
      for (std::uint32_t st = 0U; st < da.n_strips_x; ++st) {
        if (da.expected_strip_x[st] >= 20U && da.hit_strip_x[st] == 0U) ++s.dead_strips_x;
        if (ctx.total_events >= ctx.profile->min_events_qc &&
            static_cast<double>(da.total_strip_x[st]) / ev_denom >
                ctx.profile->max_top_strip_occupancy) {
          ++s.hot_strips_x;
        }
      }
      for (std::uint32_t st = 0U; st < da.n_strips_y; ++st) {
        if (da.expected_strip_y[st] >= 20U && da.hit_strip_y[st] == 0U) ++s.dead_strips_y;
        if (ctx.total_events >= ctx.profile->min_events_qc &&
            static_cast<double>(da.total_strip_y[st]) / ev_denom >
                ctx.profile->max_top_strip_occupancy) {
          ++s.hot_strips_y;
        }
      }

      // Emit DUT QC findings
      {
        QcCheckFinding f{};
        f.component_id = std::string(Id());
        f.check_id = "dut_L" + std::to_string(s.layer) + "_eff_2d";
        f.observed_value = s.eff_2d;
        f.threshold_expr = ">= " + std::to_string(ctx.profile->dut_min_eff_2d);
        if (s.fiducial_tracks < ctx.profile->min_tags_efficiency) {
          f.severity = QcSeverity::kInconclusiveLowStats;
          f.message = "Insufficient fiducial reference tracks to evaluate DUT 2D efficiency";
        } else if (s.eff_2d >= ctx.profile->dut_min_eff_2d) {
          f.severity = QcSeverity::kPass;
          f.message = "DUT 2D efficiency meets specification";
        } else if (s.eff_2d >= ctx.profile->dut_degraded_eff_2d) {
          f.severity = QcSeverity::kWarn;
          f.message = "DUT 2D efficiency below nominal target (low gain or partial HV)";
        } else {
          f.severity = QcSeverity::kFail;
          f.message = "DUT 2D efficiency critically low (HV off, disconnected, or misaligned)";
        }
        report.findings.push_back(std::move(f));
      }
      if (da.matched_2d >= ctx.profile->min_tags_efficiency) {
        const double max_bias =
            std::max(std::fabs(s.res_mean_x_mm), std::fabs(s.res_mean_y_mm));
        QcCheckFinding f{};
        f.component_id = std::string(Id());
        f.check_id = "dut_L" + std::to_string(s.layer) + "_align_res_mean";
        f.observed_value = max_bias;
        f.threshold_expr = "<= " + std::to_string(ctx.profile->dut_max_abs_res_mean_mm) + " mm";
        f.severity = (max_bias <= ctx.profile->dut_max_abs_res_mean_mm) ? QcSeverity::kPass
                                                                        : QcSeverity::kWarn;
        f.message = (f.severity == QcSeverity::kPass)
                        ? "DUT extrapolated residual bias within alignment tolerance"
                        : "DUT extrapolated residual offset detected (DUT pose alignment recommended)";
        report.findings.push_back(std::move(f));
      }

      report.dut_calibrations.push_back(std::move(s));
    }
  }

 private:
  static constexpr int kGridN = 8;
  struct DutAccum {
    std::int8_t layer{-1};
    std::string variant_id{};
    double z_mm{0.0};
    std::uint32_t n_strips_x{256U};
    std::uint32_t n_strips_y{256U};
    muon::conditions::Box2dMm illum_box{};
    std::uint64_t fiducial_tracks{0U};
    std::uint64_t matched_2d{0U};
    std::uint64_t sideband_2d{0U};
    std::uint64_t matched_x{0U};
    std::uint64_t sideband_x{0U};
    std::uint64_t matched_y{0U};
    std::uint64_t sideband_y{0U};
    double sum_width_x{0.0};
    double sum_width_y{0.0};
    double sum_var_tele_x{0.0};
    double sum_var_tele_y{0.0};
    std::uint64_t n_var_tele{0U};
    PullRingBuffer res_x{};
    PullRingBuffer res_y{};
    std::vector<double> charges_x{};
    std::vector<double> charges_y{};
    std::array<std::uint64_t, kGridN * kGridN> grid_expected{};
    std::array<std::uint64_t, kGridN * kGridN> grid_matched{};
    std::vector<std::uint64_t> expected_strip_x{};
    std::vector<std::uint64_t> hit_strip_x{};
    std::vector<std::uint64_t> total_strip_x{};
    std::vector<std::uint64_t> expected_strip_y{};
    std::vector<std::uint64_t> hit_strip_y{};
    std::vector<std::uint64_t> total_strip_y{};
  };

  SlotId tracks_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t n_tracker_layers_{3U};
  double dut_match_radius_override_mm_{0.0};
  std::vector<DutAccum> duts_{};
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
    reg.Register("dut_calibration_qc", [] { return std::make_unique<DutCalibrationQc>(); });
  });
}

}  // namespace muon::qc
