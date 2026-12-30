# Scientific Conditions Architecture, Single-File SQLite v3 Store, Three-Tier Precedence & Imaging Exposure Specification (`Muon::Conditions`)

Status: current (confirmed 2026-12-22; normative component specification for [ADR-026](../../platform/docs/adr/ADR-026_unified_conditions_architecture_iov_and_precedence.md), [ADR-027](../../platform/docs/adr/ADR-027_conditions_history_viewer_semantic_diff_and_offline_editor.md), [ADR-028](../../platform/docs/adr/ADR-028_canonical_condition_representation_formats_genesis_and_legacy_converter.md), and [ADR-029](../../platform/docs/adr/ADR-029_calibration_lifecycle_management_certificates_and_cascade_governance.md); terminology in [conditions_glossary.md](../../platform/docs/architecture/conditions_glossary.md); operational cookbook in [conditions_use_cases_and_guide.md](../../platform/docs/architecture/conditions_use_cases_and_guide.md)).

`Muon::Conditions` (`core/conditions/`) is the sole scientific conditions, coordinate-frame, calibration, and exposure authority of the Muon Platform—shared bit-identically across 7×24 headless edge stations (`OK3568-C`), standalone lab desktops (`muon-desktop` Case 1 & Case 2), OEM runtimes (`Muon::InstrumentSdk`), sold customer appliances, workstation analyst replay (`WorkbenchReplayService`), target-board HIL (`muon-sim`), HPC cluster batch reprocessing, and the standalone redistributable **`MuonCore` (`muon-pipe`)** toolkit.

---

## 1. System Boundary & Requirements Baseline (`core:COND-001` .. `core:COND-019`)

```mermaid
flowchart LR
  subgraph OP["Operational Plane (StationConfigService / CLI)"]
    TOPO["station_topology.toml / device_map.toml"]
    PROF["DeploymentProfile / Recipe / QcProfile"]
    SEL["Offline selects Condition Set + EvalMode (Live station locked to LIVE_ONLINE + step_hold)"]
  end

  subgraph SCI["Scientific Conditions Plane (Single-File SQLite v3: .cond.db / .cond.db.zst)"]
    TYPES["Open ConditionTypeTraits + 5-Frame SE(3) + RFC 8785 JCS Schemas"]
    DB["Base Store (Tier P1: conditions.db | .cond.db.zst | condition_package.toml)"]
    OVL["Candidate Overlay (Tier P2: trial.cond.db) & Ephemeral Override (Tier P3)"]
    PROM["5-Gate Promote + Probation/Rollback Ledger (cond_promotions)"]
  end

  subgraph RUN["Runtime DAG & Downstream Imaging Handoff"]
    PROV["ConditionsProvider (P3 > P2 > P1 + Lamport Resolve / Discontinuity Barriers)"]
    FRAME["BatchFrame + Conditions Slice (CondSlotId O(1), ~2.9 ns)"]
    EXP["IStage + Muon::Qc + ExposureEpochSummary (Live-Time, StripMask, Eff, Pose)"]
  end

  TOPO --> PROF --> SEL
  SEL --> DB
  SEL --> PROV
  TYPES --> DB
  PROM --> DB
  DB --> PROV
  OVL --> PROV
  PROV --> FRAME --> EXP
```

