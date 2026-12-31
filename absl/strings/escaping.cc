// Copyright 2017 The Abseil Authors.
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

#include "absl/strings/escaping.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/cpu_detect.h"
#include "absl/base/internal/endian.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/internal/unaligned_access.h"
#include "absl/base/macros.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/strings/ascii.h"
#include "absl/strings/charset.h"
#include "absl/strings/internal/append_and_overwrite.h"
#include "absl/strings/internal/escaping.h"
#include "absl/strings/internal/utf8.h"
#include "absl/strings/numbers.h"
#include "absl/strings/resize_and_overwrite.h"
#include "absl/strings/str_cat.h"

// Architecture-specific SIMD backends for Base64 encoding and decoding,
// selected via absl::base_internal::GetCpuFeatures():
//   * x86: SSSE3 (12->16 / 16->12) and AVX2 (24->32 / 32->24), compiled with
//     per-function target attributes on GCC/Clang so default baseline builds
//     dispatch to AVX2/SSSE3 at run time.
//   * Little-endian AArch64: baseline NEON (48->64 / 64->48).
//   * All other targets: portable scalar loop.
#if !defined(__CUDA_ARCH__)
#if defined(ABSL_INTERNAL_CPU_DETECT_X86) && \
    (defined(__GNUC__) || defined(__clang__))
#define ABSL_STRINGS_INTERNAL_BASE64_X86 1
#define ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3 1
#define ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2 1
#if defined(__SSSE3__)
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3
#else
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3 \
  __attribute__((target("ssse3")))
#endif
#if defined(__AVX2__)
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_AVX2
#else
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_AVX2 __attribute__((target("avx2")))
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_X86) && defined(_MSC_VER)
#define ABSL_STRINGS_INTERNAL_BASE64_X86 1
#if defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3 1
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3
#endif
#if defined(__AVX2__)
#define ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2 1
#define ABSL_STRINGS_INTERNAL_BASE64_TARGET_AVX2
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM) &&                                \
    defined(ABSL_IS_LITTLE_ENDIAN) && !defined(_M_ARM64EC) &&                 \
    !defined(__arm64ec__) &&                                                  \
    (((defined(__aarch64__) || defined(__arm64__)) && defined(__ARM_NEON)) || \
     (defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)))
#define ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON 1
#endif
#endif  // !defined(__CUDA_ARCH__)

#if defined(ABSL_STRINGS_INTERNAL_BASE64_X86)
#include <immintrin.h>
#if defined(__clang__) && defined(_MSC_VER)
// Clang < 19 skips sub-arch headers in <immintrin.h> when _MSC_VER is defined
// unless enabled globally; include them in dependency order for per-function
// target attributes.
// clang-format off
#include <emmintrin.h>
#include <tmmintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
// clang-format on
#endif
#elif defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace {

// These are used for the leave_nulls_escaped argument to CUnescapeInternal().
constexpr bool kUnescapeNulls = false;

inline bool is_octal_digit(char c) { return ('0' <= c) && (c <= '7'); }

inline unsigned int hex_digit_to_int(char c) {
  static_assert('0' == 0x30 && 'A' == 0x41 && 'a' == 0x61,
                "Character set must be ASCII.");
  assert(absl::ascii_isxdigit(static_cast<unsigned char>(c)));
  unsigned int x = static_cast<unsigned char>(c);
  if (x > '9') {
    x += 9;
  }
  return x & 0xf;
}

inline char int_to_hex_digit(int i) {
  assert(i >= 0 && i <= 15);
  return ((i < 10) ? (static_cast<char>(i) + '0')
                   : (static_cast<char>(i - 10) + 'A'));
}

inline bool IsSurrogate(char32_t c, std::string_view src,
                        std::string* absl_nullable error) {
  if (c >= 0xD800 && c <= 0xDFFF) {
    if (error) {
      *error =
          absl::StrCat("invalid surrogate character (0xD800-DFFF): \\", src);
    }
    return true;
  }
  return false;
}

// ----------------------------------------------------------------------
// CUnescapeInternal()
//    Implements both CUnescape() and CUnescapeForNullTerminatedString().
//
//    Unescapes C escape sequences and is the reverse of CEscape().
//
//    If `src` is valid, stores the unescaped string in `dst` and the length of
//    unescaped string in `dst_size`, and returns true. Otherwise returns false
//    and optionally stores the error description in `error`. Set `error` to
//    nullptr to disable error reporting.
//
//    `src` and `dst` may use the same underlying buffer (but keep in mind
//    that if this returns an error, it will leave both `src` and `dst` in
//    an unspecified state because they are using the same underlying buffer.)
//    `dst` must have at least as much space as `src`.
// ----------------------------------------------------------------------

bool CUnescapeInternal(std::string_view src, bool leave_nulls_escaped,
                       char* absl_nonnull dst, size_t* absl_nonnull dst_size,
                       std::string* absl_nullable error) {
  std::string_view::size_type p = 0;  // Current src position.
  size_t d = 0;                       // Current dst position.

  // When unescaping in-place, skip any prefix that does not have escaping.
  if (src.data() == dst) {
    while (p < src.size() && src[p] != '\\') p++, d++;
  }

  while (p < src.size()) {
    if (src[p] != '\\') {
      dst[d++] = src[p++];
    } else {
      if (++p >= src.size()) {  // skip past the '\\'
        if (error != nullptr) {
          *error = "String cannot end with \\";
        }
        return false;
      }
      switch (src[p]) {
          // clang-format off
        case 'a':  dst[d++] = '\a';  break;
        case 'b':  dst[d++] = '\b';  break;
        case 'f':  dst[d++] = '\f';  break;
        case 'n':  dst[d++] = '\n';  break;
        case 'r':  dst[d++] = '\r';  break;
        case 't':  dst[d++] = '\t';  break;
        case 'v':  dst[d++] = '\v';  break;
        case '\\': dst[d++] = '\\';  break;
        case '?':  dst[d++] = '\?';  break;
        case '\'': dst[d++] = '\'';  break;
        case '"':  dst[d++] = '\"';  break;
        // clang-format on
        case '0':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7': {
          // octal digit: 1 to 3 digits
          auto octal_start = p;
          unsigned int ch = static_cast<unsigned int>(src[p] - '0');  // digit 1
          if (p + 1 < src.size() && is_octal_digit(src[p + 1]))
            ch = ch * 8 + static_cast<unsigned int>(src[++p] - '0');  // digit 2
          if (p + 1 < src.size() && is_octal_digit(src[p + 1]))
            ch = ch * 8 + static_cast<unsigned int>(src[++p] - '0');  // digit 3
          if (ch > 0xff) {
            if (error != nullptr) {
              *error =
                  "Value of \\" +
                  std::string(src.substr(octal_start, p + 1 - octal_start)) +
                  " exceeds 0xff";
            }
            return false;
          }
          if ((ch == 0) && leave_nulls_escaped) {
            // Copy the escape sequence for the null character
            dst[d++] = '\\';
            while (octal_start <= p) {
              dst[d++] = src[octal_start++];
            }
            break;
          }
          dst[d++] = static_cast<char>(ch);
          break;
        }
        case 'x':
        case 'X': {
          if (p + 1 >= src.size()) {
            if (error != nullptr) {
              *error = "String cannot end with \\x";
            }
            return false;
          } else if (!absl::ascii_isxdigit(
                         static_cast<unsigned char>(src[p + 1]))) {
            if (error != nullptr) {
              *error = "\\x cannot be followed by a non-hex digit";
            }
            return false;
          }
          unsigned int ch = 0;
          auto hex_start = p;
          while (p + 1 < src.size() &&
                 absl::ascii_isxdigit(static_cast<unsigned char>(src[p + 1]))) {
            // Arbitrarily many hex digits
            ch = (ch << 4) + hex_digit_to_int(src[++p]);
            // If ch was 0xFF at the start of this loop, the most can it can be
            // here is (0xFF << 4) + 0xF, which is 4095, thus ch cannot overflow
            // 32-bits here. The check below is sufficient.
            if (ch > 0xFF) {
              if (error != nullptr) {
                *error = "Value of \\" +
                         std::string(src.substr(hex_start, p + 1 - hex_start)) +
                         " exceeds 0xff";
              }
              return false;
            }
          }
          if ((ch == 0) && leave_nulls_escaped) {
            // Copy the escape sequence for the null character
            dst[d++] = '\\';
            while (hex_start <= p) {
              dst[d++] = src[hex_start++];
            }
            break;
          }
          dst[d++] = static_cast<char>(ch);
          break;
        }
        case 'u': {
          // \uhhhh => convert 4 hex digits to UTF-8
          char32_t rune = 0;
          auto hex_start = p;
          if (p + 4 >= src.size()) {
            if (error != nullptr) {
              *error = "\\u must be followed by 4 hex digits";
            }
            return false;
          }
          for (int i = 0; i < 4; ++i) {
            // Look one char ahead.
            if (absl::ascii_isxdigit(static_cast<unsigned char>(src[p + 1]))) {
              rune = (rune << 4) + hex_digit_to_int(src[++p]);
            } else {
              if (error != nullptr) {
                *error = "\\u must be followed by 4 hex digits: \\" +
                         std::string(src.substr(hex_start, p + 1 - hex_start));
              }
              return false;
            }
          }
          if ((rune == 0) && leave_nulls_escaped) {
            // Copy the escape sequence for the null character
            dst[d++] = '\\';
            while (hex_start <= p) {
              dst[d++] = src[hex_start++];
            }
            break;
          }
          if (IsSurrogate(rune, src.substr(hex_start, 5), error)) {
            return false;
          }
          d += strings_internal::EncodeUTF8Char(dst + d, rune);
          break;
        }
        case 'U': {
          // \Uhhhhhhhh => convert 8 hex digits to UTF-8
          char32_t rune = 0;
          auto hex_start = p;
          if (p + 8 >= src.size()) {
            if (error != nullptr) {
              *error = "\\U must be followed by 8 hex digits";
            }
            return false;
          }
          for (int i = 0; i < 8; ++i) {
            // Look one char ahead.
            if (absl::ascii_isxdigit(static_cast<unsigned char>(src[p + 1]))) {
              // Don't change rune until we're sure this
              // is within the Unicode limit, but do advance p.
              uint32_t newrune = (rune << 4) + hex_digit_to_int(src[++p]);
              if (newrune > 0x10FFFF) {
                if (error != nullptr) {
                  *error =
                      "Value of \\" +
                      std::string(src.substr(hex_start, p + 1 - hex_start)) +
                      " exceeds Unicode limit (0x10FFFF)";
                }
                return false;
              } else {
                rune = newrune;
              }
            } else {
              if (error != nullptr) {
                *error = "\\U must be followed by 8 hex digits: \\" +
                         std::string(src.substr(hex_start, p + 1 - hex_start));
              }
              return false;
            }
          }
          if ((rune == 0) && leave_nulls_escaped) {
            // Copy the escape sequence for the null character
            dst[d++] = '\\';
            // U00000000
            while (hex_start <= p) {
              dst[d++] = src[hex_start++];
            }
            break;
          }
          if (IsSurrogate(rune, src.substr(hex_start, 9), error)) {
            return false;
          }
          d += strings_internal::EncodeUTF8Char(dst + d, rune);
          break;
        }
        default: {
          if (error != nullptr) {
            *error = std::string("Unknown escape sequence: \\") + src[p];
          }
          return false;
        }
      }
      p++;  // Read past letter we escaped.
    }
  }

  *dst_size = d;
  return true;
}

