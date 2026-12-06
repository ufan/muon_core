#include "muon/preprocess/preprocess_stages.hh"

#include <tbb/enumerable_thread_specific.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <muon/wire/fx3/codec.hh>
#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>
#include <muon/wire/fx3/stream_demuxer.hh>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "muon/conditions/tabular_csv.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

// 1. Fx3PacketFramer: serial per stream -> demuxes raw byte slices via Muon::WireFx3.
class Fx3PacketFramer final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "Fx3PacketFramer",
        NodeKind::kParallelTransform,
        StageConcurrency::kSerial,
        "Extracts complete FX3 USB frames from raw byte chunks using Muon::WireFx3::Fx3StreamDemuxer",
        {
            {"raw_bytes", "raw.bytes", RawBytesSlice::kTypeName, true, false},
            {"frames", "fx3.frames", Fx3FrameRef::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    raw_slot_ = ResolveConfiguredSlot(cfg, desc, "raw_bytes", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "frames", schema, true, error_out);
    demuxer_.Reset();
    unwrapper_.Reset();
    return raw_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& raw_col = frame.ConstColumn<RawBytesSlice>(raw_slot_);
    auto& out_col = frame.MutableColumn<Fx3FrameRef>(out_slot_);
    out_col.clear_keep_capacity();

    struct Sink final : muon::wire::fx3::IDemuxSink {
      FlatTable<Fx3FrameRef>& dst;
      muon::wire::fx3::WrappingTickUnwrapper32& unwrapper;
      std::uint64_t base_offset{0};
      std::uint64_t host_mono_ns{0};
      std::uint32_t source_idx{0};

      Sink(FlatTable<Fx3FrameRef>& d, muon::wire::fx3::WrappingTickUnwrapper32& u)
          : dst(d), unwrapper(u) {}

      void OnControlStatusBytes(muon::wire::fx3::ByteSpan bytes, std::uint64_t) override {
        base_offset += bytes.size;
      }

      void OnAcquisitionFrame(muon::wire::fx3::ByteSpan bytes,
                              const muon::wire::fx3::DemuxFrameMeta& meta,
                              std::uint64_t) override {
        const auto [off, len] = dst.append_bytes(bytes.data, bytes.size);
        Fx3FrameRef ref;
        ref.byte_offset = off;
        ref.byte_length = len;
        ref.stream_offset_bytes = base_offset;
        ref.host_mono_ns = host_mono_ns;
        ref.device_timestamp_ticks = meta.device_timestamp_ticks;
        ref.unwrapped_ticks = unwrapper.Unwrap(meta.device_timestamp_ticks);
        ref.frame_index = meta.frame_index;
        ref.crc_ok = meta.crc_ok;
        ref.index_gap = meta.index_gap;
        if (bytes.size >= 8U) {
          ref.trigger_mode = static_cast<std::uint8_t>(bytes.data[3]);
          ref.source_index = static_cast<std::uint8_t>(bytes.data[7]);
        } else {
          ref.source_index = static_cast<std::uint8_t>(source_idx);
        }
        base_offset += bytes.size;
        dst.push_back(ref);
      }
    } sink(out_col, unwrapper_);

    for (const auto& slice : raw_col.rows()) {
      const std::byte* ptr = raw_col.bytes_at(slice.byte_offset, slice.byte_length);
      if (ptr == nullptr || slice.byte_length == 0U) {
        continue;
      }
      if (slice.flags != 0U) {
        demuxer_.ResetStreamBoundary();
      }
      sink.base_offset = slice.stream_offset_bytes;
      sink.host_mono_ns = slice.host_mono_ns;
      sink.source_idx = slice.source_index;
      demuxer_.IngestChunk(muon::wire::fx3::ByteSpan{ptr, slice.byte_length},
                           slice.host_mono_ns, sink);
    }
    return true;
  }

 private:
  SlotId raw_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  muon::wire::fx3::Fx3StreamDemuxer demuxer_{};
  muon::wire::fx3::WrappingTickUnwrapper32 unwrapper_{};
};

