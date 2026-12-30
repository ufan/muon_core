# MuonCore Science Data Pipeline: Algorithm Reference & Statistical Specification

Status: Active Specification (`Muon::Core` v0.3)  
Owner: `core/` (`Muon::Calibration`, `Muon::Preprocess`, `Muon::Recon`, `Muon::Qc`)  
Related ADRs: `ADR-019` (Hardware-Free `MuonCore` Boundary), `ADR-020` (3-Tier Modular EDM), `ADR-021` (`Boost.Histogram`, Alignment Lifecycle, Mixed Variants, Two-Tier Recon & Modular `Muon::Qc`)

---

## 1. Architectural Boundary: Real-Time Preprocess vs. Combinatorial Recon, Tuning, Calibration & QC

A portable muography instrument operates across **four distinct computational regimes** with fundamentally different latency, statefulness, and statistical invariants:

```mermaid
flowchart LR
  subgraph T0["Tier 0: Wire Framing (Stateless)"]
    F1["Fx3PacketFramer / RawStreamFramer"] --> F2["Adas1128Decoder / WireFx3"]
  end
  subgraph T1["Tier 1: Fast Real-Time Preprocess (Local, O(N_ch))"]
    P1["PedestalSubtractor"] --> P2["CommonModeFilter (dense_only)"]
    P2 --> P3["GasGainNormalizer (fC + Per-Layer Townsend)"]
    P3 --> P4["ZeroSuppressor (Per-Layer Seed/Neighbor Hysteresis)"]
    P4 --> P5["DirectChannelMapper / MuxStripResolver"]
  end
  subgraph T2["Tier 2: Event, Cluster & 3-Zone SpacePoint Reduction"]
    E1["StripClusterFinder + ClusterCentroidFitter"] --> E2["TriggerEventBuilder (UTC IOV Preserved)"]
    E2 --> E3["PlanarSpacePointBuilder (WithinReadoutBox + IOV Alignment)"]
  end
  subgraph T3["Tier 3: Combinatorial Recon & World Frame"]
    R1["RansacWeightedTrackFitter / LinearTrackFitter"] --> R2["Two-Tier TrackQualityScorer (Analytic Baseline / MVA Plugin)"]
    R2 --> R3["SiteFrameTransformer (4-pi World Frame)"]
  end
  subgraph CAL["Epoch-Scoped Calibration, Offline Tuning & Modular QC"]
    C1["PedestalFitter + ThresholdBuilder (Mixed 6/8-Chip ADM)"]
    C2["AlignmentCalibrator (Z-Extremum Pinned + Shadow Canary)"]
    C3["LayerParameterTuner (5-Stage T1..T5 Commissioning)"]
    C4["Muon::Qc (8 IQcComponents + Boost.Histogram)"]
  end
  F2 --> P1
  P5 --> E1
  E3 --> R1
  C1 -. "pedestal IOV" .-> P1
  C2 -. "detector_alignment IOV" .-> E3
  C3 -. "layer_tuning_profile IOV" .-> P3
  C3 -. "3-zone + sigma_scale + MPV" .-> E1
  C3 -. "scorer_mode" .-> R2
  R1 -. "calib_core 6P tracks" .-> C2
  R3 -. "BatchFrames" .-> C4
```

### 1.1 Why These Four Boundaries Are Strictly Separated
1. **Fast, Robust Real-Time `Preprocess` ($O(N_{\text{ch}})$, zero cross-layer combinatorics)**:
   - Operates strictly locally per `(frame, chip, channel)` without track hypotheses.
   - Preserves **low-charge charge-sharing cluster flank strips** (`neighbor_sn = 2.0`, `signal_adc > 0`) and the **lower Landau ionization tail** (`seed_sn = 3.0`). Raising local zero-suppression cuts globally (e.g. to $6\sigma$) to suppress electronic noise destroys multi-strip charge-sharing centroids and carves $20\text{--}30\%$ efficiency holes out of single-plane detection.
   - At `seed_sn = 3.0`, Gaussian tail noise produces $P(Z > 3.0) \approx 1.35 \times 10^{-3}$ per channel ($\approx 0.35\text{--}0.85$ single-strip noise clusters per plane per trigger). Passing these candidate hits forward is expected and computationally cheap.
2. **Accurate Combinatorial `Recon` (Joint Hit–Cluster–SpacePoint–Track Pattern Recognition)**:
   - Operates on assembled multi-layer events (`EventHeader`, `Cluster1D`, `SpacePoint`, `Track`), where **topological redundancy** ($\nu = N_{\text{meas}} - 4$ degrees of freedom) and **gas-avalanche ionization evidence** ($Q_x/Q_{\text{mpv},l},\, Q_y/Q_{\text{mpv},l},\, N_{\text{strips}}/N_{\text{exp}},\, \text{S/N}$) are evaluated **jointly** via `ITrackQualityScorer`:
     - A **full-$2N$-plane track** ($\nu = 2$ for 3 layers) already has overwhelming geometric coincidence selectivity ($< 10^{-4}\text{ Hz}$ accidental background), retaining full single-plane Landau acceptance while rejecting only double-pedestal-noise 2D pairs.
     - A **single-missing-plane rescue track** (`5-of-6`, $\nu = 1$) lacks orthogonal strip confirmation on its 1D layer. Without combinatorial ionization gating, any 2-layer muon (or 2-layer trigger when 1 layer has HV OFF) randomly picks up a $3\sigma$ `1-strip` electronic noise hit within the `±4 mm` 1D RANSAC road ($8\text{ mm} / 409.6\text{ mm} \times 2\text{ axes} \approx 3.9\%$ accidental pickup per noise cluster). Joint track-cluster scoring suppresses single-layer-HV-OFF fake 5-of-6 tracks by **`>99%`** while preserving genuine single-plane-inefficiency muons.
3. **Separate Offline/Testbench Parameter Tuning (`muon-pipe tune`, `T1..T5`)**:
   - Heterogeneous detector stacks mix distinct strip pitches, drift gaps, and active areas in a single system. Parameter calibration (live 3-zone spatial boundaries, per-layer avalanche Landau MPV $Q_{\text{mpv},l}$, studentized pull scale `pos_sigma_scale`, and HV-off negative-control qualification) is executed as a dedicated 5-stage commissioning workflow producing a validated `layer_tuning_profile` IOV—never ad-hoc hand-editing of runtime code.
4. **Epoch-Scoped `Calibration` & Modular `Muon::Qc`**:
   - Track-based alignment (`CosmicTrackAligner`) never mutates geometry inline per batch; it solves immutable `detector_alignment` IOVs (`geometry_epoch_id`) gated by the 6-criteria `EvaluateAlignmentShadowCanary` and governed online by `CampaignConfig.alignment_policy` (default `"stage_for_approval"`).

---

## 2. Readout Framing, Clock Unwrapping & Trigger Synchronization

### 2.1 FX3 USB Packet Framing & ADAS1128 Decoding
- **Implementation**: `core/io/src/raw_stream_framer.cc`, `core/preprocess/src/readout/fx3/fx3_packet_framer.cc`, `core/preprocess/src/readout/fx3/adas1128_decoder.cc`, `contracts/wire/fx3/include/muon/wire/fx3/codec.hh`.
- **Mechanism**:
  - Scans raw byte streams for `0x55AA` / FX3 board frame headers, verifies 32-bit word alignment and CRC-32 (`crc_ok`), and unpacks per-chip ADAS1128 channel words (up to **8 chips/ADM = 1,024 channels/layer**).
  - **Device Timestamp Unwrapping (`tick_ns = 8.0 ns`, 125 MHz default)**: Each ADM reports a 32-bit device tick counter. `Fx3PacketFramer` and `Fx3RawStreamFramer` update `WrappingTickUnwrapper32::UnwrapWithHostMono` strictly on `crc_ok` frames anchored against `(anchor_mono_ns_, anchor_unwrapped_)` so both multi-minute sparse-trigger idle gaps and multi-frame batches never inject phantom $2^{32}$ (`34.36 s`) wrap jumps. `BackboneSlabSource` emits distinct per-slab `RawBytesSlice` sub-slices preserving exact `host_mono_ns`, and `Fx3RawStreamFramer` flushes chunks whenever `obs_ns` advances by $\ge 1\text{ s}$.
  - **UTC Epoch & Per-Event `ChipDiag` Preservation Across `TriggerEventBuilder`**: `TriggerEventBuilder` records per-event relative `EventHeader::t0_ns` from unwrapped device ticks while preserving the upstream `BatchFrame::timestamp_ns()` (real UTC epoch nanoseconds) on emitted event frames so downstream `PlanarSpacePointBuilder` and `SiteFrameTransformer` resolve UTC-keyed `conditions.db` IOVs causally, and forwards optional `chips.diag` rows keyed by `event_key` onto per-event CSR-partitioned `event.chips.diag` slices (`diag_tbl.EventCount() == ev_tbl.size()`) across multi-batch and exposure-epoch boundaries.