| ID | Requirement | Verification Target |
|---|---|---|
| `COND-001` | **Configuration vs. Condition Litmus Test (`RCDB` vs. `CCDB`):** Hardware topology, HV setpoints/safety limits, `DeploymentProfile`, `Recipe`, calibration solver recipes (`k_sigma`, `estimator`), and pipeline algorithm knobs (`dut_chambers`, `seed_sn_sigma`, `mcs_momentum_prior_gev`, `scorer_mode`) live in `StationConfigService` / `PipelineConfig`. `Muon::Conditions` (`core/`) owns only physical detector/environment state and as-applied hardware readout state (`CampaignConfig` and `IDqmStore` retired from `core/conditions/`). | Symbol boundary test (`core/` zero coordinator/DQM store coupling). |
| `COND-002` | **Open-Set `ConditionTypeTraits` & Versioned Schemas (`Muon::Component`):** `--plugin` `.so` libraries load *before* provider open, registering `IConditionCodec` and `IConditionDerivation` with compiled-in Draft 2020-12 / Tabular schemas persisted in `cond_types` + `cond_type_schemas` (`recommended_max_age_s` surfaces non-blocking `CalibrationStale` badges). | External `.so` plugin (`tpc.drift_velocity`) + `v1 -> v2` schema evolution & local `Compile()` gate test. |
| `COND-003` | **Single-File SQLite Artifact & Read-Only Default Governance:** All Payloads (`<= 16 MiB`: `json.zst`/`json` for trees, `arrow.zst` for tables) reside **100% inline** in `cond_payloads.payload_blob` (`application_id = 0x4D434E33`), unifying `conditions.db`, Candidate Overlays (`trial.cond.db`), and Portable/Upgrade Bundles (`.cond.db.zst` via `ATTACH DATABASE` / `sqlite3_deserialize()`). `OK3568-C` `ContinuousStream` WAL commits use `PRAGMA synchronous=NORMAL` with explicit `FULL`/`wal_checkpoint` on epoch promotions & shutdown. All compute/solver commands open `--db` `SQLITE_OPEN_READONLY` with RAII `ScopedStmtReset`; only live `muon_stationd` (`online`/`staged`) and 5-gate `muon-pipe conditions promote` (`reconciled`/branches) write, logged in immutable `cond_promotions`. | Read-only FD test; `ScopedStmtReset` WAL checkpoint test (`PROOF P3-A`); `0555` 32-thread `BackupTo()` test (`PROOF P3-B`). |
| `COND-004` | **Lamport-Ordered Overlap-Safe Resolution & Relational Vector Cuts (`PROOF P1`):** `cond_validity_windows` keys rows by `UNIQUE(origin_db_uuid, origin_seq)` and orders covering intervals by Lamport **`(logical_seq, origin_db_uuid, origin_seq)`**, clamping slice bounds against higher-precedence neighbors and coalescing adjacent same-winner boundaries (`Backfill ∘ Revert == Identity`). Locked `Condition Sets` freeze relational `cond_set_cuts(condition_set, origin_db_uuid, max_origin_seq)`. | 5,000-history (`1.3M` query) 1-ns oracle & cross-replica permutation parity test (`PROOF P1`). |
| `COND-005` | **Per-Type Three-Tier Precedence (`P3 > P2 > P1`), Explicit `[conditions.{sources,defaults,bindings}]` & Startup Receipt:** `ConditionsProvider` resolves per `condition_type`: `Tier P3 Ephemeral Override` > `Tier P2 Sparse Candidate Overlay (.cond.db)` > `Tier P1 Base Store` (`P1a` `--db`/cloud snapshot/`--conditions-package` > `P1b` `.mcap` immutable bundle), splits physical paths (`[conditions.sources]`), inherited defaults (`[conditions.defaults]`), and logical routing (`[conditions.bindings]`), and emits an **Effective Conditions Resolution Receipt** (`inspect --explain`). | Cross-stage parity, per-type multi-source binding & strict-explicit tests. |
| `COND-006` | **Zero Stage I/O, `CondSlotId` Delivery & Per-Bracket Derivation:** `ConditionsSlice` (`CondSlotId` $O(1)$) runs `IConditionDerivation` **once per bracket**; stages and `IQcComponent`s open zero files and take zero locks. | 4-thread TBB mid-run transition test (`< 10 ns/batch`, bidirectional `[from, to)` seek safety). |
| `COND-007` | **Live `(LIVE_ONLINE, step_hold)` Lock vs. Deterministic Offline Snapshot:** Live `muon_online_pipe` (`kLiveWalWatch`) is invariant-locked to `(LIVE_ONLINE, step_hold)` (`1.3 µs` `PRAGMA data_version`); offline, replay, and HIL use `kImmutableSnapshot` (zero host `steady_clock` dependency). | TSan live swap test; `1×` vs. `100×` replay & fast-NVMe `.dat` determinism test. |
| `COND-008` | **Dual-Clock Correlation, Cold-Boot Session Offset & Legacy `.dat` Ingress Anchoring:** `McapFileSource` decodes `/daq/clock_corr`; `RawDatFileSource` passes `obs_ns = 0` and applies `--time-manifest` / `--tz-offset-hours` **at ingress before `AcquireSlice`** (strict `max_pre_iov_grace_s = 0` fail-fast default; explicit opt-in offline `--pre-iov-grace-s` stamps `CLAMPED_FORWARD` in provenance). Unsynced 1970-RTC boots map both writer and live reader via constant `session_base_utc_ns + (mono_ns - opened_mono_ns)` (`(origin_db_uuid, boot_session_seq)` PK), shifting offline via `cond_clock_anchors`. | 1970-RTC 1-hour slope-preservation test; `UTC+8` `.dat` manifest & `--pre-iov-grace-s` test; 17-wrap `.dat` test. |
| `COND-009` | **Per-Type Orthogonal `ConditionsEvalMode` & Four Discontinuity Barriers:** Offline `[conditions.defaults].eval_mode` sets the default for interpolable types, overridable **per `condition_type`** (`eval_mode`, `max_interp_gap_s`) in `[conditions.bindings]` (requesting `bracketed_interp` on a `kDiscreteStep` type fails fast). `bracketed_interp` interpolates over $[t_0, t_1)$ **iff** both endpoints are open-ended point-sample knots (never closed boxcar backfills), $0 < t_1 - t_0 \le \Delta t_{\max}$, `epoch_id` and `epoch_dependencies` `sha256`s match, and no discrete regime flag changed. | Per-type mixed `step_hold`/`bracketed_interp`, discrete-type guard, boxcar, channel-map swap, HV-trip & gap-clamp tests. |
| `COND-010` | **Historical Attitude Join on Backfill:** Delayed `TbmRingInterval [t_a, t_b)` extrinsics join against historical `station.attitude` windows over `[t_a, t_b)` into closed `[t_a, t_b)` `reconciled` windows. | Delayed TBM backfill test across an intervening tilt shift. |
| `COND-011` | **Conditions-Blind `daq` Object Boundary, Customizable 1-Hour `.mcap` Packaging & `muon.provenance.v1`:** `daqd` stays 100% conditions-blind (`segment_max_seconds = 3600` default, customizable down to `60 s`), accepting typed `TriggerThresholdConfig` objects encoded per board variant by `IBoardAdapter` and echoing `DaqStatus.active_threshold_sha256`; `stationd` exports `<run_dir>/conditions.cond.db.zst` on segment seal/recovery and `muon-pipe mcap pack-standalone` embeds `.cond.db.zst` into sealed `.mcap` segments. Every `.edm`, Arrow/Parquet, ROOT, JSONL, and dual-input Imaging product embeds **`muon.provenance.v1`** (`muon-pipe inspect`). | `daq` zero-`core` link & `TriggerThresholdConfig` `IBoardAdapter` tests; standalone `.mcap` `.cond.db.zst` replay; `.edm`/`.parquet`/`.root`/imaging provenance & `--from` guard tests. |
| `COND-012` | **Five-Stage Calibration Governance ([ADR-029](../../platform/docs/adr/ADR-029_calibration_lifecycle_management_certificates_and_cascade_governance.md)), `CONTROLLED_QUIESCE_NOW`, Probation Auto-Revert & `Sync-3` Cloud Seam:** Input qualification gates + per-window `[calibration]` certificates (`cond_validity_windows.calibration_json`); `pedestal_calib` commits to `online` **only after `canary_verify` passes**; `Sync-2` runs on a dedicated worker `ServiceEndpoint`, executes `CONTROLLED_QUIESCE_NOW` for `Class U2` (enforcing `epoch_dependencies` `0x0F` cascades), and auto-reverts to LKG during `PROBATION`. `IConditionsStore` + `:memory:` `.cond.db.zst` hydration plugs cleanly into a 3-plane Private-Cloud Fleet Service. | Failed-canary zero-`online`-pollution test; `[calibration]` dedup-survival test; `U2` cascade & probation auto-revert test; `:memory:` cloud snapshot test. |
| `COND-013` | **Relocatable Standalone `MuonCore` SDK & Zero-DB `:memory:` Hydration:** Compiled-in schemas, `$ORIGIN`-relative data discovery, `PRIVATE` parser deps, single-pipeline multi-file streaming, and automatic `:memory:` hydration (`sqlite3_deserialize` / `--conditions-package`). | Out-of-tree `find_package(MuonCore)` consumer & `:memory:` tests. |
| `COND-014` | **Bounded `ConditionsInspector` & Unified `patch.toml` `ConditionsEditor` ([ADR-027](../../platform/docs/adr/ADR-027_conditions_history_viewer_semantic_diff_and_offline_editor.md)):** 1-hop `parent_timeline = "online"` CoW branches, bucketed swimlanes (`<= 1000`), `22.3 µs` `ArrowArrayView` diffs (`<= 500` rows), Wave-1 `checkout`/`branch_timeline`/`put_window`/`revert_range`, 8 orthogonal `muon-pipe conditions` verbs, `/monitor/` zero-RPC `ConditionsStatusSummary`, and persona-partitioned UIs. | `checkout -> revert_range + put_window -> plan -> apply-overlay -> diff -> promote --revert` round-trip test. |
| `COND-015` | **Three-Block `ConditionDocument` (`[meta]+[calibration]+[params]`), `[params]`-Only `RFC 8785 (JCS)` Hashing & Orthogonal 12-Type Schemas ([ADR-028](../../platform/docs/adr/ADR-028_canonical_condition_representation_formats_genesis_and_legacy_converter.md)):** `.cond.toml` & `.cond.ecsv` only (zero `.cond.json` duplication), `[params]`-only RFC 8785 `sha256` (zero `*_epoch_id`/`*_id`), RFC 3339 `Z` timestamps (`<= 2^53-1`), `chamber -> views[]` hierarchy, `detector_local -> local_level -> site_metric -> wgs84_enu`, `t=0` nominal `InitStore()` seeding, and standalone `muon-legacy-convert`. | `.cond.toml/.cond.ecsv <-> JCS` SHA-256 bijection (`PROOF P2`); `nanobind` `__arrow_c_array__` lifetime test; `core.legacy_convert_parity_test`. |
| `COND-016` | **Unified `ContinuousStreamGate`:** All `ContinuousStream` types (`gas.operating_state`, `station.attitude`, `station.extrinsics`, `station.context`, and plugins) pass through one schema-parameterized emission gate (`< 1 GiB` over 5 years on `32 GB` eMMC), duty-cycle-averaging `auto_cycle` gas flow while bypassing immediately on discrete regime/fault transitions. | Rapid `< 1 s` `station.context`/`gas_mode` discrete recovery + `1800 s` heartbeat SHA-dedup test. |
| `COND-017` | **Layered `muon.provenance.v1` (`L0..L3`) & Pluggable Imaging Handoff (`ExposureEpochSummary` + `IAcceptanceModel`):** `.edm` and `muon-pipe export` (Arrow/Parquet/ROOT/JSON) embed 4-layer `muon.provenance.v1` (conditions + hashed algo configs) and `exposure_epochs` (live-time, deadtime, pose, technology-pluggable `IAcceptanceModel` active-channel/efficiency state) + per-track `exposure_epoch_idx`. | Target vs. Open-Sky dead-strip & HV-shift synthetic flux ratio $R(k_x, k_y) = 1.000$ parity test. |
| `COND-018` | **Binding Performance & Resource Austerity SLA:** `kLiveWalWatch` polls `PRAGMA data_version` at `<= 4 Hz` (`250 ms` cooldown); `ConditionsProvider` drops transient `R1` `ConditionDocument` immediately after `Compile()`, caps `R2` cache to a 4-epoch LRU, and sets `PRAGMA cache_size = -2048` (`2 MiB`). Total overhead MUST stay **`< 0.1%` CPU, `<= 4 MiB` RSS, and `<= 500 KiB/day` eMMC writes on `OK3568-C`** (`<= 16 MiB` RSS & `< 0.5%` CPU on multi-year offline jobs). | Automated RSS/CPU/write-volume benchmark gate on 100k-row 5-year history. |
| `COND-019` | **Schema-First Machine Validation of All Conditions Manifests, Payloads & Doc Examples:** Every conditions TOML/JSON format (`conditions_binding.schema.json`, `conditions_patch.schema.json`, `condition_package.schema.json`, `condition_envelope.schema.json`, `conditions_provenance.schema.json`, and all `v1` payload schemas) MUST have a canonical Draft 2020-12 JSON Schema in `contracts/` (`additionalProperties: false`) enforced both at C++ runtime (`jsoncons::jsonschema`) and in CI (`check_schemas.py` validating all documented TOML/JSON examples). | `contracts/scripts/check_schemas.py` doc-example & negative-schema CI test. |