// 2. Adas1128Decoder: stateless parallel USB frame decoder using Muon::WireFx3::DecodeUsbFrame.
class Adas1128Decoder final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "Adas1128Decoder",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Stateless parallel decoder producing RawDigi and ChipDiag tables via Muon::WireFx3",
        {
            {"frames", "fx3.frames", Fx3FrameRef::kTypeName, true, false},
            {"digis", "digis.raw", RawDigi::kTypeName, true, true},
            {"diags", "chips.diag", ChipDiag::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    frames_slot_ = ResolveConfiguredSlot(cfg, desc, "frames", schema, true, error_out);
    digis_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
    diags_slot_ = ResolveConfiguredSlot(cfg, desc, "diags", schema, false, error_out);
    drop_crc_errors_ = cfg.params.GetBool("drop_crc_errors", true);
    return frames_slot_ != kInvalidSlotId && digis_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& ctx, std::string& /*error_out*/) override {
    const auto& in_frames = frame.ConstColumn<Fx3FrameRef>(frames_slot_);
    auto& digis = frame.MutableColumn<RawDigi>(digis_slot_);
    digis.clear_keep_capacity();
    FlatTable<ChipDiag>* diags =
        (diags_slot_ != kInvalidSlotId) ? &frame.MutableColumn<ChipDiag>(diags_slot_) : nullptr;
    if (diags != nullptr) {
      diags->clear_keep_capacity();
    }

    auto& decoded = tls_decoded_.local();
    for (const auto& fref : in_frames.rows()) {
      const std::byte* ptr = in_frames.bytes_at(fref.byte_offset, fref.byte_length);
      if (ptr == nullptr || fref.byte_length == 0U) {
        continue;
      }
      (void)muon::wire::fx3::DecodeUsbFrame(
          muon::wire::fx3::ByteSpan{ptr, fref.byte_length}, decoded);

      if (drop_crc_errors_ && !decoded.crc_ok) {
        continue;
      }

      for (const auto& chip : decoded.chips) {
        if (diags != nullptr) {
          ChipDiag cd;
          cd.event_key = decoded.event_key;
          cd.unwrapped_ticks = fref.unwrapped_ticks;
          cd.trigger_id = decoded.trigger_id;
          cd.cr0_raw = chip.cr0_raw;
          cd.cr1_raw = chip.cr1_raw;
          cd.error_flags = chip.chip_error_flags;
          cd.frame_index = decoded.frame_index;
          cd.temp_raw = chip.temp_raw;
          cd.vt_raw = chip.vt_raw;
          cd.hit_count = static_cast<std::uint16_t>(chip.hits.size());
          cd.adm = decoded.source_index;
          cd.chip = chip.chip_id;
          cd.ram_id = chip.acquisition_ram_id;
          cd.sr_raw = chip.sr_raw;
          cd.trigger_mode = decoded.trigger_mode;
          cd.has_temp = chip.has_temp;
          cd.has_vt = chip.has_vt;
          cd.has_cr0 = chip.has_cr0;
          cd.has_cr1 = chip.has_cr1;
          cd.crc_ok = decoded.crc_ok;
          diags->push_back(cd);
        }

        if (chip.chip_error_flags != muon::wire::fx3::kParseErrNone) {
          continue;
        }
        for (const auto& hit : chip.hits) {
          if (hit.channel_id < muon::wire::fx3::kMinChannelId ||
              hit.channel_id > muon::wire::fx3::kMaxChannelId) {
            continue;
          }
          RawDigi d;
          d.event_key = decoded.event_key;
          d.unwrapped_ticks = fref.unwrapped_ticks;
          d.trigger_id = decoded.trigger_id;
          d.adc_raw = hit.adc_raw;
          d.adc_signed = hit.adc_signed;
          d.frame_index = decoded.frame_index;
          d.adm = decoded.source_index;
          d.chip = chip.chip_id;
          d.ch = static_cast<std::uint8_t>(hit.channel_id - 1U);
          d.ram_id = chip.acquisition_ram_id;
          d.trigger_mode = decoded.trigger_mode;
          d.underflow_wrapped = hit.underflow_wrapped;
          d.crc_ok = decoded.crc_ok;
          digis.push_back(d);

          if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
            ctx.metrics->ObservePhysics("raw_adc_signed", static_cast<double>(d.adc_signed), 0.0,
                                        32768.0, 64U);
          }
        }
      }
    }
    return true;
  }

 private:
  SlotId frames_slot_{kInvalidSlotId};
  SlotId digis_slot_{kInvalidSlotId};
  SlotId diags_slot_{kInvalidSlotId};
  bool drop_crc_errors_{true};
  tbb::enumerable_thread_specific<muon::wire::fx3::DecodedUsbFrame> tls_decoded_{};
};

