# MuonCore Science Data Pipeline: Algorithm Reference & Statistical Specification

Status: Active Specification (`Muon::Core` v0.3)  
Owner: `core/` (`Muon::Calibration`, `Muon::Preprocess`, `Muon::Recon`)  
Related ADRs: `ADR-019` (Hardware-Free `MuonCore` Boundary), `ADR-021` (`Boost.Histogram`, Alignment, Mixed Variants, Two-Tier Recon & Modular `Muon::Qc` Architecture)

---

## 1. Architectural Boundary: Real-Time Preprocess vs. Combinatorial Reconstruction & Calibration

A high-rate cosmic-ray muography telescope operates across three distinct computational regimes with fundamentally different latency, statefulness, and statistical invariants:

```mermaid
flowchart LR
  subgraph T0["Tier 0: Wire Framing (Stateless)"]
    F1["Fx3PacketFramer"] --> F2["Adas1128Decoder / WireFx3"]
  end
  subgraph T1["Tier 1: Fast Real-Time Preprocess (Local, O(N_ch))"]
    P1["PedestalSubtractor"] --> P2["CommonModeFilter (dense_only)"]
    P2 --> P3["GasGainNormalizer (fC + Townsend)"]
    P3 --> P4["ZeroSuppressor (Seed/Neighbor Hysteresis)"]
    P4 --> P5["DirectChannelMapper / MuxStripResolver"]
  end
  subgraph T2["Tier 2: Event & Cluster Reduction"]
    E1["StripClusterFinder + ClusterCentroidFitter"] --> E2["TriggerEventBuilder (window=256)"]
    E2 --> E3["PlanarSpacePointBuilder (IOV Alignment)"]
  end
  subgraph T3["Tier 3: Combinatorial Recon & World Frame"]
    R1["RansacWeightedTrackFitter (Coupled 4x4 WLS)"] --> R2["Combinatorial Purity & Chi2 Gate"]
    R2 --> R3["SiteFrameTransformer (4-pi World Frame)"]
  end
  subgraph CAL["Epoch-Scoped Calibration & QC (Asynchronous IOV)"]
    C1["PedestalFitter (Guo 2011 + 3x3 LM)"]
    C2["CosmicTrackAligner + Shadow Canary"]
    C3["Tag-and-Probe Efficiency & Pull QC"]
  end
  F2 --> P1
  P5 --> E1
  E3 --> R1
  C1 -. "pedestal IOV" .-> P1
  C2 -. "detector_alignment IOV" .-> E3
  R1 -. "clean 6P tracks" .-> C2
  E3 -. "2-layer / 5-plane tags" .-> C3
```

### 1.1 Why the Preprocess vs. Recon Boundary Is Essential
1. **Fast, Robust Real-Time `Preprocess` (`O(N_channels)`, zero combinatorics)**:
   - Operates strictly locally per `(frame, chip, channel)` without cross-layer geometry hypotheses.
   - Must preserve **low-charge charge-shared cluster edge strips** (`neighbor_sn = 2.0`) and the **lower Landau ionization tail** (`seed_sn = 3.0`). Raising local zero-suppression thresholds globally (e.g., to `6 sigma`) to suppress electronic noise would destroy multi-strip charge-sharing centroids and carve ~20–30% efficiency holes out of single-plane detection.
   - At `seed_sn = 3.0`, Gaussian tail noise produces $P(Z > 3.0) \approx 1.35 \times 10^{-3}$ per channel ($\approx 0.35\text{--}0.85$ single-strip $\sim 10\text{ fC}$ noise clusters per 256-strip plane per trigger). Passing these candidate hits forward is expected and computationally cheap.
2. **Accurate Combinatorial `Recon` (Joint Hit–Cluster–SpacePoint–Track Pattern Recognition)**:
   - Operates on assembled multi-layer events (`EventHeader`, `Cluster1D`, `SpacePoint`, `Track`), where **topological redundancy** ($\nu = N_{\text{meas}} - 4$ degrees of freedom) and **gas-avalanche ionization evidence** ($Q_x, Q_y, N_{\text{strips}}, \text{S/N}$) are evaluated **jointly**:
     - A **6-of-6 track** ($\nu = 2$, 6 independent planes across 3 layers) already has overwhelming geometric coincidence selectivity ($< 10^{-4}\text{ Hz}$ accidental background), so individual planes retain full Landau acceptance, requiring only rejection of double-pedestal-noise 2D pairs.
     - A **5-of-6 single-missing-plane rescue track** ($\nu = 1$) lacks orthogonal strip confirmation on its 1D layer. Without combinatorial ionization gating, any 2-layer muon (or 2-layer trigger when 1 layer has HV OFF) randomly picks up a $3\sigma$ `1-strip ~10 fC` electronic noise hit within the `±4 mm` 1D RANSAC road ($8\text{ mm} / 409.6\text{ mm} \times 2\text{ axes} \approx 3.9\%$ accidental pickup per noise cluster!). Joint track-cluster pattern recognition requires the unconfirmed 1D rescue cluster to exhibit genuine Micromegas avalanche characteristics (multi-strip charge sharing or high S/N + cross-layer Landau consistency + calibrated $\chi^2(\nu=1)$ probability), suppressing HV-OFF fake 5-of-6 tracks by `>98%` while preserving genuine single-plane-inefficiency muons.
3. **Epoch-Scoped `Calibration` (`PedestalFitter`, `CosmicTrackAligner`)**:
   - Never mutates geometry on a per-batch streaming basis. Fits immutable Interval-of-Validity (IOV) payloads gated by statistical qualification checks (`EvaluateAlignmentShadowCanary`).

---

## 2. Readout Framing, Clock Unwrapping & Trigger Synchronization

