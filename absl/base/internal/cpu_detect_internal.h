// Copyright 2026 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef ABSL_BASE_INTERNAL_CPU_DETECT_INTERNAL_H_
#define ABSL_BASE_INTERNAL_CPU_DETECT_INTERNAL_H_

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "absl/base/config.h"

#if defined(__ANDROID__)
// Bionic declares getauxval() starting at API level 18.
#if defined(__ANDROID_API__) && __ANDROID_API__ >= 18
#define ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL 1
#endif
#elif defined(__linux__) && !defined(__UCLIBC__)
#if defined(__GLIBC__)
#if __GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 16)
#define ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL 1
#endif
#elif defined(__has_include)
#if __has_include(<sys/auxv.h>)
// Other Linux C libraries such as musl (which provides getauxval() since 1.1.0
// and defines no macro to identify itself).
#define ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL 1
#endif
#endif
#endif

#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
#include <sys/auxv.h>
#endif

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>

#include "absl/base/internal/errno_saver.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace cpu_detect_internal {

inline constexpr size_t kNoCapBit = ~size_t{0};

// Parses an ELF auxiliary vector byte stream of {tag, value} pairs of type
// Word, handling arbitrary chunk boundaries from read_fn(buf, len) ->
// std::ptrdiff_t (0 = EOF, < 0 = error). Stops at AT_NULL (0).
template <typename Word, typename ReadFn>
void ParseAuxvStream(ReadFn&& read_fn, Word* hwcap, Word* hwcap2) noexcept {
  constexpr Word kAtNull = 0;
  constexpr Word kAtHwcap = 16;
  constexpr Word kAtHwcap2 = 26;
  constexpr size_t kEntrySize = 2 * sizeof(Word);

  *hwcap = 0;
  if (hwcap2 != nullptr) *hwcap2 = 0;

  uint8_t buf[32 * kEntrySize];
  size_t pending = 0;
  while (true) {
    const size_t capacity = sizeof(buf) - pending;
    const std::ptrdiff_t n = read_fn(buf + pending, capacity);
    if (n <= 0 || static_cast<size_t>(n) > capacity) break;
    const size_t total = pending + static_cast<size_t>(n);
    const size_t full_entries = total / kEntrySize;
    for (size_t i = 0; i < full_entries; ++i) {
      Word tag = 0;
      Word value = 0;
      std::memcpy(&tag, buf + i * kEntrySize, sizeof(Word));
      std::memcpy(&value, buf + i * kEntrySize + sizeof(Word), sizeof(Word));
      if (tag == kAtNull) return;
      if (tag == kAtHwcap) *hwcap = value;
      if (hwcap2 != nullptr && tag == kAtHwcap2) *hwcap2 = value;
    }
    const size_t consumed = full_entries * kEntrySize;
    pending = total - consumed;
    if (pending > 0) {
      std::memmove(buf, buf + consumed, pending);
    }
  }
}

#if defined(__linux__) || defined(__ANDROID__)
// Reads AT_HWCAP and optionally AT_HWCAP2 directly from /proc/self/auxv.
// Returns false if /proc/self/auxv could not be opened.
inline bool ReadProcSelfAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
                             unsigned long* hwcap2)  // NOLINT(runtime/int)
    noexcept {
  const ErrnoSaver errno_saver;
  *hwcap = 0;
  if (hwcap2 != nullptr) *hwcap2 = 0;
#ifdef O_CLOEXEC
  constexpr int kOpenFlags = O_RDONLY | O_CLOEXEC;
#else
  constexpr int kOpenFlags = O_RDONLY;
#endif
  int fd;
  do {
    fd = open("/proc/self/auxv", kOpenFlags);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return false;
  ParseAuxvStream<unsigned long>(  // NOLINT(runtime/int)
      [fd](uint8_t* dst, size_t max_bytes) noexcept -> std::ptrdiff_t {
        ssize_t n;
        do {
          n = read(fd, dst, max_bytes);
        } while (n < 0 && errno == EINTR);
        return static_cast<std::ptrdiff_t>(n);
      },
      hwcap, hwcap2);
  close(fd);
  return true;
}

// Queries Linux/Android ELF auxiliary vector entries AT_HWCAP (16) and
// optionally AT_HWCAP2 (26), using in-memory getauxval() when available
// (glibc >= 2.16, musl, Android API >= 18) and falling back to /proc/self/auxv
// on older NDK/libc configurations (works in static binaries without
// dlopen/libdl).
inline void QueryLinuxAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
                           unsigned long* hwcap2)  // NOLINT(runtime/int)
    noexcept {
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
  const ErrnoSaver errno_saver;
  constexpr unsigned long kAtHwcap = 16;   // NOLINT(runtime/int)
  constexpr unsigned long kAtHwcap2 = 26;  // NOLINT(runtime/int)
#ifdef AT_HWCAP
  static_assert(AT_HWCAP == kAtHwcap, "AT_HWCAP value mismatch");
#endif
#ifdef AT_HWCAP2
  static_assert(AT_HWCAP2 == kAtHwcap2, "AT_HWCAP2 value mismatch");
#endif
  *hwcap = getauxval(kAtHwcap);
  if (hwcap2 != nullptr) *hwcap2 = getauxval(kAtHwcap2);
#else
  (void)ReadProcSelfAuxv(hwcap, hwcap2);
#endif
}
#endif  // defined(__linux__) || defined(__ANDROID__)

inline bool HasCapBit(const uint8_t* caps, size_t caps_size,
                      size_t bit) noexcept {
  const size_t byte_index = bit / 8;
  return byte_index < caps_size &&
         (caps[byte_index] & static_cast<uint8_t>(1U << (bit % 8))) != 0;
}