---

## 2. Physical Coordinate Frame Chain, Orthogonal 12-Type Catalog & `ConditionsSlice` Derivations

```mermaid
flowchart LR
  CHM["planar.chamber_c -> views[] (mm)\nChamber c & 1..K readout views"] -- "T_det_from_chamber_c\n(planar.geometry + planar.alignment\n100% defines detector_local)" --> DET["detector_local (mm)\nOrigin: Chamber-0 center, +Z normal"]
  DET -. "T_imu_from_det\n(station.imu_mount: static chassis tare)" .-> IMU["inclinometer_body\n3-axis gravity sensor"]
  DET -- "R_level_from_det(t)\n(station.attitude + station.imu_mount:\nwhole-detector attitude vs gravity)" --> LVL["local_level\nGravity-leveled world (+Z = Zenith/Up)\nStandalone cosmic (theta, phi)"]
  LVL -- "T_site_from_det(t)\n(station.extrinsics: 3D pos + heading + tilt)" --> SITE["site_metric (m)\nProject / Tunnel survey frame"]
  SITE -- "T_enu_from_site" --> WGS["wgs84_enu (m)\nLocal East-North-Up"]
```

| Lifecycle Class | Upgrade Class | `condition_type` | `R0` / `R1` | `[params]` Ownership & `bracketed_interp` Rule | `epoch_dependencies` | `recommended_max_age_s` |
|---|---|---|---|---|---|---|
| `StaticBaseline` | **U1 `hot_overlay`** | `station.imu_mount` | `.cond.toml` / `json_tree` | `inclinometer_body <- detector_local` (`q_xyzw`, `t_mm`); discrete step | `[]` | `0` |
| `StaticBaseline` | **U2 `idle_interlocked`** | `planar.geometry` | `.cond.toml` / `json_tree` | Pure mechanical `chambers[] -> views[]` (`kind`, `z_offset_mm`, `angle_deg`, `n_channels`, `pitch_mm`, `offset_mm`, `drift_gap_mm`, apertures); discrete step | `[]` | `0` |
| `StaticBaseline` | **U2 `idle_interlocked`** | `planar.channel_map` | `.cond.ecsv` / `arrow_table` | `adm_count`, `chips_per_adm_list`, `channels_per_chip`, `adc_fc_per_lsb[]`; PK `(adm,chip,ch,mux_idx) -> (connected,chamber,view,channel_idx)`; discrete step | `["planar.geometry"]` | `0` |
| `StaticBaseline` | **U2 `idle_interlocked`** | `planar.trigger_logic` | `.cond.toml` / `json_tree` | `trigger_chambers_min`, `fired_strips_min`, `window_ticks`, `deadtime_ticks`; discrete step | `["planar.geometry"]` | `0` |
| `CalibratedEpoch` | **U1 `hot_overlay`** | `planar.pedestal` | `.cond.ecsv` / `arrow_table` | PK `(adm,chip,ch) -> (mean_adc, sigma_adc, status)` + `[calibration]`; **linear interp** ($\Delta t_{\max} = 24\text{ h}$) on $\mu, \sigma$, worst-of `status` | `["planar.channel_map"]` | `604800` (`7 d`) |
| `CalibratedEpoch` | **U2 `idle_interlocked`** | `planar.trigger_threshold` | `.cond.ecsv` / `arrow_table` | Board-independent PK `(adm,chip,ch) -> (pedestal_mean_adc, threshold_delta_adc, masked, mask_reason)` + `[calibration]` (`IBoardAdapter` encodes board-specific wire registers); discrete step | `["planar.channel_map", "planar.pedestal"]` | `604800` (`7 d`) |
| `CalibratedEpoch` | **U1 `hot_overlay`** | `planar.alignment` | `.cond.toml` / `json_tree` | `chambers[]` `(dx,dy,dz_mm, dtheta_x,dtheta_y,dphi_z_rad, sigmas)` + `[calibration]`; discrete step | `["planar.geometry", "planar.channel_map"]` | `15552000` (`180 d`) |
| `CalibratedEpoch` | **U1 `hot_overlay`** | `planar.chamber_response` | `.cond.toml` / `json_tree` | `gas_gain_model` $(T_{\text{ref}}, P_{\text{ref}}, \text{mixture}, \text{coeffs})$ + `chambers[]` (`enabled`, `ref_mesh_hv_v`, `log_w0`, `pos_sigma_scale`, `drift_broadening_mm_per_slope`, `views[]` `{view, eff, sigma_eff}`) + `[calibration]`; discrete step | `["planar.geometry", "planar.alignment"]` | `0` |
| `ContinuousStream` | **U1 `hot_overlay`** | `gas.operating_state` | `.cond.toml` / `json_tree` | `box_temp_c`, `box_humidity_rh`, `ambient_baro_kpa`, `box_gauge_kpa`, `gas_mode`, `effective_flow_in/out_sccm`, `gas_protection_state`, `chamber_mesh_hv_v[]`, `chamber_mesh_current_na[]`, `drift_hv_v`, `hv_state`; **linear interp** ($\Delta t_{\max} = 2\text{ h}$); day-0 `t=0` genesis seeds nominal `hv_state="on"` at package `ref_mesh_hv_v` (`relative_gain = 1.0`), while `"off"`/`"tripped"` enforces `0.0` | `[]` | `7200` (`2 h` live) |
| `ContinuousStream` | **U1 `hot_overlay`** | `station.attitude` | `.cond.toml` / `json_tree` | `local_level <- inclinometer_body` (`q_xyzw`, `cov_rp_rad2`, `sensor_temp_c`, `tilt_shifted`); **SLERP** ($\Delta t_{\max} = 2\text{ h}$) | `[]` | `7200` (`2 h` live) |
| `ContinuousStream` | **U1 `hot_overlay`** | `station.extrinsics` | `.cond.toml` / `json_tree` | `site_metric <- detector_local` (`site_origin_id`, `position_source`, `t_m`, `q_xyzw`, `cov_6x6`, optional `ring_no`/`chainage_m`/`site_origin_wgs84`); step or **SLERP/linear** ($\Delta t_{\max} = 1\text{ h}$) | `[]` | `0` |
| `ContinuousStream` | **U1 `hot_overlay`** | `station.context` | `.cond.toml` / `json_tree` | `noise_level`, `motion_state`, `regime_label`, `origin_tier`; discrete step | `[]` | `0` |