### 2.1 FX3 USB Packet Framing & ADAS1128 Decoding
- **Implementation**: `core/io/src/raw_stream_framer.cc`, `core/preprocess/src/fx3_board_frame_decoder.cc`, `contracts/include/muon/wire/fx3/codec.hh`.
- **Mechanism**:
  - Scans raw byte streams for `0x55AA` / FX3 board frame headers, verifies 32-bit word alignment and CRC-32 (`crc_ok`), and unpacks per-chip ADAS1128 hit words `(channel_id, adc_raw, adc_signed, underflow_wrapped)`.
  - **200 MHz Device Timestamp Unwrapping**: Each ADM reports a 32-bit counter at $f_{\text{clk}} = 200\text{ MHz}$ ($5\text{ ns/tick}$, wrapping every $2^{32} \times 5\text{ ns} = 21.4748\text{ s}$). `WrappingTickUnwrapper32::UnwrapWithHostMono` tracks per-ADM wrap epochs anchored against host monotonic receive timestamps so multi-minute gaps (>21.5 s) across sparse triggers never lose wrap multiples.

### 2.2 Event Synchronization Invariant (`trigger_id` vs. `sync_id`)
- **Ground truth**: `trigger_id` (`uint32_t`) is latched identically by the hardware trigger distribution across all ADM boards on every accepted coincidence trigger and serves as the canonical `event_key` for `TriggerEventBuilder`.
- **Advisory counter**: `dcm_sync_id` and `adm_sync_id` are auxiliary periodic sync counters. A mismatch (`dcm_sync_id != adm_sync_id`) increments `decode_warnings` and sets `kWarnSyncIdMismatch` in `validation_flags` for DQM trending, **never** discarding valid `trigger_id`-aligned physics frames.

---

## 3. Offline Pedestal Calibration (`PedestalFitter`)

- **Rationale**: ADAS1128 16-bit charge-integrating channels exhibit per-channel DC offsets ($\mu_c \approx 16384\text{ ADC}$) and Gaussian thermal/capacitive noise ($\sigma_c \approx 15\text{--}45\text{ ADC}$), occasionally contaminated by cosmic hits or sporadic electromagnetic spikes during baseline runs.
- **Implementation**: `core/calibration/src/pedestal_fitter.cc` (`FitChannelPedestal`).
- **Four-Stage Robust Estimator**:
  1. **Exact Median & MAD Seeding**:
     $$m_0 = \text{median}(x_1, \dots, x_N), \qquad \sigma_{\text{MAD}} = 1.4826 \cdot \text{median}(|x_i - m_0|)$$
  2. **Adaptive Local Histogram**: Bins samples within $[m_0 - 4\sigma_{\text{MAD}},\, m_0 + 4\sigma_{\text{MAD}}]$ with bin width $\Delta x \ge 1.0\text{ ADC}$.
  3. **Two-Pass Weighted Log-Parabolic Fit (Guo 2011)** + **3x3 Analytical Levenberg–Marquardt Refinement**:
     - Fits $\ln y_k = a + b u_k + c u_k^2$ in normalized coordinates $u_k = (x_k - m_0)/\sigma_{\text{MAD}}$ with iterative weights $w_k = y_k^2$ (`Pass 1`) and $w_k = \hat{y}_k^2$ (`Pass 2`), recovering $(\hat{A}, \hat{\mu}, \hat{\sigma}) = (\exp(a - b^2/4c),\, m_0 - \sigma_{\text{MAD}}\frac{b}{2c},\, \sigma_{\text{MAD}}\sqrt{-1/(2c)})$.
     - Refines $(A, \mu, \sigma)$ directly against nonlinear Gaussian bin counts $f_k = A \exp\!\left(-\frac{(x_k - \mu)^2}{2\sigma^2}\right)$ via damped $3\times 3$ Levenberg–Marquardt iterations (`Solve3x3`).
     - When quantization is coarse relative to noise ($\Delta x > 0.5\,\hat{\sigma}$), applies Sheppard's variance deconvolution $\hat{\sigma}_{\text{corr}} = \sqrt{\max(\hat{\sigma}^2 - \Delta x^2/12,\, 0)}$.
  4. **3$\sigma$-Clipped Moment Fallback**: If histogram peak counts are insufficient, computes the $3\sigma$-truncated sample mean and applies the exact Gaussian truncation consistency factor $1.0136$.

---

## 4. Real-Time Channel Signal Extraction (`Preprocess`)

### 4.1 `PedestalSubtractor`
- **Implementation**: `core/preprocess/src/stages/pedestal_subtractor.cc`.
- For negative-polarity Micromegas strip signals (`signal_polarity = "negative"`):
  $$s_i = \mu_{\text{ped}}(e_i) - \text{ADC}_i, \qquad \text{S/N}_i = \frac{s_i}{\max(\sigma_{\text{ped}}(e_i),\, 0.5)}$$
  Channels flagged `masked` or non-`good` in the pedestal IOV receive `kCalibFlagMasked` and are excluded from downstream clustering and common-mode estimation.