// ----------------------------------------------------------------------
// CEscape()
// CHexEscape()
// Utf8SafeCEscape()
// Utf8SafeCHexEscape()
//    Escapes 'src' using C-style escape sequences.  This is useful for
//    preparing query flags.  The 'Hex' version uses hexadecimal rather than
//    octal sequences.  The 'Utf8Safe' version does not touch UTF-8 bytes.
//
//    Escaped chars: \n, \r, \t, ", ', \, and !absl::ascii_isprint().
// ----------------------------------------------------------------------
std::string CEscapeInternal(std::string_view src, bool use_hex,
                            bool utf8_safe) {
  std::string dest;
  bool last_hex_escape = false;  // true if last output char was \xNN.

  for (char c : src) {
    bool is_hex_escape = false;
    switch (c) {
      case '\n':
        dest.append("\\n");
        break;
      case '\r':
        dest.append("\\r");
        break;
      case '\t':
        dest.append("\\t");
        break;
      case '\"':
        dest.append("\\\"");
        break;
      case '\'':
        dest.append("\\'");
        break;
      case '\\':
        dest.append("\\\\");
        break;
      default: {
        // Note that if we emit \xNN and the src character after that is a hex
        // digit then that digit must be escaped too to prevent it being
        // interpreted as part of the character code by C.
        const unsigned char uc = static_cast<unsigned char>(c);
        if ((!utf8_safe || uc < 0x80) &&
            (!absl::ascii_isprint(uc) ||
             (last_hex_escape && absl::ascii_isxdigit(uc)))) {
          if (use_hex) {
            dest.append("\\x");
            dest.push_back(numbers_internal::kHexChar[uc / 16]);
            dest.push_back(numbers_internal::kHexChar[uc % 16]);
            is_hex_escape = true;
          } else {
            dest.append("\\");
            dest.push_back(numbers_internal::kHexChar[uc / 64]);
            dest.push_back(numbers_internal::kHexChar[(uc % 64) / 8]);
            dest.push_back(numbers_internal::kHexChar[uc % 8]);
          }
        } else {
          dest.push_back(c);
          break;
        }
      }
    }
    last_hex_escape = is_hex_escape;
  }

  return dest;
}

/* clang-format off */
constexpr std::array<unsigned char, 256> kCEscapedLen = {
    4, 4, 4, 4, 4, 4, 4, 4, 4, 2, 2, 4, 4, 2, 4, 4,  // \t, \n, \r
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    1, 1, 2, 1, 1, 1, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1,  // ", '
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  // '0'..'9'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  // 'A'..'O'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1,  // 'P'..'Z', '\'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  // 'a'..'o'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 4,  // 'p'..'z', DEL
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
};
/* clang-format on */

constexpr std::array<std::array<char, 4>, 256> kCEscapedSequence = []() {
  std::array<std::array<char, 4>, 256> a{};
  for (size_t c = 0; c < 256; ++c) {
    size_t char_len = kCEscapedLen[c];
    if (char_len == 1) {
      a[c][0] = static_cast<char>(c);
    } else if (char_len == 2) {
      a[c][0] = '\\';
      // clang-format off
      switch (c) {
        case '\n': a[c][1] = 'n'; break;
        case '\r': a[c][1] = 'r'; break;
        case '\t': a[c][1] = 't'; break;
        case '\"': a[c][1] = '\"'; break;
        case '\'': a[c][1] = '\''; break;
        case '\\': a[c][1] = '\\'; break;
      }
      // clang-format on
    } else {
      assert(char_len == 4);
      // A backslash followed by the octal value of the byte.
      a[c][0] = '\\';
      a[c][1] = static_cast<char>('0' + (c / 64));
      a[c][2] = static_cast<char>('0' + ((c % 64) / 8));
      a[c][3] = static_cast<char>('0' + (c % 8));
    }
  }
  return a;
}();

// Calculates the length of the C-style escaped version of 'src'.
// Assumes that non-printable characters are escaped using octal sequences, and
// that UTF-8 bytes are not handled specially.
inline size_t CEscapedLength(std::string_view src) {
  size_t escaped_len = 0;
  // The maximum value of kCEscapedLen[x] is 4, so we can escape any string of
  // length size_t_max/4 without checking for overflow.
  size_t unchecked_limit =
      std::min<size_t>(src.size(), std::numeric_limits<size_t>::max() / 4);
  size_t i = 0;
  while (i < unchecked_limit) {
    // Common case: No need to check for overflow.
    escaped_len += kCEscapedLen[static_cast<unsigned char>(src[i++])];
  }
  while (i < src.size()) {
    // Beyond unchecked_limit we need to check for overflow before adding.
    size_t char_len = kCEscapedLen[static_cast<unsigned char>(src[i++])];
    ABSL_INTERNAL_CHECK(
        escaped_len <= std::numeric_limits<size_t>::max() - char_len,
        "escaped_len overflow");
    escaped_len += char_len;
  }
  return escaped_len;
}

void CEscapeAndAppendInternal(std::string_view src,
                              std::string* absl_nonnull dest) {
  size_t escaped_len = CEscapedLength(src);
  if (escaped_len == src.size()) {
    dest->append(src.data(), src.size());
    return;
  }

  // The small `memcpy` is faster when the size is a compile-time constant, so
  // keep 3 slop bytes so that we can call memcpy with size=4.
  constexpr size_t kSlopBytes = 3;
  ABSL_INTERNAL_CHECK(
      escaped_len <= std::numeric_limits<size_t>::max() - kSlopBytes,
      "CEscape length overflow");
  size_t append_buf_len = escaped_len + kSlopBytes;
  strings_internal::StringAppendAndOverwrite(
      *dest, append_buf_len, [src, escaped_len](char* append_ptr, size_t) {
        for (char c : src) {
          unsigned char uc = static_cast<unsigned char>(c);
          memcpy(append_ptr, kCEscapedSequence[uc].data(), 4);
          append_ptr += kCEscapedLen[uc];
        }
        return escaped_len;
      });
}