**Once-Per-Bracket `IConditionDerivation` Evaluators in `ConditionsSlice`:**
1. **`PlanarEffectiveGeometryDerivation`** (`planar.geometry + planar.alignment + planar.chamber_response.enabled`) $\to$ per-chamber $SE(3)$ transforms & view strip-to-`detector_local` lookup tables.
2. **`PlanarGasGainDerivation`** (`gas.operating_state + planar.chamber_response.gas_gain_model`) $\to$ per-chamber relative Townsend gain scale $G_c / G_{\text{ref},c}$.
3. **`StationFrameChainDerivation`** (`station.imu_mount + station.attitude + station.extrinsics`) $\to$ `Eigen::Isometry3d` transforms `T_level_from_det`, `T_site_from_det`, and `T_enu_from_site`.

---

## 3. Exact Lamport-Ordered Resolution Theorem (`PROOF P1` Verified)

Canonical DDL: [conditions_db_v3_schema.sql](../../contracts/system/conditions/conditions_db_v3_schema.sql).

Let each row $w \in \text{cond\_validity\_windows}$ carry origin-assigned Lamport `logical_seq` (`max_seen + 1`, replicated verbatim), defining replica-invariant strict total precedence:
$$P(w) = (\text{logical\_seq},\; \text{origin\_db\_uuid},\; \text{origin\_seq})$$
Given timestamp $t \ge 0$ and vector cut `cut` (`w.origin_seq <= coalesce(cond_set_cuts[w.origin_db_uuid], 0)` when `locked = 1`; unbounded when `locked = 0`), walk `cur_tl` from `leaf_timeline` up `parent_timeline` carrying `floor_ns = 0`, `ceiling_ns = +inf`:

