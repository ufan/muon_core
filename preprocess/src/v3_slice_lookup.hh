#pragma once

#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess::detail {

inline constexpr double kDefaultAdas2048FcCoeff = 2.048 * 0.15492e-3;
inline constexpr float kDefaultFcPerAdc = static_cast<float>(15.0 * kDefaultAdas2048FcCoeff);

[[nodiscard]] inline const muon::conditions::v3::ConditionsSlice* ResolveSlicePtr(
    const muon::edm::BatchFrame& frame,
    const muon::pipeline::StageExecContext& ctx) noexcept {
  if (const auto& opaque = frame.conditions_slice_opaque()) {
    return static_cast<const muon::conditions::v3::ConditionsSlice*>(opaque.get());
  }
  if (ctx.slice != nullptr) {
    return ctx.slice;
  }
  if (ctx.conditions != nullptr && ctx.conditions->initial_slice) {
    return ctx.conditions->initial_slice.get();
  }
  return nullptr;
}

struct MappedChannelEntry {
  bool connected{false};
  std::int32_t chamber_id{-1};
  char axis{'X'};
  std::int32_t strip{-1};
  std::uint8_t adm{0U};
  std::uint8_t chip{0U};
  std::uint8_t ch{0U};
  std::uint8_t mux_idx{0U};
  float fc_per_adc{kDefaultFcPerAdc};
};

class DenseChannelMapCache {
 public:
  static constexpr std::size_t kDenseAdms = 8U;
  static constexpr std::size_t kDenseChips = 8U;
  static constexpr std::size_t kDenseChannels = 128U;
  static constexpr std::size_t kDenseTotal = kDenseAdms * kDenseChips * kDenseChannels;

  void BuildFrom(const muon::conditions::v3::PlanarChannelMap& cmap) {
    dense_valid_.fill(0U);
    dense_primary_.fill(MappedChannelEntry{});
    overflow_primary_.clear();
    mux_candidates_.clear();
    has_mux_mappings_ = false;
    adm_fc_per_lsb_ = cmap.adc_fc_per_lsb;

    auto make_mapped = [&](const muon::conditions::v3::PlanarChannelMapEntry& e) {
      MappedChannelEntry m{};
      m.connected = e.connected;
      m.chamber_id = static_cast<std::int32_t>(e.chamber);
      m.axis = (!e.view.empty())
                   ? static_cast<char>(std::toupper(static_cast<unsigned char>(e.view[0])))
                   : 'X';
      m.strip = e.channel_idx;
      m.adm = e.adm;
      m.chip = e.chip;
      m.ch = e.ch;
      m.mux_idx = e.mux_idx;
      if (e.adm < adm_fc_per_lsb_.size() && adm_fc_per_lsb_[e.adm] > 0.0) {
        m.fc_per_adc = static_cast<float>(adm_fc_per_lsb_[e.adm]);
      } else {
        m.fc_per_adc = kDefaultFcPerAdc;
      }
      return m;
    };

    for (const auto& e : cmap.entries) {
      const MappedChannelEntry m = make_mapped(e);
      const std::uint32_t eid = muon::edm::MakeFx3ElecId(e.adm, e.chip, e.ch);

      if (e.mux_idx > 0U) {
        has_mux_mappings_ = true;
      }
      auto& cvec = mux_candidates_[eid];
      cvec.push_back(m);
      if (cvec.size() > 1U) {
        has_mux_mappings_ = true;
      }

      if (e.adm < kDenseAdms && e.chip < kDenseChips && e.ch < kDenseChannels) {
        const std::size_t idx =
            (static_cast<std::size_t>(e.adm) * kDenseChips + static_cast<std::size_t>(e.chip)) *
                kDenseChannels +
            static_cast<std::size_t>(e.ch);
        if (dense_valid_[idx] == 0U || e.mux_idx == 0U) {
          dense_primary_[idx] = m;
          dense_valid_[idx] = 1U;
        }
      } else {
        auto it = overflow_primary_.find(eid);
        if (it == overflow_primary_.end() || e.mux_idx == 0U) {
          overflow_primary_[eid] = m;
        }
      }
    }
  }

