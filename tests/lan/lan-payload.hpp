#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// The payloads of the LAN tests: each 8-byte word depends on the seed of its payload and on its position, so that a
// byte received twice, at the wrong place, or overwritten while the kernel still sent it (MSG_ZEROCOPY) is detected.
namespace aeronet::lan {

// Writes the bytes [offset, offset + out.size()) of the payload of 'seed' to 'out'.
void FillPayload(std::span<char> out, uint64_t seed, uint64_t offset = 0) noexcept;

// The first 'size' bytes of the payload of 'seed'.
std::string MakePayload(std::size_t size, uint64_t seed);

// Position in 'data' of its first byte that differs from the bytes [offset, offset + data.size()) of the payload of
// 'seed', std::string_view::npos if none does.
std::size_t FirstPayloadMismatch(std::string_view data, uint64_t seed, uint64_t offset = 0);

// FNV-1a 64-bit hash of 'data': the digest of an upload.
uint64_t Fnv1a64(std::string_view data) noexcept;

}  // namespace aeronet::lan
