// Copyright 2018 The Abseil Authors.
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

#include "absl/hash/internal/hash.h"

#include <atomic>  // IWYU pragma: keep
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/const_init.h"           // IWYU pragma: keep
#include "absl/base/internal/cpu_detect.h"  // IWYU pragma: keep
#include "absl/base/internal/unaligned_access.h"  // IWYU pragma: keep
#include "absl/base/optimization.h"
#include "absl/base/prefetch.h"
#include "absl/hash/internal/city.h"

// Hardware AES configuration for 64-bit large-input hashing (>32 bytes):
//   - Static mode: compile-time target flags already guarantee AES instructions
//     (e.g., `-maes` on x86-64 or `-mcpu=neoverse-n1` / Apple Silicon on
//     AArch64). Emits ONLY the hardware path with zero dispatch or fallback
//     overhead.
//   - Runtime-dispatch mode: baseline client flags omit AES (e.g., Android
//     ARM64, Android x86-64, macOS/iOS Intel x86-64, Windows x86-64, Fuchsia,
//     ChromiumOS, generic Linux). Compiles the AES kernel alongside the
//     portable fallback and lazily caches `GetCpuFeatures()` on first use.
//   - Portable mode: all other targets (32-bit, WebAssembly, non-x86/ARM64,
//     ARM64EC, `-mno-sse2`, `-mgeneral-regs-only`, CUDA device).

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD)
#error ABSL_AES_INTERNAL_HAVE_X86_SIMD cannot be directly set
#endif
#if defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)
#error ABSL_AES_INTERNAL_HAVE_ARM_SIMD cannot be directly set
#endif

#if !defined(__CUDA_ARCH__) && !defined(__ILP32__) && !defined(_M_ARM64EC) && \
    !defined(__arm64ec__)
#if (defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)) && \
    defined(ABSL_INTERNAL_HAVE_SSE2)
#if defined(__AES__)
#define ABSL_AES_INTERNAL_HAVE_X86_SIMD 1
#define ABSL_HASH_INTERNAL_TARGET_AES
#elif defined(ABSL_INTERNAL_CPU_DETECT_X86) &&                              \
    (ABSL_HAVE_CPP_ATTRIBUTE(gnu::target) || ABSL_HAVE_ATTRIBUTE(target) || \
     (defined(_MSC_VER) && !defined(__clang__)))
#define ABSL_AES_INTERNAL_HAVE_X86_SIMD 1
#define ABSL_AES_INTERNAL_RUNTIME_DISPATCH 1
#if ABSL_HAVE_CPP_ATTRIBUTE(gnu::target)
#define ABSL_HASH_INTERNAL_TARGET_AES [[gnu::target("aes")]]
#elif ABSL_HAVE_ATTRIBUTE(target)
#define ABSL_HASH_INTERNAL_TARGET_AES __attribute__((target("aes")))
#else
// MSVC enables AES-NI intrinsics unconditionally on x64 without an attribute.
#define ABSL_HASH_INTERNAL_TARGET_AES
#endif
#endif  // defined(__AES__)
#elif (defined(__aarch64__) || defined(__arm64__)) && \
    defined(ABSL_INTERNAL_HAVE_ARM_NEON)
#if defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO)
#define ABSL_AES_INTERNAL_HAVE_ARM_SIMD 1
#define ABSL_AES_INTERNAL_STATIC_ARM_SIMD 1
#define ABSL_HASH_INTERNAL_TARGET_AES
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM) && !defined(__APPLE__) && \
    (defined(__clang__) || defined(__GNUC__))
#define ABSL_AES_INTERNAL_HAVE_ARM_SIMD 1
#define ABSL_AES_INTERNAL_RUNTIME_DISPATCH 1
#define ABSL_HASH_INTERNAL_TARGET_AES
#endif  // defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO)
#endif  // arch check
#endif  // !__CUDA_ARCH__ && !__ILP32__ && !ARM64EC

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD)
#include <emmintrin.h>
#if defined(__SSE4_1__)
#include <smmintrin.h>
#endif
#include <wmmintrin.h>
#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD

