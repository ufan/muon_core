#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"

int main() {
  using muon::daq::SlabLease;
  using muon::daq::SlabStore;
  using muon::daq::SlabStoreConfig;

  // 1. Verify page alignment, watermarks, and bounded exhaustion behavior.
  SlabStoreConfig cfg{};
  cfg.slot_count = 16;
  cfg.slot_bytes = 8192;
  cfg.soft_watermark_pct = 75;  // 12 slots
  cfg.hard_watermark_pct = 95;  // 15 slots

  SlabStore store(cfg);
  if (store.slot_count() != 16 || store.slot_bytes() != 8192) {
    std::cerr << "unexpected SlabStore geometry\n";
    return EXIT_FAILURE;
  }

  std::vector<SlabLease> held;
  for (std::size_t i = 0; i < 16; ++i) {
    auto lease = store.TryAcquire();
    if (!lease) {
      std::cerr << "expected slot acquire #" << i << " to succeed\n";
      return EXIT_FAILURE;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(lease.data());
    if ((addr % 4096U) != 0U) {
      std::cerr << "slot " << i << " is not 4 KiB page aligned\n";
      return EXIT_FAILURE;
    }
    if (i == 10 && store.is_soft_watermark_reached()) {
      std::cerr << "soft watermark tripped too early\n";
      return EXIT_FAILURE;
    }
    if (i == 11 && !store.is_soft_watermark_reached()) {
      std::cerr << "soft watermark did not trip at 12/16 (75%)\n";
      return EXIT_FAILURE;
    }
    if (i == 14 && !store.is_hard_watermark_reached()) {
      std::cerr << "hard watermark did not trip at 15/16 (95%)\n";
      return EXIT_FAILURE;
    }
    held.push_back(std::move(lease));
  }

  // 17th acquire must fail cleanly without allocating heap memory.
  if (auto overflow = store.TryAcquire(); overflow) {
    std::cerr << "expected 17th acquire to fail when bounded arena is full\n";
    return EXIT_FAILURE;
  }
  if (store.stats().acquire_failures != 1) {
    std::cerr << "acquire_failures counter mismatch\n";
    return EXIT_FAILURE;
  }

  // Release all slots and verify zero active slots.
  held.clear();
  if (store.active_slots() != 0 || store.is_soft_watermark_reached()) {
    std::cerr << "slots did not return cleanly to free list\n";
    return EXIT_FAILURE;
  }

  // 2. Multi-threaded intrusive refcount fan-out + unregistered external thread callback
  //    (simulates USB producer + MCAP disk writer + libzmq I/O thread ExternalFreeCallback).
  constexpr std::size_t kIterations = 20000;
  std::atomic<std::size_t> completed{0};

  for (std::size_t i = 0; i < kIterations; ++i) {
    SlabLease base = store.TryAcquire();
    while (!base) {
      std::this_thread::yield();
      base = store.TryAcquire();
    }
    base.meta().sequence_no = i;
    base.meta().valid_bytes = 64;
    std::memset(base.mutable_data(), static_cast<int>(i & 0xFFU), 64);

    // Fan-out to 2 extra owners: one RAII lease, one detached ExternalReleaseToken.
    SlabLease disk_lease = base.Share();
    SlabLease zmq_lease = base.Share();
    auto* token = zmq_lease.DetachForExternalCallback();
    base.Reset();

    if ((i % 2000U) == 0U) {
      // Spawn a fresh unregistered thread to prove ExternalFreeCallback works from arbitrary threads.
      std::thread ext([token, &completed]() {
        SlabStore::ExternalFreeCallback(nullptr, token);
        completed.fetch_add(1U, std::memory_order_relaxed);
      });
      disk_lease.Reset();
      ext.join();
    } else {
      SlabStore::ExternalFreeCallback(nullptr, token);
      disk_lease.Reset();
      completed.fetch_add(1U, std::memory_order_relaxed);
    }
  }

  const auto st = store.stats();
  if (completed.load() != kIterations || st.active_slots != 0 ||
      st.total_acquires != st.total_releases) {
    std::cerr << "SlabStore refcount mismatch: active=" << st.active_slots
              << " acquires=" << st.total_acquires << " releases=" << st.total_releases << "\n";
    return EXIT_FAILURE;
  }

  std::cout << "slab_store_test ok (slots=" << st.slot_count
            << ", total_acquires=" << st.total_acquires
            << ", peak_active=" << st.peak_active_slots << ")\n";
  return EXIT_SUCCESS;
}