### 2.2 Event Synchronization Invariant (`trigger_id` vs. `sync_id`)
- **Ground truth**: `trigger_id` (`uint32_t`) is latched identically across all ADM boards on every accepted hardware trigger and serves as the canonical `event_key` for `TriggerEventBuilder` (with cross-batch M:1 boundary carry and automatic `run_id` transition flush).
- **Advisory counter**: `dcm_sync_id != adm_sync_id` increments diagnostic warning counters (`kParseErrSyncMismatch`) for DQM trending, **never** discarding valid `trigger_id`-aligned physics frames.

---

## 3. Offline Pedestal Calibration & Mixed 6/8-Chip ADM Thresholding

- **Implementation**: `core/calibration/src/pedestal_fitter.cc` (`FitChannelPedestal`), `core/calibration/src/baseline_extractor.cc`, `core/calibration/src/threshold_builder.cc`.
- **Four-Stage Robust Pedestal Estimator**:
  1. **Exact Median & MAD Seeding**:
     $$m_0 = \text{median}(x_1, \dots, x_N), \qquad \sigma_{\text{MAD}} = 1.4826 \cdot \text{median}(|x_i - m_0|)$$
  2. **Adaptive Local Histogram**: Bins samples within $[m_0 - 4\sigma_{\text{MAD}},\, m_0 + 4\sigma_{\text{MAD}}]$ with bin width $\Delta x \ge 1.0\text{ ADC}$.
  3. **Two-Pass Weighted Log-Parabolic Fit (Guo 2011) + $3\times 3$ Levenberg–Marquardt Refinement**:
     - Fits $\ln y_k = a + b u_k + c u_k^2$ in normalized coordinates $u_k = (x_k - m_0)/\sigma_{\text{MAD}}$ with peak-focused weights $w_k = y_k^2$ (`Pass 1`) and $w_k = \hat{y}_k^2$ (`Pass 2`), naturally suppressing 5% HV-on cosmic left tails without hard-clipping artifacts.
     - Refines $(A, \mu, \sigma)$ via damped $3\times 3$ Levenberg–Marquardt iterations (`Solve3x3`). When bin width is coarse relative to ultra-narrow electronic noise ($\Delta x > 0.5\,\hat{\sigma}$), applies conservative half-Sheppard variance deconvolution ($\Delta x^2 / 24$).
  4. **$3\sigma$-Clipped Moment Fallback**: For low-statistics channels ($64 \le N < 200$), computes the $3\sigma$-truncated mean/variance with Gaussian truncation consistency factor `1.0136`.
- **Mixed 6-Chip / 8-Chip ADM Physical Channel Guard (`ChannelMap::IsPhysicalChannel`)**:
  - Stations mixing 6-chip ADMs (`768 ch`, e.g. `0.4×384` or `1.0×384`) and 8-chip ADMs (`1,024 ch`, `0.8×512`) declare `chips_per_adm_list` in `channel_map_meta.schema.json`. Both `BaselineExtractor` and `ThresholdBuilder` query `channel_map->IsPhysicalChannel(adm, chip, ch)` so `daq_th.csv` never emits hardware thresholds for non-existent chips `6..7` on 6-chip ADMs.

---

## 4. Real-Time Channel Signal Extraction (`Preprocess`)

### 4.1 `PedestalSubtractor`
- **Implementation**: `core/preprocess/src/stages/pedestal_subtractor.cc`.
- For negative-polarity Micromegas strip signals:
  $$s_i = \mu_{\text{ped}}(e_i) - \text{ADC}_i, \qquad \text{S/N}_i = \frac{s_i}{\max(\sigma_{\text{ped}}(e_i),\, 0.5)}$$
  Masked or bad channels receive `kCalibFlagMasked` and uncalibrated fallback channels (`default_pedestal = 16384.0`, `default_sigma = 250.0`) receive `kCalibFlagPedFallback`, propagated through `StripHit::calib_flags -> Cluster1D::calib_flags -> EventHeader::event_status (kEventStatusPedFallback)` so `calibration_health_qc` evaluates fallback coverage on both ReadoutDepot and EventDepot frames.
- **Non-Blocking ADC Rail-Saturation Tag (`kCalibFlagAdcSaturated`)**: Samples hitting the front-end ADC rail (e.g., `adc_signed <= 1` at the ADAS1128 `0x0000` negative rail on large Micromegas pulses) receive `kCalibFlagAdcSaturated` (propagated to `StripHit::calib_flags` and `Cluster1D::calib_flags`, plus stage gauge `adc_saturated_digis`). This tag is **purely observational** for energy-loss (`dE/dx`) spectroscopy stratification — downstream zero-suppression, clustering, spacepoint building, 3D track reconstruction, flux/count observables, and `Muon::Qc` usability gates NEVER reject or penalize saturated hits/clusters.

### 4.2 `CommonModeFilter` (Two-Pass Clipped Estimator with Dense-Occupancy Guard)
- **Implementation**: `core/preprocess/src/stages/common_mode_filter.cc`.
- **Dense-Occupancy Gate (`mode = "dense_only"`, `min_chip_occupancy = 96`)**: Executes common-mode subtraction on `(event_key, adm, chip)` **if and only if** unmasked transmitted channels satisfy $N_{\text{occ}} \ge 96$. On hardware-zero-suppressed sparse frames ($N_{\text{occ}} \sim 1\text{--}6$), `CommonModeFilter` is an exact no-op (preventing muon signals from being subtracted as baseline). Coherent burst telemetry (`coherent_burst_count`, `cm_shift_rms_adc`) is gated on calibrated pedestals (`!kCalibFlagPedFallback`) and non-DUT tracker layers so uncalibrated fallback or dense `neg10sigma` DUT chips never trigger false burst alarms.
- **Two-Pass Estimator**: Pass 1 unclipped chip median $m_0$, followed by Pass 2 baseline mean over $|s_i - m_0| \le 3.5\,\sigma_{\text{ped},i}$.

### 4.3 `GasGainNormalizer` (Hardware `0x82 REG0[7:0]` Auto-Gain, Per-Layer Reference Mesh HV & Townsend Normalization)
- **Implementation**: `core/preprocess/src/stages/gas_gain_normalizer.cc`, `core/edm/include/muon/edm/readout_edm.hh` (`ExtractValidAdas1128Reg0GainCode`).
- **Electronic Charge, WireFx3 `0x82` `REG0[7:0]` Auto-Derivation & Relative Gain Scale**:
  - Nominal `PlanarChannelMap::adc_fc_per_lsb` converts ADAS1128 signed deltas using $F \cdot k_{\text{ADAS}}$ (`kAdas1128FcCoeffPerGainCode = 2.048 * 0.15492e-3 = 3.1727616e-4 fC/(ADC·LSB)` per unit gain code $F \in [1, 255]$, identical in Word Mode `REG0[8]=1` and Byte Mode `REG0[8]=0`).
  - When optional input `chips.diag` carries a valid `0x82` chip trailer (`crc_ok && error_flags == 0 && has_cr0 && (cr0_raw & 0x600000) == 0 && (cr0_raw & 0xFF) != 0`), `GasGainNormalizer` extracts hardware gain code $F_{\text{hw}} = \text{cr0\_raw} \mathbin{\&} \text{0xFF}$, exports `observed_adc_gain_code_f` and `reg0_gain_mismatch_digis` telemetry gauges whenever $F_{\text{hw}} \ne 0$, and (when `auto_scale_reg0_gain = true`, default) scales `d.charge_fc` with $k_{\text{fC/ADC,hw}} = F_{\text{hw}} \cdot 3.1727616 \times 10^{-4}\text{ fC/LSB}$ (falling back unchanged to nominal `adc_fc_per_lsb` when `0x82` is absent).
  - Optional `gain_csv` supplies multiplicative per-channel equalization scale $c_i = 1 / g_c$ (default `1.0`).