struct AppleArmCapBits {
  size_t adv_simd = kNoCapBit;
  size_t crc32 = kNoCapBit;
  size_t aes = kNoCapBit;
  size_t pmull = kNoCapBit;
  size_t sha3 = kNoCapBit;
};

inline bool IsValidCapBit(size_t bit, size_t caps_size) noexcept {
  return bit != kNoCapBit && bit / 8 < caps_size;
}

// Decodes XNU's hw.optional.arm.caps byte vector into ARM64 feature flags.
// Returns false if any queried capability bit is unavailable (kNoCapBit) or
// caps_size is too short to hold it (caller should fall back to individual
// sysctlbyname calls).
inline bool DecodeAppleArmCaps(const uint8_t* caps, size_t caps_size,
                               const AppleArmCapBits& bits, bool* has_neon,
                               bool* has_crc32, bool* has_aes, bool* has_pmull,
                               bool* has_sha3) noexcept {
  if (!IsValidCapBit(bits.adv_simd, caps_size) ||
      !IsValidCapBit(bits.crc32, caps_size) ||
      !IsValidCapBit(bits.aes, caps_size) ||
      !IsValidCapBit(bits.pmull, caps_size) ||
      !IsValidCapBit(bits.sha3, caps_size)) {
    return false;
  }
  const bool neon = HasCapBit(caps, caps_size, bits.adv_simd);
  *has_neon = neon;
  *has_crc32 = HasCapBit(caps, caps_size, bits.crc32);
  *has_aes = neon && HasCapBit(caps, caps_size, bits.aes);
  *has_pmull = neon && HasCapBit(caps, caps_size, bits.pmull);
  *has_sha3 = neon && HasCapBit(caps, caps_size, bits.sha3);
  return true;
}

inline void DecodeArm64LinuxHwcap(unsigned long hwcap,  // NOLINT(runtime/int)
                                  bool* has_neon, bool* has_crc32,
                                  bool* has_aes, bool* has_pmull,
                                  bool* has_sha3) noexcept {
  // Linux/Android AArch64 uapi/asm/hwcap.h: AT_HWCAP (ASIMD = 1<<1,
  // AES = 1<<3, PMULL = 1<<4, CRC32 = 1<<7, SHA3 = 1<<17).
  constexpr unsigned long kHwcapAsimd = 1UL << 1;  // NOLINT(runtime/int)
  constexpr unsigned long kHwcapAes = 1UL << 3;    // NOLINT(runtime/int)
  constexpr unsigned long kHwcapPmull = 1UL << 4;  // NOLINT(runtime/int)
  constexpr unsigned long kHwcapCrc32 = 1UL << 7;  // NOLINT(runtime/int)
  constexpr unsigned long kHwcapSha3 = 1UL << 17;  // NOLINT(runtime/int)
  const bool neon = (hwcap & kHwcapAsimd) != 0;
  *has_neon = neon;
  *has_crc32 = (hwcap & kHwcapCrc32) != 0;
  *has_aes = neon && (hwcap & kHwcapAes) != 0;
  *has_pmull = neon && (hwcap & kHwcapPmull) != 0;
  *has_sha3 = neon && (hwcap & kHwcapSha3) != 0;
}

inline void DecodeArm32LinuxHwcap(unsigned long hwcap,   // NOLINT(runtime/int)
                                  unsigned long hwcap2,  // NOLINT(runtime/int)
                                  bool* has_neon, bool* has_crc32,
                                  bool* has_aes, bool* has_pmull) noexcept {
  // Linux/Android AArch32 uapi/asm/hwcap.h: AT_HWCAP (NEON = 1<<12),
  // AT_HWCAP2 (AES = 1<<0, PMULL = 1<<1, CRC32 = 1<<4).
  constexpr unsigned long kHwcapNeon = 1UL << 12;   // NOLINT(runtime/int)
  constexpr unsigned long kHwcap2Aes = 1UL << 0;    // NOLINT(runtime/int)
  constexpr unsigned long kHwcap2Pmull = 1UL << 1;  // NOLINT(runtime/int)
  constexpr unsigned long kHwcap2Crc32 = 1UL << 4;  // NOLINT(runtime/int)
  const bool neon = (hwcap & kHwcapNeon) != 0;
  *has_neon = neon;
  *has_crc32 = (hwcap2 & kHwcap2Crc32) != 0;
  *has_aes = neon && (hwcap2 & kHwcap2Aes) != 0;
  *has_pmull = neon && (hwcap2 & kHwcap2Pmull) != 0;
}

inline void DecodePpcLinuxHwcap(unsigned long hwcap,   // NOLINT(runtime/int)
                                unsigned long hwcap2,  // NOLINT(runtime/int)
                                bool* has_vsx, bool* has_vcrypto) noexcept {
  // Linux uapi/asm/cputable.h: AT_HWCAP = 16 (HAS_VSX = 0x80), AT_HWCAP2 = 26
  // (ARCH_2_07 = 0x80000000, VEC_CRYPTO = 0x02000000).
  constexpr unsigned long kPpcHasVsx = 0x00000080UL;     // NOLINT(runtime/int)
  constexpr unsigned long kPpcArch207 = 0x80000000UL;    // NOLINT(runtime/int)
  constexpr unsigned long kPpcVecCrypto = 0x02000000UL;  // NOLINT(runtime/int)
  const bool vsx = (hwcap & kPpcHasVsx) != 0;
  *has_vsx = vsx;
  *has_vcrypto =
      vsx && (hwcap2 & kPpcArch207) != 0 && (hwcap2 & kPpcVecCrypto) != 0;
}

}  // namespace cpu_detect_internal
}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // ABSL_BASE_INTERNAL_CPU_DETECT_INTERNAL_H_
