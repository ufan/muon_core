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
| `tomlplusplus/` | `marzer/tomlplusplus` | `9cd09ed` | MIT | Human-authored `CampaignConfig` TOML parser & JSON formatter (`ADR-017` Layer 1A `P1`) |
| `jsoncons/` | `danielaparker/jsoncons` | `6603831` (`jsoncons` + `jsonschema` + `jsonpointer`) | BSL-1.0 | Draft 2020-12 runtime schema validator isolated in 1 TU (`ADR-017` Layer 1B `P1`) |
| `rapidcsv/` | `d99kris/rapidcsv` | `v9.09` | BSD-3-Clause | Tabular conditions RFC 4180 CSV I/O (`ChannelMap`, `PedestalCalibration`, `TriggerThresholdConfig`, `ADR-017` Layer 1C `P1`) |
| `sqlitecpp/` | `SRombauts/SQLiteCpp` | `v4.0.0` (`7302cd3`) | MIT | RAII wrapper over system `libsqlite3` WAL IOV & 7×24 DQM database (`ADR-017` Layer 2 `P1`) |
| `asio/` | `chriskohlhoff/asio` | `v1.39.0` (`ASIO_STANDALONE`) | BSL-1.0 | Zero-Boost event loop, `asio::strand`, `steady_timer` (`timerfd CLOCK_MONOTONIC`), `signal_set`, TCP/serial (`ADR-017` Layer 3A `P1`) |
| `hfsm2/` | `andrew-gresyk/HFSM2` | `v2.12.1` (`d286577`) | MIT | Unified hierarchical & orthogonal zero-alloc statechart engine across `core/daq` and `instrument/` (`ADR-017` Layer 3B `P1`) |