// 3. PedestalSubtractor: subtracts baseline pedestals according to polarity.
class PedestalSubtractor final : public IStage {
 public:
  struct PedEntry {
    float mean{16384.0f};
    float sigma{32.0f};
    bool valid{false};
  };

  StageDescriptor Describe() const override {
    return {
        "PedestalSubtractor",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Subtracts channel pedestal means and computes initial S/N ratio",
        {
            {"digis_in", "digis.raw", RawDigi::kTypeName, true, false},
            {"digis_out", "digis.ped", CalibDigi::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
    if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
      return false;
    }

    polarity_ = conds.signal_polarity;
    const std::string pol_override = cfg.params.GetString("signal_polarity");
    if (pol_override == "negative") polarity_ = SignalPolarity::kNegative;
    if (pol_override == "positive") polarity_ = SignalPolarity::kPositive;
    if (pol_override == "abs") polarity_ = SignalPolarity::kAbs;

    default_mean_ = static_cast<float>(cfg.params.GetDouble("default_pedestal", 16384.0));
    default_sigma_ = static_cast<float>(cfg.params.GetDouble("default_sigma", 32.0));

    table_.assign(8U * 8U * 128U, PedEntry{default_mean_, default_sigma_, false});

    std::string ped_path = cfg.params.GetString("pedestal_csv", conds.pedestal_csv_path);
    if (!ped_path.empty()) {
      std::ifstream ifs(ped_path);
      if (ifs.is_open()) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        muon::conditions::TabularCsvDocument doc;
        std::string perr;
        if (muon::conditions::ParseTabularCsv(oss.str(), {}, doc, perr, true) &&
            doc.headers.size() >= 7U) {
          for (const auto& row : doc.rows) {
            std::int64_t adm = 0, chip = 0, ch = 0;
            double mean = 16384.0, sigma = 32.0;
            if (row.size() >= 7U &&
                muon::conditions::ParseInt64Classic(row[0], adm) &&
                muon::conditions::ParseInt64Classic(row[1], chip) &&
                muon::conditions::ParseInt64Classic(row[2], ch) &&
                muon::conditions::ParseDoubleClassic(row[5], mean) &&
                muon::conditions::ParseDoubleClassic(row[6], sigma)) {
              if (adm >= 0 && adm < 8 && chip >= 0 && chip < 8 && ch >= 0 && ch < 128) {
                const std::size_t idx =
                    (static_cast<std::size_t>(adm) * 8U + static_cast<std::size_t>(chip)) * 128U +
                    static_cast<std::size_t>(ch);
                table_[idx] = PedEntry{static_cast<float>(mean),
                                       static_cast<float>(sigma > 1.0 ? sigma : 1.0), true};
              }
            }
          }
        }
      }
    }
    return true;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& raw = frame.ConstColumn<RawDigi>(in_slot_);
    auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(raw.size());

    for (const auto& r : raw.rows()) {
      PedEntry ped{default_mean_, default_sigma_, false};
      if (r.adm < 8U && r.chip < 8U && r.ch < 128U) {
        ped = table_[(static_cast<std::size_t>(r.adm) * 8U + r.chip) * 128U + r.ch];
      }
      const float adc_f = static_cast<float>(r.adc_signed);
      float sig = 0.0f;
      if (polarity_ == SignalPolarity::kNegative) {
        sig = ped.mean - adc_f;
      } else if (polarity_ == SignalPolarity::kPositive) {
        sig = adc_f - ped.mean;
      } else {
        sig = std::fabs(adc_f - ped.mean);
      }

      CalibDigi c;
      c.event_key = r.event_key;
      c.unwrapped_ticks = r.unwrapped_ticks;
      c.trigger_id = r.trigger_id;
      c.elec_id32 = MakeElecId32(r.adm, r.chip, r.ch);
      c.adc_signed = r.adc_signed;
      c.pedestal_mean = ped.mean;
      c.pedestal_sigma = (ped.sigma > 0.5f) ? ped.sigma : 1.0f;
      c.signal_adc = sig;
      c.gain_scale = 1.0f;
      c.charge_fc = sig;
      c.sn_ratio = sig / c.pedestal_sigma;
      c.adm = r.adm;
      c.chip = r.chip;
      c.ch = r.ch;
      c.flags = ped.valid ? kCalibFlagNone : kCalibFlagPedFallback;
      out.push_back(c);
    }
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  SignalPolarity polarity_{SignalPolarity::kNegative};
  float default_mean_{16384.0f};
  float default_sigma_{32.0f};
  std::vector<PedEntry> table_{};
};

// 4. CommonModeFilter: per-chip robust trimmed median common-mode subtraction.
class CommonModeFilter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "CommonModeFilter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Per-(event, adm, chip) outlier-trimmed common-mode noise subtraction",
        {
            {"digis_in", "digis.ped", CalibDigi::kTypeName, true, false},
            {"digis_out", "digis.cm", CalibDigi::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
    min_channels_ = static_cast<std::size_t>(std::max<std::int64_t>(
        2, cfg.params.GetInt("min_channels", 32)));
    outlier_sigma_ = cfg.params.GetDouble("outlier_sigma", 3.5);
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& ctx, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
    auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());

    struct ChipGroupKey {
      std::uint64_t event_key;
      std::uint8_t adm;
      std::uint8_t chip;
      bool operator<(const ChipGroupKey& o) const noexcept {
        if (event_key != o.event_key) return event_key < o.event_key;
        if (adm != o.adm) return adm < o.adm;
        return chip < o.chip;
      }
    };

    std::map<ChipGroupKey, std::vector<float>> group_vals;
    for (const auto& d : in.rows()) {
      const double outlier_thresh = outlier_sigma_ * static_cast<double>(d.pedestal_sigma);
      if (std::fabs(static_cast<double>(d.signal_adc)) <= outlier_thresh ||
          in.size() >= min_channels_) {
        group_vals[{d.event_key, d.adm, d.chip}].push_back(d.signal_adc);
      }
    }

    std::map<ChipGroupKey, float> cm_offsets;
    for (auto& kv : group_vals) {
      auto& v = kv.second;
      if (v.size() < min_channels_) {
        cm_offsets[kv.first] = 0.0f;
        continue;
      }
      std::sort(v.begin(), v.end());
      // Trimmed median on central 50% of values to suppress cosmic hit pull.
      const std::size_t lo = v.size() / 4U;
      const std::size_t hi = v.size() - lo;
      const std::size_t mid = lo + (hi - lo) / 2U;
      cm_offsets[kv.first] = v[mid];
    }

    for (auto d : in.rows()) {
      const auto it = cm_offsets.find({d.event_key, d.adm, d.chip});
      const float cm = (it != cm_offsets.end()) ? it->second : 0.0f;
      if (cm != 0.0f) {
        d.common_mode_offset = cm;
        d.signal_adc -= cm;
        d.sn_ratio = d.signal_adc / ((d.pedestal_sigma > 0.5f) ? d.pedestal_sigma : 1.0f);
        d.flags |= kCalibFlagCmSubtracted;
      }
      out.push_back(d);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("cm_signal_adc", static_cast<double>(d.signal_adc), -512.0,
                                    4096.0, 64U);
      }
    }
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::size_t min_channels_{32U};
  double outlier_sigma_{3.5};
};

// 5. GasGainNormalizer: converts ADC signal -> fC charge & applies optional per-channel gain.
class GasGainNormalizer final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "GasGainNormalizer",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Converts ADC signals to fC charge and applies channel/plane gain calibration",
        {
            {"digis_in", "digis.cm", CalibDigi::kTypeName, true, false},
            {"digis_out", "digis.gain", CalibDigi::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
    if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
      return false;
    }

