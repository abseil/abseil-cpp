// Copyright 2026 The Abseil Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef ABSL_CRC_INTERNAL_CRC_RISCV_INTERNAL_H_
#define ABSL_CRC_INTERNAL_CRC_RISCV_INTERNAL_H_

#include <cstddef>
#include <cstdint>

#include "absl/base/config.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace crc_internal {

// Reflected CRC32C (Castagnoli, 0x11EDC6F41) constants for 64-bit carry-less
// multiplication folding and 2-instruction Barrett reduction.
//
// For a 64-bit reflected word x = word ^ crc:
//   q = clmul(x, kRiscvCrc32cBarrettMu)
//   crc = static_cast<uint32_t>(clmulh(q, kRiscvCrc32cBarrettPoly))
inline constexpr uint64_t kRiscvCrc32cBarrettMu = 0x4869ec38dea713f1ULL;
inline constexpr uint64_t kRiscvCrc32cBarrettPoly = 0x105ec76f1ULL;

// Reflected fold constants rk(128 * 2^k +/- 32) for folding 2^k 128-bit
// streams (k = 0..12, covering 1..4096 streams / RVV 1.0 max VLEN = 65536
// bits at e64m4).
inline constexpr size_t kRiscvCrc32cMaxFoldLog2 = 12;
inline constexpr uint64_t kRiscvCrc32cFoldLo[kRiscvCrc32cMaxFoldLog2 + 1] = {
    0x0f20c0dfeULL,  // 1 stream    (16 B)
    0x1384aa63aULL,  // 2 streams   (32 B)
    0x0740eef02ULL,  // 4 streams   (64 B)
    0x06992cea2ULL,  // 8 streams   (128 B)
    0x0dcb17aa4ULL,  // 16 streams  (256 B)
    0x0bd6f81f8ULL,  // 32 streams  (512 B)
    0x0fe314258ULL,  // 64 streams  (1024 B)
    0x0f7506984ULL,  // 128 streams (2048 B)
    0x0c2a5b65eULL,  // 256 streams (4096 B)
    0x0e040e0acULL,  // 512 streams (8192 B)
    0x1c226b85cULL,  // 1024 streams (16384 B)
    0x10110aa4eULL,  // 2048 streams (32768 B)
    0x16e43bad0ULL,  // 4096 streams (65536 B)
};
inline constexpr uint64_t kRiscvCrc32cFoldHi[kRiscvCrc32cMaxFoldLog2 + 1] = {
    0x14cd00bd6ULL,  // 1 stream    (16 B)
    0x0ba4fc28eULL,  // 2 streams   (32 B)
    0x09e4addf8ULL,  // 4 streams   (64 B)
    0x00d3b6092ULL,  // 8 streams   (128 B)
    0x0b9e02b86ULL,  // 16 streams  (256 B)
    0x0dd7e3b0cULL,  // 32 streams  (512 B)
    0x0170076faULL,  // 64 streams  (1024 B)
    0x1a0f717c4ULL,  // 128 streams (2048 B)
    0x18714ea86ULL,  // 256 streams (4096 B)
    0x054a86326ULL,  // 512 streams (8192 B)
    0x01dc403ccULL,  // 1024 streams (16384 B)
    0x15f0b755aULL,  // 2048 streams (32768 B)
    0x0c5013a36ULL,  // 4096 streams (65536 B)
};

