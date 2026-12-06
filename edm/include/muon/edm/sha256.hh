#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace muon::edm {

// FIPS 180-4 incremental SHA-256 hasher delegating to Muon::WireFx3.
class Sha256Hasher {
 public:
  Sha256Hasher();
  ~Sha256Hasher();

  Sha256Hasher(const Sha256Hasher&) = delete;
  Sha256Hasher& operator=(const Sha256Hasher&) = delete;
  Sha256Hasher(Sha256Hasher&&) noexcept;
  Sha256Hasher& operator=(Sha256Hasher&&) noexcept;

  void Reset() noexcept;
  void Update(const void* data, std::size_t len) noexcept;
  [[nodiscard]] const std::string& FinalHex();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::string ComputeSha256Hex(std::string_view data);
[[nodiscard]] std::uint32_t ComputeCrc32Mpeg2(const std::byte* data, std::size_t size) noexcept;

}  // namespace muon::edm