  [[nodiscard]] const MappedChannelEntry* LookupByElecId(std::uint32_t eid) const noexcept {
    const auto f = muon::edm::UnpackElecId32(eid);
    if (f.board < kDenseAdms && f.group < kDenseChips && f.channel < kDenseChannels) {
      const std::size_t idx =
          (static_cast<std::size_t>(f.board) * kDenseChips + static_cast<std::size_t>(f.group)) *
              kDenseChannels +
          static_cast<std::size_t>(f.channel);
      return (dense_valid_[idx] != 0U) ? &dense_primary_[idx] : nullptr;
    }
    const auto it = overflow_primary_.find(eid);
    return (it != overflow_primary_.end()) ? &it->second : nullptr;
  }

  [[nodiscard]] const std::vector<MappedChannelEntry>* MuxCandidates(
      std::uint32_t eid) const noexcept {
    const auto it = mux_candidates_.find(eid);
    return (it != mux_candidates_.end()) ? &it->second : nullptr;
  }

  [[nodiscard]] bool has_mux_mappings() const noexcept { return has_mux_mappings_; }

  [[nodiscard]] float NominalFcPerAdcForAdm(std::uint8_t adm, float fallback) const noexcept {
    if (adm < adm_fc_per_lsb_.size() && adm_fc_per_lsb_[adm] > 0.0) {
      return static_cast<float>(adm_fc_per_lsb_[adm]);
    }
    for (double v : adm_fc_per_lsb_) {
      if (v > 0.0) {
        return static_cast<float>(v);
      }
    }
    return fallback;
  }

 private:
  std::array<MappedChannelEntry, kDenseTotal> dense_primary_{};
  std::array<std::uint8_t, kDenseTotal> dense_valid_{};
  std::unordered_map<std::uint32_t, MappedChannelEntry> overflow_primary_{};
  std::unordered_map<std::uint32_t, std::vector<MappedChannelEntry>> mux_candidates_{};
  std::vector<double> adm_fc_per_lsb_{};
  bool has_mux_mappings_{false};
};

class EpochChannelMapHolder {
 public:
  [[nodiscard]] std::shared_ptr<const DenseChannelMapCache> Get(
      const std::shared_ptr<const muon::conditions::v3::PlanarChannelMap>& cmap) const {
    if (!cmap) {
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (last_raw_ == cmap.get() && last_owner_.lock() == cmap && cached_) {
      return cached_;
    }
    auto built = std::make_shared<DenseChannelMapCache>();
    built->BuildFrom(*cmap);
    last_raw_ = cmap.get();
    last_owner_ = cmap;
    cached_ = built;
    return built;
  }

 private:
  mutable std::mutex mu_{};
  mutable const muon::conditions::v3::PlanarChannelMap* last_raw_{nullptr};
  mutable std::weak_ptr<const muon::conditions::v3::PlanarChannelMap> last_owner_{};
  mutable std::shared_ptr<const DenseChannelMapCache> cached_{};
};

[[nodiscard]] inline double StripToLocalPosMm(
    const muon::conditions::v3::PlanarEffectiveGeometry* eff_geom,
    std::int32_t chamber_id,
    char axis,
    std::int32_t strip) noexcept {
  if (eff_geom == nullptr) {
    return static_cast<double>(strip);
  }
  const auto* ch = eff_geom->FindChamber(chamber_id);
  if (ch == nullptr) {
    return static_cast<double>(strip);
  }
  const char up_axis = static_cast<char>(std::toupper(static_cast<unsigned char>(axis)));
  const char view_buf[2]{up_axis, '\0'};
  const auto* vw = ch->FindView(std::string_view(view_buf, 1U));
  if (vw == nullptr) {
    return static_cast<double>(strip);
  }
  const double u = vw->StripToLocalCoordMm(static_cast<double>(strip));
  const double base_angle = vw->angle_rad - ch->dphi_z_rad;
  if (up_axis == 'X') {
    return u * std::cos(base_angle);
  }
  if (up_axis == 'Y') {
    return u * std::sin(base_angle);
  }
  return u;
}

}  // namespace muon::preprocess::detail