### 4.2 `CommonModeFilter` (Two-Pass Clipped Estimator with Dense-Occupancy Guard)
- **Rationale**: Capacitive pickup on a 64/128-channel front-end ASIC group shifts all channels on `(event_key, board, chip)` coherently by $\Delta_{\text{CM}}$. However, when the DAQ runs with **on-board hardware zero suppression**, only hit channels ($N_{\text{occ}} \sim 1\text{--}6$) are transmitted—computing a chip median on sparse hit-only frames would subtract the muon signal itself!
- **Implementation**: `core/preprocess/src/stages/common_mode_filter.cc`.
- **Mechanism**:
  - **Occupancy Gate (`mode = "dense_only"`, `min_chip_occupancy = 96`)**: Common-mode subtraction executes on `(event_key, chip_prefix)` **if and only if** the unmasked transmitted channel count satisfies $N_{\text{occ}} \ge N_{\min}$ (`96` channels). On sparse zero-suppressed frames, `CommonModeFilter` is an exact no-op while still monitoring coherent noise bursts (`high_sn_count >= 48` channels with $s_i \ge 20\text{ ADC}$ and $\text{S/N}_i \ge 3.0$).
  - **Pass 1 (Unclipped Median)**: $m_0 = \text{median}\{s_i : i \in \text{chip}\}$.
  - **Pass 2 (Signal-Clipped Baseline Mean)**: Rejects genuine muon hit outliers above $3.5\sigma_i$:
    $$\Delta_{\text{CM}} = \frac{1}{|\mathcal{B}|}\sum_{i \in \mathcal{B}} s_i, \qquad \mathcal{B} = \left\{i : |s_i - m_0| \le 3.5\,\sigma_{\text{ped},i}\right\}$$
  - Updates $s_i \leftarrow s_i - \Delta_{\text{CM}}$ and recomputes $\text{S/N}_i = s_i / \sigma_{\text{ped},i}$.

### 4.3 `GasGainNormalizer` (Absolute Charge & Townsend Reference Normalization)
- **Implementation**: `core/preprocess/src/stages/gas_gain_normalizer.cc`, `core/preprocess/src/hit_calibrator.cc:157-186`.
- **Two-Tier Physical Reference**:
  1. **Electronic Charge Reference (`fC/ADC`)**: Normalized to ADAS1128 charge-range code `c_sens = 15` (`0x0F`):
     $$k_{\text{ADC}\to\text{fC}} = 15 \times k_{\text{ADAS2048}} = 15 \times 0.016276\text{ fC/ADC} = 0.24414\text{ fC/ADC}$$
     divided by dimensionless per-channel relative gain $g_c$ (normalized to median channel gain $g_{\text{ref}} = 1.0$).
  2. **Environmental Townsend Gas-Gain Reference**: Normalized to standard Micromegas operating conditions $(T_{\text{ref}} = 25.0^\circ\text{C},\, P_{\text{ref}} = 101.325\text{ kPa},\, V_{\text{mesh,ref}} = 880.0\text{ V})$ for $\text{Ar/CO}_2\text{ (93:7)}$:
     $$\frac{\rho}{\rho_{\text{ref}}} = \frac{P_{\text{amb}} + P_{\text{gauge}}}{P_{\text{ref}}} \cdot \frac{T_{\text{ref,K}}}{T_{\text{box,K}}}, \qquad G_{\text{Townsend}}(l) = \exp\!\left[\alpha_V \left(V_{\text{mesh},l} - V_{\text{ref}}\right) - \alpha_\rho \left(\frac{\rho}{\rho_{\text{ref}}} - 1\right)\right]$$
     with $\alpha_V = 0.022\text{ V}^{-1}$ (gain doubling every $\approx 31.5\text{ V}$) and $\alpha_\rho = 6.5$. The stabilized physical avalanche charge is:
     $$q_i\text{ [fC]} = \frac{s_i \cdot k_{\text{ADC}\to\text{fC}}}{g_c \cdot G_{\text{Townsend}}(l)}$$

### 4.4 `ZeroSuppressor` & Channel Mapping (`DirectChannelMapper` / `MuxStripResolver`)
- **Implementation**: `core/preprocess/src/stages/zero_suppressor.cc`, `core/preprocess/src/planar/direct_channel_mapper.cc`, `core/preprocess/src/planar/mux_strip_resolver.cc`.
- **Dual-Threshold Hysteresis**:
  - **Seed hit** (`is_seed = true`): $\text{S/N}_i \ge 3.0$ and $s_i \ge 20.0\text{ ADC}$.
  - **Neighbor hit** (`is_seed = false`): $\text{S/N}_i \ge 2.0$ and $s_i \ge 12.0\text{ ADC}$ (retained to preserve charge-sharing tails adjacent to a seed strip).

---

## 5. 1D Strip Clustering & Spatial Centroid Estimation

### 5.1 Default `StripClusterFinder`
- **Implementation**: `core/recon/src/planar/strip_cluster_finder.cc`.
- **Mechanism**:
  1. Sorts `StripHit`s lexicographically by `(event_key, layer, axis, strip)` and enforces noisy-plane protection (`max_plane_hits = 64`).
  2. **Dead-Strip-Aware Gap Bridging (`gap_policy = "masked_only"`, `max_gap = 1`)**: Two hits at strips $s_a$ and $s_b$ with $s_b - s_a = 2$ are merged **if and only if** interior strip $s_a + 1$ is registered in `masked_strips_` (unmapped in `ChannelMap`, flagged bad/masked in `pedestal_csv`, or listed in `dead_strips`). Live unhit strips are never bridged across gaps, preventing nearby noise strips from pulling centroids by $1.6\text{ mm}$.
  3. **Two-Peak Valley Splitting & Proportional Valley Sharing**: When a contiguous group exhibits two local charge maxima $q_{p_1}, q_{p_2}$ separated by a valley minimum $q_v < r_{\text{valley}} \min(q_{p_1}, q_{p_2})$ ($r_{\text{valley}} = 0.5$), the group is split at strip $v$. With `share_valley_strip = true`, strip $v$ is shared between both sub-clusters, and `ClusterCentroidFitter` partitions $q_v$ proportionally to the flanking shoulder charges $q_{v-1}$ and $q_{v+1}$:
     $$f_{\text{left}} = \text{clamp}\!\left(\frac{q_{v-1}}{q_{v-1} + q_{v+1}},\, 0.05,\, 0.95\right), \qquad f_{\text{right}} = 1 - f_{\text{left}}$$
  4. **Seed Requirement**: Every emitted `Cluster1D` must contain at least one `is_seed` strip and satisfy $Q_{\text{tot}} \ge Q_{\min}$.

