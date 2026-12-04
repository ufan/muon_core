#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/stream/raw_stream_tap.hh"

namespace {

using muon::daq::RawStreamTapConfig;
using muon::daq::RawTapFrameHeader;
using muon::daq::SlabLease;
using muon::daq::SlabStore;
using muon::daq::SlabStoreConfig;
using muon::daq::ZmqStreamSubscriber;
using muon::daq::ZmqStreamTap;

// Child process helper: connects to endpoint, reads target_count chunks verifying payload byte
// pattern, then either exits cleanly (exit_after_target=true) or blocks forever awaiting SIGKILL.
int RunSubscriberChild(const std::string& endpoint,
                       std::size_t target_count,
                       bool hold_for_sigkill,
                       int ready_pipe_wr) {
  ZmqStreamSubscriber sub(endpoint, "muon.daq.raw", 64);
  if (!sub.Connect()) {
    return 10;
  }

  std::size_t received = 0;
  std::uint64_t last_seq = 0;
  bool signalled_ready = false;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (received < target_count && std::chrono::steady_clock::now() < deadline) {
    RawTapFrameHeader hdr{};
    std::vector<std::byte> payload;
    if (sub.Receive(hdr, payload, 100)) {
      if (hdr.byte_length != payload.size() || payload.size() != 1024U) {
        return 11;
      }
      const auto expected_byte = static_cast<std::byte>(hdr.sequence_no & 0xFFU);
      if (payload[0] != expected_byte || payload[1023] != expected_byte) {
        return 12;
      }
      if (received > 0 && hdr.sequence_no <= last_seq) {
        return 13;
      }
      last_seq = hdr.sequence_no;
      ++received;
      if (!signalled_ready && received >= 5) {
        const char ok = 'R';
        if (::write(ready_pipe_wr, &ok, 1) == 1) {
          signalled_ready = true;
        }
      }
    }
  }

  if (received < target_count) {
    return 14;
  }

  if (hold_for_sigkill) {
    const char done = 'D';
    (void)::write(ready_pipe_wr, &done, 1);
    for (;;) {
      ::pause();
    }
  }
  return 0;
}

}  // namespace

