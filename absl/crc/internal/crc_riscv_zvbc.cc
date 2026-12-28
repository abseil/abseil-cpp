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

// Vector Zvbc carry-less multiplication kernel for RISC-V CRC32C.
// Uses function-level target("arch=+v,+zvbc") and <riscv_vector.h> intrinsics
// (no per-file -march downgrade, no inline assembly):
//   - VLEN-agnostic vlseg2e64 loads at e64m4 (VLMAX streams, scaling with VLEN)
//   - In-register LMUL 4 -> 2 -> 1 vget and vslidedown tree reduction
//   - 2-instruction 64-bit Barrett finish, tail, and short inputs (using scalar
//     Zbc/Zbkc when in baseline -march, a Clang 20+ runtime-dispatched
//     target("arch=+v,+zvbc,+zbkc") variant when Zbc/Zbkc is detected at
//     runtime, or Zvbc vl=1 intrinsics otherwise)
//   - Accelerated ExtendByZeroes and UnextendByZeroes.

#include <cstddef>
#include <cstdint>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/crc/internal/crc_riscv_internal.h"
#include "absl/numeric/bits.h"

#if defined(__riscv) && (__riscv_xlen == 64) &&                        \
    defined(ABSL_IS_LITTLE_ENDIAN) &&                                  \
    ((defined(__GNUC__) && !defined(__clang__) && (__GNUC__ >= 14)) || \
     (defined(__clang__) && (__clang_major__ >= 20)))
#include <riscv_vector.h>
#define ABSL_INTERNAL_HAVE_CRC_RISCV_ZVBC 1
#if defined(__riscv_v) && defined(__riscv_zvbc)
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET
#elif ABSL_HAVE_CPP_ATTRIBUTE(gnu::target)
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET [[gnu::target("arch=+v,+zvbc")]]
#else
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET \
  __attribute__((target("arch=+v,+zvbc")))
#endif
// Use scalar clmul builtins directly whenever Zbc/Zbkc is in the baseline
// -march (calling __builtin_riscv_clmul{,h}_64 directly avoids GCC 14's
// always_inline target mismatch on <riscv_bitmanip.h> wrappers when V + Zvbc
// are enabled via function target attributes).
#if (defined(__riscv_zbc) || defined(__riscv_zbkc))
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_SCALAR_CLMUL 1
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT 0
#else
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_SCALAR_CLMUL 0
// When Zbc/Zbkc is not in -march, Clang 20+ supports __builtin_riscv_clmul{,h}
// under function target attributes, so emit a Zvbc+Zbkc variant selected at
// runtime when hwprobe reports both Zvbc and Zbc/Zbkc. Include +v,+zvbc in the
// target attribute when they are not in -march so FoldZvbcBulk can inline into
// Crc32cFoldRiscvZvbcZbc without an sret stack round trip.
#if defined(__clang__) && (__clang_major__ >= 20)
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT 1
#if defined(__riscv_v) && defined(__riscv_zvbc)
#if ABSL_HAVE_CPP_ATTRIBUTE(gnu::target)
#define ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET [[gnu::target("arch=+zbkc")]]
#else
#define ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET \
  __attribute__((target("arch=+zbkc")))
#endif
#elif ABSL_HAVE_CPP_ATTRIBUTE(gnu::target)
#define ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET \
  [[gnu::target("arch=+v,+zvbc,+zbkc")]]
#else
#define ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET \
  __attribute__((target("arch=+v,+zvbc,+zbkc")))