### 5.2 Default `ClusterCentroidFitter`
- **Implementation**: `core/recon/src/planar/cluster_centroid_fitter.cc`.
- **Awes Logarithmic Charge Weighting (`weighting = "log"`, $w_0 = 4.5$)**:
  - Standard linear charge centroids $\bar{s}_{\text{lin}} = \sum q_k s_k / \sum q_k$ are strongly pulled by asymmetric high-charge $\delta$-ray knock-on electrons on a single flank strip. Following Awes et al. (NIM A311, 1992), logarithmic weights damp extreme tail asymmetry smoothly without sharp window-truncation discontinuities:
    $$w_k = \max\!\left(0,\; w_0 + \ln\!\frac{q_k}{Q_{\text{tot}}}\right), \qquad \bar{s}_{\text{log}} = \frac{\sum_k w_k s_k}{\sum_k w_k}$$
    (falling back to $\bar{s}_{\text{lin}}$ if fewer than 2 strips have $w_k > 0$). Local coordinate is mapped via `DetectorGeometry::StripToLocalMm(layer, axis, centroid_strip)`.
- **Spatial Resolution & Open-Sky Cosmic Covariance Calibration**:
  - Continuous intrinsic model (`cluster_centroid_fitter.cc:196-208`, pitch $p = 1.6\text{ mm}$):
    $$\sigma_{\text{intr}}(N_s, \text{S/N}) = \begin{cases} p / \sqrt{12} \approx 0.462\text{ mm}, & N_s = 1 \\ p \sqrt{0.165^2 + (0.85/\text{S/N})^2} \approx 0.27\text{--}0.38\text{ mm}, & 2 \le N_s \le 3 \\ p \sqrt{(0.18 + 0.07(N_s - 3))^2 + (0.85/\text{S/N})^2}, & N_s \ge 4 \end{cases}$$
  - **Empirical Open-Sky Cosmic Broadening (see §8.2)**: In wide-angle ($0^\circ\text{--}55^\circ$) sea-level cosmic-ray operation across a $d_{\text{gap}} = 5\text{ mm}$ Micromegas drift gap and $150\text{ mm}$ inter-layer spacing, effective single-plane resolution incorporates thresholded 2-strip discretization ($\sigma_{N=2} \approx 0.56\text{ mm}$ vs $\sigma_{N=3} \approx 0.45\text{ mm}$), longitudinal primary-ionization cluster fluctuations along inclined tracks ($\sigma_{\text{drift}}(\theta) \approx 0.58\,|k|\text{ mm}$), and multiple Coulomb scattering ($\sigma_{\text{MCS}} \approx 0.15\text{ mm}$):
    $$\sigma_{\text{eff}}^2(N_s, \text{S/N}, k) = \sigma_{\text{base}}^2(N_s, \text{S/N}) + \sigma_{\text{MCS}}^2 + (c_{\text{drift}}\, k)^2$$

### 5.3 Pluggable Clustering & Centroid Alternatives (`libmuon_clustering_plugins.so`)
- **Implementation**: `core/plugins/clustering/src/clustering_plugins.cc`.
- Loaded dynamically via `muon-pipe run --plugin libmuon_clustering_plugins.so`:
  1. `MathiesonPeakClusterFinder` (Mathieson 1988): Analytical Gatti–Mathieson cathode induced-charge profile ($K_2 = 0.88$) with Expectation–Maximization (EM) multi-peak deconvolution for overlapping high-multiplicity clusters.
  2. `SimpleContiguousClusterFinder`: Zero-gap, no-split contiguous baseline for A/B regression studies.
  3. `EtaCorrectedCentroidFitter` (Belau et al. 1983): Nonlinear 2-strip charge-sharing S-curve correction $\eta = q_R / (q_L + q_R)$ compensating inter-strip capacitive discretization bias.

---

## 6. Event Building & Planar SpacePoint Construction

### 6.1 `TriggerEventBuilder`
- **Implementation**: `core/recon/src/stages/trigger_event_builder.cc`.
- Maintains a bounded `window_triggers = 256` map keyed by `trigger_id`, merging asynchronous board fragments into canonical `EventHeader` + CSR-indexed `event.clusters` (`FlatTable<Cluster1D>`).

### 6.2 `PlanarSpacePointBuilder`
- **Implementation**: `core/recon/src/planar/planar_space_point_builder.cc`.
- **XY Avalanche Charge-Sharing Pair Ranking**:
  - Both X and Y strip planes read out the **same** Micromegas mesh electron avalanche. When multiple clusters exist on a layer, candidate `(ix, iy)` pairs (after sorting each axis by descending `total_charge_fc`) are ranked by:
    $$\text{cost}(i_x, i_y) = (i_x + i_y) + 1.5\,\frac{|Q_x - Q_y|}{Q_x + Q_y} + 0.25\,|i_x - i_y|$$
    preferring charge-balanced true avalanche pairs over `(muon, noise)` combinations, and filtering by `DetectorGeometry::WithinFiducialHitRange(layer, lx, ly)`.