1. **Active Covering Winner in `cur_tl`:** Query cut-visible windows in `(condition_type, cur_tl)` with `valid_from_ns <= t AND (valid_to_ns IS NULL OR valid_to_ns > t)` ordered by **`logical_seq DESC, origin_db_uuid DESC, origin_seq DESC LIMIT 1`** *(reduces on `since_stream` `online` to `valid_from_ns <= t ORDER BY valid_from_ns DESC LIMIT 1` in `5.65 µs` at 100k rows)*.
2. **Exact Constant-Winner Bounds in `cur_tl`:**
   - **If winner $w^\star$ found:** clamp `floor_ns = max(floor_ns, w*.valid_from_ns, max{w'.valid_to_ns <= t : P(w') > P(w*)})` and `ceiling_ns = min(ceiling_ns, coalesce(w*.valid_to_ns, +inf), min{w'.valid_from_ns > t : P(w') > P(w*)})`. If `w*.is_revert_to_parent == 0`, return `(w*.payload_sha256, (w*.origin_db_uuid, w*.origin_seq), [floor_ns, ceiling_ns))`; else (`is_revert_to_parent == 1`) fall through to `parent_timeline`.
   - **If empty at $t$:** clamp `floor_ns` by `max{valid_to_ns <= t}` and `ceiling_ns` by `min{valid_from_ns > t}` in `cur_tl`, then fall through to `parent_timeline`.