// The two strings below provide maps from normal 6-bit characters to their
// base64-escaped equivalent.
// For the inverse case, see kUn(WebSafe)Base64 in the external
// escaping.cc.
constexpr char kBase64Chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

constexpr char kWebSafeBase64Chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

// Muła-Lemire SIMD Base64 block kernels.
//
// Encode offset LUTs (indexed by `saturating_sub(x, 51) + (x > 25 ? 1 : 0)` in
// [0..13] for 6-bit index `x` in [0..63]):
//   x in  0..25 -> idx 0:     +65 ('A'..'Z')
//   x in 26..51 -> idx 1:     +71 ('a'..'z')
//   x in 52..61 -> idx 2..11:  -4 ('0'..'9')
//   x == 62     -> idx 12:    -19 ('+', std) or -17 ('-', web-safe)
//   x == 63     -> idx 13:    -16 ('/', std) or +32 ('_', web-safe)
//
// Decode validation & offset LUTs (indexed by `lo = c & 0x0F`, `hi = c >> 4`):
// Each high-nibble bucket carries a single bit in kDecHiLut; kDec{Std,Web}LoLut
// sets the bit mask of *disallowed* high nibbles for each low nibble, so
// `(lut_lo[lo] & lut_hi[hi]) == 0` holds if and only if `c` is in the 64-byte
// RFC 4648 §4 (or §5) alphabet. Every valid byte except one special character
// (`'/'` = 47 for standard, `'_'` = 95 for web-safe) maps to its 6-bit value by
// adding `kDec{Std,Web}RollLut[hi]` mod 256; the single special character adds
// `-3` (std) or `+33` (web-safe).
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)

#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2)
alignas(16) constexpr int8_t kEncStdOffsetLut[16] = {
    65, 71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 0, 0,
};
alignas(16) constexpr int8_t kEncWebOffsetLut[16] = {
    65, 71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 0, 0,
};
#endif

alignas(16) constexpr uint8_t kDecHiLut[16] = {
    16, 16, 1, 2, 4, 8, 4, 32, 16, 16, 16, 16, 16, 16, 16, 16,
};
alignas(16) constexpr uint8_t kDecStdLoLut[16] = {
    21, 17, 17, 17, 17, 17, 17, 17, 17, 17, 19, 58, 59, 59, 59, 58,
};
alignas(16) constexpr int8_t kDecStdRollLut[16] = {
    0, 0, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0,
};
alignas(16) constexpr uint8_t kDecWebLoLut[16] = {
    21, 17, 17, 17, 17, 17, 17, 17, 17, 17, 19, 59, 59, 58, 59, 51,
};
alignas(16) constexpr int8_t kDecWebRollLut[16] = {
    0, 0, 17, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0,
};

#endif

#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3)

ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3
ABSL_ATTRIBUTE_ALWAYS_INLINE inline void Base64EncodeChunkSsse3(
    const unsigned char* src, char* dest, __m128i lut) {
  // Shuffle 12 input bytes [b0,b1,b2,...] into four 32-bit groups [b1,b0,b2,b1]
  // so 16-bit multiply-high/low extracts all 16 6-bit indices without variable
  // byte shifts.
  const __m128i shuf =
      _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
  const __m128i in = _mm_shuffle_epi8(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(src)), shuf);
  const __m128i t0 = _mm_and_si128(in, _mm_set1_epi32(0x0fc0fc00));
  const __m128i t1 = _mm_mulhi_epu16(t0, _mm_set1_epi32(0x04000040));
  const __m128i t2 = _mm_and_si128(in, _mm_set1_epi32(0x003f03f0));
  const __m128i t3 = _mm_mullo_epi16(t2, _mm_set1_epi32(0x01000010));
  const __m128i indices = _mm_or_si128(t1, t3);

  const __m128i sub51 = _mm_subs_epu8(indices, _mm_set1_epi8(51));
  const __m128i gt25 = _mm_cmpgt_epi8(indices, _mm_set1_epi8(25));
  const __m128i lut_idx = _mm_sub_epi8(sub51, gt25);
  const __m128i out = _mm_add_epi8(indices, _mm_shuffle_epi8(lut, lut_idx));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dest), out);
}

ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3
size_t Base64EncodeBlocksSsse3(const unsigned char* src, size_t szsrc,
                               char* dest, bool web_safe) {
  const __m128i lut = _mm_load_si128(reinterpret_cast<const __m128i*>(
      web_safe ? kEncWebOffsetLut : kEncStdOffsetLut));
  size_t consumed = 0;
  // Each iteration reads 16 bytes (encoding 12) and writes 16 bytes.
  while (consumed + 16 <= szsrc) {
    Base64EncodeChunkSsse3(src + consumed, dest, lut);
    consumed += 12;
    dest += 16;
  }
  return consumed;
}

ABSL_STRINGS_INTERNAL_BASE64_TARGET_SSSE3
size_t Base64DecodeBlocksSsse3(const unsigned char* src, size_t szsrc,
                               char* dest, size_t szdest, bool web_safe) {
  const __m128i lut_lo = _mm_load_si128(
      reinterpret_cast<const __m128i*>(web_safe ? kDecWebLoLut : kDecStdLoLut));
  const __m128i lut_hi =
      _mm_load_si128(reinterpret_cast<const __m128i*>(kDecHiLut));
  const __m128i lut_roll = _mm_load_si128(reinterpret_cast<const __m128i*>(
      web_safe ? kDecWebRollLut : kDecStdRollLut));
  const __m128i special_ch = _mm_set1_epi8(web_safe ? '_' : '/');
  const __m128i special_delta = _mm_set1_epi8(web_safe ? 33 : -3);
  const __m128i mask_0f = _mm_set1_epi8(0x0f);
  const __m128i zero = _mm_setzero_si128();
  const __m128i pack_shuf =
      _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);

  size_t consumed = 0;
  size_t destidx = 0;
  // Each iteration reads 16 chars and writes 16 bytes (12 decoded + 4 scratch).
  while (consumed + 16 <= szsrc && destidx + 16 <= szdest) {
    const __m128i in =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + consumed));
    const __m128i lo = _mm_and_si128(in, mask_0f);
    const __m128i hi = _mm_and_si128(_mm_srli_epi32(in, 4), mask_0f);
    const __m128i err = _mm_and_si128(_mm_shuffle_epi8(lut_lo, lo),
                                      _mm_shuffle_epi8(lut_hi, hi));
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) != 0xffff) {
      break;
    }
    const __m128i off = _mm_shuffle_epi8(lut_roll, hi);
    const __m128i adj =
        _mm_and_si128(_mm_cmpeq_epi8(in, special_ch), special_delta);
    const __m128i vals = _mm_add_epi8(_mm_add_epi8(in, off), adj);
    const __m128i merge = _mm_maddubs_epi16(vals, _mm_set1_epi32(0x01400140));
    const __m128i out32 = _mm_madd_epi16(merge, _mm_set1_epi32(0x00011000));
    const __m128i packed = _mm_shuffle_epi8(out32, pack_shuf);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dest + destidx), packed);
    consumed += 16;
    destidx += 12;
  }
  return consumed;
}

#endif  // defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3)

#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2)

