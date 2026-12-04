#include "muon/daq/stream/raw_stream_tap.hh"

#include <zmq.h>

#include <atomic>
#include <cstring>
#include <utility>

namespace muon::daq {

namespace {

constexpr std::size_t kTapHeaderWireBytes = 44U;

void EncodeTapHeader(const RawTapFrameHeader& h, std::byte* dst) noexcept {
  auto put16 = [](std::byte* p, std::uint16_t v) {
    p[0] = static_cast<std::byte>(v & 0xFFU);
    p[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  };
  auto put32 = [](std::byte* p, std::uint32_t v) {
    p[0] = static_cast<std::byte>(v & 0xFFU);
    p[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    p[2] = static_cast<std::byte>((v >> 16U) & 0xFFU);
    p[3] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  };
  auto put64 = [](std::byte* p, std::uint64_t v) {
    for (std::size_t i = 0; i < 8; ++i) {
      p[i] = static_cast<std::byte>((v >> (8U * i)) & 0xFFU);
    }
  };
  put32(dst + 0, h.magic);
  put32(dst + 4, h.version);
  put64(dst + 8, h.sequence_no);
  put64(dst + 16, h.host_mono_ns);
  put32(dst + 24, h.byte_length);
  put16(dst + 28, h.first_frame_index);
  put16(dst + 30, h.frame_count);
  put16(dst + 32, h.flags);
  put16(dst + 34, h.reserved);
  put64(dst + 36, h.dropped_before);
}

bool DecodeTapHeader(const std::byte* src, std::size_t len, RawTapFrameHeader& out) noexcept {
  if (len != kTapHeaderWireBytes) {
    return false;
  }
  auto get16 = [](const std::byte* p) -> std::uint16_t {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(static_cast<std::uint8_t>(p[0])) |
        (static_cast<std::uint16_t>(static_cast<std::uint8_t>(p[1])) << 8U));
  };
  auto get32 = [](const std::byte* p) -> std::uint32_t {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[1])) << 8U) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[2])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[3])) << 24U);
  };
  auto get64 = [](const std::byte* p) -> std::uint64_t {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
      v |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[i])) << (8U * i);
    }
    return v;
  };
  out.magic = get32(src + 0);
  out.version = get32(src + 4);
  if (out.magic != 0x54415031U || out.version != 1U) {
    return false;
  }
  out.sequence_no = get64(src + 8);
  out.host_mono_ns = get64(src + 16);
  out.byte_length = get32(src + 24);
  out.first_frame_index = get16(src + 28);
  out.frame_count = get16(src + 30);
  out.flags = get16(src + 32);
  out.reserved = get16(src + 34);
  out.dropped_before = get64(src + 36);
  return true;
}

}  // namespace

struct ZmqStreamTap::Impl {
  void* ctx{nullptr};
  void* pub_sock{nullptr};
  bool running{false};

  std::atomic<std::uint64_t> published_chunks{0};
  std::atomic<std::uint64_t> published_bytes{0};
  std::atomic<std::uint64_t> dropped_chunks{0};
};

ZmqStreamTap::ZmqStreamTap(RawStreamTapConfig config)
    : config_(std::move(config)), impl_(std::make_unique<Impl>()) {}

ZmqStreamTap::~ZmqStreamTap() { Stop(); }

bool ZmqStreamTap::Start() {
  if (impl_->running) {
    return true;
  }
  impl_->ctx = zmq_ctx_new();
  if (impl_->ctx == nullptr) {
    return false;
  }
  zmq_ctx_set(impl_->ctx, ZMQ_IO_THREADS, config_.io_threads);

  impl_->pub_sock = zmq_socket(impl_->ctx, ZMQ_PUB);
  if (impl_->pub_sock == nullptr) {
    Stop();
    return false;
  }

  const int linger = 0;
  const int sndhwm = config_.sndhwm;
  const int sndtimeo = 0;
  const int nodrop = 0;
  zmq_setsockopt(impl_->pub_sock, ZMQ_LINGER, &linger, sizeof(linger));
  zmq_setsockopt(impl_->pub_sock, ZMQ_SNDHWM, &sndhwm, sizeof(sndhwm));
  zmq_setsockopt(impl_->pub_sock, ZMQ_SNDTIMEO, &sndtimeo, sizeof(sndtimeo));
  zmq_setsockopt(impl_->pub_sock, ZMQ_XPUB_NODROP, &nodrop, sizeof(nodrop));

  if (zmq_bind(impl_->pub_sock, config_.endpoint.c_str()) != 0) {
    Stop();
    return false;
  }

  impl_->running = true;
  return true;
}