3. **Same-Winner Coalescing & `ResolveBracketed` Discontinuity Barriers:** Extend clamped `[floor_ns, ceiling_ns)` across adjacent sub-spans won by the identical `(origin_db_uuid, origin_seq)` (`Backfill ∘ Revert == Identity`). `ResolveBracketed` interpolates `cur = Resolve(t)` toward `next = Resolve(cur.to_ns)` **iff** both winners have `raw_valid_to_ns IS NULL` and `effective_from_ns == raw_valid_from_ns` (point-sample knots, never boxcar backfills), $0 < \text{next.from} - \text{cur.from} \le \Delta t_{\max}$, matching `epoch_id` & `epoch_dependencies` `sha256`s, and matching discrete regime state; otherwise it clamps cleanly to `step_hold`.

---

## 4. Unified `ContinuousStreamGate` Policy (All `ContinuousStream` Types)

Discrete state transitions **always emit immediately** (never dropped by `hard_min_interval_s = 1.0 s`, queueing any `< 1 s` trailing recovery at `+1.0 s` so state never sticks in `extreme` or `hv_trip`); steady-state heartbeats (`1800 s`) reuse identical content-only RFC 8785 `sha256` (`0` duplicate blobs):

| `condition_type` | Monitored Numeric Axes | `ema_alpha` | `deadband` | `min_emit_interval_s` | `large_step_bypass` | `heartbeat_s` | Discrete Immediate Bypass |
|---|---|---|---|---|---|---|---|
| `gas.operating_state` | `box_temp_c`, `P_abs`, `effective_flow_in_sccm`, $\max_c |V_{\text{mesh},c}|$, $\max_c |I_{\text{mesh},c}|$, `drift_hv_v` | `0.3` (T/P/flow), `1.0` (HV) | `0.25 °C`, `0.05 kPa`, `2.0 sccm`, `1.0 V`, `20 nA`, `5.0 V` | `30 s` | `2.0 °C`, `0.5 kPa`, `10 sccm`, `10.0 V`, `100 nA`, `25.0 V` | `1800 s` | `hv_state`, `gas_mode`, `gas_protection_state` |
| `station.attitude` | `q_xyzw` angular delta | `0.2` | `0.25°` | `30 s` | `1.0°` | `1800 s` | `tilt_shifted` |
| `station.extrinsics` | 3D `dist`, `q_xyzw` angular delta | `1.0` | `0.05 m`, `0.25°` | `30 s` | `0.5 m`, `1.0°` | `1800 s` | `ring_no`, `position_source`, `force_write` |
| `station.context` | *(Pure discrete regime stream)* | `1.0` | *(none)* | `0 s` (trailing `1 s` coalesce) | *(none)* | `1800 s` | `noise_level`, `motion_state`, `regime_label` |

