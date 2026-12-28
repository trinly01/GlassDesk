#pragma once

#include <cstdint>
#include <span>

namespace glassdesk {

// Standard reflected CRC-32 (the same check value as zlib crc32 for input "123456789":
// 0xcbf43926). The historical XREAL reference code calls this crc32_adler, but the
// table and polynomial are CRC-32, not Adler-32.
uint32_t crc32(std::span<const uint8_t> bytes) noexcept;

} // namespace glassdesk