- **Per-Layer Environmental Townsend Factor**:
  - Different detector variants in a mixed stack operate at distinct nominal mesh voltages $V_{\text{ref},l}$ (e.g., `820 V` on `0.4 mm` pitch vs `880 V` on `1.6 mm` pitch, sourced per layer from `DetectorGeometry::ref_mesh_hv_v` / `LayerTuningProfile`):
    $$\frac{\rho}{\rho_{\text{ref}}} = \frac{P_{\text{amb}} + P_{\text{gauge}}}{P_{\text{ref}}} \cdot \frac{T_{\text{ref,K}}}{T_{\text{box,K}}}, \qquad G_{\text{Townsend}}(l) = \exp\!\left[\alpha_V \left(V_{\text{mesh},l} - V_{\text{ref},l}\right) - \alpha_\rho \left(\frac{\rho}{\rho_{\text{ref}}} - 1\right)\right]$$
    with $T_{\text{ref}} = 25.0^\circ\text{C}$, $P_{\text{ref}} = 101.325\text{ kPa}$, $\alpha_V = 0.022\text{ V}^{-1}$, $\alpha_\rho = 6.5$. Collected charge is stabilized by **dividing** by $G_{\text{Townsend}}(l)$:
    $$q_i\text{ [fC]} = s_i \cdot \frac{c_i}{G_{\text{Townsend}}(l)} \cdot k_{\text{fC/ADC}}(l)$$

### 4.4 `ZeroSuppressor` (Per-Layer Seed/Neighbor Hysteresis & Hot-Strip Quarantine)
- **Implementation**: `core/preprocess/src/stages/zero_suppressor.cc`.
- **Per-Chip Sparse vs. Dense Occupancy Gating (`dense_chip_occupancy = 96`)**: Computes per-`(event_key, chip)` occupancy so dense un-zero-suppressed chips ($N_{\text{occ}} \ge 96$, e.g., `0x0F` baselines and `neg10sigma` DUTs) always enforce full `seed_sn / neighbor_sn` suppression, while uncalibrated hardware-sparse `0x0B` chips ($N_{\text{occ}} < 96 \land \text{kCalibFlagPedFallback}$) cap effective thresholds at `(min(seed_sn, 2.5), min(neighbor_sn, 1.5))` against `default_sigma = 250.0` so real lower-Landau cosmic hits on `0.4×384` and `1.6×256` detectors are preserved without destructive double-zero-suppression.
- **Per-Layer Thresholds**: Defaults to global `(seed_sn, neighbor_sn, min_signal_adc)` (`3.0, 2.0, 20.0` in `T1_standard_muon.toml`) with automatic per-layer overrides from `ConditionsBundle::layer_tuning`:
  - **Seed hit** (`kCalibFlagSeed`): $\text{S/N}_i \ge \text{seed\_sn}_l$ and $s_i \ge s_{\min,l}$.
  - **Adjacent neighbor hit**: $\text{S/N}_i \ge \text{neighbor\_sn}_l$ and $s_i > 0$ (no minimum ADC floor on diffused neighbor tails, preserving flank strips for accurate centroiding; unconnected channels are never rescued).
  - **Three-Stage Hot-Strip Masking & Quarantine**:
    1. **Forensic visibility (default OFF)**: `hot_strip_occupancy_limit` defaults to `0.0` in offline CLI/topologies so `StripHealthQc` exposes offending hot strips in `QcReport::hot_strips` (with `(layer, axis, strip, occupancy, count, adm, chip, ch)` and `--emit-hot-mask <csv>`).
    2. **Explicit deterministic masking (`--hot-mask` / `conditions.hot_mask`)**: Accepts a CSV file (`layer,axis,strip` or `adm,chip,ch`) or inline comma-separated `layer:X|Y:strip[-strip]` / `adm:chip:ch` tokens; masked channels are dropped from event 0 across seeds, neighbors, and dynamic occupancy counting.
    3. **Dynamic Hot-Strip Quarantine (24×7 headless)**: When `hot_strip_occupancy_limit > 0` (e.g., `--hot-strip-occ-limit 0.05`), tracks per-channel seed occupancy after `hot_strip_min_events` (default `100`) while excluding coherent EMI burst events (`>= coherent_burst_seed_threshold` seeds in one event) so transient blast/EMI spikes never falsely quarantine healthy strips.

---

## 5. Mixed Detector Variants, Multi-Pitch Clustering & Spatial Resolution

### 5.1 Supported Detector Variants & Hybrid Stack Architecture
`MuonCore` natively supports homogeneous and mixed-variant detector stacks within a single station:

| Variant ID | Subdetector Kind | Strip Pitch | Strips / Plane | Active Area | Chips / ADM (X+Y) | Typical Use |
|---|---|---|---|---|---|---|
| `mm_0p4_384` | `planar_strip` (`0`) | `0.4 mm` | `384` | `153.6 × 153.6 mm²` | `6` (`768 ch`) | High-resolution tracker (`150test`) |
| `mm_0p8_512` | `planar_strip` (`0`) | `0.8 mm` | `512` | `409.6 × 409.6 mm²` | `8` (`1,024 ch`) | Fine-pitch 400 mm muography module |
| `mm_1p0_384` | `planar_strip` (`0`) | `1.0 mm` | `384` | `384.0 × 384.0 mm²` | `6` (`768 ch`) | Medium-pitch 384 mm module |
| `mm_1p6_256` | `planar_strip` (`0`) | `1.6 mm` | `256` | `409.6 × 409.6 mm²` | `4–6` (`512–768 ch`) | Standard `shentie` / `nankeda` 400 mm |
| `tpc_minimal` | `tpc_pad` (`1`) | Configurable | Configurable | Configurable | Drift-time + pad | Minimal TPC EDM/recon extension |

- **Non-Monotonic-$Z$ Stacks**: Real mixed testbenches (e.g., `legacy/config/150test/fullsys` with layers `0..2 = 0.4×384` at $Z = [-70, 0, +70]\text{ mm}$ and layer `3 = 1.6×256` at $Z = -174.3\text{ mm}$) are handled without assuming layer index order equals vertical $Z$ order.
- **Explicit Per-Layer Roles (`tracker`, `dut`, `disabled`)**: `DetectorGeometry` (`detector_geometry.schema.json`, `LayerRole::kTracker` default vs `LayerRole::kDut` vs `LayerRole::kDisabled`, TOML `[conditions] dut_layers` / `disabled_layers`, and `--dut-layers` / `--disable-layers` CLI overrides) separates reference-telescope layers from single-layer Device-Under-Test (DUT) layers (`T9_dut_calibration_bench.toml` + `dut_calibration_bench.toml`) and disabled/HV-off layers (enabling clean degraded $N-1$ tracking such as 2-layer Mid+Bot readout while excluding disabled layers from SpacePoint building, track fitting, burst gating, QC hot-strip/efficiency checks, and DUT calibration):
  - **Unbiased Reference Tracking**: All four track fitters (`exclude_dut_layers = true` default) fit reference tracks strictly on `tracker` layers so DUT HV-off (`baseline_hv_swap`), low gain, noise, or initial misalignment never drops or biases reference tracks.
  - **4-DOF DUT Pose Alignment (`CosmicTrackAligner`)**: When `dut` layers are present, all `tracker` layers are pinned in translation and rotation while each `dut` layer solves 4-DOF `(dx, dy, dz, dphi)` directly from unbiased extrapolated reference residuals.
  - **Mixed-Aperture Guards**: `LayerParameterTuner` (`T1`) never trims un-illuminated outer strips on `dut` or aperture-shadowed layers, and `PlaneClusterQc` normalizes by effective illuminated overlap area (and evaluates balance over `tracker` layers when `dut` layers exist) instead of dividing a shadowed `409.6 mm` chamber by `(409.6/153.6)^2 = 7.11`.
