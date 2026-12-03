# Tier T0 Raw FX3 Gen1 Fixtures (`core/daq/tests/fixtures/`)

Small byte-exact slices committed in `core` per platform `ADR-011` and
`platform/iterations/2026-10-daq-iteration-1/golden-data.md` §3 so unit and
contract tests (`daq.fx3_stream_demux_t0`) run everywhere without requiring
`$MUON_DATA_ROOT`.

## Provenance

| File | Source dataset (`testdata`) | Relative path in dataset | Byte slice | Bytes | SHA-256 | Covers |
| --- | --- | --- | --- | --- | --- | --- |
| `f1_baseline_t0.dat` | `shentie@v1` | `assembly/cabin_assembly/baseline/nohv/run-0.dat` | `[0 : 640740]` | `640,740` | `9c116e13e2421dab276f8f302fb9ad240e1db9933ffa48058734e32e4ba16278` | First 198 baseline (`0x0F`) USB frames (`frame_index 0..197`, 66 triggers across ADMs `0,1,2`, 6 chips × 128 channels) + 3 leading status frames (`fa0602fe`, `fa0604fe`, `fa0707fe`). |
| `f2_cosmic_midstatus_t0.dat` | `150only@v1` | `run-30.dat` | `[769112 : 855560]` | `86,448` | `a38824cf2b2aa9e9c9ab132adee690e98203294afa78c4e271a9515edd952e32` | Final 198 cosmic (`0x0B`) USB frames (`frame_index 60768..60965`, 66 triggers across ADMs `0,1,2`, 6 zero-suppressed chips) + 1 mid-stream status frame (`fa8207fe` before frame 1953) + 1 32-bit `device_timestamp` wrap. |

Note: `150only@v1/run-30.dat` places its mid-stream status frame (`fa8207fe`) at byte offset `817,424` (before USB frame `1953` of `2046`), so `f2_cosmic_midstatus_t0.dat` cuts the final 198 USB frames (`[769112 : 855560]`) rather than `[0 : ...]` in order to include the mid-stream status frame and a 32-bit timestamp wrap.
