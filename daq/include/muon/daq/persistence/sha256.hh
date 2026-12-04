#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace muon::daq {

// Self-contained FIPS 180-4 incremental SHA-256 hasher (zero OpenSSL dependency for ARM64
// Buildroot portability and zero post-close disk re-read during MCAP segment sealing).
class Sha256Hasher {
 public:
  Sha256Hasher() noexcept { Reset(); }

  void Reset() noexcept {
    state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
              0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    total_bits_ = 0;
    buffer_len_ = 0;
    finalized_ = false;
    final_hex_.clear();
  }

  void Update(const void* data, std::size_t len) noexcept {
    if (finalized_ || data == nullptr || len == 0) {
      return;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    while (len > 0) {
      const std::size_t space = 64U - buffer_len_;
      const std::size_t take = (len < space) ? len : space;
      std::memcpy(buffer_.data() + buffer_len_, bytes, take);
      buffer_len_ += take;
      bytes += take;
      len -= take;
      total_bits_ += static_cast<std::uint64_t>(take) * 8ULL;
      if (buffer_len_ == 64U) {
        Transform(buffer_.data());
        buffer_len_ = 0;
      }
    }
  }

  // Finalizes the digest (idempotent on repeated calls) and returns lowercase 64-char hex.
  [[nodiscard]] const std::string& FinalHex() {
    if (finalized_) {
      return final_hex_;
    }
    buffer_[buffer_len_++] = 0x80U;
    if (buffer_len_ > 56U) {
      std::memset(buffer_.data() + buffer_len_, 0, 64U - buffer_len_);
      Transform(buffer_.data());
      buffer_len_ = 0;
    }
    std::memset(buffer_.data() + buffer_len_, 0, 56U - buffer_len_);
    for (int i = 0; i < 8; ++i) {
      buffer_[56 + i] = static_cast<std::uint8_t>((total_bits_ >> (56 - i * 8)) & 0xFFU);
    }
    Transform(buffer_.data());

    static constexpr char kHex[] = "0123456789abcdef";
    final_hex_.clear();
    final_hex_.reserve(64);
    for (std::uint32_t w : state_) {
      for (int shift = 28; shift >= 0; shift -= 4) {
        final_hex_.push_back(kHex[(w >> shift) & 0xFU]);
      }
    }
    finalized_ = true;
    return final_hex_;
  }

 private:
  void Transform(const std::uint8_t block[64]) noexcept {
    static constexpr std::uint32_t kK[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
        0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
        0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
        0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
        0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
        0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
        0xc67178f2U};

    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(block[i * 4 + 0]) << 24U) |
             (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16U) |
             (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8U) |
             static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t x = w[i - 15];
      const std::uint32_t y = w[i - 2];
      const std::uint32_t s0 = ((x >> 7U) | (x << 25U)) ^ ((x >> 18U) | (x << 14U)) ^ (x >> 3U);
      const std::uint32_t s1 = ((y >> 17U) | (y << 15U)) ^ ((y >> 19U) | (y << 13U)) ^ (y >> 10U);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (int i = 0; i < 64; ++i) {
      const std::uint32_t S1 = ((e >> 6U) | (e << 26U)) ^ ((e >> 11U) | (e << 21U)) ^ ((e >> 25U) | (e << 7U));
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
      const std::uint32_t S0 = ((a >> 2U) | (a << 30U)) ^ ((a >> 13U) | (a << 19U)) ^ ((a >> 22U) | (a << 10U));
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = S0 + maj;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_{};
  std::uint64_t total_bits_{0};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffer_len_{0};
  bool finalized_{false};
  std::string final_hex_{};
};

[[nodiscard]] inline std::string ComputeSha256Hex(std::string_view data) {
  Sha256Hasher hasher;
  hasher.Update(data.data(), data.size());
  return hasher.FinalHex();
}

}  // namespace muon::daq
