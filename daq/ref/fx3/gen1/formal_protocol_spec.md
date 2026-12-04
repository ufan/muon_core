# MUON DAQ Formal Protocol Description (`fx3/gen1`)

- **Upstream root of truth:** [`通信协议说明-251107-1539.docx`](通信协议说明-251107-1539.docx) (latest upstream version from the electronics group; filename date `251107` = `2025-11-07`; internal revision dates `2025-11-07` and `2025-11-11`)
- **Formal wire schema:** [`schema/protocol.asn`](schema/protocol.asn) (sole formal schema in this directory; wire frames only)
- **Working hardware reference (read-only):** `legacy/usb_app2` (`daemon-dev@3a00ac2` lab firmware, `deploy@f9ba4e0` field firmware) and golden raw captures (`platform/iterations/2026-10-daq-iteration-1/as-is.md`)

## 1. Scope and Provenance Tiers

This document converts the upstream electronics communication note into a formal, implementation-oriented wire specification for the `fx3/gen1` target. Because the upstream Word document omits several transport and bit-level details that are proven by the working hardware and recorded captures, every requirement below is classified by provenance:

1. **Upstream normative (`.docx`):** stated directly in `通信协议说明-251107-1539.docx`.
2. **Hardware-verified (`usb_app2` / captures):** observed consistently across the working demo software and recorded golden raw captures (`as-is.md` §1, §4), filling gaps or resolving contradictions in `.docx`.
3. **Open firmware question (`D*`):** unresolved discrepancy with the upstream electronics group (`platform/iterations/2026-10-daq-iteration-1/as-is.md` §5, tracked in DAQ iteration task 9: `D1`, `D2`, `D4`, `D9`–`D12`, `D14`).

The protocol has two directions:

- **Host PC → DCM:** command frames
- **DCM → Host PC:** 4-byte status frames and acquisition data frames

The acquisition data path is hierarchical:

1. `USB Frame`
2. `ADM Frame` (one per `USB Frame`)
3. `Chip Frame` (one per ADAS1128 chip on the ADM board, ordered by `chip_id`)

## 2. System Workflow and Command-Response Semantics

The upstream `.docx` defines a 3-stage operational flow (and a 7-box happy-path diagram `PC:CHECK → DAQ allot ID → FEC back ready → DAQ upload ready → PC:CFG_DATA → DAQ issue cfg_data → DAQ upload state → PC:START OR STOP`):

1. Host sends `Check` (`0x01`) to discover connected ADM/FEC boards.
2. Host sends configuration commands (`0x02`, `0x03`, `0x04`, `0x05`, `0x06`, `0x81`).
3. Host sends `Start` (`0x07`, `0x01`) to begin acquisition; DCM streams `USB Frame` packets.
4. Host sends `Stop` (`0x07`, `0x00`) to end acquisition and reset the front-end system.

> **No upstream formal state machine:** The upstream electronics group does **not** specify a formal state machine. [`pic/device_state_model.puml`](pic/device_state_model.puml) is an inferred behavioral sketch only and is **not** the implementation guide for the host DAQ state machine (which lives in `core/contracts/science/fsm/`).

### 2.1 Per-Command Status and Error Rules (Upstream `.docx`)

- After every command frame, the DCM shall return one 4-byte `StatusFrame` within `0..2 s`.
- The `.docx` defines **two distinct error paths**:
  1. **Command decode error (`return_op_type = 0x00`):** the back-end failed to decode the command; the host shall **resend the command** (bounded retry before escalating to recovery).
  2. **Status timeout (no status frame within `2 s`):** the host shall send `Stop` (`0x07`, `0x00`) to reset the device, treat it as recovering, and restart configuration from the reset baseline.

## 3. Common Conventions and USB Transport

### 3.1 Endianness (Upstream `.docx`)

All acquisition data uploaded from DCM to the host is serialized in **big-endian** byte order, with 32-bit Double Words (DW) as the minimum alignment unit. Multi-byte payload fields in host commands (`REG[23:0]`, `Th_Data[23:0]`) are likewise serialized big-endian (`[23:16]`, `[15:8]`, `[7:0]`).

### 3.2 Board Selection (Upstream `.docx`)

`ADM_Select` is an 8-bit active-high bitmap assigned by the back-end RJ45 channels:

