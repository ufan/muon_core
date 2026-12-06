#include "muon/edm/sha256.hh"

#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>

namespace muon::edm {

struct Sha256Hasher::Impl {
  muon::wire::fx3::Sha256Hasher wire_hasher{};
};

Sha256Hasher::Sha256Hasher() : impl_(std::make_unique<Impl>()) {}
Sha256Hasher::~Sha256Hasher() = default;
Sha256Hasher::Sha256Hasher(Sha256Hasher&&) noexcept = default;
Sha256Hasher& Sha256Hasher::operator=(Sha256Hasher&&) noexcept = default;

void Sha256Hasher::Reset() noexcept {
  if (impl_) {
    impl_->wire_hasher.Reset();
  }
}

void Sha256Hasher::Update(const void* data, std::size_t len) noexcept {
  if (impl_) {
    impl_->wire_hasher.Update(data, len);
  }
}

const std::string& Sha256Hasher::FinalHex() {
  if (!impl_) {
    impl_ = std::make_unique<Impl>();
  }
  return impl_->wire_hasher.FinalHex();
}

std::string ComputeSha256Hex(std::string_view data) {
  return muon::wire::fx3::ComputeSha256Hex(data);
}

std::uint32_t ComputeCrc32Mpeg2(const std::byte* data, std::size_t size) noexcept {
  return muon::wire::fx3::ComputeCrc32Mpeg2(muon::wire::fx3::ByteSpan{data, size});
}

}  // namespace muon::edm
