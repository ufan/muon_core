# Tier T0 Raw FX3 Gen1 Fixtures (`core/daq/tests/fixtures/`)

Small byte-exact slices committed in `core` per platform `ADR-011` and
`platform/iterations/2026-10-daq-iteration-1/golden-data.md` §3 so unit and
contract tests (`daq.fx3_stream_demux_t0`, `daq.raw_segment_roundtrip`) run
everywhere without requiring `$MUON_DATA_ROOT`.

## Provenance

| File | Source dataset (`testdata`) | Relative path in dataset | Byte slice | Bytes | SHA-256 | Covers |
| --- | --- | --- | --- | --- | --- | --- |
| `f1_baseline_t0.dat` | `shentie@v1` | `assembly/cabin_assembly/baseline/nohv/run-0.dat` | `[0 : 640740]` | `640,740` | `9c116e13e2421dab276f8f302fb9ad240e1db9933ffa48058734e32e4ba16278` | First 198 baseline (`0x0F`) USB frames (`frame_index 0..197`, 66 triggers across ADMs `0,1,2`, 6 chips × 128 channels `0x01..0x80`) + 3 leading status frames (`fa0602fe`, `fa0604fe`, `fa0707fe`). |
| `f2_cosmic_t0.dat` | `shentie@v1` | `device_3/20260311_1835/run-0.dat` | `[0 : 129880]` | `129,880` | `d4c15ec0fcf3e1a3ca0f55421d14e58b4387ee638f7db70bd9a74200aca83695` | First 330 cosmic (`0x0B`) USB frames (`frame_index 0..329`, 110 triggers across ADMs `0,1,2`, 6 zero-suppressed chips) + 3 leading status frames (`fa0504fe`, `fa8104fe`, `fa0707fe`) + 1 32-bit `device_timestamp` wrap (at frame 306). |
