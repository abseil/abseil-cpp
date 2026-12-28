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

// Scalar Zbc/Zbkc carry-less multiplication kernel for RISC-V CRC32C.
// Uses 4 independent 128-bit fold streams (64 B/iteration) and a 2-instruction
// 64-bit Barrett reduction for the finish, tail, and short inputs, plus
// carry-less multiply ExtendByZeroes/UnextendByZeroes.
// Based on https://github.com/abseil/abseil-cpp/pull/1986.

#include <cstddef>
#include <cstdint>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/crc/internal/crc_riscv_internal.h"
#include "absl/numeric/bits.h"

#if defined(__riscv) && (__riscv_xlen == 64) && defined(ABSL_IS_LITTLE_ENDIAN)
#if (defined(__riscv_zbc) || defined(__riscv_zbkc)) && \
    defined(__has_include) && __has_include(<riscv_bitmanip.h>)
#include <riscv_bitmanip.h>
#define ABSL_INTERNAL_HAVE_CRC_RISCV_ZBC 1
#define ABSL_INTERNAL_CRC_RISCV_ZBC_USE_HEADER 1
#define ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET
#elif defined(__clang__) && (__clang_major__ >= 19)
// Clang 19+ supports __builtin_riscv_clmul{,h}_64 under target("arch=+zbkc")
// without downgrading the translation unit's baseline -march (and Zbkc is
// legal on both Zbc and Zbkc-only CPUs). GCC 14 does not expose scalar
// bitmanip builtins under function target attributes, so GCC requires Zbc or
// Zbkc in the build's -march (while Zvbc still dispatches via target attr).
#define ABSL_INTERNAL_HAVE_CRC_RISCV_ZBC 1
#define ABSL_INTERNAL_CRC_RISCV_ZBC_USE_HEADER 0
#if ABSL_HAVE_CPP_ATTRIBUTE(gnu::target)
#define ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET [[gnu::target("arch=+zbkc")]]
#else
#define ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET __attribute__((target("arch=+zbkc")))
#endif
#endif
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace crc_internal {

#if defined(ABSL_INTERNAL_HAVE_CRC_RISCV_ZBC)

namespace {

struct V128 {
  uint64_t lo;
  uint64_t hi;
};

#if !ABSL_INTERNAL_CRC_RISCV_ZBC_USE_HEADER
// Derive the argument type directly from the builtin declaration so both
// Clang <= 20 (long) and Clang >= 21 / GCC (unsigned long) compile cleanly
// under -Wsign-conversion.
using ClmulArg = decltype(__builtin_riscv_clmul_64(0, 0));
#endif

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint64_t ClMul(uint64_t a,
                                                         uint64_t b) {
#if ABSL_INTERNAL_CRC_RISCV_ZBC_USE_HEADER
  return __riscv_clmul_64(a, b);
#else
  return static_cast<uint64_t>(__builtin_riscv_clmul_64(
      static_cast<ClmulArg>(a), static_cast<ClmulArg>(b)));
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint64_t ClMulH(uint64_t a,
                                                          uint64_t b) {
#if ABSL_INTERNAL_CRC_RISCV_ZBC_USE_HEADER
  return __riscv_clmulh_64(a, b);
#else
  return static_cast<uint64_t>(__builtin_riscv_clmulh_64(
      static_cast<ClmulArg>(a), static_cast<ClmulArg>(b)));
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint64_t LoadAligned64(
    const unsigned char* p) {
  uint64_t v;
  __builtin_memcpy(&v, __builtin_assume_aligned(p, 8), sizeof(v));
  return v;
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline V128 LoadAligned128(
    const unsigned char* p) {
  return V128{LoadAligned64(p), LoadAligned64(p + 8)};
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline V128 Fold128(V128 state, V128 next,
                                                       uint64_t k_lo,
                                                       uint64_t k_hi) {
  const uint64_t lo = ClMul(state.lo, k_lo) ^ ClMul(state.hi, k_hi) ^ next.lo;
  const uint64_t hi = ClMulH(state.lo, k_lo) ^ ClMulH(state.hi, k_hi) ^ next.hi;
  return V128{lo, hi};
}

// Full 8-byte CRC32C step via 64-bit Barrett reduction (2 instructions:
// clmul + clmulh, compatible with both Zbc and Zbkc).
ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint32_t Crc32cU64(uint32_t crc,
                                                             uint64_t word) {
  const uint64_t x = word ^ static_cast<uint64_t>(crc);
  const uint64_t q = ClMul(x, kRiscvCrc32cBarrettMu);
  return static_cast<uint32_t>(ClMulH(q, kRiscvCrc32cBarrettPoly));
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint32_t MultiplyWithExtraX33(
    uint32_t a, uint32_t b) {
  return Crc32cU64(0,
                   ClMul(static_cast<uint64_t>(a), static_cast<uint64_t>(b)));
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET inline uint32_t ApplyZeroPowers(
    uint32_t crc, size_t length, const uint32_t (&powers)[64]) {
  if (length == 0) return crc;
  int index = absl::countr_zero(length);
  uint32_t factor = powers[index];
  length &= length - 1;
  while (length != 0) {
    index = absl::countr_zero(length);
    factor = MultiplyWithExtraX33(factor, powers[index]);
    length &= length - 1;
  }
  return MultiplyWithExtraX33(crc, factor);
}

}  // namespace

bool HasCrc32cRiscvZbcKernel() { return true; }

// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET uint32_t
Crc32cFoldRiscvZbc(uint32_t crc, const unsigned char* buf, size_t len) {
  constexpr uint64_t kFold16Lo = kRiscvCrc32cFoldLo[0];
  constexpr uint64_t kFold16Hi = kRiscvCrc32cFoldHi[0];
  constexpr uint64_t kFold64Lo = kRiscvCrc32cFoldLo[2];
  constexpr uint64_t kFold64Hi = kRiscvCrc32cFoldHi[2];

  if (len >= 128) {
    // 4 independent 128-bit streams (64 B/iteration) to hide clmul latency.
    V128 x0 = LoadAligned128(buf);
    V128 x1 = LoadAligned128(buf + 16);
    V128 x2 = LoadAligned128(buf + 32);
    V128 x3 = LoadAligned128(buf + 48);
    x0.lo ^= static_cast<uint64_t>(crc);
    buf += 64;
    len -= 64;

    while (len >= 64) {
      x0 = Fold128(x0, LoadAligned128(buf), kFold64Lo, kFold64Hi);
      x1 = Fold128(x1, LoadAligned128(buf + 16), kFold64Lo, kFold64Hi);
      x2 = Fold128(x2, LoadAligned128(buf + 32), kFold64Lo, kFold64Hi);
      x3 = Fold128(x3, LoadAligned128(buf + 48), kFold64Lo, kFold64Hi);
      buf += 64;
      len -= 64;
    }

    // Reduce 4 streams -> 2 streams -> 1 stream.
    constexpr uint64_t kFold32Lo = kRiscvCrc32cFoldLo[1];
    constexpr uint64_t kFold32Hi = kRiscvCrc32cFoldHi[1];
    x2 = Fold128(x0, x2, kFold32Lo, kFold32Hi);
    x3 = Fold128(x1, x3, kFold32Lo, kFold32Hi);
    V128 x = Fold128(x2, x3, kFold16Lo, kFold16Hi);

    while (len >= 16) {
      x = Fold128(x, LoadAligned128(buf), kFold16Lo, kFold16Hi);
      buf += 16;
      len -= 16;
    }

    crc = Crc32cU64(Crc32cU64(0, x.lo), x.hi);
  } else if (len >= 48) {
    V128 x = LoadAligned128(buf);
    x.lo ^= static_cast<uint64_t>(crc);
    buf += 16;
    len -= 16;

    while (len >= 16) {
      x = Fold128(x, LoadAligned128(buf), kFold16Lo, kFold16Hi);
      buf += 16;
      len -= 16;
    }

    crc = Crc32cU64(Crc32cU64(0, x.lo), x.hi);
  }

  // Scalar 8-byte Barrett loop for short inputs and any remaining 8-byte word.
  while (len >= 8) {
    crc = Crc32cU64(crc, LoadAligned64(buf));
    buf += 8;
    len -= 8;
  }

  return crc;
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET uint32_t
Crc32cExtendByZeroesRiscvZbc(uint32_t crc, size_t length) {
  return ApplyZeroPowers(crc, length, kRiscvCrc32cZeroPowers);
}

ABSL_INTERNAL_CRC_RISCV_ZBC_TARGET uint32_t
Crc32cUnextendByZeroesRiscvZbc(uint32_t crc, size_t length) {
  return ApplyZeroPowers(crc, length, kRiscvCrc32cInvZeroPowers);
}

#else

bool HasCrc32cRiscvZbcKernel() { return false; }

uint32_t Crc32cFoldRiscvZbc(uint32_t crc, const unsigned char*, size_t) {
  return crc;
}

uint32_t Crc32cExtendByZeroesRiscvZbc(uint32_t crc, size_t) { return crc; }

uint32_t Crc32cUnextendByZeroesRiscvZbc(uint32_t crc, size_t) { return crc; }

#endif

}  // namespace crc_internal
ABSL_NAMESPACE_END
}  // namespace absl