    cmap_ = conds.channel_map;
    geom_ = conds.geometry;
    default_fc_per_adc_ =
        static_cast<float>(cfg.params.GetDouble("default_fc_per_adc", 15.0 * muon::conditions::kAdas2048FcCoeff));
    gains_.assign(8U * 8U * 128U, static_cast<float>(cfg.params.GetDouble("default_gain", 1.0)));

    const std::string gain_csv = cfg.params.GetString("gain_csv", conds.gain_csv_path);
    if (!gain_csv.empty()) {
      std::ifstream ifs(gain_csv);
      if (ifs.is_open()) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        muon::conditions::TabularCsvDocument doc;
        std::string perr;
        if (muon::conditions::ParseTabularCsv(oss.str(), {}, doc, perr, true)) {
          for (const auto& row : doc.rows) {
            std::int64_t adm = 0, chip = 0, ch = 0;
            double g = 1.0;
            if (row.size() >= 4U &&
                muon::conditions::ParseInt64Classic(row[0], adm) &&
                muon::conditions::ParseInt64Classic(row[1], chip) &&
                muon::conditions::ParseInt64Classic(row[2], ch) &&
                muon::conditions::ParseDoubleClassic(row[3], g)) {
              if (adm >= 0 && adm < 8 && chip >= 0 && chip < 8 && ch >= 0 && ch < 128 && g > 0.0) {
                gains_[(static_cast<std::size_t>(adm) * 8U + chip) * 128U + ch] =
                    static_cast<float>(g);
              }
            }
          }
        }
      }
    }
    return true;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
    auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());

    for (auto d : in.rows()) {
      float g = 1.0f;
      if (d.adm < 8U && d.chip < 8U && d.ch < 128U) {
        g = gains_[(static_cast<std::size_t>(d.adm) * 8U + d.chip) * 128U + d.ch];
      }
      float fc_scale = default_fc_per_adc_;
      if (cmap_ && geom_) {
        if (const auto* entry = cmap_->Lookup(d.adm, d.chip, d.ch);
            entry != nullptr && entry->connected) {
          if (const auto* pg = geom_->Plane(entry->layer, entry->axis)) {
            fc_scale = static_cast<float>(pg->fc_per_adc());
          }
        }
      }
      d.gain_scale = g;
      d.charge_fc = d.signal_adc * g * fc_scale;
      d.flags |= kCalibFlagGainApplied;
      out.push_back(d);
    }
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  float default_fc_per_adc_{0.00475914f};
  std::vector<float> gains_{};
};