- **Hybrid Planar + TPC Bitmask Isolation (`track_fit_math.cc:32-44`)**: `LayerBitFor(SpacePoint)` maps `kPlanarStrip` layers to bits `0..15` and `kTpcPad` / `kPixel` layers to bits `16..63`, preventing layer-0 bitmask collisions in hybrid planar+TPC telescopes.

### 5.2 `StripClusterFinder` & `ClusterCentroidFitter`
- **`StripClusterFinder` (`core/recon/src/planar/strip_cluster_finder.cc`)**:
  - Sorts hits by `(event_key, layer, axis, strip)` (supporting multi-digit layer specs in `dead_strips`), enforces `max_plane_hits = 64`, bridges single-strip gaps **only** across known dead/masked strips (`gap_policy = "masked_only"`), and splits two-peak clusters at deep valleys ($q_v < 0.5\min(q_{p_1}, q_{p_2})$) with proportional valley-strip charge sharing (`share_valley_strip = true`).
- **`ClusterCentroidFitter` (`core/recon/src/planar/cluster_centroid_fitter.cc`)**:
  - **Awes Logarithmic Weighting** (Awes et al., 1992; per-layer tunable `log_w0`, default `4.5`):
    $$w_k = \max\!\left(0,\; w_{0,l} + \ln\!\frac{q_k}{Q_{\text{tot}}}\right), \qquad \bar{s}_{\text{log}} = \frac{\sum_k w_k s_k}{\sum_k w_k}$$
    damping $\delta$-ray flank asymmetry (`-29.9%` Layer-1 LOO residual MAD improvement on `shentie-device-3` over unweighted COG).
  - **Dimensionless Pitch-Normalized Spatial Resolution Model**:
    Let transverse diffusion scale be $\sigma_{\text{diff}}(d_{\text{gap}}) = 0.42\text{ mm}\sqrt{d_{\text{gap}} / 5.0\text{ mm}}$ and dimensionless diffusion-to-pitch ratio $\rho = \sigma_{\text{diff}} / p$. Base single-plane resolution $\sigma_{\text{base}}(p, d_{\text{gap}}, N_s, \text{S/N})$ scales continuously from coarse quantization ($\rho \ll 0.5$, e.g. `1.6 mm` pitch where 2-strip thresholded discretization gives `0.58 mm` and 3-strip optimal sharing gives `0.49 mm`) to fine multi-strip charge sharing ($\rho \gtrsim 0.5$, e.g. `0.4 mm` pitch where $N_s \sim 3\text{--}5$ achieves `~0.11–0.14 mm`), multiplied by per-layer `pos_sigma_scale` from `LayerTuningProfile`.
- **Pluggable Clustering Alternatives (`libmuon_clustering_plugins.so`)**:
  - `MathiesonPeakClusterFinder`: Gatti–Mathieson EM multi-peak deconvolution with pitch- and gap-scaled $K_{2,\text{strip}} = K_{2,\text{ref}}\,(p / 1.6\text{ mm})\sqrt{5.0\text{ mm} / d_{\text{gap}}}$ and unbiased $K=1$ direct centroiding.
  - `BelauEtaCentroidFitter`: Precomputed per-`(layer, axis)` Gaussian-diffusion $\eta = q_R / (q_L + q_R)$ S-curve lookup table + `pos_sigma_scale`.
  - `GaussianParabolaCentroidFitter`: 3-strip logarithmic Gaussian parabola interpolation + `pos_sigma_scale`.

---

## 6. Three-Zone Spatial Apertures & `PlanarSpacePointBuilder`

### 6.1 Retirement of Arbitrary `[-200, +200] mm` Hit-Range -> Three Physical Zones
Unconstrained (`enforce_hitrange = false`) profiling of real `409.6 mm` Micromegas data (`256 × 1.6 mm = [-204.8, +204.8] mm`) proved that the legacy hard-coded `[-200, +200] mm` cut arbitrarily clipped 3 live strips on every edge (`-1.56%` loss of real 6-plane muons) while still failing to exclude the `~15 mm` perimeter drift-frame E-field distortion zone during alignment—and was completely invalid for `153.6 mm` (`0.4×384`) or `384.0 mm` (`1.0×384`) layers.

`DetectorGeometry` (`detector_geometry.hh:35-80`) therefore maintains **three nested per-layer 2D boxes (`Box2dMm`)** in local plane coordinates, automatically computed from `(n_strips, pitch, offset, drift_gap_mm)` and refinable via `LayerTuningProfile`:

1. **`readout_box_mm` (Active Physical Readout Envelope)**:
   - Spans the full active unmasked strip envelope (e.g. `[-204.8, +204.8] mm` on `1.6×256`; `[-76.8, +76.8] mm` on `0.4×384`).
   - Enforced by **`PlanarSpacePointBuilder::WithinReadoutBox`** so every live outer-strip hit participates in full-plane tracking.
2. **`fiducial_box_mm` (50% Efficiency Missing-Plane Extrapolation Aperture)**:
   - Inset from `readout_box_mm` by $\max(1.5\,p,\, 0.5\,d_{\text{gap}})$ (e.g. `[-202.3, +202.3] mm` on `1.6×256`).
   - Enforced by **`CheckMissingPlaneFiducial`** in all track fitters so a track missing one plane must extrapolate strictly inside the active gas volume on the unmeasured axis.
3. **`calib_core_box_mm` (Undistorted Drift-Field Calibration Core)**:
   - Inset from `fiducial_box_mm` by $\max(15.0\text{ mm},\, 3.0\,d_{\text{gap}})$ (e.g. `[-187.3, +187.3] mm` on `1.6×256`).
   - Enforced by **`CosmicTrackAligner`** and **`TagAndProbeEfficiencyQc`** so perimeter electric-field inward pull and geometric edge roll-off never bias alignment parameters or plateau efficiency metrics.

### 6.2 `PlanarSpacePointBuilder`
- **Implementation**: `core/recon/src/planar/planar_space_point_builder.cc`.
- Ranks candidate `(ix, iy)` 2D pairs by avalanche charge-sharing consistency $\text{cost}(i_x, i_y) = (i_x + i_y) + 1.5\frac{|Q_x - Q_y|}{Q_x + Q_y} + 0.25|i_x - i_y|$, filters by `WithinReadoutBox`, populates `x_max_sn`, `y_max_sn`, `plane_cluster_mult`, applies `alignment_mode` (`"full_3d"`, `"offset_only_2d"`, `"base_survey_only"`, or `"off"`), and emits exact 1D projected `SpacePoint`s (`meas_angle_rad`, `meas_sigma_mm`).

---

## 7. Track Reconstruction, Fiducial 5-of-6 Rescue & Two-Tier Combinatorial Selection