void ZmqStreamTap::Stop() noexcept {
  impl_->running = false;
  if (impl_->pub_sock != nullptr) {
    zmq_close(impl_->pub_sock);
    impl_->pub_sock = nullptr;
  }
  if (impl_->ctx != nullptr) {
    zmq_ctx_term(impl_->ctx);
    impl_->ctx = nullptr;
  }
}

bool ZmqStreamTap::TryPublish(SlabLease lease) noexcept {
  if (!impl_->running || impl_->pub_sock == nullptr || !lease) {
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }

  const auto& meta = lease.meta();
  const std::size_t payload_len = meta.valid_bytes;
  auto* payload_ptr = lease.mutable_data();

  RawTapFrameHeader hdr{};
  hdr.sequence_no = meta.sequence_no;
  hdr.host_mono_ns = meta.host_mono_ns;
  hdr.byte_length = static_cast<std::uint32_t>(payload_len);
  hdr.first_frame_index = meta.first_frame_index;
  hdr.frame_count = meta.frame_count;
  hdr.flags = meta.flags;
  hdr.dropped_before = impl_->dropped_chunks.load(std::memory_order_relaxed);

  std::byte hdr_wire[kTapHeaderWireBytes]{};
  EncodeTapHeader(hdr, hdr_wire);

  // Frame 0: topic
  zmq_msg_t topic_msg;
  if (zmq_msg_init_size(&topic_msg, config_.topic.size()) != 0) {
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }
  std::memcpy(zmq_msg_data(&topic_msg), config_.topic.data(), config_.topic.size());

  // Frame 1: fixed 44-byte binary metadata header
  zmq_msg_t hdr_msg;
  if (zmq_msg_init_size(&hdr_msg, kTapHeaderWireBytes) != 0) {
    zmq_msg_close(&topic_msg);
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }
  std::memcpy(zmq_msg_data(&hdr_msg), hdr_wire, kTapHeaderWireBytes);

  // Frame 2: zero-copy payload directly referencing the SlabStore slot.
  // Ownership transfers to libzmq; SlabStore::ExternalFreeCallback releases the slot
  // on whichever thread finishes sending (or immediately on zmq_msg_close on error).
  zmq_msg_t payload_msg;
  auto* token = lease.DetachForExternalCallback();
  if (zmq_msg_init_data(&payload_msg,
                        payload_ptr,
                        payload_len,
                        &SlabStore::ExternalFreeCallback,
                        token) != 0) {
    SlabStore::ExternalFreeCallback(payload_ptr, token);
    zmq_msg_close(&hdr_msg);
    zmq_msg_close(&topic_msg);
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }

  if (zmq_msg_send(&topic_msg, impl_->pub_sock, ZMQ_SNDMORE | ZMQ_DONTWAIT) < 0) {
    zmq_msg_close(&topic_msg);
    zmq_msg_close(&hdr_msg);
    zmq_msg_close(&payload_msg);
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }
  if (zmq_msg_send(&hdr_msg, impl_->pub_sock, ZMQ_SNDMORE | ZMQ_DONTWAIT) < 0) {
    zmq_msg_close(&hdr_msg);
    zmq_msg_close(&payload_msg);
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }
  if (zmq_msg_send(&payload_msg, impl_->pub_sock, ZMQ_DONTWAIT) < 0) {
    zmq_msg_close(&payload_msg);
    impl_->dropped_chunks.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }

  impl_->published_chunks.fetch_add(1U, std::memory_order_relaxed);
  impl_->published_bytes.fetch_add(payload_len, std::memory_order_relaxed);
  return true;
}