// 6. ZeroSuppressor: dual-threshold seed/neighbor S/N filter preserving seq_no even if 0 hits pass.
class ZeroSuppressor final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "ZeroSuppressor",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Filters calibrated digis using seed/neighbor S/N and minimum signal thresholds",
        {
            {"digis_in", "digis.gain", CalibDigi::kTypeName, true, false},
            {"digis_out", "digis.zs", CalibDigi::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
    seed_sn_ = static_cast<float>(cfg.params.GetDouble("seed_sn", conds.seed_sn));
    neighbor_sn_ = static_cast<float>(cfg.params.GetDouble("neighbor_sn", conds.neighbor_sn));
    min_signal_adc_ = static_cast<float>(
        cfg.params.GetDouble("min_signal_adc", conds.min_signal_adc));
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& ctx, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
    auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());

    for (auto d : in.rows()) {
      if ((d.flags & kCalibFlagMasked) != 0U) {
        continue;
      }
      if (d.signal_adc < min_signal_adc_ || d.sn_ratio < neighbor_sn_) {
        continue;
      }
      if (d.sn_ratio >= seed_sn_) {
        d.flags |= kCalibFlagSeed;
      }
      out.push_back(d);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("digis_zs_sn", static_cast<double>(d.sn_ratio), 0.0, 100.0, 50U);
      }
    }
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  float seed_sn_{5.0f};
  float neighbor_sn_{3.0f};
  float min_signal_adc_{10.0f};
};