ABSL_STRINGS_INTERNAL_BASE64_TARGET_AVX2
size_t Base64EncodeBlocksAvx2(const unsigned char* src, size_t szsrc,
                              char* dest, bool web_safe) {
  const __m128i lut128 = _mm_load_si128(reinterpret_cast<const __m128i*>(
      web_safe ? kEncWebOffsetLut : kEncStdOffsetLut));
  size_t consumed = 0;

  // Prime with one 12->16 SSSE3 chunk so the AVX2 loop can safely load
  // `[src + consumed - 4 .. src + consumed + 27]` without reading before `src`
  // or needing a cross-lane permutation.
  if (szsrc >= 40) {
    Base64EncodeChunkSsse3(src, dest, lut128);
    consumed = 12;
    dest += 16;

    const __m256i lut = _mm256_broadcastsi128_si256(lut128);
    const __m256i shuf =
        _mm256_setr_epi8(5, 4, 6, 5, 8, 7, 9, 8, 11, 10, 12, 11, 14, 13, 15, 14,
                         1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
    const __m256i mask_ac = _mm256_set1_epi32(0x0fc0fc00);
    const __m256i mul_ac = _mm256_set1_epi32(0x04000040);
    const __m256i mask_bd = _mm256_set1_epi32(0x003f03f0);
    const __m256i mul_bd = _mm256_set1_epi32(0x01000010);
    const __m256i v51 = _mm256_set1_epi8(51);
    const __m256i v25 = _mm256_set1_epi8(25);

    while (consumed + 28 <= szsrc) {
      const __m256i raw = _mm256_loadu_si256(
          reinterpret_cast<const __m256i*>(src + consumed - 4));
      const __m256i in = _mm256_shuffle_epi8(raw, shuf);
      const __m256i t0 = _mm256_and_si256(in, mask_ac);
      const __m256i t1 = _mm256_mulhi_epu16(t0, mul_ac);
      const __m256i t2 = _mm256_and_si256(in, mask_bd);
      const __m256i t3 = _mm256_mullo_epi16(t2, mul_bd);
      const __m256i indices = _mm256_or_si256(t1, t3);

      const __m256i sub51 = _mm256_subs_epu8(indices, v51);
      const __m256i gt25 = _mm256_cmpgt_epi8(indices, v25);
      const __m256i lut_idx = _mm256_sub_epi8(sub51, gt25);
      const __m256i out =
          _mm256_add_epi8(indices, _mm256_shuffle_epi8(lut, lut_idx));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dest), out);
      consumed += 24;
      dest += 32;
    }
  }

  // Drain remaining 12-byte chunks with 128-bit SSSE3.
  while (consumed + 16 <= szsrc) {
    Base64EncodeChunkSsse3(src + consumed, dest, lut128);
    consumed += 12;
    dest += 16;
  }
  return consumed;
}

ABSL_STRINGS_INTERNAL_BASE64_TARGET_AVX2
size_t Base64DecodeBlocksAvx2(const unsigned char* src, size_t szsrc,
                              char* dest, size_t szdest, bool web_safe) {
  const __m128i lut_lo128 = _mm_load_si128(
      reinterpret_cast<const __m128i*>(web_safe ? kDecWebLoLut : kDecStdLoLut));
  const __m128i lut_hi128 =
      _mm_load_si128(reinterpret_cast<const __m128i*>(kDecHiLut));
  const __m128i lut_roll128 = _mm_load_si128(reinterpret_cast<const __m128i*>(
      web_safe ? kDecWebRollLut : kDecStdRollLut));

  const __m256i lut_lo = _mm256_broadcastsi128_si256(lut_lo128);
  const __m256i lut_hi = _mm256_broadcastsi128_si256(lut_hi128);
  const __m256i lut_roll = _mm256_broadcastsi128_si256(lut_roll128);
  const __m256i special_ch = _mm256_set1_epi8(web_safe ? '_' : '/');
  const __m256i special_delta = _mm256_set1_epi8(web_safe ? 33 : -3);
  const __m256i mask_0f = _mm256_set1_epi8(0x0f);
  const __m256i pack_shuf =
      _mm256_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
                       2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
  const __m256i pack_perm = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 0, 0);

  size_t consumed = 0;
  size_t destidx = 0;
  while (consumed + 32 <= szsrc && destidx + 32 <= szdest) {
    const __m256i in =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + consumed));
    const __m256i lo = _mm256_and_si256(in, mask_0f);
    const __m256i hi = _mm256_and_si256(_mm256_srli_epi32(in, 4), mask_0f);
    const __m256i err = _mm256_and_si256(_mm256_shuffle_epi8(lut_lo, lo),
                                         _mm256_shuffle_epi8(lut_hi, hi));
    if (!_mm256_testz_si256(err, err)) {
      break;
    }
    const __m256i off = _mm256_shuffle_epi8(lut_roll, hi);
    const __m256i adj =
        _mm256_and_si256(_mm256_cmpeq_epi8(in, special_ch), special_delta);
    const __m256i vals = _mm256_add_epi8(_mm256_add_epi8(in, off), adj);
    const __m256i merge =
        _mm256_maddubs_epi16(vals, _mm256_set1_epi32(0x01400140));
    const __m256i out32 =
        _mm256_madd_epi16(merge, _mm256_set1_epi32(0x00011000));
    const __m256i packed = _mm256_permutevar8x32_epi32(
        _mm256_shuffle_epi8(out32, pack_shuf), pack_perm);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dest + destidx), packed);
    consumed += 32;
    destidx += 24;
  }

  // Drain a remaining 16-char chunk with 128-bit SSSE3.
  if (consumed + 16 <= szsrc && destidx + 16 <= szdest) {
    consumed +=
        Base64DecodeBlocksSsse3(src + consumed, szsrc - consumed,
                                dest + destidx, szdest - destidx, web_safe);
  }
  return consumed;
}

#endif  // defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2)

#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)

size_t Base64EncodeBlocksNeon(const unsigned char* src, size_t szsrc,
                              char* dest, bool web_safe) {
  const uint8_t* alphabet = reinterpret_cast<const uint8_t*>(
      web_safe ? kWebSafeBase64Chars : kBase64Chars);
  const uint8x16x4_t tbl = {{vld1q_u8(alphabet), vld1q_u8(alphabet + 16),
                             vld1q_u8(alphabet + 32), vld1q_u8(alphabet + 48)}};
  const uint8x16_t mask6 = vdupq_n_u8(0x3f);

  size_t consumed = 0;
  // Exact 48->64 encoding via vld3q/vqtbl4q/vst4q with zero overread/overwrite.
  while (consumed + 48 <= szsrc) {
    const uint8x16x3_t in = vld3q_u8(src + consumed);
    const uint8x16_t idx0 = vshrq_n_u8(in.val[0], 2);
    const uint8x16_t idx1 =
        vandq_u8(vsliq_n_u8(vshrq_n_u8(in.val[1], 4), in.val[0], 4), mask6);
    const uint8x16_t idx2 =
        vandq_u8(vsliq_n_u8(vshrq_n_u8(in.val[2], 6), in.val[1], 2), mask6);
    const uint8x16_t idx3 = vandq_u8(in.val[2], mask6);
    const uint8x16x4_t out = {{vqtbl4q_u8(tbl, idx0), vqtbl4q_u8(tbl, idx1),
                               vqtbl4q_u8(tbl, idx2), vqtbl4q_u8(tbl, idx3)}};
    vst4q_u8(reinterpret_cast<uint8_t*>(dest), out);
    consumed += 48;
    dest += 64;
  }
  return consumed;
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint8x16_t Base64DecMapNeon(
    uint8x16_t in, uint8x16_t lut_lo, uint8x16_t lut_hi, uint8x16_t lut_roll,
    uint8x16_t special_ch, uint8x16_t special_delta, uint8x16_t mask_0f,
    uint8x16_t& err_acc) {
  const uint8x16_t lo = vandq_u8(in, mask_0f);
  const uint8x16_t hi = vshrq_n_u8(in, 4);
  const uint8x16_t err =
      vandq_u8(vqtbl1q_u8(lut_lo, lo), vqtbl1q_u8(lut_hi, hi));
  err_acc = vorrq_u8(err_acc, err);
  const uint8x16_t off = vqtbl1q_u8(lut_roll, hi);
  const uint8x16_t adj = vandq_u8(vceqq_u8(in, special_ch), special_delta);
  return vaddq_u8(vaddq_u8(in, off), adj);
}

size_t Base64DecodeBlocksNeon(const unsigned char* src, size_t szsrc,
                              char* dest, size_t szdest, bool web_safe) {
  const uint8x16_t lut_lo = vld1q_u8(web_safe ? kDecWebLoLut : kDecStdLoLut);
  const uint8x16_t lut_hi = vld1q_u8(kDecHiLut);
  const uint8x16_t lut_roll = vld1q_u8(reinterpret_cast<const uint8_t*>(
      web_safe ? kDecWebRollLut : kDecStdRollLut));
  const uint8x16_t special_ch = vdupq_n_u8(web_safe ? '_' : '/');
  const uint8x16_t special_delta =
      vdupq_n_u8(static_cast<uint8_t>(web_safe ? 33 : 253));
  const uint8x16_t mask_0f = vdupq_n_u8(0x0f);

  size_t consumed = 0;
  size_t destidx = 0;
  // Exact 64->48 decoding via vld4q/vst3q with zero overread/overwrite.
  while (consumed + 64 <= szsrc && destidx + 48 <= szdest) {
    const uint8x16x4_t in = vld4q_u8(src + consumed);
    uint8x16_t err = vdupq_n_u8(0);
    const uint8x16_t v0 =
        Base64DecMapNeon(in.val[0], lut_lo, lut_hi, lut_roll, special_ch,
                         special_delta, mask_0f, err);
    const uint8x16_t v1 =
        Base64DecMapNeon(in.val[1], lut_lo, lut_hi, lut_roll, special_ch,
                         special_delta, mask_0f, err);
    const uint8x16_t v2 =
        Base64DecMapNeon(in.val[2], lut_lo, lut_hi, lut_roll, special_ch,
                         special_delta, mask_0f, err);
    const uint8x16_t v3 =
        Base64DecMapNeon(in.val[3], lut_lo, lut_hi, lut_roll, special_ch,
                         special_delta, mask_0f, err);
    if (vmaxvq_u8(err) != 0) {
      break;
    }
    const uint8x16x3_t out = {{
        vorrq_u8(vshlq_n_u8(v0, 2), vshrq_n_u8(v1, 4)),
        vorrq_u8(vshlq_n_u8(v1, 4), vshrq_n_u8(v2, 2)),
        vorrq_u8(vshlq_n_u8(v2, 6), v3),
    }};
    vst3q_u8(reinterpret_cast<uint8_t*>(dest + destidx), out);
    consumed += 64;
    destidx += 48;
  }
  return consumed;
}

#endif  // defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)

#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)

constexpr size_t kMinSimdBase64EncodeSrc =
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
    48;
#else
    16;
#endif

constexpr size_t kMinSimdBase64DecodeSrc =
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
    64;
#else
    16;
#endif

constexpr size_t kMinSimdBase64DecodeDst =
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
    48;
#else
    16;
#endif

using Base64EncodeBlocksFn = size_t (*)(const unsigned char*, size_t, char*,
                                        bool);
using Base64DecodeBlocksFn = size_t (*)(const unsigned char*, size_t, char*,
                                        size_t, bool);

size_t Base64EncodeBlocksNoop(const unsigned char*, size_t, char*, bool) {
  return 0;
}

size_t Base64DecodeBlocksNoop(const unsigned char*, size_t, char*, size_t,
                              bool) {
  return 0;
}

size_t Base64EncodeBlocksInit(const unsigned char* src, size_t szsrc,
                              char* dest, bool web_safe);
size_t Base64DecodeBlocksInit(const unsigned char* src, size_t szsrc,
                              char* dest, size_t szdest, bool web_safe);

// Constant-initialized lock-free dispatch pointers. Steady-state calls compile
// to a single relaxed atomic load and indirect call with no guard variable.
ABSL_CONST_INIT std::atomic<Base64EncodeBlocksFn> g_base64_encode_blocks{
    &Base64EncodeBlocksInit};
ABSL_CONST_INIT std::atomic<Base64DecodeBlocksFn> g_base64_decode_blocks{
    &Base64DecodeBlocksInit};

size_t Base64EncodeBlocksInit(const unsigned char* src, size_t szsrc,
                              char* dest, bool web_safe) {
  const base_internal::CpuFeatures f = base_internal::GetCpuFeatures();
  Base64EncodeBlocksFn fn = &Base64EncodeBlocksNoop;
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2)
  if (f.has_ssse3 && f.has_avx2) {
    fn = &Base64EncodeBlocksAvx2;
  } else
#endif
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3)
      if (f.has_ssse3) {
    fn = &Base64EncodeBlocksSsse3;
  }