RawStreamTapStats ZmqStreamTap::stats() const noexcept {
  RawStreamTapStats s{};
  s.published_chunks = impl_->published_chunks.load(std::memory_order_relaxed);
  s.published_bytes = impl_->published_bytes.load(std::memory_order_relaxed);
  s.dropped_chunks = impl_->dropped_chunks.load(std::memory_order_relaxed);
  return s;
}

struct ZmqStreamSubscriber::Impl {
  void* ctx{nullptr};
  void* sub_sock{nullptr};
};

ZmqStreamSubscriber::ZmqStreamSubscriber(std::string endpoint, std::string topic, int rcvhwm)
    : endpoint_(std::move(endpoint)),
      topic_(std::move(topic)),
      rcvhwm_(rcvhwm),
      impl_(std::make_unique<Impl>()) {}

ZmqStreamSubscriber::~ZmqStreamSubscriber() { Close(); }

bool ZmqStreamSubscriber::Connect() {
  if (impl_->sub_sock != nullptr) {
    return true;
  }
  impl_->ctx = zmq_ctx_new();
  if (impl_->ctx == nullptr) {
    return false;
  }
  impl_->sub_sock = zmq_socket(impl_->ctx, ZMQ_SUB);
  if (impl_->sub_sock == nullptr) {
    Close();
    return false;
  }
  const int linger = 0;
  zmq_setsockopt(impl_->sub_sock, ZMQ_LINGER, &linger, sizeof(linger));
  zmq_setsockopt(impl_->sub_sock, ZMQ_RCVHWM, &rcvhwm_, sizeof(rcvhwm_));
  zmq_setsockopt(impl_->sub_sock, ZMQ_SUBSCRIBE, topic_.data(), topic_.size());
  if (zmq_connect(impl_->sub_sock, endpoint_.c_str()) != 0) {
    Close();
    return false;
  }
  return true;
}

void ZmqStreamSubscriber::Close() noexcept {
  if (impl_->sub_sock != nullptr) {
    zmq_close(impl_->sub_sock);
    impl_->sub_sock = nullptr;
  }
  if (impl_->ctx != nullptr) {
    zmq_ctx_term(impl_->ctx);
    impl_->ctx = nullptr;
  }
}

bool ZmqStreamSubscriber::Receive(RawTapFrameHeader& header_out,
                                  std::vector<std::byte>& payload_out,
                                  int timeout_ms) {
  if (impl_->sub_sock == nullptr) {
    return false;
  }
  zmq_setsockopt(impl_->sub_sock, ZMQ_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));

  zmq_msg_t topic_msg;
  zmq_msg_init(&topic_msg);
  if (zmq_msg_recv(&topic_msg, impl_->sub_sock, 0) < 0) {
    zmq_msg_close(&topic_msg);
    return false;
  }
  const bool more1 = (zmq_msg_more(&topic_msg) != 0);
  zmq_msg_close(&topic_msg);
  if (!more1) {
    return false;
  }

  zmq_msg_t hdr_msg;
  zmq_msg_init(&hdr_msg);
  if (zmq_msg_recv(&hdr_msg, impl_->sub_sock, 0) < 0) {
    zmq_msg_close(&hdr_msg);
    return false;
  }
  const bool hdr_ok = DecodeTapHeader(
      static_cast<const std::byte*>(zmq_msg_data(&hdr_msg)), zmq_msg_size(&hdr_msg), header_out);
  const bool more2 = (zmq_msg_more(&hdr_msg) != 0);
  zmq_msg_close(&hdr_msg);
  if (!hdr_ok || !more2) {
    return false;
  }

  zmq_msg_t payload_msg;
  zmq_msg_init(&payload_msg);
  if (zmq_msg_recv(&payload_msg, impl_->sub_sock, 0) < 0) {
    zmq_msg_close(&payload_msg);
    return false;
  }
  const std::size_t psz = zmq_msg_size(&payload_msg);
  payload_out.resize(psz);
  if (psz > 0) {
    std::memcpy(payload_out.data(), zmq_msg_data(&payload_msg), psz);
  }
  zmq_msg_close(&payload_msg);
  return true;
}

}  // namespace muon::daq