- `bit7` corresponds to the 8th front-end board (`ADM_index = 7`)
- `bit0` corresponds to the 1st front-end board (`ADM_index = 0`)
- `1` = selected, `0` = not selected

### 3.3 Reserved Operation Space (Upstream `.docx`)

- `0x01..0x80`: front-end (ADM/FEC) operations
- `0x81..0xFD`: back-end (DCM) operations
- `0xFE..0xFF`: reserved for internal front-end ↔ back-end communication; **forbidden** from PC

### 3.4 USB Length Constraint for Host Commands (Upstream `.docx`)

Host command frame lengths **must avoid integer multiples of 512 bytes** (e.g., 512 B, 1024 B). Otherwise the Cypress FX3 USB chip flag misbehaves and the FPGA does not read the buffered command.

- `Check`, `Th_num`, `Mode`, `Start/Stop`, `TriggerLayers`: `4` bytes (safe)
- `Reg1` / `Reg0`: `4 + 4 × N_chips` bytes (`28` B for 6 chips, `100` B for 24 chips; encoder must reject `len % 512 == 0`, e.g., `N_chips = 127`)
- `Th_data`: `4 + 128 × 4 = 516` bytes (safe — avoids 512 B)

### 3.5 USB Transport and Shared Bulk IN Endpoint (Hardware-Verified)

Not specified in `.docx`, verified from `legacy/usb_app2` (`main.py:42-45@3a00ac2`) and golden captures (`as-is.md` §1):

- **USB identity:** Cypress FX3 VID `0x04B4`, PID `0x00F1`, configuration 1, interface `(0, 0)`.
- **Endpoints:** Bulk OUT `EP 0x01` (host commands), Bulk IN `EP 0x81` (status frames **and** acquisition data frames).
- **Mandatory IN stream demultiplexing:** Because 4-byte `StatusFrame` (`FA <op> <val> FE`) and `USBFrame` (`FF AB 53 xx ...`) share **`EP 0x81`**, late or stop-time status frames arrive interleaved with acquisition data on the same pipe (`as-is.md` §1, `D8`). A compliant host transport must demultiplex 4-byte status frames from acquisition frames before handing data to persistence, and must never persist status frames into raw capture files.

## 4. Host to DCM Command Frames

### 4.1 Generic Command Frame (Upstream `.docx`)

Every command frame begins with a 4-byte header:

| Byte offset | Field | Size | Meaning |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | Fixed `0xFA` |
| 1 | `adm_select` | 8 bit | Board selection bitmap (`0x00` for back-end commands) |
| 2 | `op_type` | 8 bit | Operation code |
| 3 | `op_value` | 8 bit | Operation argument (`0x00` when unused) |
| `4..L-1` | `payload` | variable | Optional 4-byte-aligned payload per `op_type` |

### 4.2 Check Link (`0x01`)

- `adm_select = 0xFF` (required: probe all 8 front-end links)
- `op_type = 0x01`
- `op_value = 0x00`
- Length: 4 bytes

Purpose: discover all connected ADM boards. The returned status `value` bitmap indicates which boards are online. Acquisition may subsequently use a subset via `Start`'s `adm_select`.

### 4.3 Configure ADAS1128 Registers (`0x02`, `0x03`)

- `op_type = 0x02`: write `REG1`
- `op_type = 0x03`: write `REG0`
- `op_value = 0x00`
- Payload: repeated 4-byte entries (`chip_id`, `reg_value[23:16]`, `reg_value[15:8]`, `reg_value[7:0]`), one per chip.

Notes:

- **Variable chip count (`.docx`):** `.docx` illustrates `CHIP0..CHIP5` (6 chips) and explicitly allows reducing or extending the list according to the number of ADAS1128 chips on the ADM board. All current golden captures have 6 chips per ADM; `legacy/usb_app2` supports 6 / 16 / 24 (`D12` open).
- **Hardware-verified defaults (`usb_app2`):** `0x02` (`REG1`) default `0x00AC0837`; `0x03` (`REG0`) default `0x0080010F`; sent one board at a time (`D4` open).
- **Reset behavior:** cleared by `Stop`/reset and power-off.

### 4.4 Configure Threshold Data (`0x04`)