#endif
#else
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT 0
#endif
#endif
// GCC miscompiles RVV segment-load tuple types (vuint64m{1,2,4}x2_t) under
// function-level [[gnu::target("arch=+v,+zvbc")]] when +v is absent from
// -march, spilling the tuple to the stack and reloading field 1 from the wrong
// vlenb offset. Use strided loads (vlse64) in that configuration to avoid RVV
// tuple types while keeping vlseg2e64 for Clang and -march=+v builds.
#if defined(__GNUC__) && !defined(__clang__) && !defined(__riscv_v)
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_USE_VLSEG2 0
#else
#define ABSL_INTERNAL_CRC_RISCV_ZVBC_USE_VLSEG2 1
#endif
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace crc_internal {

#if defined(ABSL_INTERNAL_HAVE_CRC_RISCV_ZVBC)

namespace {

#if ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_SCALAR_CLMUL || \
    ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT
// Derive the argument type directly from the builtin declaration so both
// Clang <= 20 (long) and Clang >= 21 / GCC (unsigned long) compile cleanly
// under -Wsign-conversion.
using ClmulArg = decltype(__builtin_riscv_clmul_64(0, 0));
#endif

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline void LoadPairM4(
    const unsigned char* buf, size_t vl, vuint64m4_t& lo, vuint64m4_t& hi) {
  const uint64_t* p =
      reinterpret_cast<const uint64_t*>(__builtin_assume_aligned(buf, 8));
#if ABSL_INTERNAL_CRC_RISCV_ZVBC_USE_VLSEG2
  vuint64m4x2_t seg = __riscv_vlseg2e64_v_u64m4x2(p, vl);
  lo = __riscv_vget_v_u64m4x2_u64m4(seg, 0);
  hi = __riscv_vget_v_u64m4x2_u64m4(seg, 1);
#else
  lo = __riscv_vlse64_v_u64m4(p, 16, vl);
  hi = __riscv_vlse64_v_u64m4(p + 1, 16, vl);
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline void LoadPairM2(
    const unsigned char* buf, size_t vl, vuint64m2_t& lo, vuint64m2_t& hi) {
  const uint64_t* p =
      reinterpret_cast<const uint64_t*>(__builtin_assume_aligned(buf, 8));
#if ABSL_INTERNAL_CRC_RISCV_ZVBC_USE_VLSEG2
  vuint64m2x2_t seg = __riscv_vlseg2e64_v_u64m2x2(p, vl);
  lo = __riscv_vget_v_u64m2x2_u64m2(seg, 0);
  hi = __riscv_vget_v_u64m2x2_u64m2(seg, 1);
#else
  lo = __riscv_vlse64_v_u64m2(p, 16, vl);
  hi = __riscv_vlse64_v_u64m2(p + 1, 16, vl);
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline void LoadPairM1(
    const unsigned char* buf, size_t vl, vuint64m1_t& lo, vuint64m1_t& hi) {
  const uint64_t* p =
      reinterpret_cast<const uint64_t*>(__builtin_assume_aligned(buf, 8));
#if ABSL_INTERNAL_CRC_RISCV_ZVBC_USE_VLSEG2
  vuint64m1x2_t seg = __riscv_vlseg2e64_v_u64m1x2(p, vl);
  lo = __riscv_vget_v_u64m1x2_u64m1(seg, 0);
  hi = __riscv_vget_v_u64m1x2_u64m1(seg, 1);
#else
  lo = __riscv_vlse64_v_u64m1(p, 16, vl);
  hi = __riscv_vlse64_v_u64m1(p + 1, 16, vl);
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline uint64_t LoadAligned64(
    const unsigned char* p) {
  uint64_t v;
  __builtin_memcpy(&v, __builtin_assume_aligned(p, 8), sizeof(v));
  return v;
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline uint64_t ClMulScalar(uint64_t a,
                                                                uint64_t b) {
#if ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_SCALAR_CLMUL
  return static_cast<uint64_t>(__builtin_riscv_clmul_64(
      static_cast<ClmulArg>(a), static_cast<ClmulArg>(b)));
#else
  vuint64m1_t va = __riscv_vmv_s_x_u64m1(a, 1);
  return __riscv_vmv_x_s_u64m1_u64(__riscv_vclmul_vx_u64m1(va, b, 1));
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline uint32_t Crc32cU64(uint32_t crc,
                                                              uint64_t word) {
  const uint64_t x = word ^ static_cast<uint64_t>(crc);
#if ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_SCALAR_CLMUL
  const uint64_t q = static_cast<uint64_t>(__builtin_riscv_clmul_64(
      static_cast<ClmulArg>(x), static_cast<ClmulArg>(kRiscvCrc32cBarrettMu)));
  const uint64_t r = static_cast<uint64_t>(__builtin_riscv_clmulh_64(
      static_cast<ClmulArg>(q),
      static_cast<ClmulArg>(kRiscvCrc32cBarrettPoly)));
  return static_cast<uint32_t>(r);
#else
  vuint64m1_t vx = __riscv_vmv_s_x_u64m1(x, 1);
  vuint64m1_t vq = __riscv_vclmul_vx_u64m1(vx, kRiscvCrc32cBarrettMu, 1);
  vuint64m1_t vr = __riscv_vclmulh_vx_u64m1(vq, kRiscvCrc32cBarrettPoly, 1);
  return static_cast<uint32_t>(__riscv_vmv_x_s_u64m1_u64(vr));
#endif
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline uint32_t MultiplyWithExtraX33(
    uint32_t a, uint32_t b) {
  return Crc32cU64(
      0, ClMulScalar(static_cast<uint64_t>(a), static_cast<uint64_t>(b)));
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline uint32_t ApplyZeroPowers(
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

struct ZvbcFoldResult {
  uint64_t s_lo;
  uint64_t s_hi;
  size_t consumed;
};

// Reduces `cur_vl` (power of two >= 1) 128-bit streams in LMUL=1 registers
// (v_lo, v_hi) down to a single 128-bit pair without any stack round trip.
ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline ZvbcFoldResult ReduceM1ToPair(
    vuint64m1_t v_lo, vuint64m1_t v_hi, size_t cur_vl, size_t consumed) {
  while (cur_vl > 1) {
    const size_t half = cur_vl >> 1;
    const size_t log2_half = static_cast<size_t>(absl::countr_zero(half));
    const uint64_t k_lo = kRiscvCrc32cFoldLo[log2_half];
    const uint64_t k_hi = kRiscvCrc32cFoldHi[log2_half];

    vuint64m1_t hi_lo = __riscv_vslidedown_vx_u64m1(v_lo, half, half);
    vuint64m1_t hi_hi = __riscv_vslidedown_vx_u64m1(v_hi, half, half);

    vuint64m1_t t_lo = __riscv_vclmul_vx_u64m1(v_lo, k_lo, half);
    vuint64m1_t t_hi = __riscv_vclmulh_vx_u64m1(v_lo, k_lo, half);
    vuint64m1_t u_lo = __riscv_vclmul_vx_u64m1(v_hi, k_hi, half);
    vuint64m1_t u_hi = __riscv_vclmulh_vx_u64m1(v_hi, k_hi, half);

    v_lo = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_lo, u_lo, half), hi_lo,
                                 half);
    v_hi = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_hi, u_hi, half), hi_hi,
                                 half);
    cur_vl = half;
  }

  return ZvbcFoldResult{__riscv_vmv_x_s_u64m1_u64(v_lo),
                        __riscv_vmv_x_s_u64m1_u64(v_hi), consumed};
}

// Precondition: buf is 8-byte aligned, len >= 64, and len % 8 == 0.
ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET inline ZvbcFoldResult
FoldZvbcBulk(uint32_t crc, const unsigned char* buf, size_t len) {
  constexpr size_t kMaxStreams = size_t{1} << kRiscvCrc32cMaxFoldLog2;
  const size_t initial_len = len;
  const size_t vlmax_m4 = __riscv_vsetvlmax_e64m4();
  const size_t chunk_m4 = vlmax_m4 * 16;

  // Require vlmax_m4 <= kMaxStreams so the vget(..., 1) LMUL 4 -> 2 -> 1
  // reductions always split at vl_m4 / 2 (never reading uninitialized tail).
  if (vlmax_m4 <= kMaxStreams && len >= chunk_m4) {
    const size_t vl_m4 = vlmax_m4;
    const size_t log2_m4 = static_cast<size_t>(absl::countr_zero(vl_m4));
    const uint64_t k_lo_m4 = kRiscvCrc32cFoldLo[log2_m4];
    const uint64_t k_hi_m4 = kRiscvCrc32cFoldHi[log2_m4];

    vuint64m4_t v_lo;
    vuint64m4_t v_hi;
    LoadPairM4(buf, vl_m4, v_lo, v_hi);

    // Inject initial CRC into lane 0 of v_lo without touching the stack.
    vuint64m1_t v_lo0 = __riscv_vget_v_u64m4_u64m1(v_lo, 0);
    const uint64_t lane0 =
        __riscv_vmv_x_s_u64m1_u64(v_lo0) ^ static_cast<uint64_t>(crc);
    v_lo0 = __riscv_vmv_s_x_u64m1_tu(v_lo0, lane0, 1);
    v_lo = __riscv_vset_v_u64m1_u64m4(v_lo, 0, v_lo0);

    buf += chunk_m4;
    len -= chunk_m4;

    while (len >= chunk_m4) {
      vuint64m4_t next_lo;
      vuint64m4_t next_hi;
      LoadPairM4(buf, vl_m4, next_lo, next_hi);

      vuint64m4_t t_lo = __riscv_vclmul_vx_u64m4(v_lo, k_lo_m4, vl_m4);
      vuint64m4_t t_hi = __riscv_vclmulh_vx_u64m4(v_lo, k_lo_m4, vl_m4);
      vuint64m4_t u_lo = __riscv_vclmul_vx_u64m4(v_hi, k_hi_m4, vl_m4);
      vuint64m4_t u_hi = __riscv_vclmulh_vx_u64m4(v_hi, k_hi_m4, vl_m4);

      v_lo = __riscv_vxor_vv_u64m4(__riscv_vxor_vv_u64m4(t_lo, u_lo, vl_m4),
                                   next_lo, vl_m4);
      v_hi = __riscv_vxor_vv_u64m4(__riscv_vxor_vv_u64m4(t_hi, u_hi, vl_m4),
                                   next_hi, vl_m4);
      buf += chunk_m4;
      len -= chunk_m4;
    }

    // Reduce LMUL 4 -> LMUL 2 in registers.
    const size_t vl_m2 = vl_m4 >> 1;
    const size_t chunk_m2 = vl_m2 * 16;
    const uint64_t k_lo_m2 = kRiscvCrc32cFoldLo[log2_m4 - 1];
    const uint64_t k_hi_m2 = kRiscvCrc32cFoldHi[log2_m4 - 1];

    vuint64m2_t lo0_m2 = __riscv_vget_v_u64m4_u64m2(v_lo, 0);
    vuint64m2_t lo1_m2 = __riscv_vget_v_u64m4_u64m2(v_lo, 1);
    vuint64m2_t hi0_m2 = __riscv_vget_v_u64m4_u64m2(v_hi, 0);
    vuint64m2_t hi1_m2 = __riscv_vget_v_u64m4_u64m2(v_hi, 1);

    vuint64m2_t m2_lo = __riscv_vxor_vv_u64m2(
        __riscv_vxor_vv_u64m2(__riscv_vclmul_vx_u64m2(lo0_m2, k_lo_m2, vl_m2),
                              __riscv_vclmul_vx_u64m2(hi0_m2, k_hi_m2, vl_m2),
                              vl_m2),
        lo1_m2, vl_m2);
    vuint64m2_t m2_hi = __riscv_vxor_vv_u64m2(
        __riscv_vxor_vv_u64m2(__riscv_vclmulh_vx_u64m2(lo0_m2, k_lo_m2, vl_m2),
                              __riscv_vclmulh_vx_u64m2(hi0_m2, k_hi_m2, vl_m2),
                              vl_m2),
        hi1_m2, vl_m2);

    if (len >= chunk_m2) {
      vuint64m2_t next_lo;
      vuint64m2_t next_hi;
      LoadPairM2(buf, vl_m2, next_lo, next_hi);

      vuint64m2_t t_lo = __riscv_vclmul_vx_u64m2(m2_lo, k_lo_m2, vl_m2);
      vuint64m2_t t_hi = __riscv_vclmulh_vx_u64m2(m2_lo, k_lo_m2, vl_m2);
      vuint64m2_t u_lo = __riscv_vclmul_vx_u64m2(m2_hi, k_hi_m2, vl_m2);
      vuint64m2_t u_hi = __riscv_vclmulh_vx_u64m2(m2_hi, k_hi_m2, vl_m2);

      m2_lo = __riscv_vxor_vv_u64m2(__riscv_vxor_vv_u64m2(t_lo, u_lo, vl_m2),
                                    next_lo, vl_m2);
      m2_hi = __riscv_vxor_vv_u64m2(__riscv_vxor_vv_u64m2(t_hi, u_hi, vl_m2),
                                    next_hi, vl_m2);
      buf += chunk_m2;
      len -= chunk_m2;
    }

    // Reduce LMUL 2 -> LMUL 1 in registers.
    const size_t vl_m1 = vl_m2 >> 1;
    const size_t chunk_m1 = vl_m1 * 16;
    const uint64_t k_lo_m1 = kRiscvCrc32cFoldLo[log2_m4 - 2];
    const uint64_t k_hi_m1 = kRiscvCrc32cFoldHi[log2_m4 - 2];

    vuint64m1_t lo0_m1 = __riscv_vget_v_u64m2_u64m1(m2_lo, 0);
    vuint64m1_t lo1_m1 = __riscv_vget_v_u64m2_u64m1(m2_lo, 1);
    vuint64m1_t hi0_m1 = __riscv_vget_v_u64m2_u64m1(m2_hi, 0);
    vuint64m1_t hi1_m1 = __riscv_vget_v_u64m2_u64m1(m2_hi, 1);

    vuint64m1_t m1_lo = __riscv_vxor_vv_u64m1(
        __riscv_vxor_vv_u64m1(__riscv_vclmul_vx_u64m1(lo0_m1, k_lo_m1, vl_m1),
                              __riscv_vclmul_vx_u64m1(hi0_m1, k_hi_m1, vl_m1),
                              vl_m1),
        lo1_m1, vl_m1);
    vuint64m1_t m1_hi = __riscv_vxor_vv_u64m1(
        __riscv_vxor_vv_u64m1(__riscv_vclmulh_vx_u64m1(lo0_m1, k_lo_m1, vl_m1),
                              __riscv_vclmulh_vx_u64m1(hi0_m1, k_hi_m1, vl_m1),
                              vl_m1),
        hi1_m1, vl_m1);

    if (len >= chunk_m1) {
      vuint64m1_t next_lo;
      vuint64m1_t next_hi;
      LoadPairM1(buf, vl_m1, next_lo, next_hi);

      vuint64m1_t t_lo = __riscv_vclmul_vx_u64m1(m1_lo, k_lo_m1, vl_m1);
      vuint64m1_t t_hi = __riscv_vclmulh_vx_u64m1(m1_lo, k_lo_m1, vl_m1);
      vuint64m1_t u_lo = __riscv_vclmul_vx_u64m1(m1_hi, k_hi_m1, vl_m1);
      vuint64m1_t u_hi = __riscv_vclmulh_vx_u64m1(m1_hi, k_hi_m1, vl_m1);

      m1_lo = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_lo, u_lo, vl_m1),
                                    next_lo, vl_m1);
      m1_hi = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_hi, u_hi, vl_m1),
                                    next_hi, vl_m1);
      buf += chunk_m1;
      len -= chunk_m1;
    }

    return ReduceM1ToPair(m1_lo, m1_hi, vl_m1, initial_len - len);
  }

  // Medium inputs (64 B .. chunk_m4 - 8 B), or any VLEN exceeding
  // kMaxStreams at e64m4: fold at e64m1 using the largest power-of-two
  // stream count fitting vlmax_m1, kMaxStreams, and len / 16 (safe because
  // ReduceM1ToPair uses vslidedown rather than vget).
  const size_t vlmax_m1 = __riscv_vsetvlmax_e64m1();
  const size_t vl_m1 = vlmax_m1 < kMaxStreams ? vlmax_m1 : kMaxStreams;
  size_t vl = absl::bit_floor(len >> 4);
  if (vl > vl_m1) vl = vl_m1;
  const size_t chunk = vl * 16;
  const size_t log2_vl = static_cast<size_t>(absl::countr_zero(vl));
  const uint64_t k_lo = kRiscvCrc32cFoldLo[log2_vl];
  const uint64_t k_hi = kRiscvCrc32cFoldHi[log2_vl];

  vuint64m1_t m1_lo;
  vuint64m1_t m1_hi;
  LoadPairM1(buf, vl, m1_lo, m1_hi);

  const uint64_t lane0 =
      __riscv_vmv_x_s_u64m1_u64(m1_lo) ^ static_cast<uint64_t>(crc);
  m1_lo = __riscv_vmv_s_x_u64m1_tu(m1_lo, lane0, 1);
  buf += chunk;
  len -= chunk;

  while (len >= chunk) {
    vuint64m1_t next_lo;
    vuint64m1_t next_hi;
    LoadPairM1(buf, vl, next_lo, next_hi);

    vuint64m1_t t_lo = __riscv_vclmul_vx_u64m1(m1_lo, k_lo, vl);
    vuint64m1_t t_hi = __riscv_vclmulh_vx_u64m1(m1_lo, k_lo, vl);
    vuint64m1_t u_lo = __riscv_vclmul_vx_u64m1(m1_hi, k_hi, vl);
    vuint64m1_t u_hi = __riscv_vclmulh_vx_u64m1(m1_hi, k_hi, vl);

    m1_lo = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_lo, u_lo, vl),
                                  next_lo, vl);
    m1_hi = __riscv_vxor_vv_u64m1(__riscv_vxor_vv_u64m1(t_hi, u_hi, vl),
                                  next_hi, vl);
    buf += chunk;
    len -= chunk;
  }

  return ReduceM1ToPair(m1_lo, m1_hi, vl, initial_len - len);
}