// Precomputed powers for ExtendByZeroes() and UnextendByZeroes().
// Entry i is bit_reflect(x^(+/- 8 * 2^i - 33) mod P, 32), compensating for the
// extra factor of x^33 introduced by MultiplyWithExtraX33().
inline constexpr uint32_t kRiscvCrc32cZeroPowers[64] = {
    0xbf818109U, 0x780d5a4dU, 0x05ec76f1U, 0x00000001U, 0x493c7d27U,
    0xba4fc28eU, 0x9e4addf8U, 0x0d3b6092U, 0xb9e02b86U, 0xdd7e3b0cU,
    0x170076faU, 0xa51b6135U, 0x82f89c77U, 0x54a86326U, 0x1dc403ccU,
    0x5ae703abU, 0xc5013a36U, 0xac2ac6ddU, 0x9b4615a9U, 0x688d1c61U,
    0xf6af14e6U, 0xb6ffe386U, 0xb717425bU, 0x478b0d30U, 0x54cc62e5U,
    0x7b2102eeU, 0x8a99adefU, 0xa7568c8fU, 0xd610d67eU, 0x6b086b3fU,
    0xd94f3c0bU, 0xbf818109U, 0x780d5a4dU, 0x05ec76f1U, 0x00000001U,
    0x493c7d27U, 0xba4fc28eU, 0x9e4addf8U, 0x0d3b6092U, 0xb9e02b86U,
    0xdd7e3b0cU, 0x170076faU, 0xa51b6135U, 0x82f89c77U, 0x54a86326U,
    0x1dc403ccU, 0x5ae703abU, 0xc5013a36U, 0xac2ac6ddU, 0x9b4615a9U,
    0x688d1c61U, 0xf6af14e6U, 0xb6ffe386U, 0xb717425bU, 0x478b0d30U,
    0x54cc62e5U, 0x7b2102eeU, 0x8a99adefU, 0xa7568c8fU, 0xd610d67eU,
    0x6b086b3fU, 0xd94f3c0bU, 0xbf818109U, 0x780d5a4dU,
};

inline constexpr uint32_t kRiscvCrc32cInvZeroPowers[64] = {
    0xa738873bU, 0x616f3095U, 0xc915ea3bU, 0x77f5096bU, 0x55953016U,
    0x8d6b52b5U, 0x0e6e0c8aU, 0xd6667510U, 0xbe7257f3U, 0xa319ac44U,
    0x095a58f0U, 0x7bea9ec2U, 0xca41fd90U, 0x1ef45b26U, 0xfd76e8a2U,
    0xc6a704fdU, 0x0a9bdf61U, 0xbd5060e9U, 0x0d4e18ddU, 0xf58257a3U,
    0x697849ddU, 0xec59259eU, 0x97cbee2cU, 0x74a64152U, 0x64c0d836U,
    0xb9280158U, 0xac2fda6bU, 0x4b416fefU, 0x5677c2ebU, 0xacef85d6U,
    0xb866fabaU, 0xa738873bU, 0x616f3095U, 0xc915ea3bU, 0x77f5096bU,
    0x55953016U, 0x8d6b52b5U, 0x0e6e0c8aU, 0xd6667510U, 0xbe7257f3U,
    0xa319ac44U, 0x095a58f0U, 0x7bea9ec2U, 0xca41fd90U, 0x1ef45b26U,
    0xfd76e8a2U, 0xc6a704fdU, 0x0a9bdf61U, 0xbd5060e9U, 0x0d4e18ddU,
    0xf58257a3U, 0x697849ddU, 0xec59259eU, 0x97cbee2cU, 0x74a64152U,
    0x64c0d836U, 0xb9280158U, 0xac2fda6bU, 0x4b416fefU, 0x5677c2ebU,
    0xacef85d6U, 0xb866fabaU, 0xa738873bU, 0x616f3095U,
};

bool HasCrc32cRiscvZbcKernel();
// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
uint32_t Crc32cFoldRiscvZbc(uint32_t crc, const unsigned char* buf, size_t len);
uint32_t Crc32cExtendByZeroesRiscvZbc(uint32_t crc, size_t length);
uint32_t Crc32cUnextendByZeroesRiscvZbc(uint32_t crc, size_t length);

bool HasCrc32cRiscvZvbcKernel();
// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
uint32_t Crc32cFoldRiscvZvbc(uint32_t crc, const unsigned char* buf,
                             size_t len);
uint32_t Crc32cExtendByZeroesRiscvZvbc(uint32_t crc, size_t length);
uint32_t Crc32cUnextendByZeroesRiscvZvbc(uint32_t crc, size_t length);

bool HasCrc32cRiscvZvbcZbcKernel();
// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
uint32_t Crc32cFoldRiscvZvbcZbc(uint32_t crc, const unsigned char* buf,
                                size_t len);

}  // namespace crc_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // ABSL_CRC_INTERNAL_CRC_RISCV_INTERNAL_H_