- **Alignment Overlay Modes & $3\times 3$ Covariance Rotation**:
  - Controlled by `alignment_mode` (`"full_3d"` default, `"offset_only_2d"`, or `"off"`), resolved lock-free per event timestamp via `CachedIovResolver` against `SqliteConditionsStore`:
    $$\mathbf{r}_{\text{det}} = R_l\,\mathbf{r}_{\text{local}} + \Delta\mathbf{t}_l, \qquad \Sigma_{\text{det}} = R_l\,\text{diag}(\sigma_x^2, \sigma_y^2, \sigma_z^2)\,R_l^T$$
- **Exact 1D Projected Single-Axis SpacePoints**:
  - Emits up to 2 single-axis fallback `SpacePoint`s per layer (`kSpacePointSingleAxisX | kSpacePoint1DProjected` or `kSpacePointSingleAxisY | kSpacePoint1DProjected`) storing exact strip-normal angle $\alpha_m = \text{meas\_angle\_rad}$ and 1D uncertainty $\sigma_m = \text{meas\_sigma\_mm}$ without 1000 mm dummy-variance distortion.

---

## 7. Track Reconstruction, Fiducial 5-of-6 Rescue & World Frame Transformation

### 7.1 Coupled 4x4 3D RANSAC + Weighted Least Squares (`RansacWeightedTrackFitter`)
- **Implementation**: `core/recon/src/stages/ransac_weighted_track_fitter.cc`, `core/recon/src/stages/track_fit_math.cc:180-513`.
- **Parameterization**: Straight-line trajectory in detector coordinates at reference plane $z_{\text{ref}} = 0$:
  $$x(z) = x_0 + k_x z, \qquad y(z) = y_0 + k_y z, \qquad \boldsymbol{\tau} = [x_0,\, k_x,\, y_0,\, k_y]^T$$
- **RANSAC Hypothesis & Consensus**:
  1. Seeds candidate lines from pairs of 2D anchor `SpacePoint`s on distinct layers, sorted by largest $\Delta z$ lever arm (`L0–L2` $\Delta z = 297\text{ mm}$ first; deterministically shuffled before `stable_sort` when pairs exceed `max_iterations = 256`).
  2. Within road `inlier_threshold_mm` (`4.0 mm`), enforces **strict 1-measurement-per-`(layer, axis)` uniqueness**: prefers the closest in-road 2D `SpacePoint` on each layer, falling back to at most one 1D X or 1D Y `SpacePoint` if no 2D pair lies in road.
- **Two-Pass Coupled $4\times 4$ WLS Solve**:
  - Centers longitudinal coordinates at $\bar{z} = \frac{1}{N}\sum z_i$ (`dz = z_i - z_bar`) for optimal condition number.
  - **2D SpacePoint Contribution**: Projects full $3\times 3$ aligned covariance $\Sigma_{\text{det},i}$ onto the transverse plane at slope $(k_x, k_y)$:
    $$C_{xx,\text{eff}} = \text{cov}_{xx} + k_x^2(\text{cov}_{zz} + c_{\text{drift}}) - 2 k_x \text{cov}_{xz}$$
    $$C_{yy,\text{eff}} = \text{cov}_{yy} + k_y^2(\text{cov}_{zz} + c_{\text{drift}}) - 2 k_y \text{cov}_{yz}$$
    $$C_{xy,\text{eff}} = \text{cov}_{xy} + k_x k_y \text{cov}_{zz} - k_x \text{cov}_{yz} - k_y \text{cov}_{xz}$$
    Inverts the $2\times 2$ block $W_i = C_{\text{eff},i}^{-1}$ (coupling $x$ and $y$ whenever layer roll $\Delta\phi_l \ne 0$ or $k_x k_y \text{cov}_{zz} \ne 0$) and accumulates $H_i^T W_i H_i$ into the $4\times 4$ normal matrix $M$.
  - **1D Projected Strip Contribution**: Projects along measurement normal $\mathbf{n} = (\cos\alpha_m, \sin\alpha_m)$ with $u_m = x_m\cos\alpha_m + y_m\sin\alpha_m$, row Jacobian $\mathbf{h} = [\cos\alpha_m,\, \Delta z\cos\alpha_m,\, \sin\alpha_m,\, \Delta z\sin\alpha_m]$, and scalar weight $w_u = \left[\sigma_m^2 + (k_x\cos\alpha_m + k_y\sin\alpha_m)^2(\text{cov}_{zz} + c_{\text{drift}})\right]^{-1}$.
  - Solves $M\bar{\boldsymbol{\tau}} = \mathbf{b}$ and $C_{\bar{\tau}} = M^{-1}$ via $4\times 4$ Gauss–Jordan elimination with partial pivoting, then shifts back to $z_{\text{ref}} = 0$ via $J_{\text{shift}}$:
    $$\boldsymbol{\tau}_0 = J_{\text{shift}}\bar{\boldsymbol{\tau}}, \qquad C_{\tau_0} = J_{\text{shift}}\,C_{\bar{\tau}}\,J_{\text{shift}}^T, \qquad J_{\text{shift}} = \begin{pmatrix} 1 & -\bar{z} & 0 & 0 \\ 0 & 1 & 0 & 0 \\ 0 & 0 & 1 & -\bar{z} \\ 0 & 0 & 0 & 1 \end{pmatrix}$$