#if defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)
#include <arm_neon.h>
#endif  // ABSL_AES_INTERNAL_HAVE_ARM_SIMD

#ifdef ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
#error ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL cannot be directly set
#elif defined(__clang__)
#define ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL \
  _Pragma("clang loop unroll(disable)")
#else
#define ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace hash_internal {

namespace {

// Software prefetch lookahead distance.
constexpr size_t kPrefetchBytes = 5 * ABSL_CACHELINE_SIZE;
static_assert(kPrefetchBytes >= 128 && kPrefetchBytes < PiecewiseChunkSize(),
              "kPrefetchBytes must lie in [128, PiecewiseChunkSize())");

#if defined(ABSL_HAVE_INTRINSIC_INT128) &&          \
    ((!defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD) &&  \
      !defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)) || \
     defined(ABSL_AES_INTERNAL_RUNTIME_DISPATCH))
#define ABSL_AES_INTERNAL_NEED_SCALAR_HASH64 1
#endif

#if defined(ABSL_AES_INTERNAL_NEED_SCALAR_HASH64)
void PrefetchFutureDataToLocalCache(const uint8_t* ptr) {
  PrefetchToLocalCache(ptr + kPrefetchBytes);
}

template <bool kPrefetch, typename State>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline std::pair<const uint8_t*, size_t>
Hash64ByteBlocks(const uint8_t* ptr, size_t len, State& state) {
  assert(len > 64);
  if constexpr (kPrefetch) {
    assert(len > kPrefetchBytes);
    // Stop prefetching once remaining bytes fit within the prefetch distance
    // so we never read past the end of the buffer.
    ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
    do {
      PrefetchFutureDataToLocalCache(ptr);
      state.Mix64Bytes(ptr);
      ptr += 64;
      len -= 64;
    } while (len > kPrefetchBytes);
  }
  // Already 64B/iter and >1 iteration (>128B, ~2.2% in fleetbench) is rare,
  // so avoid extra unroll bloat (and GPR spills under preserve_most).
  ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
  do {
    state.Mix64Bytes(ptr);
    ptr += 64;
    len -= 64;
  } while (len > 64);
  return {ptr, len};
}
#endif  // ABSL_AES_INTERNAL_NEED_SCALAR_HASH64

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD) || \
    defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD)