### 7.1 Coupled 3D (`RansacWeightedTrackFitter`, `LinearTrackFitter`) & Decoupled 2D (`libmuon_track_fit_2d_plugin.so`)
- **Coupled $4\times 4$ 3D WLS (`track_fit_math.cc`)**: Parameterizes $\mathbf{r}(z) = (x_0 + k_x z,\, y_0 + k_y z)^T$, enforces strict 1-measurement-per-`(layer, axis)` uniqueness (`best_2d` preferred over 1D fallback), and performs a 2-pass coupled $4\times 4$ Gauss–Jordan WLS fit incorporating $3\times 3$ rotated layer covariances ($\sigma_z = 0.15\text{ mm}$ for fine-pitch $\le 0.9\text{ mm}$ chambers, `0.50 mm` for coarse pitch), longitudinal drift-gap ionization broadening $k^2(\text{cov}_{zz} + c_{\text{drift},l}^2)$ ($c_{\text{drift}} = 0.25\text{ mm/slope}$ for `0.4x384`, `0.38 mm/slope` for `0.8x512`, `0.116 * d_gap = 0.58 mm/slope` for coarse `1.6x256`), and multiple Coulomb scattering $\sigma_{\text{MCS},l}^2$ (`0.05 mm` for `0.4x384`, `0.15 mm` for coarse pitch).
- **Decoupled 2D Plugin (`T7_planar_2d_offset_only.toml`)**: `Decoupled2dLinearTrackFitter` and `Decoupled2dRansacTrackFitter` solve independent $2\times 2$ WLS lines with identical 2-pass drift/MCS broadening, 3-zone `fiducial_box_mm` checks, and `ITrackQualityScorer` gating.
- **4-$\pi$ World Frame (`SiteFrameTransformer`)**: Rotates unit direction vectors across the full $4\pi$ sphere and propagates $4\times 4$ ray–plane Jacobian covariances.

### 7.2 Physics of `"Fiducial 5-of-6"` Tracks & the HV-Off Negative-Control Paradox
- **Definition**: On an $N$-layer X–Y telescope ($2N$ planes; 6 planes for $N=3$), 4 track parameters leave $\nu = 5 - 4 = 1$ degree of freedom when one plane misses (`(quality_flags & kTrackMissingPlane) != 0`). `"Fiducial"` means the fitted trajectory $(x(z_l), y(z_l))$ transformed via `GlobalToLocalMm` lies inside `fiducial_box_mm` on **all layers, including the unmeasured orthogonal axis**, distinguishing true internal single-plane inefficiency ($\approx 6\epsilon^5(1-\epsilon)$) from steep 2-layer muons that exited the side of the detector.
- **Resolving the Single-Layer HV-Off Paradox (`seg_0002`, L0 HV = 0 V)**: Under a 2-layer hardware trigger (`L1 & L2`), real cosmic muons traverse `L1` and `L2` at $\sim 12\text{ Hz}$. Although `L0` has zero gas amplification, random $3\sigma$ single-strip electronic noise hits on `L0X` or `L0Y` occasionally fall inside the `±4 mm` 1D RANSAC road of the `L1–L2` track, creating fake 5-of-6 candidates unless gated by joint track–cluster ionization evidence.

### 7.3 Two-Tier Combinatorial Track Quality Selection (`ITrackQualityScorer`)
All four track fitters evaluate `ExtractTrackQualityFeatures` (`core/recon/src/track_quality_scorer.cc`), which normalizes charges by per-layer `mpv_charge_fc` ($Q_{\text{mpv},l}$) and strip counts by `ExpectedNormalIncidenceStrips(pitch_mm, drift_gap_mm) * sec(theta_proj)` so cuts and learned weights transfer invariantly across `0.4 / 0.8 / 1.0 / 1.6 mm` pitches:

1. **Tier 1 — Predictable, Explainable Analytical Baseline (`quality_scorer = "analytic_baseline"`, default in `T1_standard_muon.toml`)**:
   - **Full-Plane Tracks ($\nu = 2N - 4$)**: Calibrated upper-tail probability gate $\chi^2 \le \chi^2_{p=10^{-3}}(\nu)$ (`13.82` for $\nu=2$) and rejection of double-pedestal-tail 2D noise pairs ($Q_{\text{sum}}/Q_{\text{mpv}} < 0.35 \land N_{s,x}+N_{s,y} \le 2 \land \text{S/N}_{\max} < 4.5$).
   - **Single-Missing-Plane Rescue Tracks ($\nu = 2N - 5$)**: Requires `min_inward_margin_mm >= 0` (`fiducial_box_mm`), $\chi^2 \le \chi^2_{p=10^{-2}}(\nu)$ (`6.63` for $\nu=1$), non-burst 1D plane multiplicity (`plane_mult_1d <= 6`), 2D anchor avalanche integrity ($Q_{\min}/Q_{\text{mpv}} \ge 0.28$, $\sum Q_{\min}/Q_{\text{mpv}} \ge 0.72$, $|Q_x - Q_y|/(Q_x + Q_y) \le 0.78$), and 1D rescue avalanche ionization ($(N_s \ge 1.25\,N_{\text{exp}} \land Q_{1\text{D}}/Q_{\text{mpv}} \ge 0.45 \land \text{S/N} \ge 4.8) \lor (Q_{1\text{D}}/Q_{\text{mpv}} \ge 0.68 \land \text{S/N} \ge 6.8)$).
2. **Tier 2 — Advanced Multivariate Pattern-Recognition Plugin (`T8_advanced_mva_muon.toml` + `libmuon_mva_recon_plugin.so`)**:
   - **Zero external ML runtime (`ADR-019`)**: Deterministic `constexpr` weights (`mva_weights_generated.hh`) trained on unbiased data-driven signal (axis-masked real 6-of-6 cosmic tracks) vs pure hardware background (`seg_0002` L0-HV-OFF 5-of-6 noise pickups) over a **10D dimensionless variant-normalized feature space**:
     `[0] ln_q_ratio`, `[1] ln_sn1`, `[2] ns_excess`, `[3] ln_pm1`, `[4] ln_qamin`, `[5] ln_qa_bal`, `[6] max_asym`, `[7] ns2d_corr`, `[8] ln_chi2`, `[9] edge_pen_mm = max(0, 7.6 - inward_margin_mm)`.
   - Guarded by hard physical pre-gates (`fiducial_box_mm`, $\chi^2_{p=10^{-2}}$, `plane_mult_1d <= 8`) and auto-loaded dynamically whenever requested by `quality_scorer` or a `LayerTuningProfile` IOV:
     - **`gbdt_phys` (Recommended MVA Default)**: Histogram Gradient Boosted Decision Trees (`87.5%` true 5-of-6 retention @ `99.22%` L0-HV-OFF fake rejection).
     - **`mlp_phys`**: Compact `[10 -> 16 -> 8 -> 1]` ReLU neural network (`89.1%` retention @ `99.22%` HV-off rejection).
     - **`svd_qda`**: Whitened SVD Quadratic Discriminant Analysis log-likelihood ratio (`65.4%` retention @ `99.22%` HV-off rejection).
3. **Three User-Selectable Working-Point Deployment Policies (`TrackWorkingPointEvaluator` & `TrackQualityFlags`)**:
   - Every emitted `Track` carries self-describing working-point bitmasks in `Track::quality_flags` (`kTrackMissingPlane = 1<<0`, `kTrackPassTier1Tight = 1<<1`, `kTrackPassTier2Mva = 1<<2`, `kTrackPassStabilityGuard = 1<<3`), filterable offline via `muon-pipe export --working-point all|tight|mva|mva_guarded` and summarized in `Muon::Qc` (`tracks_tier1_tight`, `tracks_tier2_mva`, `tracks_tier2_guarded`):
     - **Policy 1 — Parallel Dual Working Points (`quality_scorer = "dual_working_points"`, `T11_dual_working_point_muon.toml`)**: Evaluates `analytic_baseline` and `gbdt_phys` (plus the stability guard) inside a single RANSAC pass using `(n_planes, passes_tier1, passes_event_occupancy, n_sels, -rmse)` ranking—achieving `100.0%` bit-exact Tier-1 parity and `99.7–100.0%` MVA parity without duplicating `6-of-6` storage—and publishes two dedicated online StateBus track streams (`pipeline/tracks/tight` and `pipeline/tracks/mva`, alongside `pipeline/tracks`) in `muon_online_pipe`.
     - **Policy 2 — Conservative Tier-1 Baseline (`quality_scorer = "analytic_baseline"`, `T1_standard_muon.toml`)**: Single-stream analytical cuts only.
     - **Policy 3 — Occupancy & Regime-Guarded MVA (`quality_scorer = "gbdt_phys_guarded"`, `T12_guarded_mva_muon.toml`)**: Single-stream `gbdt_phys` protected by (A) per-event coherent-burst occupancy (`plane_mult_1d <= 6`, `max_plane_mult <= 16`, `n_2d_anchors <= 16 * min_layers`) and (B) an oscillation-free open-loop sliding-window `mva_six_plane_fraction` hysteresis monitor (`0.75` trip / `0.78` recovery over `128` MVA events, plus `>= 6`-track startup storm check), retaining `+4.1–5.0%` cosmic muon gain on clean runs (`S06`, `S08`, `S15`) while suppressing `99.5–99.7%` of 5-plane combinatorial inflation during shaker (`S33`) and isotropic noise-burst (`S39`) storms and keeping `0` fake tracks on HV-off controls (`S05`, `S37`).