### 7.2 Definition of `"Fiducial 5-of-6"` Tracks & Combinatorial Purity Gate
- **What `"5-of-6"` Means**: A 3-layer X–Y strip telescope comprises $3 \times 2 = 6$ independent 1D strip planes (`L0X, L0Y, L1X, L1Y, L2X, L2Y`). Because $4$ track parameters $(x_0, k_x, y_0, k_y)$ require at least $5$ scalar measurements for an overdetermined fit ($\nu = 5 - 4 = 1$ degree of freedom), a track with $(N_x = 3, N_y = 2)$ or $(N_x = 2, N_y = 3)$ (`quality_flags = 1`) recovers genuine cosmic muons when exactly **one** of the 6 planes suffers gas-gap/dead-strip inefficiency ($\approx 6\,\epsilon^5(1-\epsilon)$ binomial fraction).
- **What `"Fiducial"` Means (`track_fit_math.cc:442-454`)**:
  - On the layer missing one axis (say `L0Y` is missing, only `L0X` fired), $x(z_0)$ is measured, **but $y(z_0) = y_0 + k_y z_0$ is unconstrained on Layer 0 and only extrapolated from Layers 1 and 2**.
  - Without a fiducial aperture check on $(x(z_l), y(z_l))$, a steep 2-layer muon hitting `L1` and `L2` that physically exited the side of the telescope before reaching `L0` ($|y(z_0)| > 200\text{ mm}$, outside the active gas volume!) could accidentally pick up a random X-strip noise hit at $x(z_0)$ and be misclassified as a 3-layer track.
  - `"Fiducial 5-of-6"` enforces that the fitted trajectory $(x(z_l), y(z_l))$ intersects the **active detector fiducial boundary** (`WithinFiducialHitRange`, $[-200, +200]\text{ mm}$ on `shentie`) on **all three layers**, including the unmeasured orthogonal coordinate.
- **Combinatorial Pattern-Recognition Purity Gate (Recommended Recon Gate)**:
  - **2D Anchor Integrity**: Every 2D anchor layer in a 5-of-6 candidate must exhibit gas-avalanche charge ($Q_x + Q_y \ge 36\text{ fC}$, $\min(Q_x, Q_y) \ge 13\text{ fC}$, $|Q_x - Q_y|/(Q_x + Q_y) \le 0.78$), preventing two `~10 fC` noise strips on an HV-OFF layer from forming a fake 2D anchor.
  - **1D Rescue Ionization Gate**: An unconfirmed 1D single-axis rescue cluster must exhibit gas-avalanche ionization: $(N_{\text{strips}} \ge 2 \land Q \ge 22\text{ fC} \land \text{S/N} \ge 4.8) \lor (Q \ge 32\text{ fC} \land \text{S/N} \ge 6.8)$, plus cross-layer Landau consistency $Q_{1\text{D}} \ge 0.22 \min_{l \in \text{2D}} \bar{Q}_l$.
  - **Statistical $\chi^2(\nu)$ Probability Gate**: Replaces raw `RMSE` box cuts with $\chi^2(\nu=2) \le 13.82$ ($p \ge 10^{-3}$) for 6-of-6 tracks and $\chi^2(\nu=1) \le 6.63$ ($p \ge 10^{-2}$) for 5-of-6 tracks.

### 7.3 Decoupled 2D Plugin (`libmuon_track_fit_2d_plugin.so`) & 4-$\pi$ World Frame (`SiteFrameTransformer`)
- **Decoupled 2D Track Fitters (`core/plugins/track_fit_2d/src/track_fit_2d_plugin.cc`)**: `Decoupled2dLinearTrackFitter` and `Decoupled2dRansacTrackFitter` solve independent $2\times 2$ WLS lines in $x(z)$ and $y(z)$ with translation-only alignment (`offset_only_2d`) when requested via `--plugin`.
- **4-$\pi$ World Frame Transformation (`core/recon/src/stages/site_frame_transformer.cc`, `track_fit_math.cc:684-902`)**:
  - Rotates unit direction vector $\mathbf{d}_{\text{world}} = R_{\text{site}}(\text{roll}, \text{pitch}, \text{yaw})\,\mathbf{d}_{\text{det}}$ across the full $4\pi$ sphere (preserving vertical/horizontal wall-scanning tracks where $d_{z,\text{world}} \to 0$).
  - When $|d_{z,\text{world}}| > 10^{-5}$, propagates the $4\times 4$ slope-intercept covariance via the exact ray–plane intersection Jacobian $C_{\text{world}} = J_{\text{ray}}\,C_{\text{det}}\,J_{\text{ray}}^T$.

---

## 8. Alignment Calibration, Detector Efficiency & Statistical Verification

### 8.1 Calibration-Scoped Layer Alignment (`CosmicTrackAligner`)
- **Implementation**: `core/recon/src/cosmic_track_aligner.cc`.
- **Gauge Pinning**: Pins outer layers $L_0$ and $L_{N-1}$ in translation ($\Delta x_0 = \Delta y_0 = \Delta x_{N-1} = \Delta y_{N-1} = 0$) and $L_0$ in rotation ($\Delta\phi_0 = 0$) to eliminate the 4 global Galilean weak modes $(x_0, y_0, k_x, k_y)$ of a parallel-plane cosmic telescope (Blobel et al., Millepede-II).
- **Solver & Canary Gate**: Minimizes weighted track-to-hit residuals over $(\Delta x_l, \Delta y_l, \Delta\phi_l)$ via damped Gauss–Newton iterations with coarse-to-fine outlier annealing (`5.0 mm -> 2.5 mm`). Promotion to `SqliteConditionsStore` requires passing all 6 `EvaluateAlignmentShadowCanary` gates (`tracks_used >= 400`, `converged`, Hessian $\kappa \le 10^6$, `rms_after <= rms_before`, shift/rotation bounds, per-layer residual bias $\le 0.15\text{ mm}$).