- `op_type = 0x04`
- `op_value = threshold_ram_select` (selects the target chip's threshold RAM on the selected ADM)
- Payload: 128 × 4-byte entries (`channel_id` `0x00..0x7F`, `threshold[23:16]`, `threshold[15:8]`, `threshold[7:0]`).
- Total length: `4 + 512 = 516` bytes (avoids the 512-byte USB constraint).

Notes:

- **Naming & encoding of `op_value` (`D2` open):** `.docx` prose explains that each ADAS1128 chip on an ADM has its own threshold RAM, and its table prints `0bxxxx_xxxx` for `OP_value`. Working hardware (`legacy/usb_app2/main.py:605,820` on both `daemon-dev` and `deploy`) sends the **integer chip index (`0..N-1`)**, not a bitmask. Do **not** confuse this field with `ChipFrame.acquisition_ram_id` (`0..3`, the 4-bank ping-pong acquisition view buffer in §6.3).
- **Firmware-variant threshold value convention (owner-verified 2026-11-12, `D13` resolved):** Wire layout is identical across firmware versions, but the 24-bit threshold value meaning depends on the loaded firmware:
  - Lab firmware (`daemon-dev`): **absolute** threshold (`floor(0x4000 - kσ)`).
  - Field firmware (`deploy-*`): **relative** pedestal-subtracted threshold (`floor(mean + kσ) - 0x4000`).
- **Reset behavior:** preserved across `Stop`/reset; lost on power-off.

### 4.5 Configure Threshold Count (`0x05`)

- `op_type = 0x05`
- `op_value = threshold_count` (`Th_num`: over-threshold channel count threshold on the front-end board; `D1` open on valid range/semantics)
- Length: 4 bytes
- **Reset behavior:** cleared by `Stop`/reset and power-off.

### 4.6 Configure Acquisition Mode (`0x06`)

- `op_type = 0x06` (`Th_en`)
- `op_value = 0x01`: cosmic mode (threshold comparison enabled / zero-suppressed)
- `op_value = 0x00`: baseline mode (threshold comparison disabled / all 128 channels uploaded)
- Length: 4 bytes
- **Reset behavior:** cleared by `Stop`/reset and power-off.

### 4.7 Start or Stop Acquisition (`0x07`)

- `op_type = 0x07`
- `op_value = 0x01`: start acquisition for boards selected in `adm_select`
- `op_value = 0x00`: stop acquisition and reset front-end
- Length: 4 bytes

Stop behavior (Upstream `.docx`):

- Front-end enters global reset.
- Threshold data RAM (`0x04`) and back-end trigger layers (`0x81`) are **preserved**.
- All other front-end configuration (`REG1`, `REG0`, `Th_num`, acquisition mode) is **cleared**.
- Back-end resets only its front-end communication path; its PC USB link remains active.

Hardware-verified stop & reset semantics (`legacy/usb_app2` + owner clarification 2026-12-02 + live `shentie-device-3` FX3 bench 2026-12-04):

- **No dedicated hardware `Reset` command exists.** On `fx3/gen1`, `Stop` (`0x07`, `0x00`) is the only wire command that triggers front-end reset.
- **`Start` vs. `Stop` status-frame asymmetry (hardware-verified on `shentie-device-3`, 2026-12-04):** Whereas `Start` (`0x07`, `0x01`) emits a 4-byte status ACK (`FA 07 <mask> FE`), **`Stop` (`0x07`, `0x00`) emits NO 4-byte status ACK frame** — neither when idle (`0 B`) nor while streaming (the DCM finishes any in-flight `USBFrame` cleanly and goes silent, matching `legacy/usb_app2/main.py:704-707`, which skips `read_from_usb()` on `"Stop"`). Host `Stop` and `Recover` workflows must therefore complete via quiet-window FIFO drain on `EP 0x81` rather than awaiting a `0x07` status frame.
- **Post-`Stop` FPGA reset settle window & silent-armed `SIGKILL` recovery (hardware-verified on `shentie-device-3`, 2026-12-04):** `Stop` (`0x07`, `0x00`) triggers an ADM/FPGA reset that requires **`~1.0 s` (`post_stop_settle_ms: 1000`)** to settle before subsequent `Check` (`0x01`) or volatile re-arm `Start` (`0x07`, `0x01`): probing `Check` (`0x01`) at `100..500 ms` returns `FA 01 00 FE` (`0` online boards) and starting at `~50 ms` yields `FA 07 07 FE` with zero acquisition frames, whereas waiting `1000 ms` from `Stop` yields `FA 01 07 FE` and full streaming immediately. Moreover, if a prior process was killed (`SIGKILL`) while the front-end was armed in a low-rate or `0 Hz` masked cosmic run, `EP 0x81` may appear idle (`0 B` drained) and `Check` (`0x01`) still replies `FA 01 07 FE`, yet the next `WriteReg1` (`0x02`) is rejected with `FA 02 00 FE` by the still-armed ADMs. Host initialization (`connect`) must therefore unconditionally issue broadcast `Stop` (`FA FF 07 00`) + drain + `post_stop_settle_ms` before `Check` (`0x01`) to guarantee a true quiescent `standby` baseline.
- `legacy/usb_app2` uses `Stop` (`FA FF 07 00`, broadcast `0xFF`, `D14` open) for two distinct host-level purposes:
  1. **Reset / recovery:** sending `Stop` to force the front-end back to its reset baseline (without an active acquisition run), draining any stale FIFO bytes, and re-probing with `Check` (`0x01`).
  2. **Real acquisition stop:** a composite host operation combining `Stop` (`FA FF 07 00`), draining buffered in-flight `USBFrame`s from `EP 0x81` until the quiet window elapses, halting async capture, and closing run files.
- Synthesizing a clean "reset" capability (distinct from a composite acquisition stop) is an **upper-layer DAQ software responsibility**, not a separate wire opcode.

### 4.8 Configure Trigger Layers (`0x81`, Back-End)

- `adm_select = 0x00`
- `op_type = 0x81`
- `op_value = trigger_layer_count`
- Length: 4 bytes
- **Reset behavior:** preserved across `Stop`/reset; lost on power-off.

### 4.9 Unsupported Prototype Opcode (`0x08`, `D3` Resolved)

`legacy/usb_app2` (`main.py:802-806`) includes a legacy GUI entry `08-Filter` (`FA <adm_select> 08 <val>`). Per owner confirmation (2026-12-02), opcode `0x08` is **not supported and will not be supported**; do not implement or emit it.

## 5. DCM to Host Status Frame

Fixed 4-byte frame returned on `EP 0x81` within `0..2 s` of every host command:

| Byte offset | Field | Size | Meaning |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | Fixed `0xFA` |
| 1 | `return_op_type` | 8 bit | `0x00` (decode error) or echoed command `op_type` (`0x01..0x07`, `0x81`) |
| 2 | `value` | 8 bit | Status payload (front-end ACK bitmap or back-end status byte) |
| 3 | `frame_tail` | 8 bit | Fixed `0xFE` |

### 5.1 Status Interpretation (Upstream `.docx` + Hardware-Verified Exception)

- `return_op_type = 0x00`: back-end command decode error; host shall **resend** the command (bounded retry before escalating to recovery).
- `return_op_type in {0x01..0x07}` (front-end commands): `value` is an 8-bit ADM acknowledgement bitmap (`bit i = 1` means ADM `i` received the command). For `Check (0x01)`, `value` is the discovered online ADM bitmap.
  - **Hardware-verified `Stop (0x07, 0x00)` exception (`shentie-device-3`, 2026-12-04):** `Start (0x07, 0x01)` returns `FA 07 <mask> FE` as documented, but `Stop (0x07, 0x00)` emits **no** 4-byte `StatusFrame` (matching `legacy/usb_app2/main.py:704-707`); host stop/recovery workflows complete via quiet-window drain on `EP 0x81` instead of waiting for a `0x07` ACK.
- `return_op_type = 0x81` (back-end command): `value = 0x00` means back-end rejected/error; any non-zero `value` (`.docx` table shows `0x01`; `shentie/v1/device_3` captures observe `FA 81 04 FE`) means accepted.

## 6. DCM to Host Acquisition Data

All tables below use **0-based** 32-bit Double Word (DW) indices (`0..L-1`). Where `.docx` used 1-based numbering (`USB Frame`), the `.docx` index is noted explicitly.

### 6.1 USB Frame

Each `USB Frame` wraps exactly one `ADM Frame`. Total length is `N + 3` 32-bit words (`.docx` numbers DWs `1..N+3`; normalized here to `0..N+2`):

| DW offset (0-based) | `.docx` DW | Wire layout (big-endian) | Meaning |
| --- | --- | --- | --- |
| 0 | 1 | `FF AB 53 xx` | Header sentinel; `xx = 0x0B` normal (cosmic) trigger, `0x0F` baseline mode |
| 1 | 2 | `xx xx D4 yy` | `xxxx = frame_index` (16-bit unsigned), `0xD4` fixed marker, `yy = adm_index` (`0..7`) |
| 2 | 3 | `yy yy yy yy` | `dcm_sync_id` (32-bit unsigned, starts at 0) |
| `3 .. N-1` | `4 .. N` | `ADM Frame` | Exactly one embedded `ADM Frame` (`N - 3` words) |
| `N` | `N + 1` | `tt tt tt tt` | `device_timestamp` (**32-bit unsigned**, 8 ns LSB) |
| `N + 1` | `N + 2` | `FF CC 00 00` | Fixed USB frame trailer |
| `N + 2` | `N + 3` | `cc cc cc cc` | 32-bit `crc` covering this USB frame |

Rules and proven clarifications:

- **`frame_index` (`.docx` contradiction resolved by captures, `D10` open for firmware sign-off):** `.docx` prose says *"从1开始"* while the `.docx` table says *"from 0"*. Golden captures (`as-is.md` §4) confirm a single **DCM-wide 16-bit counter starting at `0`**, reset on `Start`, continuous across file rotations, and wrapping modulo `65536` (`0xFFFF → 0x0000`). A non-modulo-1 discontinuity indicates packet loss and a hardware/transport fault.
- **Unordered `adm_index` (`.docx`):** Multiple ADM frames for the same trigger are sent in separate USB frames and are not required to arrive in `adm_index` order. (Captures observe them arriving adjacently per trigger, but host decoders must not require adjacency.)
- **`device_timestamp` 32-bit wrap (hardware-verified, `D11` open):** Because DW `N` is a single 32-bit word with 8 ns resolution, it wraps every `2^32 × 8 ns ≈ 34.3597 s`. Host time reconstruction must unwrap it using periodic clock-correlation records (DAQ-4 / DAQ-5).
- **`crc` algorithm (hardware-verified, `D9` open):** `.docx` leaves the CRC algorithm unspecified. Golden captures (`as-is.md` §4) verify **CRC-32/MPEG-2** (`poly = 0x04C11DB7`, `init = 0xFFFFFFFF`, `refin = false`, `refout = false`, `xorout = 0x00000000`) computed over DW `0` (`FFAB53xx`) through DW `N + 1` (`FFCC0000`) inclusive.

### 6.2 ADM Frame

| DW offset (0-based) | Wire layout (big-endian) | Meaning |
| --- | --- | --- |
| 0 | `AC 0F xx xx` | Header sentinel; `xxxx = frame_length_words = byte_length / 4 + 5` (4 header DWs + payload DWs + 1 trailer DW) |
| 1 | `trigger_id` | 32-bit unsigned event identifier (starts at 0) |
| 2 | `adm_sync_id` | 32-bit unsigned sampling cycle counter (starts at 0) |
| 3 | `byte_length` | 32-bit byte count of all embedded `Chip Frame`s (excludes ADM 4-DW header and 1-DW trailer; must be divisible by 4) |
| `4 .. M` | `Chip 0 .. Chip i` | One `Chip Frame` per ADAS1128 chip on the ADM, ordered by ascending `chip_id` |
| `M + 1` | `FF FE AA AA` | Fixed ADM trailer |

Rules:

- `adm_index` is supplied only by the enclosing `USB Frame` (DW 1 low byte).
- Within one logical event (same `trigger_id`), `adm_sync_id` should match across all contributing ADMs; captures also show `dcm_sync_id == adm_sync_id`.

### 6.3 Chip Frame

| DW offset (0-based) | Wire layout (big-endian) | Meaning |
| --- | --- | --- |
| 0 | `FA xx yy ee` | `0xFA` header; `xx = chip_id` (from 0); `yy = acquisition_ram_id` (`0..3`, 4-bank ping-pong buffer aligning view windows across layers); `ee = word_count` (8-bit unsigned) |
| 1 | `00 0A zz zz` | Temperature word: `xx = 0x00`, `yy = 0x0A`, `zzzz = TEMP` (16-bit raw ADAS1128 temperature) |
| `2 .. O + 1` | `xx yy yy yy` | Hit channel records (`0..128` entries): `xx = chn_id` (**1-based `0x01..0x80` = `1..128`**; distinct from `0x00` TEMP and `0x81..0x83` trailers), `yyyyyy = adc_data` (24-bit unsigned) |
| `O + 2` | `81 yy zz zz` | `0x81` tag, `yy = SR` (ADAS1128 status register), `zzzz = VT` (voltage test input) |
| `O + 3` | `82 yy yy yy` | `0x82` tag, `yyyyyy = CR0` (24-bit configuration register 0) |
| `O + 4` | `83 yy yy yy` | `0x83` tag, `yyyyyy = CR1` (24-bit configuration register 1) |

Rules and proven clarifications:

- **`ee` (`word_count`, hardware-verified):** `.docx` leaves the base of `word_nr` implicit. Golden captures prove `ee = num_hits + 4` (excludes DW 0 header; includes 1 temperature word + `num_hits` channel words + 3 trailer telemetry words). Total Chip Frame size is `ee + 1` words (`5` words when `num_hits = 0`; `133` words / `ee = 0x84` in baseline mode with all 128 channels).
- **Empty chip frames (`.docx`):** Even if a chip has zero over-threshold hits, its 5-word empty `Chip Frame` is still uploaded so the 3-layer frame structure stays invariant.
- **Zero suppression:** Cosmic mode (`0x0B`) uploads only over-threshold channels; baseline mode (`0x0F`) uploads all 128 channels.
- **1-based `chn_id` (`0x01..0x80`) vs 0-based `Th_data` (`0x00..0x7F`) (`.docx` Table 12 & hardware-verified):** Every high byte in a `Chip Frame` carries a distinct non-overlapping tag: `0x00` (`0`) is the `TEMP` word (`00 0A zzzz`), **`0x01..0x80` (`1..128`)** are the 128 ADAS1128 ADC channels (confirmed in `F1` baseline captures where `min=0x01, max=0x80, count=128`, and in `legacy/usb_app2/baseline.py:144`), `0x81` (`129`) is `SR`/`VT`, `0x82` (`130`) is `CR0`, and `0x83` (`131`) is `CR1`. Note that host `Th_data` commands (`0x04`, `.docx` Table 4) index the same 128 channels as 0-based `0x00..0x7F` (`CH0..CH127`).

## 7. Event Aggregation Guidance (Wire-Level)

From `.docx` (for downstream event builders; host-side event EDM and schemas live in `core/contracts/science/pipeline/`, not in `ref/fx3/gen1/schema/`):

- **Strict aggregation key:** `trigger_id` (ADM Frame DW 1).
- **Consistency / diagnostic metadata (never primary keys):** `dcm_sync_id`, `adm_sync_id`, `frame_index`, `device_timestamp`, `acquisition_ram_id`.
- Up to 8 ADM frames may contribute to one event; their USB frames are not guaranteed to arrive sorted by `adm_index`.

## 8. Reset and Persistence Semantics (Upstream `.docx`)

| Item | Opcode | After `Stop` / reset | After power loss |
| --- | --- | --- | --- |
| ADAS1128 `REG1` / `REG0` | `0x02`, `0x03` | cleared | cleared |
| Threshold data RAM | `0x04` | **preserved** | lost |
| Threshold count (`Th_num`) | `0x05` | cleared | cleared |
| Acquisition mode (`Th_en`) | `0x06` | cleared | cleared |
| Back-end trigger layers | `0x81` | **preserved** | lost |

## 9. Compliance Notes

A host implementation for `fx3/gen1` is compliant with this specification if it:

1. Emits and parses the exact big-endian sentinels, packed bitfields, and length relations defined in §§4–6, and enforces command frame length `len % 512 != 0`.
2. Demultiplexes 4-byte `StatusFrame`s from `USBFrame`s on shared Bulk IN `EP 0x81`, and never persists status frames into raw acquisition files.
3. Enforces the `0..2 s` status timeout (escalating to `Stop` + recovery + reconfigure) while treating `return_op_type = 0x00` as a bounded command-resend error.
4. Validates USB frame CRC-32/MPEG-2 and modulo-65536 `frame_index` continuity, flagging discontinuities as faults.
5. Treats `device_timestamp` as a 32-bit 8 ns wrapping counter (~34.36 s period) and aggregates events strictly by `trigger_id`.