namespace {

std::unordered_set<int> ParseChipFilter(const std::string& csv) {
  std::unordered_set<int> out;
  if (csv.empty()) {
    return out;
  }
  std::stringstream ss(csv);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) {
      out.insert(std::atoi(item.c_str()));
    }
  }
  return out;
}

bool MapCalibDigisToStripHits(const FlatTable<CalibDigi>& in,
                              FlatTable<StripHit>& out,
                              const muon::conditions::ChannelMap& cmap,
                              const muon::conditions::DetectorGeometry* geom,
                              const std::unordered_set<int>& chip_filter,
                              bool mark_mux) {
  out.clear_keep_capacity();
  out.reserve(in.size());
  for (const auto& d : in.rows()) {
    if (!chip_filter.empty() && chip_filter.count(static_cast<int>(d.chip)) == 0U) {
      continue;
    }
    const auto* entry = cmap.Lookup(d.adm, d.chip, d.ch);
    if (entry == nullptr || !entry->connected || entry->layer < 0 || entry->strip < 0) {
      continue;
    }
    StripHit h;
    h.event_key = d.event_key;
    h.unwrapped_ticks = d.unwrapped_ticks;
    h.trigger_id = d.trigger_id;
    const std::uint32_t axis_code = (entry->axis == 'X' || entry->axis == 'x') ? 0U : 1U;
    h.det_id32 = MakeDetId32(static_cast<std::uint32_t>(entry->layer), axis_code,
                             static_cast<std::uint32_t>(entry->strip));
    h.elec_id32 = d.elec_id32;
    h.charge_fc = d.charge_fc;
    h.signal_adc = d.signal_adc;
    h.sn_ratio = d.sn_ratio;
    h.strip_pos_mm =
        geom != nullptr
            ? static_cast<float>(geom->StripToLocalMm(entry->layer, entry->axis,
                                                      static_cast<double>(entry->strip)))
            : static_cast<float>(entry->strip);
    h.strip = entry->strip;
    h.layer = entry->layer;
    h.axis = entry->axis;
    h.adm = d.adm;
    h.chip = d.chip;
    h.ch = d.ch;
    h.is_seed = (d.flags & kCalibFlagSeed) != 0U;
    h.is_mux_resolved = mark_mux;
    out.push_back(h);
  }
  return true;
}

}  // namespace

// 7. DirectChannelMapper: maps electronics channels to physical detector strips.
class DirectChannelMapper final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "DirectChannelMapper",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Maps CalibDigi (adm, chip, ch) -> StripHit using ChannelMap & DetectorGeometry",
        {
            {"digis", "digis.zs", CalibDigi::kTypeName, true, false},
            {"hits", "hits.strip", StripHit::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
    if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
      return false;
    }
    cmap_ = conds.channel_map;
    if (!cmap_) {
      error_out = "DirectChannelMapper requires ConditionsBundle::channel_map";
      return false;
    }
    geom_ = conds.geometry;
    chip_filter_ = ParseChipFilter(cfg.params.GetString("adm_chips"));
    return true;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
    auto& out = frame.MutableColumn<StripHit>(out_slot_);
    return MapCalibDigisToStripHits(in, out, *cmap_, geom_.get(), chip_filter_, false);
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::unordered_set<int> chip_filter_{};
};