#if ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT
ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET inline uint64_t LoadAligned64Zbkc(
    const unsigned char* p) {
  uint64_t v;
  __builtin_memcpy(&v, __builtin_assume_aligned(p, 8), sizeof(v));
  return v;
}

ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET inline uint32_t Crc32cU64Zbkc(
    uint32_t crc, uint64_t word) {
  const uint64_t x = word ^ static_cast<uint64_t>(crc);
  const uint64_t q = static_cast<uint64_t>(__builtin_riscv_clmul_64(
      static_cast<ClmulArg>(x), static_cast<ClmulArg>(kRiscvCrc32cBarrettMu)));
  const uint64_t r = static_cast<uint64_t>(__builtin_riscv_clmulh_64(
      static_cast<ClmulArg>(q),
      static_cast<ClmulArg>(kRiscvCrc32cBarrettPoly)));
  return static_cast<uint32_t>(r);
}
#endif

}  // namespace

bool HasCrc32cRiscvZvbcKernel() { return true; }

// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET uint32_t
Crc32cFoldRiscvZvbc(uint32_t crc, const unsigned char* buf, size_t len) {
  if (len >= 64) {
    const ZvbcFoldResult r = FoldZvbcBulk(crc, buf, len);
    crc = Crc32cU64(Crc32cU64(0, r.s_lo), r.s_hi);
    buf += r.consumed;
    len -= r.consumed;
  }

  // Scalar 8-byte Barrett loop for short inputs and remainder after vector
  // folding (removes the 32 B minimum and the vector tail loop).
  while (len >= 8) {
    crc = Crc32cU64(crc, LoadAligned64(buf));
    buf += 8;
    len -= 8;
  }

  return crc;
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET uint32_t
Crc32cExtendByZeroesRiscvZvbc(uint32_t crc, size_t length) {
  return ApplyZeroPowers(crc, length, kRiscvCrc32cZeroPowers);
}

ABSL_INTERNAL_CRC_RISCV_ZVBC_TARGET uint32_t
Crc32cUnextendByZeroesRiscvZvbc(uint32_t crc, size_t length) {
  return ApplyZeroPowers(crc, length, kRiscvCrc32cInvZeroPowers);
}

#if ABSL_INTERNAL_CRC_RISCV_ZVBC_HAS_ZBC_VARIANT
bool HasCrc32cRiscvZvbcZbcKernel() { return true; }

// Precondition: buf is 8-byte aligned, len >= 8, and len % 8 == 0.
ABSL_INTERNAL_CRC_RISCV_ZBKC_TARGET uint32_t
Crc32cFoldRiscvZvbcZbc(uint32_t crc, const unsigned char* buf, size_t len) {
  if (len >= 64) {
    const ZvbcFoldResult r = FoldZvbcBulk(crc, buf, len);
    crc = Crc32cU64Zbkc(Crc32cU64Zbkc(0, r.s_lo), r.s_hi);
    buf += r.consumed;
    len -= r.consumed;
  }

  while (len >= 8) {
    crc = Crc32cU64Zbkc(crc, LoadAligned64Zbkc(buf));
    buf += 8;
    len -= 8;
  }

  return crc;
}
#else
bool HasCrc32cRiscvZvbcZbcKernel() { return false; }

uint32_t Crc32cFoldRiscvZvbcZbc(uint32_t crc, const unsigned char*, size_t) {
  return crc;
}
#endif

#else

bool HasCrc32cRiscvZvbcKernel() { return false; }

uint32_t Crc32cFoldRiscvZvbc(uint32_t crc, const unsigned char*, size_t) {
  return crc;
}

uint32_t Crc32cExtendByZeroesRiscvZvbc(uint32_t crc, size_t) { return crc; }

uint32_t Crc32cUnextendByZeroesRiscvZvbc(uint32_t crc, size_t) { return crc; }

bool HasCrc32cRiscvZvbcZbcKernel() { return false; }

uint32_t Crc32cFoldRiscvZvbcZbc(uint32_t crc, const unsigned char*, size_t) {
  return crc;
}

#endif

}  // namespace crc_internal
ABSL_NAMESPACE_END
}  // namespace absl