---

## 8. Rate Forensics, Alignment Lifecycle, 5-Stage Tuning & Modular `Muon::Qc`

### 8.1 First-Principles Cosmic-Ray Rate Verification & `legacy/muon_tools/rate_estimate` Audit
- **First-Principles Geometric Acceptance**: For a horizontal 3-layer `409.6 × 409.6 mm²` stack spanning $H = z_{\max} - z_{\min} = 297\text{--}300\text{ mm}$, integrating the PDG / EcoMug sea-level muon intensity $I(\theta) = I_0 \cos^2\theta$ ($I_{\text{int}} \approx 168\text{ m}^{-2}\text{s}^{-1}$) over the exact overlapping-rectangle differential aperture:
  $$R_{\text{geom}} = \int_0^{2\pi}\!\!d\phi \int_0^{\pi/2}\!\!d\theta\; I_0 \cos^3\theta \sin\theta \max(0,\, W_x - H\tan\theta|\cos\phi|)\max(0,\, W_y - H\tan\theta|\sin\phi|) \approx 9.85\text{ Hz}$$
  Weighted by measured Tag-and-Probe layer efficiencies ($\epsilon_{6\text{P}} \approx 0.86\text{--}0.91$, plus binomial 5-of-6 recovery), the observed steady-state open-sky rate of **`8.8–9.3 Hz`** is in quantitative agreement with sea-level cosmic-ray physics.
- **Forensic Audit of `legacy/muon_tools/rate_estimate`**: Source inspection revealed that `rate_estimate` defaulted its CLI inclination parameter `--angle` to **`55°` (tilted borehole pose, predicting `3.63 Hz`)** rather than `0°` horizontal zenith (`9.85 Hz`), and lacked `t >= 0` forward-ray checks. At `--angle 0`, `rate_estimate` agrees with the first-principles `~9.85 Hz` horizontal ceiling.

### 8.2 Calibration-Scoped Alignment (`CosmicTrackAligner`) & `"stage_for_approval"` Policy
- **Implementation**: `core/recon/src/cosmic_track_aligner.cc`, `core/calibration/src/alignment_calibrator.cc` (`muon-pipe align`).
- **Nominal Mechanical Base Survey & Physical $Z$-Extremum Gauge Pinning**:
  - `DetectorGeometry::LoadFromLegacySiteDir` intentionally ignores legacy `alignmentbase.{csv,txt}` and `rotatebase.{csv,txt}` (which can hold stale or wrong-convention legacy alignment numbers) so every station starts from clean nominal mechanical geometry (`alignment_params = 0`, `rotation_3x3 = I`), and v3 `CosmicTrackAligner` (`detector_alignment` IOV) is the sole authoritative internal alignment.
  - Selects strictly 1-per-layer full-plane tracks inside `calib_core_box_mm` using a **multi-pass coarse-to-fine schedule**: when an active non-zero `planar.alignment` is present (and `--from-base-survey` is not set), `AlignmentCalibrator` auto-seeds `SE(2) × R_z` fine refinement from the active alignment (falling back to cold-start `base_survey_only` if refinement fails to compose) and preserves converged posterior `sigma_*` without $\sqrt{K}$ quadrature inflation. On cold-start (`--from-base-survey` or zero alignment), Pass 1 runs on `alignment_mode = "base_survey_only"` (strictly stripping active `planar.alignment` translations and rotations; `10 mm` road, charge-prioritized SpacePoints so multi-mm mechanical shifts like `-3.2 mm` are captured without crosstalk-satellite trapping), followed by fine Pass 2..3 re-collection on the coarse-aligned geometry (`5 mm` road, exact closest-inlier selection + full track-fit effective variance $\text{cov} + \sigma_{\text{MCS}}^2 + k^2(\text{cov}_{zz} + c_{\text{drift}}^2)$) composed in $\text{SE}(2) \times \mathbb{R}_z$, weak-mode twist regularization, and a 3-step core-median translation polish that suppresses asymmetric $\delta$-ray / crosstalk tail bias.
  - Pins the **physical $Z$-extremum layers** $l_{\min} = \arg\min_l z_l$ and $l_{\max} = \arg\max_l z_l$ in translation and $l_{\min}$ in rotation—eliminating the 4 Galilean parallel-plane weak modes even on non-monotonic-$Z$ stacks (`150test/fullsys`).
  - **Auto $N$-Layer Full-Plane Tracking**: `RansacWeightedTrackFitter` and `LinearTrackFitter` default `min_layers` to `DetectorGeometry::TrackerLayerCount()` (when unset in TOML), preventing 3-of-4 partial noise tracks from drowning out 4-of-4 full tracks on 4-layer stations (`nankeda`, with dedicated `core/configs/topologies/T10_4layer_muon.toml`).
  - **Physical Mounting Pose Precedence**: World-frame transformation (`SiteFrameTransformer`) and tilt-aware angular acceptance (`AngularExposureQc`) resolve physical station rotation `(roll_deg, pitch_deg, yaw_deg)` in strict precedence order:
    1. `station_extrinsics` IOV in `conditions.db` (`site_pose_6dof` / `site_rotation_deg`, published via `muon-pipe publish-pose --conditions-db <dir> --mount-rotation roll,pitch,yaw`)
    2. Explicit CLI `--mount-rotation roll,pitch,yaw` (`muon-pipe run|export|qc|align|tune`) or TOML `[conditions] mount_rotation_deg = [roll, pitch, yaw]`
    3. `DetectorGeometry` JSON `site_rotation_deg` / legacy `system.json` `geometry.rotation` (fallback; never trusted when physically tilted/vertical).
  - Promotion to `conditions.db` (`geometry_epoch_id`) requires passing all 6 `EvaluateAlignmentShadowCanary` gates.
- **Online Instrument Policy (`CampaignConfig.alignment_policy = "stage_for_approval"`)**:
  - On post-`pose.tilt_shifted` or post-`vibration.shock_detected` settling (or `live_qc` `RECALIBRATION_NEEDED`), `InstrumentCoordinator` stages an alignment recalibration alert (`muon.instrument.alignment_recalibration_needed`) for operator approval via `RunCalibration(kind="alignment")` (`muonctl calibrate --kind alignment` or Web UI), or promotes automatically when configured to `"auto_shadow_canary"`.