#elif defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
  if (f.has_neon) {
    fn = &Base64EncodeBlocksNeon;
  }
#endif
  g_base64_encode_blocks.store(fn, std::memory_order_relaxed);
  return fn(src, szsrc, dest, web_safe);
}

size_t Base64DecodeBlocksInit(const unsigned char* src, size_t szsrc,
                              char* dest, size_t szdest, bool web_safe) {
  const base_internal::CpuFeatures f = base_internal::GetCpuFeatures();
  Base64DecodeBlocksFn fn = &Base64DecodeBlocksNoop;
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2)
  if (f.has_ssse3 && f.has_avx2) {
    fn = &Base64DecodeBlocksAvx2;
  } else
#endif
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3)
      if (f.has_ssse3) {
    fn = &Base64DecodeBlocksSsse3;
  }
#elif defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
  if (f.has_neon) {
    fn = &Base64DecodeBlocksNeon;
  }
#endif
  g_base64_decode_blocks.store(fn, std::memory_order_relaxed);
  return fn(src, szsrc, dest, szdest, web_safe);
}

#endif  // SIMD Base64 backends

// ----------------------------------------------------------------------
//   Take the input in groups of 4 characters and turn each
//   character into a code 0 to 63 thus:
//           A-Z map to 0 to 25
//           a-z map to 26 to 51
//           0-9 map to 52 to 61
//           +(- for WebSafe) maps to 62
//           /(_ for WebSafe) maps to 63
//   There will be four numbers, all less than 64 which can be represented
//   by a 6 digit binary number (aaaaaa, bbbbbb, cccccc, dddddd respectively).
//   Arrange the 6 digit binary numbers into three bytes as such:
//   aaaaaabb bbbbcccc ccdddddd
//   Equals signs (one or two) are used at the end of the encoded block to
//   indicate that the text was not an integer multiple of three bytes long.
// ----------------------------------------------------------------------
size_t Base64EscapeInternal(const unsigned char* src, size_t szsrc, char* dest,
                            size_t szdest, const char* base64,
                            bool do_padding) {
  constexpr char kPad64 = '=';

  constexpr size_t kMaxSize = (std::numeric_limits<size_t>::max() - 1) / 4 * 3;
  if (ABSL_PREDICT_FALSE(szsrc > kMaxSize || szsrc * 4 > szdest * 3)) return 0;

  char* cur_dest = dest;
  const unsigned char* cur_src = src;

  char* const limit_dest = dest + szdest;
  const unsigned char* const limit_src = src + szsrc;

  // (from https://tools.ietf.org/html/rfc3548)
  // Special processing is performed if fewer than 24 bits are available
  // at the end of the data being encoded.  A full encoding quantum is
  // always completed at the end of a quantity.  When fewer than 24 input
  // bits are available in an input group, zero bits are added (on the
  // right) to form an integral number of 6-bit groups.
  //
  // If do_padding is true, padding at the end of the data is performed. This
  // output padding uses the '=' character.

  // Three bytes of data encodes to four characters of cyphertext.
  // So we can pump through three-byte chunks atomically.
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
  if (szsrc >= kMinSimdBase64EncodeSrc &&
      (base64 == kBase64Chars || base64 == kWebSafeBase64Chars)) {
    const size_t consumed =
        g_base64_encode_blocks.load(std::memory_order_relaxed)(
            cur_src, szsrc, cur_dest, base64 == kWebSafeBase64Chars);
    cur_src += consumed;
    cur_dest += (consumed / 3) * 4;
  }
#endif
  if (szsrc >= 3) {                    // "limit_src - 3" is UB if szsrc < 3.
    while (cur_src < limit_src - 3) {  // While we have >= 32 bits.
      uint32_t in = absl::big_endian::Load32(cur_src) >> 8;

      cur_dest[0] = base64[in >> 18];
      in &= 0x3FFFF;
      cur_dest[1] = base64[in >> 12];
      in &= 0xFFF;
      cur_dest[2] = base64[in >> 6];
      in &= 0x3F;
      cur_dest[3] = base64[in];

      cur_dest += 4;
      cur_src += 3;
    }
  }
  // To save time, we didn't update szdest or szsrc in the loop.  So do it now.
  szdest = static_cast<size_t>(limit_dest - cur_dest);
  szsrc = static_cast<size_t>(limit_src - cur_src);

  /* now deal with the tail (<=3 bytes) */
  switch (szsrc) {
    case 0:
      // Nothing left; nothing more to do.
      break;
    case 1: {
      // One byte left: this encodes to two characters, and (optionally)
      // two pad characters to round out the four-character cypherblock.
      if (szdest < 2) return 0;
      uint32_t in = cur_src[0];
      cur_dest[0] = base64[in >> 2];
      in &= 0x3;
      cur_dest[1] = base64[in << 4];
      cur_dest += 2;
      szdest -= 2;
      if (do_padding) {
        if (szdest < 2) return 0;
        cur_dest[0] = kPad64;
        cur_dest[1] = kPad64;
        cur_dest += 2;
        szdest -= 2;
      }
      break;
    }
    case 2: {
      // Two bytes left: this encodes to three characters, and (optionally)
      // one pad character to round out the four-character cypherblock.
      if (szdest < 3) return 0;
      uint32_t in = absl::big_endian::Load16(cur_src);
      cur_dest[0] = base64[in >> 10];
      in &= 0x3FF;
      cur_dest[1] = base64[in >> 4];
      in &= 0x00F;
      cur_dest[2] = base64[in << 2];
      cur_dest += 3;
      szdest -= 3;
      if (do_padding) {
        if (szdest < 1) return 0;
        cur_dest[0] = kPad64;
        cur_dest += 1;
        szdest -= 1;
      }
      break;
    }
    case 3: {
      // Three bytes left: same as in the big loop above.  We can't do this in
      // the loop because the loop above always reads 4 bytes, and the fourth
      // byte is past the end of the input.
      if (szdest < 4) return 0;
      uint32_t in =
          (uint32_t{cur_src[0]} << 16) + absl::big_endian::Load16(cur_src + 1);
      cur_dest[0] = base64[in >> 18];
      in &= 0x3FFFF;
      cur_dest[1] = base64[in >> 12];
      in &= 0xFFF;
      cur_dest[2] = base64[in >> 6];
      in &= 0x3F;
      cur_dest[3] = base64[in];
      cur_dest += 4;
      szdest -= 4;
      break;
    }
    default:
      // Should not be reached: blocks of 4 bytes are handled
      // in the while loop before this switch statement.
      ABSL_RAW_LOG(FATAL, "Logic problem? szsrc = %zu", szsrc);
      break;
  }
  return static_cast<size_t>(cur_dest - dest);
}