### 8.2 Unbiased Background-Subtracted Tag-and-Probe Plane Efficiency
- **Why 6-of-6 Ratios Are Insufficient**: Computing efficiency solely from `6P / (6P + 5P)` breaks whenever an entire layer is degraded or HV-OFF (both `L0X` and `L0Y` fail simultaneously) or when accidental noise contaminates `5P`.
- **Unbiased Tag-and-Probe Method**:
  1. **Tag Selection**: Require unambiguous, single-muon 2D avalanche hits ($Q_x, Q_y \ge 24\text{ fC}$, $\text{S/N} \ge 5.0$, $|Q_x - Q_y|/(Q_x + Q_y) \le 0.65$) on the **two non-probe layers** $l_a, l_b \ne l_p$, forming a clean track ($\theta \le 22^\circ$) whose extrapolated intercept $(x_{\text{pred}}(z_{l_p}), y_{\text{pred}}(z_{l_p}))$ lies deep inside the probe layer's central fiducial zone ($[-165, +165]\text{ mm}$, $>35\text{ mm}$ from chamber edges). *(When probing single-axis electronic/strip efficiency on an active layer, a 5-plane tag additionally requires the orthogonal axis $\bar{a}_p$ on layer $l_p$ to confirm the muon).*
  2. **Signal & Sideband Windows**:
     - Signal window: $\mathcal{W}_{\text{sig}} = \{|u_{\text{meas}} - u_{\text{pred}}| \le W\}$ ($W = 6.0\text{ mm}$, width $2W = 12.0\text{ mm}$), hit fraction $f_{\text{sig}}$.
     - Control sideband: $\mathcal{W}_{\text{sb}} = \{18.0\text{ mm} \le |u_{\text{meas}} - u_{\text{pred}}| \le 42.0\text{ mm}\}$ (width $48.0\text{ mm} = 4 \times 2W$), yielding local accidental hit probability per $2W$ road $p_{\text{acc}} = f_{\text{sb}} / 4$.
  3. **Exact Accidental-Subtracted Plane Efficiency**:
     Since $f_{\text{sig}} = \epsilon + (1 - \epsilon)p_{\text{acc}}$, the unbiased efficiency estimator and its binomial standard error are:
     $$\hat{\epsilon}_{l_p, a_p} = \frac{f_{\text{sig}} - p_{\text{acc}}}{1 - p_{\text{acc}}}, \qquad \sigma_{\hat{\epsilon}} = \frac{1}{1 - p_{\text{acc}}}\sqrt{\frac{f_{\text{sig}}(1 - f_{\text{sig}})}{N_{\text{tag}}}}$$

### 8.3 Studentized Pulls, $\chi^2(\nu)$, $p$-Values, and Why `RMSE` Is Rayleigh-Distributed
1. **Why Track `RMSE` Is Not Gaussian**:
   - For a 6-plane straight-line fit ($3$ layers in $X$, $3$ layers in $Y$; $4$ parameters $x_0, k_x, y_0, k_y$), each projection has $\nu_x = 3 - 2 = 1$ and $\nu_y = 3 - 2 = 1$ degree of freedom ($\nu_{\text{tot}} = 2$).
   - Under Gaussian measurement errors $\epsilon \sim \mathcal{N}(0, \sigma^2)$, $\text{RSS}_x = \sigma^2 Z_x^2$ and $\text{RSS}_y = \sigma^2 Z_y^2$ with $Z_x, Z_y \sim \mathcal{N}(0,1)$, so:
     $$\text{RMSE}_{\text{tot}} = \sqrt{\frac{\text{RSS}_x}{3} + \frac{\text{RSS}_y}{3}} = \frac{\sigma}{\sqrt{3}}\sqrt{Z_x^2 + Z_y^2}$$
     follows a **Rayleigh distribution** ($f(r) = \frac{r}{s^2}e^{-r^2/(2s^2)}$, vanishing at $r = 0$ and peaking at $s = \sigma/\sqrt{3}$), **never** a zero-mean normal curve.
2. **True Studentized Residual Pulls**:
   - Because the fitted track is pulled toward the measured points, the fit residual $r_i = m_i - (H\hat{\boldsymbol{\tau}})_i$ has reduced variance $\text{Var}(r_i) = \sigma_{m,i}^2 - (H C_\tau H^T)_{ii}$. Dividing $r_i$ naively by $\sigma_{m,i}$ yields an artificially narrow width ($\sqrt{2/3} \approx 0.816$ at $L_1$ and $\sqrt{1/6} \approx 0.408$ at $L_0, L_2$).
   - The **exact studentized pull** (identically equal to the Leave-One-Out interpolation pull at middle layer $L_1$ with $\alpha = (z_1 - z_0)/(z_2 - z_0)$):
     $$p_{1,x} = \frac{r_{1,x}}{\sqrt{\sigma_{1,x}^2 - (H C_\tau H^T)_{11,x}}} \equiv \frac{x_1 - \left[(1-\alpha)x_0 + \alpha x_2\right]}{\sqrt{\sigma_{1,x}^2 + (1-\alpha)^2\sigma_{0,x}^2 + \alpha^2\sigma_{2,x}^2}}$$
     satisfies $p_{1,x}, p_{1,y} \sim \mathcal{N}(0, 1)$, $\chi^2 = p_{1,x}^2 + p_{1,y}^2 \sim \chi^2(\nu=2)$ ($\mathbb{E}[\chi^2] = 2.00$, $\text{median} = 2\ln 2 = 1.386$), and upper-tail probability $P = \exp(-\chi^2 / 2) \sim \text{Uniform}(0, 1)$ whenever per-plane variances $\sigma^2(N_s, \text{S/N}, k)$ are properly calibrated (with Molière multiple-scattering power-law tails beyond $|p| > 3.5$).

---

## 9. Source Map & Literature References

