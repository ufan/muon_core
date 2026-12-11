# Conditions Boundary, IOV Store & Reproducibility (`Muon::Conditions`)

Status: current (`core/conditions/`, implementing system architecture §6, `ADR-017`, `ADR-018`, `ADR-019`, and `ADR-021`).

## 1. Implemented `Muon::Conditions` Layer

`Muon::Conditions` (`core/conditions/`) owns typed schemas, legacy site-directory adapters, JSON Schema Draft 2020-12 validation, and causal interval-of-validity (IOV) resolution:

- **Channel Mapping (`ChannelMap`)**: Maps `(adm, chip, ch)` electronic IDs to detector `(layer, axis, strip)` with `IsPhysicalChannel` support for mixed 6-chip (`768 ch`) and 8-chip (`1,024 ch`) ADMs and dead-link-0 legacy `channel_mapping/` directory loading (`DirExists`).
- **Detector Geometry (`DetectorGeometry`)**: Supports mixed Micromegas variants (`0.4×384`, `0.8×512`, `1.0×384`, `1.6×256`), minimal TPC placeholders, `LayerRole` (`tracker` vs `dut` for Reference-Telescope + DUT calibration benches), and nested 3-zone spatial apertures (`readout_box_mm`, `fiducial_box_mm`, `calib_core_box_mm`).
- **SQLite WAL IOV Store (`SqliteConditionsStore` + `CachedIovResolver`)**: Persists immutable, content-SHA-256-verified payloads in `conditions.db` keyed by `(kind, valid_from_utc_ns, epoch_id)`:
  - `pedestal`, `threshold`, `detector_alignment`, `layer_tuning_profile`, `station_extrinsics`, `gas_gain_env`, `detector_attitude`, and `context_interval`.
- **Read-Only Algorithm Snapshots**: Stages receive immutable `ConditionsBundle` snapshots resolved before execution; algorithms never search the filesystem or mutate conditions.

## 2. Authoritative v3 Geometry & Mounting-Pose Precedence

Legacy parameter trees (`legacy/config/`, read-only) provide base mechanical surveys (`system.json`, `link_mapping.csv`, `channel_mapping/*.csv`), but legacy alignment/pose files are not trusted as ground truth:

1. **Internal Layer Alignment**: `DetectorGeometry::LoadFromLegacySiteDir` intentionally ignores legacy `alignmentbase.{csv,txt}` and `rotatebase.{csv,txt}` (which may contain stale or wrong-convention parameters). Every station starts from nominal mechanical survey geometry (`alignment_params = 0`, `rotation_3x3 = I`), and v3 `detector_alignment` IOVs (`muon_calib align` + 6-gate shadow canary) are the sole authoritative internal alignment.
2. **Physical Mounting Pose (`roll_deg, pitch_deg, yaw_deg`)**: `SiteFrameTransformer` and tilt-aware `AngularExposureQc` resolve physical station orientation in strict precedence order:
   1. `station_extrinsics` IOV in `conditions.db` (`muon_calib publish-pose --conditions-db <dir> --mount-rotation roll,pitch,yaw`, populated from IMU telemetry or survey);
   2. Explicit CLI `--mount-rotation roll,pitch,yaw` or TOML `[conditions] mount_rotation_deg = [roll, pitch, yaw]`;
   3. `DetectorGeometry` JSON `site_rotation_deg` / legacy `system.json` `geometry.rotation` (fallback only).

## 3. Provenance & Reproducibility Invariants

- Online acquisition records `conditions_snapshot_id`, `conditions_content_sha256`, `core_git_sha`, and dual-clock correlation (`utc_ns`, `mono_ns`, `boot_id`) in raw/track provenance.
- Offline reprocessing defaults to recorded conditions and may explicitly override with revised IOVs while retaining both original and override identities.
- Missing required conditions fail fast with an explicit error rather than substituting an implicit default. Online (`muon_online_pipe`) and offline (`muon-pipe`) runners execute identical `Muon::Core` stages over the same resolved `ConditionsBundle`.
