# Third-Party Dependencies (`core/third_party/`)

Pinned, license-audited vendored dependencies approved under `daq:ADR-010` (`P1` baseline).
System libraries (`libzstd`, `libzmq`, `cppzmq`, `nlohmann-json`, `libusb-1.0`, `libsqlite3`)
are consumed via standard CMake / pkg-config discovery on both Phase 1 `x86_64` Ubuntu and
Phase 2 ARM64 Buildroot targets.

| Directory | Upstream Project | Pinned Version | License | Role |
|---|---|---|---|---|
| `mcap/` | `foxglove/mcap` | `v2.2.0` (`ce83d8e`) | MIT | Multi-channel raw segment container (`DAQ-2`, `mcap.v1`, Zstd) |
| `libhv/` | `ithewei/libhv` | `v1.3.4` (`b1a6cbd`) | BSD-3-Clause | Multi-loop epoll HTTP/WS/SSE/OpenMetrics control server (`IControlServer`) |
| `comms/` | `commschamp/comms` | `v5.6` (`74476d7`) | MPL-2.0 | FX3 Gen1 wire command encoding & zero-allocation inline diagnostics (`fx3_wire_codec`) |
| `readerwriterqueue/` | `cameron314/readerwriterqueue` | `07abad5` (verbatim upstream, zero local patches) | BSD-2-Clause | Non-blocking SPSC `SlabLease` ring queue (`ReaderWriterQueue`, paired with `MonotonicEventSignal` Linux `eventfd`/`poll`) |