int main() {
  const std::string ipc_path =
      "/tmp/muon_daq_zmq_tap_" + std::to_string(static_cast<long>(::getpid())) + ".ipc";
  const std::string endpoint = "ipc://" + ipc_path;
  std::remove(ipc_path.c_str());

  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 64;
  slab_cfg.slot_bytes = 4096;
  SlabStore store(slab_cfg);

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = endpoint;
  tap_cfg.topic = "muon.daq.raw";
  tap_cfg.sndhwm = 64;

  ZmqStreamTap tap(tap_cfg);
  if (!tap.Start()) {
    std::cerr << "ZmqStreamTap::Start failed on " << endpoint << "\n";
    return EXIT_FAILURE;
  }

  // Phase 1: Fork subscriber 1, receive >= 50 zero-copy chunks, then SIGKILL subscriber mid-stream.
  int pipe1[2]{-1, -1};
  if (::pipe(pipe1) != 0) {
    return EXIT_FAILURE;
  }

  pid_t child1 = ::fork();
  if (child1 < 0) {
    return EXIT_FAILURE;
  }
  if (child1 == 0) {
    ::close(pipe1[0]);
    _exit(RunSubscriberChild(endpoint, 50, true, pipe1[1]));
  }
  ::close(pipe1[1]);

  std::uint64_t seq = 1;
  auto publish_one = [&]() -> bool {
    SlabLease lease = store.TryAcquire();
    const auto spin_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (!lease && std::chrono::steady_clock::now() < spin_deadline) {
      std::this_thread::yield();
      lease = store.TryAcquire();
    }
    if (!lease) {
      return false;
    }
    lease.meta().sequence_no = seq;
    lease.meta().host_mono_ns = seq * 1000ULL;
    lease.meta().valid_bytes = 1024U;
    std::memset(lease.mutable_data(), static_cast<int>(seq & 0xFFU), 1024U);
    ++seq;
    return tap.TryPublish(std::move(lease));
  };

  // Publish until child1 signals 'D' (received 50 chunks and parked waiting for SIGKILL).
  bool got_done = false;
  const auto p1_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!got_done && std::chrono::steady_clock::now() < p1_deadline) {
    if (!publish_one()) {
      std::cerr << "SlabStore exhausted during Phase 1\n";
      ::kill(child1, SIGKILL);
      ::waitpid(child1, nullptr, 0);
      return EXIT_FAILURE;
    }
    struct timeval tv{0, 1000};
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(pipe1[0], &rfds);
    if (::select(pipe1[0] + 1, &rfds, nullptr, nullptr, &tv) > 0) {
      char ch = 0;
      if (::read(pipe1[0], &ch, 1) == 1 && ch == 'D') {
        got_done = true;
      }
    }
  }
  ::close(pipe1[0]);

  if (!got_done) {
    std::cerr << "child1 did not reach 50 chunks in time\n";
    ::kill(child1, SIGKILL);
    ::waitpid(child1, nullptr, 0);
    return EXIT_FAILURE;
  }

  // Phase 2: SIGKILL subscriber 1 while publisher keeps bursting 300 chunks non-blocking.
  ::kill(child1, SIGKILL);
  int status1 = 0;
  ::waitpid(child1, &status1, 0);

  for (int i = 0; i < 300; ++i) {
    if (!publish_one()) {
      std::cerr << "publisher stalled or leaked SlabStore after SIGKILL at burst " << i << "\n";
      return EXIT_FAILURE;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }

  // Phase 3: Fork subscriber 2 and prove live reconnect on the exact same ipc:// endpoint.
  int pipe2[2]{-1, -1};
  if (::pipe(pipe2) != 0) {
    return EXIT_FAILURE;
  }
  pid_t child2 = ::fork();
  if (child2 < 0) {
    return EXIT_FAILURE;
  }
  if (child2 == 0) {
    ::close(pipe2[0]);
    _exit(RunSubscriberChild(endpoint, 30, false, pipe2[1]));
  }
  ::close(pipe2[1]);

  int status2 = 0;
  bool child2_exited = false;
  const auto p3_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!child2_exited && std::chrono::steady_clock::now() < p3_deadline) {
    if (!publish_one()) {
      std::cerr << "SlabStore exhausted during Phase 3 reconnect\n";
      ::kill(child2, SIGKILL);
      ::waitpid(child2, nullptr, 0);
      return EXIT_FAILURE;
    }
    if (::waitpid(child2, &status2, WNOHANG) == child2) {
      child2_exited = true;
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ::close(pipe2[0]);

  if (!child2_exited || !WIFEXITED(status2) || WEXITSTATUS(status2) != 0) {
    std::cerr << "child2 live reconnect verification failed\n";
    if (!child2_exited) {
      ::kill(child2, SIGKILL);
      ::waitpid(child2, nullptr, 0);
    }
    return EXIT_FAILURE;
  }

  // Stop tap and verify 100% of zero-copy SlabStore leases were returned by libzmq's I/O thread.
  tap.Stop();
  std::remove(ipc_path.c_str());

  const auto st = store.stats();
  if (st.active_slots != 0 || st.total_acquires != st.total_releases) {
    std::cerr << "zero-copy SlabStore leak detected after ZmqStreamTap::Stop: active="
              << st.active_slots << " acquires=" << st.total_acquires
              << " releases=" << st.total_releases << "\n";
    return EXIT_FAILURE;
  }

  std::cout << "zmq_slab_tap_test ok (published=" << tap.stats().published_chunks
            << ", slab_acquires=" << st.total_acquires
            << ", active_slots=" << st.active_slots << ")\n";
  return EXIT_SUCCESS;
}