// 8. MuxStripResolver: companion/mux branch mapper supporting optional neighbor ambiguity scoring.
class MuxStripResolver final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "MuxStripResolver",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Resolves multiplexed strip channels and geometric coordinates into StripHit",
        {
            {"digis", "digis.zs", CalibDigi::kTypeName, true, false},
            {"hits", "hits.mux", StripHit::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
    if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
      return false;
    }
    cmap_ = conds.channel_map;
    if (!cmap_) {
      error_out = "MuxStripResolver requires ConditionsBundle::channel_map";
      return false;
    }
    geom_ = conds.geometry;
    chip_filter_ = ParseChipFilter(cfg.params.GetString("adm_chips"));
    return true;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
    auto& out = frame.MutableColumn<StripHit>(out_slot_);
    return MapCalibDigisToStripHits(in, out, *cmap_, geom_.get(), chip_filter_, true);
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::unordered_set<int> chip_filter_{};
};

// 9. HitCombiner: deterministically merges parallel StripHit branch tables into canonical hits.
class HitCombiner final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "HitCombiner",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Combines multiple parallel StripHit branch tables into one deterministically sorted StripHit table",
        {
            {"hits_a", "hits.direct", StripHit::kTypeName, true, false},
            {"hits_b", "hits.mux", StripHit::kTypeName, false, false},
            {"hits", "hits.strip", StripHit::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    slot_a_ = ResolveConfiguredSlot(cfg, desc, "hits_a", schema, true, error_out);
    slot_b_ = ResolveConfiguredSlot(cfg, desc, "hits_b", schema, false, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
    return slot_a_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& a = frame.ConstColumn<StripHit>(slot_a_);
    auto& out = frame.MutableColumn<StripHit>(out_slot_);
    out.clear_keep_capacity();

    std::size_t total = a.size();
    const FlatTable<StripHit>* b = nullptr;
    if (slot_b_ != kInvalidSlotId && frame.SlotWritten(slot_b_)) {
      b = &frame.ConstColumn<StripHit>(slot_b_);
      total += b->size();
    }
    out.reserve(total);
    for (const auto& h : a.rows()) {
      out.push_back(h);
    }
    if (b != nullptr) {
      for (const auto& h : b->rows()) {
        out.push_back(h);
      }
    }

    std::sort(out.rows().begin(), out.rows().end(), [](const StripHit& x, const StripHit& y) {
      if (x.event_key != y.event_key) return x.event_key < y.event_key;
      if (x.layer != y.layer) return x.layer < y.layer;
      if (x.axis != y.axis) return x.axis < y.axis;
      return x.strip < y.strip;
    });
    return true;
  }

 private:
  SlotId slot_a_{kInvalidSlotId};
  SlotId slot_b_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
};

struct AutoPreprocessRegistrar {
  AutoPreprocessRegistrar() { RegisterPreprocessStages(); }
} g_auto_preprocess_registrar;

}  // namespace

void RegisterPreprocessStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    auto& reg = StageRegistry::Instance();
    reg.RegisterType<Fx3PacketFramer>();
    reg.RegisterType<Adas1128Decoder>();
    reg.RegisterType<PedestalSubtractor>();
    reg.RegisterType<CommonModeFilter>();
    reg.RegisterType<GasGainNormalizer>();
    reg.RegisterType<ZeroSuppressor>();
    reg.RegisterType<DirectChannelMapper>();
    reg.RegisterType<MuxStripResolver>();
    reg.RegisterType<HitCombiner>();
  });
}

}  // namespace muon::preprocess