std::string Base64EscapeToStringInternal(const unsigned char* src, size_t szsrc,
                                         bool do_padding,
                                         const char* base64_chars) {
  std::string escaped;
  const size_t calc_escaped_size =
      strings_internal::CalculateBase64EscapedLenInternal(szsrc, do_padding);
  StringResizeAndOverwrite(
      escaped, calc_escaped_size,
      [src, szsrc, base64_chars, do_padding](char* buf, size_t buf_size) {
        const size_t escaped_len = Base64EscapeInternal(
            src, szsrc, buf, buf_size, base64_chars, do_padding);
        assert(escaped_len == buf_size);
        return escaped_len;
      });
  return escaped;
}

// Reverses the mapping in Base64EscapeInternal; see that method's
// documentation for details of the mapping.
bool Base64UnescapeInternal(const char* absl_nullable src_param, size_t szsrc,
                            char* absl_nullable dest, size_t szdest,
                            const std::array<signed char, 256>& unbase64,
                            bool web_safe, size_t* absl_nonnull len) {
  static const char kPad64Equals = '=';
  static const char kPad64Dot = '.';

  size_t destidx = 0;
  int decode = 0;
  int state = 0;
  unsigned char ch = 0;
  unsigned int temp = 0;

  // If "char" is signed by default, using *src as an array index results in
  // accessing negative array elements. Treat the input as a pointer to
  // unsigned char to avoid this.
  const unsigned char* src = reinterpret_cast<const unsigned char*>(src_param);

  // The GET_INPUT macro gets the next input character, skipping
  // over any whitespace, and stopping when we reach the end of the
  // string or when we read any non-data character.  The arguments are
  // an arbitrary identifier (used as a label for goto) and the number
  // of data bytes that must remain in the input to avoid aborting the
  // loop.
#define GET_INPUT(label, remain)                                \
  label:                                                        \
  --szsrc;                                                      \
  ch = *src++;                                                  \
  decode = unbase64[ch];                                        \
  if (decode < 0) {                                             \
    if (absl::ascii_isspace(ch) && szsrc >= remain) goto label; \
    state = 4 - remain;                                         \
    break;                                                      \
  }

  // if dest is null, we're just checking to see if it's legal input
  // rather than producing output.  (I suspect this could just be done
  // with a regexp...).  We duplicate the loop so this test can be
  // outside it instead of in every iteration.

  if (dest) {
    // This loop consumes 4 input bytes and produces 3 output bytes
    // per iteration.  We can't know at the start that there is enough
    // data left in the string for a full iteration, so the loop may
    // break out in the middle; if so 'state' will be set to the
    // number of input bytes read.
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
    bool try_simd = (szsrc >= kMinSimdBase64DecodeSrc);
#endif

    while (szsrc >= 4) {
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
      if (try_simd && szsrc >= kMinSimdBase64DecodeSrc &&
          destidx + kMinSimdBase64DecodeDst <= szdest) {
        const size_t consumed =
            g_base64_decode_blocks.load(std::memory_order_relaxed)(
                src, szsrc, dest + destidx, szdest - destidx, web_safe);
        src += consumed;
        szsrc -= consumed;
        destidx += (consumed / 4) * 3;
        try_simd = false;
        if (szsrc < 4) break;
      }
#endif
      // We'll start by optimistically assuming that the next four
      // bytes of the string (src[0..3]) are four good data bytes
      // (that is, no nulls, whitespace, padding chars, or illegal
      // chars).  We need to test src[0..2] for nulls individually
      // before constructing temp to preserve the property that we
      // never read past a null in the string (no matter how long
      // szsrc claims the string is).

      if (!src[0] || !src[1] || !src[2] ||
          ((temp = ((unsigned(unbase64[src[0]]) << 18) |
                    (unsigned(unbase64[src[1]]) << 12) |
                    (unsigned(unbase64[src[2]]) << 6) |
                    (unsigned(unbase64[src[3]])))) &
           0x80000000)) {
        // Iff any of those four characters was bad (null, illegal,
        // whitespace, padding), then temp's high bit will be set
        // (because unbase64[] is -1 for all bad characters).
        //
        // We'll back up and resort to the slower decoder, which knows
        // how to handle those cases.

        GET_INPUT(first, 4);
        temp = static_cast<unsigned char>(decode);
        GET_INPUT(second, 3);
        temp = (temp << 6) | static_cast<unsigned char>(decode);
        GET_INPUT(third, 2);
        temp = (temp << 6) | static_cast<unsigned char>(decode);
        GET_INPUT(fourth, 1);
        temp = (temp << 6) | static_cast<unsigned char>(decode);
#if defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_SSSE3) || \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_AVX2) ||  \
    defined(ABSL_STRINGS_INTERNAL_BASE64_HAVE_NEON)
        // Re-enable SIMD after crossing a whitespace boundary (e.g. MIME
        // line breaks) so subsequent lines use the vector path.
        try_simd = true;
#endif
      } else {
        // We really did have four good data bytes, so advance four
        // characters in the string.

        szsrc -= 4;
        src += 4;
      }

      // temp has 24 bits of input, so write that out as three bytes.

      if (destidx + 3 > szdest) return false;
      dest[destidx + 2] = static_cast<char>(temp);
      temp >>= 8;
      dest[destidx + 1] = static_cast<char>(temp);
      temp >>= 8;
      dest[destidx] = static_cast<char>(temp);
      destidx += 3;
    }
  } else {
    while (szsrc >= 4) {
      if (!src[0] || !src[1] || !src[2] ||
          ((temp = ((unsigned(unbase64[src[0]]) << 18) |
                    (unsigned(unbase64[src[1]]) << 12) |
                    (unsigned(unbase64[src[2]]) << 6) |
                    (unsigned(unbase64[src[3]])))) &
           0x80000000)) {
        GET_INPUT(first_no_dest, 4);
        GET_INPUT(second_no_dest, 3);
        GET_INPUT(third_no_dest, 2);
        GET_INPUT(fourth_no_dest, 1);
      } else {
        szsrc -= 4;
        src += 4;
      }
      destidx += 3;
    }
  }

#undef GET_INPUT

  // if the loop terminated because we read a bad character, return
  // now.
  if (decode < 0 && ch != kPad64Equals && ch != kPad64Dot &&
      !absl::ascii_isspace(ch))
    return false;

  if (ch == kPad64Equals || ch == kPad64Dot) {
    // if we stopped by hitting an '=' or '.', un-read that character -- we'll
    // look at it again when we count to check for the proper number of
    // equals signs at the end.
    ++szsrc;
    --src;
  } else {
    // This loop consumes 1 input byte per iteration.  It's used to
    // clean up the 0-3 input bytes remaining when the first, faster
    // loop finishes.  'temp' contains the data from 'state' input
    // characters read by the first loop.
    while (szsrc > 0) {
      --szsrc;
      ch = *src++;
      decode = unbase64[ch];
      if (decode < 0) {
        if (absl::ascii_isspace(ch)) {
          continue;
        } else if (ch == kPad64Equals || ch == kPad64Dot) {
          // back up one character; we'll read it again when we check
          // for the correct number of pad characters at the end.
          ++szsrc;
          --src;
          break;
        } else {
          return false;
        }
      }

      // Each input character gives us six bits of output.
      temp = (temp << 6) | static_cast<unsigned char>(decode);
      ++state;
      if (state == 4) {
        // If we've accumulated 24 bits of output, write that out as
        // three bytes.
        if (dest) {
          if (destidx + 3 > szdest) return false;
          dest[destidx + 2] = static_cast<char>(temp);
          temp >>= 8;
          dest[destidx + 1] = static_cast<char>(temp);
          temp >>= 8;
          dest[destidx] = static_cast<char>(temp);
        }
        destidx += 3;
        state = 0;
        temp = 0;
      }
    }
  }

  // Process the leftover data contained in 'temp' at the end of the input.
  int expected_equals = 0;
  switch (state) {
    case 0:
      // Nothing left over; output is a multiple of 3 bytes.
      break;

    case 1:
      // Bad input; we have 6 bits left over.
      return false;

    case 2:
      // Produce one more output byte from the 12 input bits we have left.
      if (dest) {
        if (destidx + 1 > szdest) return false;
        temp >>= 4;
        dest[destidx] = static_cast<char>(temp);
      }
      ++destidx;
      expected_equals = 2;
      break;

    case 3:
      // Produce two more output bytes from the 18 input bits we have left.
      if (dest) {
        if (destidx + 2 > szdest) return false;
        temp >>= 2;
        dest[destidx + 1] = static_cast<char>(temp);
        temp >>= 8;
        dest[destidx] = static_cast<char>(temp);
      }
      destidx += 2;
      expected_equals = 1;
      break;

    default:
      // state should have no other values at this point.
      ABSL_RAW_LOG(FATAL, "This can't happen; base64 decoder state = %d",
                   state);
  }

  // The remainder of the string should be all whitespace, mixed with
  // exactly 0 equals signs, or exactly 'expected_equals' equals
  // signs.  (Always accepting 0 equals signs is an Abseil extension
  // not covered in the RFC, as is accepting dot as the pad character.)

  int equals = 0;
  while (szsrc > 0) {
    if (*src == kPad64Equals || *src == kPad64Dot)
      ++equals;
    else if (!absl::ascii_isspace(*src))
      return false;
    --szsrc;
    ++src;
  }

  const bool ok = (equals == 0 || equals == expected_equals);
  if (ok) *len = destidx;
  return ok;
}