---

## 5. Confirmed Owner Policy Decisions (`OD-01` .. `OD-07`, Confirmed 2026-12-22)

1. **`OD-01` (ADR Packaging):** **4-ADR suite** — `ADR-026` (Store/Runtime/Precedence/Sync/Provenance/Imaging), `ADR-027` (Viewer/Diff/Editor/UI), `ADR-028` (`[meta]+[calibration]+[params]` Document/Formats/Coordinate Chain/12-Type Schemas/Genesis/Legacy Converter), and `ADR-029` (Calibration Lifecycle Management, `[calibration]` Certificates & Cascade Governance).
2. **`OD-02` (Tabular DB Storage Format):** Store tabular payloads inside SQLite `cond_payloads` exclusively as **`arrow.zst`** (`162.7 KiB`, `0.181 ms` decode in `PROOF P2`); human disk checkout/input always uses **`.cond.ecsv`** (`ECSV 1.0`).
3. **`OD-03` (Timeline Inheritance Depth & Wave-1 Editor Scope):** Cap `parent_timeline` to **1 hop** (`<branch> -> online`, using Iceberg-style Copy-on-Write of `< 10 KiB` overlay window rows when branching from `reconciled`/branches) and ship `checkout` + `branch_timeline` + `put_window` + `revert_range` + read-only Gantt/Diff UI in Wave 1.
4. **`OD-04` (`EdgeGateway` Service Topology):** Preserve `ADR-025`'s **5-service gateway perimeter** (live `Apply`/`Rollback` on `InstrumentControlService`, read/diff/studio on `ConfigService` + `WorkbenchReplayService`, plus streaming binary `GET/POST /api/v1/conditions/bundle`).
5. **`OD-05` (Surveying `[site]` Ownership):** Remove surveying `[site]` pose/waypoints from `station_topology.toml` so `conditions.db` (`station.extrinsics`) is the single source of truth.
6. **`OD-06` (Sold-Appliance Bundle Signing Timing):** Defer 2-file `Monocypher` (`< 35 KiB`, zero OpenSSL) Ed25519 + `bundle_seq` signing until sold untrusted-USB appliances ship; Waves 1–3 stay zero-crypto (`SHA-256` + `TokenMutationPolicy`).
7. **`OD-07a` & `OD-07b` (`OK3568-C` WAL Sync Mode & Legacy `.dat` Pre-First-IOV Grace):** Use `PRAGMA synchronous=NORMAL` for `30 s` `ContinuousStream` writes with explicit `FULL`/`wal_checkpoint` on epoch promotions and shutdown; enforce strict `max_pre_iov_grace_s = 0` fail-fast by default with explicit opt-in offline `--pre-iov-grace-s` (`CLAMPED_FORWARD` in provenance) for minute-rounded legacy `.dat` runs.