using Vector128 = __m128i;

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Load128(const uint8_t* ptr) {
  return _mm_loadu_si128(reinterpret_cast<const Vector128*>(ptr));
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Set128(uint64_t a, uint64_t b) {
  return _mm_set_epi64x(static_cast<int64_t>(a), static_cast<int64_t>(b));
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Add128(Vector128 a,
                                                      Vector128 b) {
  return _mm_add_epi64(a, b);
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Sub128(Vector128 a,
                                                      Vector128 b) {
  return _mm_sub_epi64(a, b);
}

// Bits of the second argument to Encrypt128/Decrypt128 are XORed with the
// first argument after encryption/decryption.

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Encrypt128(Vector128 data,
                                                          Vector128 key) {
  return _mm_aesenc_si128(data, key);
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 Decrypt128(Vector128 data,
                                                          Vector128 key) {
  return _mm_aesdec_si128(data, key);
}

// We use each value as the first argument to shuffle all the bits around. We do
// not add any salt to the state or loaded data, instead we vary instructions
// used to mix bits Encrypt128/Decrypt128 and Add128/Sub128. On x86,
// Add128/Sub128 are combined to one instruction with data loading like
// `vpaddq xmm1, xmm0, xmmword ptr [rdi]`.

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 MixA(Vector128 a,
                                                    Vector128 state) {
  return Decrypt128(Add128(state, a), state);
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 MixB(Vector128 b,
                                                    Vector128 state) {
  return Decrypt128(Sub128(state, b), state);
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 MixC(Vector128 c,
                                                    Vector128 state) {
  return Encrypt128(Add128(state, c), state);
}

ABSL_HASH_INTERNAL_TARGET_AES inline Vector128 MixD(Vector128 d,
                                                    Vector128 state) {
  return Encrypt128(Sub128(state, d), state);
}

ABSL_HASH_INTERNAL_TARGET_AES inline uint64_t ExtractLow64(Vector128 v) {
  return static_cast<uint64_t>(_mm_cvtsi128_si64(v));
}

ABSL_HASH_INTERNAL_TARGET_AES inline uint64_t ExtractHigh64(Vector128 v) {
#if defined(__SSE4_1__)
  return static_cast<uint64_t>(_mm_extract_epi64(v, 1));
#else
  // Use pure SSE2 when SSE4.1 is not enabled at compile time so dispatched
  // x86-64 builds only depend on SSE2 + AES-NI (`has_aes`).
  return static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(v, v)));
#endif
}

ABSL_HASH_INTERNAL_TARGET_AES inline uint64_t Mix4x16Vectors(Vector128 a,
                                                             Vector128 b,
                                                             Vector128 c,
                                                             Vector128 d) {
  Vector128 res128 =
      Add128(Encrypt128(Add128(a, c), d), Decrypt128(Sub128(b, d), a));
  uint64_t x64 = ExtractLow64(res128);
  uint64_t y64 = ExtractHigh64(res128);
  return x64 ^ y64;
}

#else  // ABSL_AES_INTERNAL_HAVE_ARM_SIMD

using Vector128 = uint8x16_t;

inline Vector128 Load128(const uint8_t* ptr) { return vld1q_u8(ptr); }

inline Vector128 Set128(uint64_t a, uint64_t b) {
  return vreinterpretq_u8_u64(vsetq_lane_u64(a, vdupq_n_u64(b), 1));
}

inline Vector128 Add128(Vector128 a, Vector128 b) {
  return vreinterpretq_u8_u64(
      vaddq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}

// Bits of the second argument to Decrypt128/Encrypt128 are XORed with the
// state argument BEFORE encryption (in x86 version they are XORed after).

inline Vector128 Encrypt128(Vector128 data, Vector128 key) {
#if defined(ABSL_AES_INTERNAL_STATIC_ARM_SIMD)
  return vaesmcq_u8(vaeseq_u8(data, key));
#else
  // On baseline -march=armv8-a targets (e.g., Android ARM64, Fuchsia, Linux),
  // emit AESE+AESMC using .arch_extension crypto, matching absl/crc. Only
  // called from noinline functions guarded by runtime FEAT_AES detection; kept
  // in one block to guarantee AESE+AESMC macro-op fusion and avoid hoisting.
  __asm__ __volatile__(
      ".arch_extension crypto\n\t"
      "aese %0.16b, %1.16b\n\t"
      "aesmc %0.16b, %0.16b\n\t"
      ".arch_extension nocrypto\n\t"
      : "+w"(data)
      : "w"(key));
  return data;
#endif
}

inline Vector128 Decrypt128(Vector128 data, Vector128 key) {
#if defined(ABSL_AES_INTERNAL_STATIC_ARM_SIMD)
  return vaesimcq_u8(vaesdq_u8(data, key));
#else
  // On baseline -march=armv8-a targets, emit AESD+AESIMC guarded by runtime
  // FEAT_AES detection. Kept in one block to guarantee AESD+AESIMC fusion.
  __asm__ __volatile__(
      ".arch_extension crypto\n\t"
      "aesd %0.16b, %1.16b\n\t"
      "aesimc %0.16b, %0.16b\n\t"
      ".arch_extension nocrypto\n\t"
      : "+w"(data)
      : "w"(key));
  return data;
#endif
}

// We use decryption for a, b and encryption for c, d. That helps us to avoid
// collisions for trivial byte rotations. Mix4x16Vectors later uses
// encrypted/decrypted pairs differently to ensure that the order of blocks is
// important for the hash value.
// We also avoid using Add128/Sub128 instructions because state is being mixed
// before encryption/decryption. On ARM, there is no fusion of load and add/sub
// instructions so it is more expensive to use them.

inline Vector128 MixA(Vector128 a, Vector128 state) {
  return Decrypt128(a, state);
}

inline Vector128 MixB(Vector128 b, Vector128 state) {
  return Decrypt128(b, state);
}

inline Vector128 MixC(Vector128 c, Vector128 state) {
  return Encrypt128(c, state);
}

inline Vector128 MixD(Vector128 d, Vector128 state) {
  return Encrypt128(d, state);
}

inline uint64_t ExtractLow64(Vector128 v) {
  return vgetq_lane_u64(vreinterpretq_u64_u8(v), 0);
}

inline uint64_t ExtractHigh64(Vector128 v) {
  return vgetq_lane_u64(vreinterpretq_u64_u8(v), 1);
}

uint64_t Mix4x16Vectors(Vector128 a, Vector128 b, Vector128 c, Vector128 d) {
  Vector128 res128 = Add128(Encrypt128(a, c), Decrypt128(b, d));
  uint64_t x64 = ExtractLow64(res128);
  uint64_t y64 = ExtractHigh64(res128);
  return x64 ^ y64;
}

#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD

// Mixing two 128-bit vectors at a time with corresponding states.
// All variables are mixed slightly differently to avoid hash collision
// due to trivial byte rotation.
// We combine state and data with _mm_add_epi64/_mm_sub_epi64 before applying
// AES encryption to make the hash function dependent on the order of blocks.
ABSL_HASH_INTERNAL_TARGET_AES ABSL_ATTRIBUTE_ALWAYS_INLINE inline void MixAB(
    const uint8_t* p, Vector128& state0, Vector128& state1) {
  Vector128 a = Load128(p);
  Vector128 b = Load128(p + 16);
  state0 = MixA(a, state0);
  state1 = MixB(b, state1);
}

ABSL_HASH_INTERNAL_TARGET_AES ABSL_ATTRIBUTE_ALWAYS_INLINE inline void MixCD(
    const uint8_t* p, Vector128& state2, Vector128& state3) {
  Vector128 c = Load128(p);
  Vector128 d = Load128(p + 16);
  state2 = MixC(c, state2);
  state3 = MixD(d, state3);
}

ABSL_HASH_INTERNAL_TARGET_AES ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t
Hash64BitLen33To64Aes(uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 32);
  assert(len <= 64);
  Vector128 state0 = Set128(seed, len);
  Vector128 state1 = state0;
  Vector128 state2 = state0;
  Vector128 state3 = state0;
  MixAB(ptr, state0, state1);
  MixCD(ptr + len - 32, state2, state3);

  // Perform another round of encryption to mix bits between two halves of the
  // input.
  return Mix4x16Vectors(state0, state1, state2, state3);
}

struct AesState64Bytes {
  Vector128 s0;
  Vector128 s1;
  Vector128 s2;
  Vector128 s3;

  ABSL_HASH_INTERNAL_TARGET_AES ABSL_ATTRIBUTE_ALWAYS_INLINE void Mix64Bytes(
      const uint8_t* p) {
    MixAB(p, s0, s1);
    MixCD(p + 32, s2, s3);
  }
};

template <bool kPrefetch>
ABSL_HASH_INTERNAL_TARGET_AES
    ABSL_ATTRIBUTE_ALWAYS_INLINE inline std::pair<const uint8_t*, size_t>
    Hash64ByteBlocksAes(const uint8_t* ptr, size_t len,
                        AesState64Bytes& state) {
  assert(len > 64);
  if constexpr (kPrefetch) {
    assert(len > kPrefetchBytes);
    // Stop prefetching once remaining bytes fit within the prefetch distance
    // so we never read past the end of the buffer.
    ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
    do {
      PrefetchToLocalCache(ptr + kPrefetchBytes);
      state.Mix64Bytes(ptr);
      ptr += 64;
      len -= 64;
    } while (len > kPrefetchBytes);
  }
  // Already 64B/iter and >1 iteration (>128B, ~2.2% in fleetbench) is rare,
  // so avoid extra unroll bloat (and GPR spills under preserve_most).
  ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
  do {
    state.Mix64Bytes(ptr);
    ptr += 64;
    len -= 64;
  } while (len > 64);
  return {ptr, len};
}

template <bool kPrefetch>
ABSL_HASH_INTERNAL_TARGET_AES ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t
Hash64BitLenGt64Aes(uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 64);
  const uint8_t* last_32_ptr = ptr + len - 32;

  // If we have more than 64 bytes, we're going to handle chunks of 64
  // bytes at a time. We're going to build up four separate hash states
  // which we will then hash together. This avoids short dependency chains.
  const Vector128 init = Set128(seed, len);
  AesState64Bytes state{init, init, init, init};

  std::tie(ptr, len) = Hash64ByteBlocksAes<kPrefetch>(ptr, len, state);

  // We now have a data `ptr` with at most 64 bytes.
  if (len > 32) {
    MixAB(ptr, state.s0, state.s1);
  }
  MixCD(last_32_ptr, state.s2, state.s3);

  return Mix4x16Vectors(state.s0, state.s1, state.s2, state.s3);
}
#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD || ABSL_AES_INTERNAL_HAVE_ARM_SIMD

#if (!defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD) &&  \
     !defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)) || \
    defined(ABSL_AES_INTERNAL_RUNTIME_DISPATCH)

#ifdef ABSL_HAVE_INTRINSIC_INT128
uint64_t Mix32Bytes(const uint8_t* ptr, uint64_t current_state) {
  uint64_t a = absl::base_internal::UnalignedLoad64(ptr);
  uint64_t b = absl::base_internal::UnalignedLoad64(ptr + 8);
  uint64_t c = absl::base_internal::UnalignedLoad64(ptr + 16);
  uint64_t d = absl::base_internal::UnalignedLoad64(ptr + 24);

  uint64_t cs0 = Mix(a ^ kStaticRandomData[1], b ^ current_state);
  uint64_t cs1 = Mix(c ^ kStaticRandomData[2], d ^ current_state);
  return cs0 ^ cs1;
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64Fallback(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 32);
  assert(len <= 64);
  uint64_t current_state = seed ^ kStaticRandomData[0] ^ len;
  const uint8_t* last_32_ptr = ptr + len - 32;
  return Mix32Bytes(last_32_ptr, Mix32Bytes(ptr, current_state));
}

struct ScalarState64Bytes {
  uint64_t s0;
  uint64_t s1;
  uint64_t s2;
  uint64_t s3;

  ABSL_ATTRIBUTE_ALWAYS_INLINE void Mix64Bytes(const uint8_t* p) {
    uint64_t a = absl::base_internal::UnalignedLoad64(p);
    uint64_t b = absl::base_internal::UnalignedLoad64(p + 8);
    uint64_t c = absl::base_internal::UnalignedLoad64(p + 16);
    uint64_t d = absl::base_internal::UnalignedLoad64(p + 24);
    uint64_t e = absl::base_internal::UnalignedLoad64(p + 32);
    uint64_t f = absl::base_internal::UnalignedLoad64(p + 40);
    uint64_t g = absl::base_internal::UnalignedLoad64(p + 48);
    uint64_t h = absl::base_internal::UnalignedLoad64(p + 56);

    s0 = Mix(a ^ kStaticRandomData[1], b ^ s0);
    s1 = Mix(c ^ kStaticRandomData[2], d ^ s1);

    s2 = Mix(e ^ kStaticRandomData[3], f ^ s2);
    s3 = Mix(g ^ kStaticRandomData[4], h ^ s3);
  }
};

template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64Fallback(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 64);
  const uint8_t* last_32_ptr = ptr + len - 32;
  // If we have more than 64 bytes, we're going to handle chunks of 64
  // bytes at a time. We're going to build up four separate hash states
  // which we will then hash together. This avoids short dependency chains.
  const uint64_t init = seed ^ kStaticRandomData[0] ^ len;
  ScalarState64Bytes state{init, init, init, init};

  std::tie(ptr, len) = Hash64ByteBlocks<kPrefetch>(ptr, len, state);

  uint64_t current_state = (state.s0 ^ state.s1) ^ (state.s2 + state.s3);
  // We now have a data `ptr` with at most 64 bytes and the current state
  // of the hashing state machine stored in current_state.
  if (len > 32) {
    current_state = Mix32Bytes(ptr, current_state);
  }

  // We now have a data `ptr` with at most 32 bytes and the current state
  // of the hashing state machine stored in current_state. But we can
  // safely read from `ptr + len - 32`.
  return Mix32Bytes(last_32_ptr, current_state);
}