// The arrays below map base64-escaped characters back to their original values.
// For the inverse case, see k(WebSafe)Base64Chars in the internal
// escaping.cc.
// These arrays were generated by the following inversion code:
// #include <sys/time.h>
// #include <stdlib.h>
// #include <string.h>
// main()
// {
//   static const char Base64[] =
//     "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
//   char* pos;
//   int idx, i, j;
//   printf("    ");
//   for (i = 0; i < 255; i += 8) {
//     for (j = i; j < i + 8; j++) {
//       pos = strchr(Base64, j);
//       if ((pos == nullptr) || (j == 0))
//         idx = -1;
//       else
//         idx = pos - Base64;
//       if (idx == -1)
//         printf(" %2d,     ", idx);
//       else
//         printf(" %2d/*%c*/,", idx, j);
//     }
//     printf("\n    ");
//   }
// }
//
// where the value of "Base64[]" was replaced by one of k(WebSafe)Base64Chars
// in the internal escaping.cc.
/* clang-format off */
constexpr std::array<signed char, 256> kUnBase64 = {
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      62/*+*/, -1,      -1,      -1,      63/*/ */,
    52/*0*/, 53/*1*/, 54/*2*/, 55/*3*/, 56/*4*/, 57/*5*/, 58/*6*/, 59/*7*/,
    60/*8*/, 61/*9*/, -1,      -1,      -1,      -1,      -1,      -1,
    -1,       0/*A*/,  1/*B*/,  2/*C*/,  3/*D*/,  4/*E*/,  5/*F*/,  6/*G*/,
    07/*H*/,  8/*I*/,  9/*J*/, 10/*K*/, 11/*L*/, 12/*M*/, 13/*N*/, 14/*O*/,
    15/*P*/, 16/*Q*/, 17/*R*/, 18/*S*/, 19/*T*/, 20/*U*/, 21/*V*/, 22/*W*/,
    23/*X*/, 24/*Y*/, 25/*Z*/, -1,      -1,      -1,      -1,      -1,
    -1,      26/*a*/, 27/*b*/, 28/*c*/, 29/*d*/, 30/*e*/, 31/*f*/, 32/*g*/,
    33/*h*/, 34/*i*/, 35/*j*/, 36/*k*/, 37/*l*/, 38/*m*/, 39/*n*/, 40/*o*/,
    41/*p*/, 42/*q*/, 43/*r*/, 44/*s*/, 45/*t*/, 46/*u*/, 47/*v*/, 48/*w*/,
    49/*x*/, 50/*y*/, 51/*z*/, -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1
};

constexpr std::array<signed char, 256> kUnWebSafeBase64 = {
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      62/*-*/, -1,      -1,
    52/*0*/, 53/*1*/, 54/*2*/, 55/*3*/, 56/*4*/, 57/*5*/, 58/*6*/, 59/*7*/,
    60/*8*/, 61/*9*/, -1,      -1,      -1,      -1,      -1,      -1,
    -1,       0/*A*/,  1/*B*/,  2/*C*/,  3/*D*/,  4/*E*/,  5/*F*/,  6/*G*/,
    07/*H*/,  8/*I*/,  9/*J*/, 10/*K*/, 11/*L*/, 12/*M*/, 13/*N*/, 14/*O*/,
    15/*P*/, 16/*Q*/, 17/*R*/, 18/*S*/, 19/*T*/, 20/*U*/, 21/*V*/, 22/*W*/,
    23/*X*/, 24/*Y*/, 25/*Z*/, -1,      -1,      -1,      -1,      63/*_*/,
    -1,      26/*a*/, 27/*b*/, 28/*c*/, 29/*d*/, 30/*e*/, 31/*f*/, 32/*g*/,
    33/*h*/, 34/*i*/, 35/*j*/, 36/*k*/, 37/*l*/, 38/*m*/, 39/*n*/, 40/*o*/,
    41/*p*/, 42/*q*/, 43/*r*/, 44/*s*/, 45/*t*/, 46/*u*/, 47/*v*/, 48/*w*/,
    49/*x*/, 50/*y*/, 51/*z*/, -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1,
    -1,      -1,      -1,      -1,      -1,      -1,      -1,      -1
};
/* clang-format on */

template <typename String>
bool Base64UnescapeInternal(const char* absl_nullable src, size_t slen,
                            String* absl_nonnull dest,
                            const std::array<signed char, 256>& unbase64,
                            bool web_safe) {
  ABSL_ASSERT(src != dest->data());

  // Determine the size of the output string.  Base64 encodes every 3 bytes into
  // 4 characters.  Any leftover chars are added directly for good measure.
  const size_t dest_len = 3 * (slen / 4) + (slen % 4);

  bool ok;
  StringResizeAndOverwrite(
      *dest, dest_len,
      [src, slen, &unbase64, web_safe, &ok](char* buf, size_t buf_size) {
        size_t len;
        ok = Base64UnescapeInternal(src, slen, buf, buf_size, unbase64,
                                    web_safe, &len);
        if (!ok) {
          len = 0;
        }
        assert(len <= buf_size);  // Could be shorter if there was padding.
        return len;
      });
  return ok;
}

/* clang-format off */
constexpr std::array<uint8_t, 256> kHexValueLenient = {
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  1,  2,  3,  4,  5,  6, 7, 8, 9, 0, 0, 0, 0, 0, 0,  // '0'..'9'
    0, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0,  // 'A'..'F'
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0,  // 'a'..'f'
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

constexpr std::array<int8_t, 256> kHexValueStrict = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, -1, -1, -1, -1, -1, -1,  // '0'..'9'
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,  // 'A'..'F'
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,  // 'a'..'f'
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
};
/* clang-format on */

// This is a templated function so that T can be either a char*
// or a string.  This works because we use the [] operator to access
// individual characters at a time.
template <typename T>
void HexStringToBytesInternal(const char* absl_nullable from, T to,
                              size_t num) {
  for (size_t i = 0; i < num; i++) {
    to[i] = static_cast<char>(kHexValueLenient[from[i * 2] & 0xFF] << 4) +
            static_cast<char>(kHexValueLenient[from[i * 2 + 1] & 0xFF]);
  }
}

void BytesToHexStringInternal(const unsigned char* absl_nullable src,
                              char* dest, size_t num) {
  for (auto src_ptr = src; src_ptr != (src + num); ++src_ptr, dest += 2) {
    const char* hex_p = &numbers_internal::kHexTable[*src_ptr * 2];
    std::copy(hex_p, hex_p + 2, dest);
  }
}

}  // namespace

// ----------------------------------------------------------------------
// CUnescape()
//
// See CUnescapeInternal() for implementation details.
// ----------------------------------------------------------------------

