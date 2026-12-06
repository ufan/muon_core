#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::plugin::demo_voxel {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

// External plugin stage (libmuon_demo_voxel_plugin.so): accumulates muon ray intersections
// in a 3D voxel grid via ray marching from FusedEvent or Track inputs.
class DemoVoxelFusionStage final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "DemoVoxelFusionStage",
        NodeKind::kRunReducer,
        StageConcurrency::kSerial,
        "Dynamic-plugin 3D voxel path-length & track density accumulator over FusedEvent or Track",
        {
            {"events_fused", "events.fused", "", true, false},
            {"voxels", "voxels.grid", VoxelCell::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    const std::string tag = ResolveEffectivePortTag(cfg, desc, "events_fused");
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "events_fused", schema, true, error_out);
    if (in_slot_ == kInvalidSlotId) {
      return false;
    }
    const auto* spec = schema.Spec(in_slot_);
    if (spec != nullptr && spec->type_name == FusedEvent::kTypeName) {
      input_is_fused_ = true;
    } else if (spec != nullptr && spec->type_name == Track::kTypeName) {
      input_is_fused_ = false;
    } else {
      error_out = "DemoVoxelFusionStage unsupported input type '" +
                  (spec != nullptr ? spec->type_name : std::string("unknown")) +
                  "' on '" + tag + "' (expected FusedEvent or Track)";
      return false;
    }
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "voxels", schema, true, error_out);
    voxel_size_mm_ = cfg.params.GetDouble("voxel_size_mm", 50.0);
    if (voxel_size_mm_ <= 0.0) {
      voxel_size_mm_ = 50.0;
    }
    z_min_mm_ = cfg.params.GetDouble("z_min_mm", -300.0);
    z_max_mm_ = cfg.params.GetDouble("z_max_mm", 300.0);
    step_mm_ = cfg.params.GetDouble("step_mm", 25.0);
    if (step_mm_ <= 0.0) {
      step_mm_ = 25.0;
    }
    grid_.clear();
    return out_slot_ != kInvalidSlotId;
  }

  bool Accumulate(const BatchFrame& frame,
                  StageExecContext& /*ctx*/,
                  std::string& /*error_out*/) override {
    if (!frame.SlotWritten(in_slot_)) {
      return true;
    }
    if (input_is_fused_) {
      const auto& fused = frame.ConstColumn<FusedEvent>(in_slot_);
      for (const auto& fe : fused.rows()) {
        const double dz = (std::abs(fe.dir_z) > 1e-6) ? fe.dir_z : 1.0;
        TraceRay(fe.world_x0_mm, fe.world_y0_mm, fe.world_z0_mm,
                 fe.dir_x / dz, fe.dir_y / dz);
      }
    } else {
      const auto& trs = frame.ConstColumn<Track>(in_slot_);
      for (const auto& tr : trs.rows()) {
        TraceRay(tr.x0_mm, tr.y0_mm, tr.ref_z_mm, tr.kx, tr.ky);
      }
    }
    return true;
  }

  bool FinalizeRun(FrameLease& out_lease,
                   StageExecContext& ctx,
                   std::string& error_out) override {
    if (ctx.event_depot == nullptr) {
      error_out = "DemoVoxelFusionStage requires event_depot";
      return false;
    }
    out_lease = ctx.event_depot->AcquireBlocking();
    if (!out_lease.valid()) {
      error_out = "DemoVoxelFusionStage failed to acquire FrameLease";
      return false;
    }
    auto& out_col = out_lease->MutableColumn<VoxelCell>(out_slot_);
    out_col.clear_keep_capacity();
    out_col.reserve(grid_.size());
    for (const auto& kv : grid_) {
      VoxelCell cell;
      cell.vx = std::get<0>(kv.first);
      cell.vy = std::get<1>(kv.first);
      cell.vz = std::get<2>(kv.first);
      cell.track_count = kv.second.count;
      cell.total_path_mm = kv.second.path_mm;
      cell.density_score =
          (kv.second.path_mm > 0.0) ? (static_cast<double>(kv.second.count) / kv.second.path_mm)
                                    : 0.0;
      out_col.push_back(cell);
    }
    return true;
  }

 private:
  struct VoxelAccum {
    std::uint32_t count{0};
    double path_mm{0.0};
  };

  void TraceRay(double x0, double y0, double z0, double kx, double ky) {
    const double seg_len = std::sqrt(kx * kx + ky * ky + 1.0) * step_mm_;
    for (double z = z_min_mm_; z <= z_max_mm_; z += step_mm_) {
      const double x = x0 + kx * (z - z0);
      const double y = y0 + ky * (z - z0);
      const auto vx = static_cast<std::int32_t>(std::floor(x / voxel_size_mm_));
      const auto vy = static_cast<std::int32_t>(std::floor(y / voxel_size_mm_));
      const auto vz = static_cast<std::int32_t>(std::floor(z / voxel_size_mm_));
      auto& cell = grid_[{vx, vy, vz}];
      ++cell.count;
      cell.path_mm += seg_len;
    }
  }

  using VoxelKey = std::tuple<std::int32_t, std::int32_t, std::int32_t>;
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  bool input_is_fused_{true};
  double voxel_size_mm_{50.0};
  double z_min_mm_{-300.0};
  double z_max_mm_{300.0};
  double step_mm_{25.0};
  std::map<VoxelKey, VoxelAccum> grid_{};
};

void RegisterPlugin(StageRegistry& registry) {
  registry.RegisterType<DemoVoxelFusionStage>();
}

}  // namespace
}  // namespace muon::plugin::demo_voxel

MUON_DEFINE_PLUGIN_REGISTRAR(muon::plugin::demo_voxel::RegisterPlugin)