### 8.3 Dedicated 5-Stage Offline/Testbench Parameter Tuning (`muon-pipe tune`)
Executed via `RunOfflineLayerParameterTuning` (`core/calibration/src/layer_parameter_tuner.cc`) to commission new or mixed-variant detector stacks into an immutable `layer_tuning_profile` IOV:
1. **`T1` — Unconstrained 3-Zone Spatial Profiling**: Runs with `enforce_hitrange = false` on 1-per-layer full-plane inliers to verify live strip boundaries (`readout_box_mm`, trimming only if $\ge 4$ outer strips are dead), `fiducial_box_mm`, and `calib_core_box_mm`, alongside $N$-layer 2D Tag-and-Probe efficiency (`tag_probe_eff_x/y`).
2. **`T2` — Per-Layer Core Landau MPV Calibration**: Estimates normal-incidence-corrected ($\div \sec\theta$) avalanche MPV $Q_{\text{mpv},l} \approx \text{median}(Q_{\text{core},l}) / 1.18$ inside `calib_core_box_mm`.
3. **`T3` — Homogeneous Idempotent Studentized Pull Variance Calibration**: Computes 1-per-layer algebraic studentized pull widths $\sigma_{\text{MAD}}(p_{l,x}), \sigma_{\text{MAD}}(p_{l,y})$ and updates `pos_sigma_scale`, `mcs_sigma_mm`, and `drift_broadening_mm_per_slope` homogeneously by `0.5 * (mad_x + mad_y)` so all detector pitches (`0.4 / 0.8 / 1.0 / 1.6 mm`) converge idempotently to $\sigma_{\text{MAD}}(p) \approx 1.00$.
4. **`T4` — HV-Off Negative-Control Fake-Track Audit**: Re-runs the candidate `Response(1)` override on an optional HV-off / single-layer-HV-off capture (`--negative-control-input` / `--neg-control`) to measure fake tracks per event under the newly tuned response.
5. **`T5` — Qualification Gate, Acyclic `Align(*) -> Response(*)` Closure & IOV Publication (`TD-QUAL-20`, `TD-QUAL-27`)**: Requires sufficient full-plane statistics (`>= min_tracks`) and negative-control fake rate `< 0.005` tracks/event, populates binomial Tag-and-Probe `sigma_eff`, and when `polish_alignment = true` (`--align-polish` default when writing `--out-candidate`, `--out-alignment`, or an output directory), commits polished `Align(*)` **first** (using in-memory `Response(1)` override), conditionally refreshes LOO pull variance if `Align(*)` shifted `> 25 um` or `> 0.10 mrad`, stamps `Response(*)`'s `upstream_conditions["planar.alignment"] = Align(*).sha256`, and commits `Response(*)` **second** into the candidate overlay so studentized `pull_mean` closes near `0` with a strictly acyclic `ADR-029` provenance DAG. `build-thresholds --hot-mask` accepts both inline `adm:chip:ch` tokens and 8-column/3-column hot-mask CSV files emitted by `muon-pipe qc --emit-hot-mask`, recording `hot_strip_overlay_count` in `[calibration.method.solver_params]`.

### 8.4 Unbiased Tag-and-Probe Efficiency & Exact 1-per-Layer Studentized Pulls
1. **Generalized $N$-Layer Sideband-Subtracted Tag-and-Probe (`TagAndProbeEfficiencyQc`)**:
   - Uses clean 1-hit-per-layer collinear tags on the $N - 1$ non-probe layers whose predicted impact on probe layer $l_p$ falls inside `calib_core_box_mm`.
   - Subtracts local annular/1D sideband accidental probability ($r \in [30, 60]\text{ mm}$ vs signal $r \le 15\text{ mm}$):
     $$\hat{\epsilon} = \frac{f_{\text{sig}} - p_{\text{acc}}}{1 - p_{\text{acc}}}$$
     reporting both **2D layer efficiency** (`4P` tag, sensitive to correlated gas-gap/HV losses; `0.000` on HV-off layers) and **single-axis strip efficiency** (`5P` tag, `94.5%–100.0%` on `shentie` steady soak).
2. **Why `RMSE` Is Rayleigh-Distributed & Exact 1-per-Layer Inlier Studentized Pulls (`TrackingStatisticalQc`)**:
   - For a 6-plane line fit ($\nu_x = 1, \nu_y = 1$), $\text{RMSE}_{\text{tot}} = \frac{\sigma}{\sqrt{3}}\sqrt{Z_x^2 + Z_y^2}$ follows a **Rayleigh distribution** (never a zero-mean Gaussian).
   - True statistical verification selects **strictly the single closest 2D inlier SpacePoint per layer** (excluding split-cluster combinatorial ghost pairs) in detector frame and evaluates the exact projected measurement variance including longitudinal $z$-uncertainty and drift/MCS broadening:
     $$\sigma_{\text{eff},x}^2 = \text{cov}_{xx} + \sigma_{\text{MCS},l}^2 + k_x^2(\text{cov}_{zz} + c_{\text{drift},l}^2) - 2 k_x \text{cov}_{xz}, \qquad p_{l,x} = \frac{r_{l,x}}{\sqrt{\sigma_{\text{eff},x}^2 - (H C_\tau H^T)_{ll,x}}}$$
     yielding $p_{l,x}, p_{l,y} \sim \mathcal{N}(0, 1)$, full-plane $\chi^2 \sim \chi^2(\nu=2)$ ($\text{median} = 2\ln 2 = 1.386$), and $p$-value $\sim \text{Uniform}(0, 1)$. For continuous 7×24 online telemetry (`2 Hz` `BuildReport()`), pulls are maintained in independent per-`(layer, axis)` sliding ring buffers (`kPullWindowCap = 10,000`) with sequence-cached single-scratch median/MAD evaluation so post-startup alignment shifts and $\sigma$ drift remain responsive without steady-state heap churn.

### 8.5 Modular Scientific Data Quality Control (`Muon::Qc`)
- **Implementation**: `core/qc/` (`QcEngine`, `QcComponentRegistry`, `QcCollectorSink`), shared identically between offline `muon-pipe qc` and online `muon_online_pipe` (`PipelineMetricsSnapshot.live_qc` + server-side `Boost.Histogram` 1D/2D exports).
- **9 Built-In `IQcComponent`s**: `readout_integrity_qc`, `calibration_health_qc` (observes `digis.zs`/`digis.ped` on ReadoutDepot or `event.clusters` `calib_flags` on EventDepot; checks `pedestal_csv_path` or an actual `"pedestal"` IOV in `conditions_store` so alignment-only DBs emit `kInfo` rather than false `kFail`), `strip_health_qc` (excludes `dut` layers, which are audited by `dut_calibration_qc`), `plane_cluster_qc` (effective overlap area-normalized across mixed-size variants), `tag_and_probe_efficiency_qc` (never masks a statistically significant degraded/dead tracker layer behind low tag counts on other layers), `tracking_statistical_qc` (exports universal target-invariant `track_pull` $\sim \mathcal{N}(0,1)$ over $[-6,+6]\,\sigma$, clean core full-plane 2D avalanche MIP charge `cluster_charge_ontrack` $= \frac{1}{2}(Q_X + Q_Y)\cos\theta$ cancelling 2D X/Y geometric charge-partition anti-correlation $f_X + f_Y = 1$ and ADAS1128 single-strip negative-rail clipping/crosstalk exponential skirts with dynamic `event.chips.diag` / `chips.diag` $16384 \cdot k_{\text{fC/ADC,eff}}$ rail reconciliation + `observed_adc_gain_code_f` / `reg0_gain_mismatch_digis` telemetry without failing `SCIENCE_READY`, companion `cluster_charge_1d_ontrack` per-plane diagnostic, and `on_track_charge_mpv_fc` gain-window gate), `alignment_residual_qc` (`Boost.Histogram` `accumulators::mean<double>` profiles + rotational shear), `angular_exposure_qc` (exact `DetectorGeometry` 2D $90\times 72$ $(\theta_{\text{loc}},\phi_{\text{loc}})$ overlapping-area $\cos\theta_{\text{loc}}$ projection rotated through resolved `station_extrinsics` IOV or `site_rotation_deg` into 15 exact $6^\circ$ world $\cos^2\theta_{\text{world}}$ zenith bins—eliminating $3^\circ\to 5^\circ$ rebinning aliasing—with undirected $>90^\circ$ folding for tilted/vertical mounts), and `dut_calibration_qc` (auto-active when `dut` layers exist: sideband-subtracted 2D/1D efficiency, deconvolved intrinsic DUT spatial resolution $\sigma_{\text{dut}} = \sqrt{\max(0,\, \sigma_{\{res\}}^2 - \langle H_{\text{dut}} C_{\text{tele}} H_{\text{dut}}^T \rangle)}$, cluster multiplicity, Landau MPV, 2D uniformity map, and dead/hot strip counts).
- **7 Declarative TOML Profiles (`core/configs/qc/`) & Universal vs Open-Sky Partitioning**:
  - **Universal / Target-in-View Profiles** (`enable_angular_tvd_check = false` so target absorption shadows in the FOV never trigger false detector QC alarms): `field_target.toml` (default online field-deployment profile), `tunnel_quiet.toml`, `tunnel_excavating.toml`, `canary_fast.toml`, `mixed_testbench.toml`, and `dut_calibration_bench.toml`.
  - **Open-Sky Calibration Profile**: `open_sky_bench.toml` (`enable_angular_tvd_check = true`, verifying unobstructed $\cos^2\theta$ acceptance during open-sky commissioning/reference campaigns). Runtime hot-swap via `QcEngine::SetProfile()` re-evaluates accumulated run statistics across regimes without resetting counters.