bool CUnescape(std::string_view source, std::string* absl_nonnull dest,
               std::string* absl_nullable error) {
  bool success;

  // `CUnescape()` allows for in-place unescaping, which means `source` may
  // alias `*dest`.  However, absl::StringResizeAndOverwrite() invalidates all
  // iterators, pointers, and references into the string, regardless whether
  // reallocation occurs. Therefore we need to avoid calling
  // absl::StringResizeAndOverwrite() when `source.data() ==
  // dest->data()`. Comparing the sizes is sufficient to cover this case.
  if (dest->size() >= source.size()) {
    size_t dest_size = 0;
    success = CUnescapeInternal(source, kUnescapeNulls, dest->data(),
                                &dest_size, error);
    ABSL_ASSERT(dest_size <= dest->size());
    dest->erase(dest_size);
  } else {
    StringResizeAndOverwrite(
        *dest, source.size(),
        [source, error, &success](char* buf, size_t buf_size) {
          size_t dest_size = 0;
          success =
              CUnescapeInternal(source, kUnescapeNulls, buf, &dest_size, error);
          ABSL_ASSERT(dest_size <= buf_size);
          return dest_size;
        });
  }
  return success;
}

std::string CEscape(std::string_view src) {
  std::string dest;
  CEscapeAndAppendInternal(src, &dest);
  return dest;
}

std::string CHexEscape(std::string_view src) {
  return CEscapeInternal(src, true, false);
}

std::string Utf8SafeCEscape(std::string_view src) {
  return CEscapeInternal(src, false, true);
}

std::string Utf8SafeCHexEscape(std::string_view src) {
  return CEscapeInternal(src, true, true);
}

bool Base64Unescape(std::string_view src, std::string* absl_nonnull dest) {
  return Base64UnescapeInternal(src.data(), src.size(), dest, kUnBase64,
                                /*web_safe=*/false);
}

bool WebSafeBase64Unescape(std::string_view src,
                           std::string* absl_nonnull dest) {
  return Base64UnescapeInternal(src.data(), src.size(), dest, kUnWebSafeBase64,
                                /*web_safe=*/true);
}

std::string Base64Escape(std::string_view src) {
  return Base64EscapeToStringInternal(
      reinterpret_cast<const unsigned char*>(src.data()), src.size(), true,
      kBase64Chars);
}

std::string WebSafeBase64Escape(std::string_view src) {
  return Base64EscapeToStringInternal(
      reinterpret_cast<const unsigned char*>(src.data()), src.size(), false,
      kWebSafeBase64Chars);
}

bool HexStringToBytes(std::string_view hex, std::string* absl_nonnull bytes) {
  std::string output;

  size_t num_bytes = hex.size() / 2;
  if (hex.size() != num_bytes * 2) {
    return false;
  }

  StringResizeAndOverwrite(
      output, num_bytes, [hex](char* buf, size_t buf_size) {
        auto hex_p = hex.cbegin();
        for (size_t i = 0; i < buf_size; ++i) {
          int h1 = absl::kHexValueStrict[static_cast<size_t>(
              static_cast<uint8_t>(*hex_p++))];
          int h2 = absl::kHexValueStrict[static_cast<size_t>(
              static_cast<uint8_t>(*hex_p++))];
          if (h1 == -1 || h2 == -1) {
            return size_t{0};
          }
          buf[i] = static_cast<char>((h1 << 4) + h2);
        }
        return buf_size;
      });

  if (output.size() != num_bytes) {
    return false;
  }
  *bytes = std::move(output);
  return true;
}

std::string HexStringToBytes(std::string_view from) {
  std::string result;
  const auto num = from.size() / 2;
  StringResizeAndOverwrite(result, num, [from](char* buf, size_t buf_size) {
    absl::HexStringToBytesInternal<char*>(from.data(), buf, buf_size);
    return buf_size;
  });
  return result;
}

std::string BytesToHexString(std::string_view from) {
  std::string result;
  ABSL_INTERNAL_CHECK(from.size() <= std::numeric_limits<size_t>::max() / 2,
                      "BytesToHexString() overflow");
  StringResizeAndOverwrite(
      result, 2 * from.size(), [from](char* buf, size_t buf_size) {
        absl::BytesToHexStringInternal(
            reinterpret_cast<const unsigned char*>(from.data()), buf,
            from.size());
        return buf_size;
      });
  return result;
}

static std::string UrlEscapeInternal(std::string_view input,
                                     const bool escape_space_to_plus) {
  // Unreserved characters from RFC 3986.
  // See https://www.rfc-editor.org/info/rfc3986/#section-2.3.
  static constexpr absl::CharSet kRfc3986Unreserved =
      absl::CharSet::AsciiAlphanumerics() | absl::CharSet("-._~");

  std::string output;
  std::string_view::iterator in = input.begin();

  // Fast path for when we don't need to do any escaping.
  while (in < input.end() && kRfc3986Unreserved.contains(*in)) {
    ++in;
  }

  std::size_t initial_portion =
      static_cast<std::size_t>(std::distance(input.begin(), in));

  if (initial_portion == input.size()) {
    return std::string(input);
  }

  // We need a buffer with enough space to store at most the initial portion
  // plus 3 bytes for each remaining character since escapes use 3 characters.
  ABSL_INTERNAL_CHECK(
      (input.size() - initial_portion) <=
          (std::numeric_limits<size_t>::max() - initial_portion) / 3,
      "UrlEscape() overflow");
  StringResizeAndOverwrite(
      output, initial_portion + 3 * (input.size() - initial_portion),
      [&](char* buf, size_t) {
        char* out = buf;

        // Copy the initial portion that did not need escaping.
        out = std::copy(input.begin(), in, out);

        // Handle the rest of the string.
        while (in < input.end()) {
          char c = *in++;
          if (kRfc3986Unreserved.contains(c)) {
            *out++ = c;
          } else if (escape_space_to_plus && c == ' ') {
            *out++ = '+';
          } else {
            *out++ = '%';
            *out++ = static_cast<char>(
                int_to_hex_digit((static_cast<unsigned char>(c) >> 4) & 0xf));
            *out++ = static_cast<char>(
                int_to_hex_digit(static_cast<unsigned char>(c) & 0xf));
          }
        }
        return static_cast<size_t>(std::distance(buf, out));
      });

  return output;
}

static std::optional<std::string> UrlUnescapeInternal(
    std::string_view input, const bool unescape_plus_to_space) {
  std::string output;

  // Fast path for when we don't need to do any unescaping.
  // This case includes empty input, which allows us to return 0 from the
  // lambda below to signal the error case.
  size_t in =
      unescape_plus_to_space ? input.find_first_of("%+") : input.find('%');
  if (in == input.npos) {
    return std::string(input);
  }

  StringResizeAndOverwrite(output, input.size(), [&](char* buf, size_t) {
    char* out = buf;

    // Copy the initial portion that did not need unescaping.
    out = std::copy_n(input.data(), in, out);

    // Handle the rest of the string.
    while (in < input.size()) {
      char c = input[in++];
      if (unescape_plus_to_space && c == '+') {
        *out++ = ' ';
      } else if (c == '%') {
        if (in + 1 >= input.size() ||
            !absl::ascii_isxdigit(static_cast<unsigned char>(input[in])) ||
            !absl::ascii_isxdigit(static_cast<unsigned char>(input[in + 1]))) {
          return size_t{0};  // Error.
        }
        int x = static_cast<int>(hex_digit_to_int(input[in++])) << 4;
        x += static_cast<int>(hex_digit_to_int(input[in++]));
        *out++ = static_cast<char>(x);
      } else {
        *out++ = c;
      }
    }
    return static_cast<size_t>(std::distance(buf, out));
  });

  if (output.empty()) {
    // Empty output is only valid if the input was empty, and that case is
    // handled above.
    return std::nullopt;
  }

  return output;
}

std::string UrlEscape(std::string_view input) {
  constexpr bool kEscapeSpaceToPlus = false;
  return UrlEscapeInternal(input, kEscapeSpaceToPlus);
}

std::optional<std::string> UrlUnescape(std::string_view input) {
  constexpr bool kUnescapePlusToSpace = false;
  return UrlUnescapeInternal(input, kUnescapePlusToSpace);
}

std::string UrlEscapePlus(std::string_view input) {
  constexpr bool kEscapeSpaceToPlus = true;
  return UrlEscapeInternal(input, kEscapeSpaceToPlus);
}

std::optional<std::string> UrlUnescapePlus(std::string_view input) {
  constexpr bool kUnescapePlusToSpace = true;
  return UrlUnescapeInternal(input, kUnescapePlusToSpace);
}

ABSL_NAMESPACE_END
}  // namespace absl