### 9.1 Implementation File Map
| Pipeline Stage / Utility | Primary Source File | Key Entry Points |
|---|---|---|
| FX3 Packet Framer & Wire Codec | `core/io/src/raw_stream_framer.cc`, `core/preprocess/src/fx3_board_frame_decoder.cc` | `Fx3BoardFrameDecoder::DecodeFrame` |
| Robust Pedestal Calibration | `core/calibration/src/pedestal_fitter.cc` | `FitChannelPedestal`, `FitGuo2011TwoPass` |
| Pedestal Subtraction | `core/preprocess/src/stages/pedestal_subtractor.cc` | `PedestalSubtractor::Process` |
| Common-Mode Noise Filter | `core/preprocess/src/stages/common_mode_filter.cc` | `CommonModeFilter::Process` |
| Charge & Townsend Normalization | `core/preprocess/src/stages/gas_gain_normalizer.cc`, `core/preprocess/src/hit_calibrator.cc` | `GasGainNormalizer::Process`, `ComputeTownsendGainScaleFactor` |
| Hysteresis Zero Suppression | `core/preprocess/src/stages/zero_suppressor.cc` | `ZeroSuppressor::Process` |
| 1D Strip Clustering | `core/recon/src/planar/strip_cluster_finder.cc` | `StripClusterFinder::Process`, `CanBridgeGap` |
| Awes Log Centroid & Resolution | `core/recon/src/planar/cluster_centroid_fitter.cc` | `ClusterCentroidFitter::Process` |
| Pluggable Clustering & $\eta$ Fit | `core/plugins/clustering/src/clustering_plugins.cc` | `MathiesonPeakClusterFinder`, `EtaCorrectedCentroidFitter` |
| Trigger Window Event Builder | `core/recon/src/stages/trigger_event_builder.cc` | `TriggerEventBuilder::Process` |
| 2D/1D SpacePoint & Alignment IOV | `core/recon/src/planar/planar_space_point_builder.cc` | `PlanarSpacePointBuilder::Process`, `ApplyLayerTransformAndCov` |
| Coupled 4x4 3D RANSAC + WLS | `core/recon/src/stages/ransac_weighted_track_fitter.cc`, `core/recon/src/stages/track_fit_math.cc` | `RansacWeightedTrackFitter::Process`, `FitCoupled3dTrackFromPoints` |
| Decoupled 2D Track Fit Plugin | `core/plugins/track_fit_2d/src/track_fit_2d_plugin.cc` | `Decoupled2dLinearTrackFitter`, `Decoupled2dRansacTrackFitter` |
| 4-$\pi$ World Frame Transform | `core/recon/src/stages/site_frame_transformer.cc` | `SiteFrameTransformer::Process`, `TransformTrackToWorld` |
| Cosmic Layer Alignment & Canary | `core/recon/src/cosmic_track_aligner.cc`, `core/calibration/src/alignment_calibrator.cc` | `SolveCosmicLayerAlignment`, `RunAlignmentCalibration` |
| Offline 5-Stage Parameter Tuner | `core/calibration/src/layer_parameter_tuner.cc` | `RunOfflineLayerParameterTuning` (`muon_calib tune`) |
| Two-Tier Track Quality Scorers | `core/recon/src/track_quality_scorer.cc`, `core/plugins/mva_recon/src/mva_recon_plugin.cc` | `analytic_baseline` (Tier 1), `gbdt_phys`/`mlp_phys`/`svd_qda` (Tier 2) |
| Modular Scientific QC Engine | `core/qc/src/{qc_types,qc_engine,builtin_qc_components}.cc` | `QcEngine`, `QcComponentRegistry`, 8 built-in `IQcComponent`s |
| 3-Zone Mixed-Variant Geometry | `core/conditions/src/{detector_geometry,layer_tuning_profile,channel_map}.cc` | `Box2dMm` (`readout`/`fiducial`/`calib_core`), `IsPhysicalChannel`, `LayerTuningProfile` |

### 9.2 References
1. **Pedestal Gaussian Fitting**: H. Guo, *"A Simple Algorithm for Fitting a Gaussian Function [DSP Tips and Tricks]"*, IEEE Signal Processing Magazine **28**(5), 134–137 (2011).
2. **Chip Common-Mode Subtraction**: CMS Tracker Collaboration, *"APV25 Readout & Median/Clipped Common-Mode Subtraction in the CMS Silicon Strip Tracker"*, JINST **3** S08004 (2008).
3. **Micromegas Detectors & Gas Gain**: Y. Giomataris et al., *"MICROMEGAS: a high-granularity position-sensitive gaseous detector"*, NIM A **376**, 29–35 (1996); W. Blum, W. Riegler, L. Rolandi, *Particle Detection with Drift Chambers*, 2nd ed., Springer (2008).
4. **Logarithmic Cluster Centroids**: T. C. Awes et al., *"A simple method of shower localization and identification in laterally segmented calorimeters"*, NIM A **311**, 130–138 (1992).
5. **Cathode Induced-Charge Deconvolution**: E. Mathieson, *"Cathode charge distributions in multiwire chambers: 4. Empirical formula for small anode-cathode separation"*, NIM A **270**, 602–603 (1988).
6. **Non-Linear Two-Strip $\eta$ Centroid Correction**: E. Belau et al., *"Charge collection in silicon strip detectors"*, NIM **214**, 253–260 (1983).
7. **Track-Based Detector Alignment & Weak Modes**: V. Blobel, *"Software alignment for tracking detectors"*, NIM A **566**, 5–13 (2006).
8. **Sea-Level Cosmic-Ray Muon Flux & EcoMug Generator**: D. Pagano et al., *"EcoMug: An Efficient COsmic MUon Generator for cosmic-ray muon applications"*, NIM A **1014**, 165732 (2021); Particle Data Group (R. L. Workman et al.), *"Cosmic Rays"*, PTEP **2022**, 083C01 (§30.3.1).
