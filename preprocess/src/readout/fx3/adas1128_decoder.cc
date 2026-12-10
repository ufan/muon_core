#include "readout/fx3/adas1128_decoder.hh"

#include <muon/wire/fx3/common.hh>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor Adas1128Decoder::Describe() const {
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

bool Adas1128Decoder::Configure(const StageConfig& cfg,
                                const ConditionsBundle& /*conds*/,
                                const BatchSchema& schema,
                                std::string& error_out) {
  const auto desc = Describe();
  frames_slot_ = ResolveConfiguredSlot(cfg, desc, "frames", schema, true, error_out);
  digis_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
  diags_slot_ = ResolveConfiguredSlot(cfg, desc, "diags", schema, false, error_out);
  drop_crc_errors_ = cfg.params.GetBool("drop_crc_errors", true);
  const std::int64_t mode_param = cfg.params.GetInt("accept_trigger_mode", 0);
  accept_trigger_mode_ =
      (mode_param > 0 && mode_param <= 255) ? static_cast<std::uint8_t>(mode_param) : 0U;
  return frames_slot_ != kInvalidSlotId && digis_slot_ != kInvalidSlotId;
}

bool Adas1128Decoder::Process(BatchFrame& frame,
                              StageExecContext& ctx,
                              std::string& /*error_out*/) {
  const auto& in_frames = frame.ConstColumn<Fx3FrameRef>(frames_slot_);
  auto& digis = frame.MutableColumn<RawDigi>(digis_slot_);
  digis.clear_keep_capacity();
  FlatTable<ChipDiag>* diags =
      (diags_slot_ != kInvalidSlotId) ? &frame.MutableColumn<ChipDiag>(diags_slot_) : nullptr;
  if (diags != nullptr) {
    diags->clear_keep_capacity();
  }

  auto& decoded = tls_decoded_.local();
  std::uint64_t sync_mismatch_warnings = 0U;
  std::uint64_t crc_error_frames = 0U;
  std::uint64_t structural_error_frames = 0U;

  for (const auto& fref : in_frames.rows()) {
    const std::byte* ptr = in_frames.bytes_at(fref.byte_offset, fref.byte_length);
    if (ptr == nullptr || fref.byte_length == 0U) {
      continue;
    }
    if (accept_trigger_mode_ != 0U && fref.trigger_mode != 0U &&
        fref.trigger_mode != accept_trigger_mode_) {
      continue;
    }
    if (drop_crc_errors_ && !fref.crc_ok && diags == nullptr) {
      ++crc_error_frames;
      continue;
    }
    // Skip redundant second CRC-32 byte scan when Fx3StreamDemuxer already proved fref.crc_ok.
    (void)muon::wire::fx3::DecodeUsbFrame(
        muon::wire::fx3::ByteSpan{ptr, fref.byte_length}, decoded, /*verify_crc=*/!fref.crc_ok);

    const bool frame_crc_ok = fref.crc_ok && decoded.crc_ok;
    if (!frame_crc_ok) {
      ++crc_error_frames;
    }
    if (drop_crc_errors_ && !frame_crc_ok) {
      continue;
    }
    if (accept_trigger_mode_ != 0U && decoded.trigger_mode != accept_trigger_mode_) {
      continue;
    }

    // Hardware ground truth: trigger_id is authoritative for FX3-ADAS1128 event synchronization.
    // dcm_sync_id != adm_sync_id (kParseErrSyncMismatch) is recorded strictly as a diagnostic
    // warning counter and MUST NOT drop frames or reject hits.
    if ((decoded.validation_flags & muon::wire::fx3::kParseErrSyncMismatch) != 0U) {
      ++sync_mismatch_warnings;
    }
    constexpr std::uint32_t kFatalStructuralMask =
        muon::wire::fx3::kParseErrInvalidSize | muon::wire::fx3::kParseErrBadUsbHeader |
        muon::wire::fx3::kParseErrBadAdmHeader | muon::wire::fx3::kParseErrBadAdmTrailer |
        muon::wire::fx3::kParseErrBadUsbTrailer;
    if ((decoded.validation_flags & kFatalStructuralMask) != 0U) {
      ++structural_error_frames;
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
        cd.crc_ok = frame_crc_ok;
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
        d.elec_id = MakeFx3ElecId(d.adm, d.chip, d.ch);
        d.ram_id = chip.acquisition_ram_id;
        d.trigger_mode = decoded.trigger_mode;
        d.underflow_wrapped = hit.underflow_wrapped;
        d.crc_ok = frame_crc_ok;
        digis.push_back(d);
      }
    }
  }
  if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist &&
      !digis.empty()) {
    std::vector<float> hist_vals;
    hist_vals.reserve(digis.size());
    for (const auto& d : digis.rows()) {
      hist_vals.push_back(static_cast<float>(d.adc_signed));
    }
    ctx.metrics->ObservePhysicsBatch("raw_adc_signed", hist_vals.data(), hist_vals.size(), 0.0,
                                     32768.0, 64U);
  }
  if (ctx.metrics != nullptr) {
    if (sync_mismatch_warnings > 0U) {
      ctx.metrics->AddCustomGauge("sync_mismatch_warnings",
                                  static_cast<double>(sync_mismatch_warnings));
    }
    if (crc_error_frames > 0U) {
      ctx.metrics->AddCustomGauge("crc_error_frames", static_cast<double>(crc_error_frames));
    }
    if (structural_error_frames > 0U) {
      ctx.metrics->AddCustomGauge("structural_error_frames",
                                  static_cast<double>(structural_error_frames));
    }
  }
  return true;
}

void RegisterAdas1128DecoderStage() {
  StageRegistry::Instance().RegisterType<Adas1128Decoder>();
}

}  // namespace muon::preprocess
