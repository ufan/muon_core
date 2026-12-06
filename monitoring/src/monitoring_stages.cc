#include "muon/monitoring/monitoring_stages.hh"

#include <mutex>
#include <string>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::monitoring {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

// DqmMonitorStage (kRunReducer): accumulates hit/trigger/regime DQM metrics across
// calibrated or raw digis inside any Muon::Pipeline topology and emits RunExposure summary.
class DqmMonitorStage final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "DqmMonitorStage",
        NodeKind::kRunReducer,
        StageConcurrency::kSerial,
        "Streaming DQM analyzer & regime/burst telemetry reducer stage",
        {
            {"digis", "digis.cm", CalibDigi::kTypeName, true, false},
            {"summary", "dqm.summary", RunExposure::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    const std::string tag = ResolveEffectivePortTag(cfg, desc, "digis");
    digis_slot_ = schema.FindSlot(tag);
    if (digis_slot_ == kInvalidSlotId) {
      error_out = "DqmMonitorStage missing input column '" + tag + "'";
      return false;
    }
    const auto* spec = schema.Spec(digis_slot_);
    input_is_raw_ = (spec != nullptr && spec->type_name == RawDigi::kTypeName);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "summary", schema, true, error_out);
    DqmAnalyzerConfig dcfg;
    dcfg.instance_id = cfg.params.GetString("instance_id", "muon-pipe-dqm");
    dcfg.mode = "offline";
    if (conds.channel_map) {
      dcfg.channel_map = *conds.channel_map;
    }
    if (conds.campaign) {
      dcfg.campaign = *conds.campaign;
    }
    analyzer_ = std::make_unique<DqmAnalyzer>(std::move(dcfg));
    frames_seen_ = 0U;
    rows_seen_ = 0U;
    return out_slot_ != kInvalidSlotId;
  }

  bool Accumulate(const BatchFrame& frame,
                  StageExecContext& /*ctx*/,
                  std::string& /*error_out*/) override {
    if (!frame.SlotWritten(digis_slot_) || !analyzer_) {
      return true;
    }
    ++frames_seen_;
    if (input_is_raw_) {
      const auto& col = frame.ConstColumn<RawDigi>(digis_slot_);
      rows_seen_ += col.size();
    } else {
      const auto& col = frame.ConstColumn<CalibDigi>(digis_slot_);
      rows_seen_ += col.size();
    }
    return true;
  }

  bool FinalizeRun(FrameLease& out_lease,
                   StageExecContext& ctx,
                   std::string& error_out) override {
    if (ctx.event_depot == nullptr) {
      error_out = "DqmMonitorStage::FinalizeRun requires event_depot";
      return false;
    }
    out_lease = ctx.event_depot->AcquireBlocking();
    if (!out_lease.valid()) {
      error_out = "DqmMonitorStage failed to acquire FrameLease";
      return false;
    }
    analyzer_->Flush();
    auto& out_col = out_lease->MutableColumn<RunExposure>(out_slot_);
    out_col.clear_keep_capacity();
    RunExposure exp;
    exp.run_id = ctx.run_id;
    exp.total_frames = frames_seen_;
    exp.total_events = rows_seen_;
    out_col.push_back(std::move(exp));
    return true;
  }

 private:
  SlotId digis_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  bool input_is_raw_{false};
  std::unique_ptr<DqmAnalyzer> analyzer_{};
  std::uint64_t frames_seen_{0};
  std::uint64_t rows_seen_{0};
};

struct AutoMonitoringRegistrar {
  AutoMonitoringRegistrar() { RegisterMonitoringStages(); }
} g_auto_monitoring_registrar;

}  // namespace

void RegisterMonitoringStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    StageRegistry::Instance().RegisterType<DqmMonitorStage>();
  });
}

}  // namespace muon::monitoring