#else  // !ABSL_HAVE_INTRINSIC_INT128

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64Fallback(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return hash_internal::CityHash64WithSeed(reinterpret_cast<const char*>(ptr),
                                           len, seed);
}

template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64Fallback(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return hash_internal::CityHash64WithSeed(reinterpret_cast<const char*>(ptr),
                                           len, seed);
}

#endif  // ABSL_HAVE_INTRINSIC_INT128
#endif  // fallback hash path

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t HashBlock32(
    uint64_t state, const unsigned char* data, size_t len) {
  // TODO(b/417141985): expose and use CityHash32WithSeed.
  // Note: we can't use PrecombineLengthMix here because len can be up to
  // 1024.
  return CombineRawImpl(
      state + len,
      hash_internal::CityHash32(reinterpret_cast<const char*>(data), len));
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombine32(uint64_t state, const unsigned char* first, size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = HashBlock32(state, first, PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  // Do not call CombineContiguousImpl for empty range since it modifies state.
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<4>(state, first, len);
}

#if defined(ABSL_AES_INTERNAL_RUNTIME_DISPATCH)

ABSL_HASH_INTERNAL_TARGET_AES ABSL_INTERNAL_PRESERVE_MOST
    ABSL_ATTRIBUTE_NOINLINE uint64_t CombineLargeContiguousAesWithPrefetch(
        uint64_t state, const unsigned char* first, size_t len);

// Kept without `target("aes")` so trailing `CombineContiguousImpl<8>` stays in
// the baseline instruction set (avoids leaking AES/GCC target mismatches).
// Calls `CombineLargeContiguousAesWithPrefetch` with `len ==
// PiecewiseChunkSize()`, which never exceeds `PiecewiseChunkSize()` and avoids
// emitting a duplicate 1024-byte AES prefetch loop.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombineAes(uint64_t state, const unsigned char* first, size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = CombineLargeContiguousAesWithPrefetch(state, first,
                                                  PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  // Do not call CombineContiguousImpl for empty range since it modifies state.
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<8>(state, first, len);
}

ABSL_HASH_INTERNAL_TARGET_AES ABSL_INTERNAL_PRESERVE_MOST
    ABSL_ATTRIBUTE_NOINLINE uint64_t
    CombineLargeContiguousAesWithPrefetch(uint64_t state,
                                          const unsigned char* first,
                                          size_t len) {
  assert(len > kPrefetchBytes);
  if (ABSL_PREDICT_FALSE(len > PiecewiseChunkSize())) {
    ABSL_INTERNAL_MUSTTAIL return SplitAndCombineAes(state, first, len);
  }
  return Hash64BitLenGt64Aes</*kPrefetch=*/true>(state, first, len);
}

ABSL_HASH_INTERNAL_TARGET_AES ABSL_INTERNAL_PRESERVE_MOST
    ABSL_ATTRIBUTE_NOINLINE uint64_t
    CombineLargeContiguousAesLengthGt64(uint64_t state,
                                        const unsigned char* first,
                                        size_t len) {
  assert(len > 64);
  if (ABSL_PREDICT_FALSE(len > kPrefetchBytes)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousAesWithPrefetch(
        state, first, len);
  }
  return Hash64BitLenGt64Aes</*kPrefetch=*/false>(state, first, len);
}

ABSL_HASH_INTERNAL_TARGET_AES ABSL_INTERNAL_PRESERVE_MOST
    ABSL_ATTRIBUTE_NOINLINE uint64_t
    CombineLargeContiguousAesLengthGt32(uint64_t state,
                                        const unsigned char* first,
                                        size_t len) {
  assert(len > 32);
  if (ABSL_PREDICT_FALSE(len > 64)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousAesLengthGt64(
        state, first, len);
  }
  return Hash64BitLen33To64Aes(state, first, len);
}

#ifdef ABSL_HAVE_INTRINSIC_INT128
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousFallbackWithPrefetch(uint64_t state,
                                           const unsigned char* first,
                                           size_t len);

// Calls `CombineLargeContiguousFallbackWithPrefetch` with `len ==
// PiecewiseChunkSize()`, avoiding a duplicate scalar 64-byte mixing loop.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombineFallback(uint64_t state, const unsigned char* first,
                        size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = CombineLargeContiguousFallbackWithPrefetch(state, first,
                                                       PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<8>(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousFallbackWithPrefetch(uint64_t state,
                                           const unsigned char* first,
                                           size_t len) {
  assert(len > kPrefetchBytes);
  if (ABSL_PREDICT_FALSE(len > PiecewiseChunkSize())) {
    ABSL_INTERNAL_MUSTTAIL return SplitAndCombineFallback(state, first, len);
  }
  return Hash64BitLenGt64Fallback</*kPrefetch=*/true>(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousFallbackLengthGt64(uint64_t state,
                                         const unsigned char* first,
                                         size_t len) {
  assert(len > 64);
  if (ABSL_PREDICT_FALSE(len > kPrefetchBytes)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousFallbackWithPrefetch(
        state, first, len);
  }
  return Hash64BitLenGt64Fallback</*kPrefetch=*/false>(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousFallbackLengthGt32(uint64_t state,
                                         const unsigned char* first,
                                         size_t len) {
  assert(len > 32);
  if (ABSL_PREDICT_FALSE(len > 64)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousFallbackLengthGt64(
        state, first, len);
  }
  return Hash64BitLen33To64Fallback(state, first, len);
}
#else   // !ABSL_HAVE_INTRINSIC_INT128
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombineFallback(uint64_t state, const unsigned char* first,
                        size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = Hash64BitLenGt64Fallback</*kPrefetch=*/true>(state, first,
                                                         PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<8>(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousFallbackLengthGt32(uint64_t state,
                                         const unsigned char* first,
                                         size_t len) {
  assert(len > 32);
  if (ABSL_PREDICT_FALSE(len > PiecewiseChunkSize())) {
    ABSL_INTERNAL_MUSTTAIL return SplitAndCombineFallback(state, first, len);
  }
  return Hash64BitLen33To64Fallback(state, first, len);
}
#endif  // ABSL_HAVE_INTRINSIC_INT128

// Cached runtime AES-capability state:
//   0 = uninitialized
//   1 = hardware AES unavailable (use portable fallback)
//   2 = hardware AES available
// Relaxed atomics are data-race-free because every writer computes the same
// immutable hardware capability from `GetCpuFeatures()` and publishes no
// dependent memory. Duplicate startup probes are benign.
ABSL_CONST_INIT std::atomic<uint8_t> g_hw_aes_state{0};

bool SupportsHardwareAes() noexcept {
#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD)
  return absl::base_internal::GetCpuFeatures().has_aes;
#elif defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)
  const absl::base_internal::CpuFeatures features =
      absl::base_internal::GetCpuFeatures();
  return features.has_neon && features.has_aes;
#endif
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
InitAndCombineLargeContiguous(uint64_t state, const unsigned char* first,
                              size_t len) {
  const bool has_aes = SupportsHardwareAes();
  g_hw_aes_state.store(has_aes ? 2 : 1, std::memory_order_relaxed);
  if (has_aes) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousAesLengthGt32(
        state, first, len);
  }
  ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousFallbackLengthGt32(
      state, first, len);
}

#else  // !ABSL_AES_INTERNAL_RUNTIME_DISPATCH

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD) || \
    defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return Hash64BitLen33To64Aes(seed, ptr, len);
}
template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return Hash64BitLenGt64Aes<kPrefetch>(seed, ptr, len);
}
#else
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return Hash64BitLen33To64Fallback(seed, ptr, len);
}
template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return Hash64BitLenGt64Fallback<kPrefetch>(seed, ptr, len);
}
#endif

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombine64(uint64_t state, const unsigned char* first, size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = Hash64BitLenGt64</*kPrefetch=*/true>(state, first,
                                                 PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  // Do not call CombineContiguousImpl for empty range since it modifies state.
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<8>(state, first, len);
}

// Hashes inputs larger than the prefetch lookahead distance with bounded
// software prefetching, delegating multi-chunk inputs to chunked hashing.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousImplOn64BitWithPrefetch(uint64_t state,
                                              const unsigned char* first,
                                              size_t len) {
  assert(len > kPrefetchBytes);
  if (ABSL_PREDICT_FALSE(len > PiecewiseChunkSize())) {
    ABSL_INTERNAL_MUSTTAIL return SplitAndCombine64(state, first, len);
  }
  return Hash64BitLenGt64</*kPrefetch=*/true>(state, first, len);
}

// Skips software prefetching until inputs exceed the prefetch lookahead
// distance, avoiding out-of-bounds prefetches on medium inputs.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousImplOn64BitLengthGt64(uint64_t state,
                                            const unsigned char* first,
                                            size_t len) {
  assert(len > 64);
  if (ABSL_PREDICT_FALSE(len > kPrefetchBytes)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousImplOn64BitWithPrefetch(
        state, first, len);
  }
  return Hash64BitLenGt64</*kPrefetch=*/false>(state, first, len);
}

#endif  // ABSL_AES_INTERNAL_RUNTIME_DISPATCH

}  // namespace

uint64_t CombineLargeContiguousImplOn32BitLengthGt8(uint64_t state,
                                                    const unsigned char* first,
                                                    size_t len) {
  assert(len > 8);
  assert(sizeof(size_t) == 4);  // NOLINT(misc-static-assert)
  if (ABSL_PREDICT_TRUE(len <= PiecewiseChunkSize())) {
    return HashBlock32(state, first, len);
  }
  return SplitAndCombine32(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousImplOn64BitLengthGt32(uint64_t state,
                                            const unsigned char* first,
                                            size_t len) {
  assert(len > 32);
  assert(sizeof(size_t) == 8);  // NOLINT(misc-static-assert)
#if defined(ABSL_AES_INTERNAL_RUNTIME_DISPATCH)
  const uint8_t aes_state = g_hw_aes_state.load(std::memory_order_relaxed);
  if (ABSL_PREDICT_TRUE(aes_state == 2)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousAesLengthGt32(
        state, first, len);
  }
  if (aes_state == 1) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousFallbackLengthGt32(
        state, first, len);
  }
  ABSL_INTERNAL_MUSTTAIL return InitAndCombineLargeContiguous(state, first,
                                                              len);
#else
  if (ABSL_PREDICT_FALSE(len > 64)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousImplOn64BitLengthGt64(
        state, first, len);
  }
  return Hash64BitLen33To64(state, first, len);
#endif
}

ABSL_CONST_INIT const void* const MixingHashState::kSeed = &kSeed;

}  // namespace hash_internal
ABSL_NAMESPACE_END
}  // namespace absl