- **5 Self-Describing `UsabilityStatus` Verdicts**: `SCIENCE_READY`, `RECALIBRATION_NEEDED`, `DEGRADED_USABLE`, `REJECT_UNUSABLE`, and `INCONCLUSIVE_LOW_STATS` (`ClassifyUsability` never promotes `INCONCLUSIVE_LOW_STATS` findings to `SCIENCE_READY` or `DEGRADED_USABLE`).
- **Closed-Loop `RECALIBRATION_NEEDED` Archive Recovery (`muon::calibration::RunAutoRecalibration`, `muon-pipe recalibrate`, `muon-pipe qc --auto-recalibrate`)**:
  - Whenever an offline batch run or field diagnostic slice scores `RECALIBRATION_NEEDED`, `AutoRecalibrator` (`core/calibration/src/auto_recalibrator.cc`) inspects the triggering QC findings (`pull_mean` / `align_residual_mean` -> `need_alignment`, `pull_mad_sigma` -> `need_tuning`, `pedestal_fallback_fraction` / `hot_strip_occupancy` -> `need_pedestal`), searches `--calib-search-dir` + ancestor epoch directories for geometry-compatible `0x0F` `baseline/` captures and high-statistics quiet cosmic reference runs (`48 MiB` / `--max-calib-segments` adaptive byte budget), executes Shadow-Canary-gated (`force_publish = false`) alignment + self-consistent 2-pass `T1..T5` tuning (with seeded fine target polish when the target has $\ge 300$ clean full-plane tracks), re-evaluates `Muon::Qc`, and rolls back `conditions.db` automatically if usability regresses.

---

## 9. Source Map & Literature References

### 9.1 Implementation File Map
| Pipeline Stage / Component | Primary Source File | Key Entry Points |
|---|---|---|
| FX3 Framing & Wire Codec | `core/io/src/raw_stream_framer.cc`, `core/preprocess/src/readout/fx3/{fx3_packet_framer,adas1128_decoder}.cc` | `Fx3PacketFramer`, `Adas1128Decoder` |
| Robust Pedestal & Mixed-ADM Thresholds | `core/calibration/src/{pedestal_fitter,baseline_extractor,threshold_builder}.cc` | `FitChannelPedestal`, `IsPhysicalChannel` |
| Pedestal, Dense-Only CM, Gain & ZS | `core/preprocess/src/stages/{pedestal_subtractor,common_mode_filter,gas_gain_normalizer,zero_suppressor}.cc` | `CommonModeFilter`, `GasGainNormalizer`, `ZeroSuppressor` |
| 3-Zone Mixed-Variant Geometry & Tuning IOV | `core/conditions/src/{detector_geometry,channel_map,layer_tuning_profile,detector_alignment}.cc` | `DetectorGeometry::WithLayerTuning`, `Box2dMm` |
| Strip Clustering & Pitch-Normalized Centroids | `core/recon/src/planar/{strip_cluster_finder,cluster_centroid_fitter}.cc`, `core/plugins/clustering/src/clustering_plugins.cc` | `StripClusterFinder`, `ClusterCentroidFitter`, `MathiesonPeakClusterFinder`, `BelauEtaCentroidFitter` |
| Trigger Event Builder & 3-Zone SpacePoints | `core/recon/src/stages/trigger_event_builder.cc`, `core/recon/src/planar/planar_space_point_builder.cc` | `TriggerEventBuilder`, `PlanarSpacePointBuilder` |
| Coupled 3D & Decoupled 2D Track Fitters | `core/recon/src/stages/{ransac_weighted_track_fitter,linear_track_fitter,track_fit_math}.cc`, `core/plugins/track_fit_2d/src/track_fit_2d_plugin.cc` | `FitCoupled3dTrackFromPoints`, `FitDecoupled2dTrackFromPoints` |
| Two-Tier Track Quality Scorers & 3-Policy Working-Point Evaluator | `core/recon/src/track_quality_scorer.cc`, `core/plugins/mva_recon/src/mva_recon_plugin.cc` | `TrackWorkingPointEvaluator`, `AnalyticBaselineScorer`, `GbdtPhysScorer`, `MlpPhysScorer`, `SvdQdaScorer` |
| Cosmic Layer Alignment, 5-Stage Tuner & Closed-Loop Auto-Recalibrator | `core/recon/src/cosmic_track_aligner.cc`, `core/calibration/src/{alignment_calibrator,layer_parameter_tuner,auto_recalibrator}.cc` | `SolveCosmicLayerAlignment`, `RunAlignmentCalibration`, `RunOfflineLayerParameterTuning`, `RunAutoRecalibration` |
| Modular Scientific QC Engine (`Muon::Qc`) | `core/qc/src/{qc_types,qc_engine,builtin_qc_components}.cc` | `QcEngine`, `QcComponentRegistry` |

### 9.2 References
1. **Pedestal Gaussian Fitting**: H. Guo, *"A Simple Algorithm for Fitting a Gaussian Function [DSP Tips and Tricks]"*, IEEE Signal Processing Magazine **28**(5), 134–137 (2011).
2. **Chip Common-Mode Subtraction**: CMS Tracker Collaboration, *"APV25 Readout & Median/Clipped Common-Mode Subtraction in the CMS Silicon Strip Tracker"*, JINST **3** S08004 (2008).
3. **Micromegas Detectors & Gas Gain**: Y. Giomataris et al., *"MICROMEGAS: a high-granularity position-sensitive gaseous detector"*, NIM A **376**, 29–35 (1996); W. Blum, W. Riegler, L. Rolandi, *Particle Detection with Drift Chambers*, 2nd ed., Springer (2008).
4. **Logarithmic Cluster Centroids**: T. C. Awes et al., *"A simple method of shower localization and identification in laterally segmented calorimeters"*, NIM A **311**, 130–138 (1992).
5. **Cathode Induced-Charge Deconvolution**: E. Mathieson, *"Cathode charge distributions in multiwire chambers: 4. Empirical formula for small anode-cathode separation"*, NIM A **270**, 602–603 (1988).
6. **Non-Linear Two-Strip $\eta$ Centroid Correction**: E. Belau et al., *"Charge collection in silicon strip detectors"*, NIM **214**, 253–260 (1983).
7. **Track-Based Detector Alignment & Weak Modes**: V. Blobel, *"Software alignment for tracking detectors"*, NIM A **566**, 5–13 (2006).
8. **Sea-Level Cosmic-Ray Muon Flux & EcoMug Generator**: D. Pagano et al., *"EcoMug: An Efficient COsmic MUon Generator for cosmic-ray muon applications"*, NIM A **1014**, 165732 (2021); Particle Data Group (R. L. Workman et al.), *"Cosmic Rays"*, PTEP **2022**, 083C01 (§30.3.1).
9. **Multivariate Gradient Boosting & HEP Pattern Recognition**: J. H. Friedman, *"Greedy Function Approximation: A Gradient Boosting Machine"*, Annals of Statistics **29**(5), 1189–1232 (2001); A. Hoecker et al., *"TMVA — Toolkit for Multivariate Data Analysis"*, PoS ACAT **040** (2007).
