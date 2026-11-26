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

#include "absl/strings/str_cat.h"

#include <assert.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/hardening.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/macros.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/throw_delegate.h"
#include "absl/strings/internal/append_and_overwrite.h"
#include "absl/strings/numbers.h"
#include "absl/strings/resize_and_overwrite.h"

namespace absl {
ABSL_NAMESPACE_BEGIN

// ----------------------------------------------------------------------
// StrCat()
//    This merges the given strings or integers, with no delimiter. This
//    is designed to be the fastest possible way to construct a string out
//    of a mix of raw C strings, string_views, strings, and integer values.
// ----------------------------------------------------------------------

namespace {
// Append copies `piece` to `out`, decrements `remaining`, and returns the
// address of the byte after the area just overwritten.
inline char* absl_nonnull Append(char* absl_nonnull out, size_t& remaining,
                                 std::string_view piece) {
  const size_t size = piece.size();
  absl::base_internal::HardeningAssertLE(size, remaining);
  remaining -= size;
  if (size != 0) {
    // SAFETY: `size <= remaining` is verified by `HardeningAssertLE` above,
    // and `piece` is a valid `std::string_view` of length `size`.
    ABSL_UNSAFE_BUFFERS(std::memcpy(out, piece.data(), size));
    return std::next(out, static_cast<ptrdiff_t>(size));
  }
  return out;
}

// Safely adds size_t values, throwing std::length_error if overflow occurs.
inline size_t SafeAdd(size_t a, size_t b) {
  const uint64_t sum = static_cast<uint64_t>(a) + b;
  if (ABSL_PREDICT_FALSE(sum > (std::numeric_limits<size_t>::max)())) {
    ThrowStdLengthError("absl string append length overflow");
  }
  return static_cast<size_t>(sum);
}

inline size_t SafeAdd(std::initializer_list<size_t> sizes) {
  uint64_t sum = 0;
  for (size_t size : sizes) {
    sum += size;
  }
  if (ABSL_PREDICT_FALSE(sum > (std::numeric_limits<size_t>::max)())) {
    ThrowStdLengthError("absl string append length overflow");
  }
  return static_cast<size_t>(sum);
}

template <typename Integer>
std::string IntegerToString(Integer i) {
  // Any integer (signed/unsigned) up to 64 bits can be formatted into a buffer
  // with 22 bytes (including NULL at the end).
  constexpr size_t kMaxDigits10 = 22;
  std::string result;
  StringResizeAndOverwrite(
      result, kMaxDigits10, [i](char* start, size_t buf_size) {
        // Note: This can be optimized to not write last zero.
        char* end = numbers_internal::FastIntToBuffer(i, start);
        auto size = static_cast<size_t>(end - start);
        ABSL_ASSERT(size < buf_size);
        return size;
      });
  return result;
}

template <typename Float>
std::string FloatToString(Float f) {
  std::string result;
  StringResizeAndOverwrite(result, numbers_internal::kSixDigitsToBufferSize,
                           [f](char* start, size_t buf_size) {
                             size_t size = numbers_internal::SixDigitsToBuffer(
                                 static_cast<double>(f), start);
                             ABSL_ASSERT(size < buf_size);
                             return size;
                           });
  return result;
}

}  // namespace

strings_internal::AlphaNumBuffer<numbers_internal::kFastToBufferSize>
HighPrecision(float f) {
  strings_internal::AlphaNumBuffer<numbers_internal::kFastToBufferSize> result;
  numbers_internal::RoundTripFloatToBuffer(f, result.data.data());
  result.size =
      std::string_view(result.data.data(), result.data.size()).find('\0');
  return result;
}

strings_internal::AlphaNumBuffer<numbers_internal::kFastToBufferSize>
HighPrecision(double d) {
  strings_internal::AlphaNumBuffer<numbers_internal::kFastToBufferSize> result;
  numbers_internal::RoundTripDoubleToBuffer(d, result.data.data());
  result.size =
      std::string_view(result.data.data(), result.data.size()).find('\0');
  return result;
}

std::string StrCat(const AlphaNum& a, const AlphaNum& b) {
  std::string result;
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  // Use uint64_t to prevent size_t overflow. We assume it is not possible for
  // in memory strings to overflow a uint64_t.
  constexpr uint64_t kMaxSize = uint64_t{std::numeric_limits<size_t>::max()};
  const uint64_t result_size =
      static_cast<uint64_t>(a_piece.size()) +
      static_cast<uint64_t>(b_piece.size());
  ABSL_INTERNAL_CHECK(result_size <= kMaxSize, "size_t overflow");
  absl::StringResizeAndOverwrite(
      result, static_cast<size_t>(result_size),
      [a_piece, b_piece](char* const begin, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(begin, remaining, a_piece);
        Append(out, remaining, b_piece);
        assert(remaining == 0);
        return buf_size;
      });
  return result;
}

std::string StrCat(const AlphaNum& a, const AlphaNum& b, const AlphaNum& c) {
  std::string result;
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  const std::string_view c_piece = c.Piece();
  // Use uint64_t to prevent size_t overflow. We assume it is not possible for
  // in memory strings to overflow a uint64_t.
  constexpr uint64_t kMaxSize = uint64_t{std::numeric_limits<size_t>::max()};
  const uint64_t result_size = static_cast<uint64_t>(a_piece.size()) +
                               static_cast<uint64_t>(b_piece.size()) +
                               static_cast<uint64_t>(c_piece.size());
  ABSL_INTERNAL_CHECK(result_size <= kMaxSize, "size_t overflow");
  absl::StringResizeAndOverwrite(
      result, static_cast<size_t>(result_size),
      [a_piece, b_piece, c_piece](char* const begin, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(begin, remaining, a_piece);
        out = Append(out, remaining, b_piece);
        Append(out, remaining, c_piece);
        assert(remaining == 0);
        return buf_size;
      });
  return result;
}

std::string StrCat(const AlphaNum& a, const AlphaNum& b, const AlphaNum& c,
                   const AlphaNum& d) {
  std::string result;
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  const std::string_view c_piece = c.Piece();
  const std::string_view d_piece = d.Piece();
  // Use uint64_t to prevent size_t overflow. We assume it is not possible for
  // in memory strings to overflow a uint64_t.
  constexpr uint64_t kMaxSize = uint64_t{std::numeric_limits<size_t>::max()};
  const uint64_t result_size = static_cast<uint64_t>(a_piece.size()) +
                               static_cast<uint64_t>(b_piece.size()) +
                               static_cast<uint64_t>(c_piece.size()) +
                               static_cast<uint64_t>(d_piece.size());
  ABSL_INTERNAL_CHECK(result_size <= kMaxSize, "size_t overflow");
  absl::StringResizeAndOverwrite(
      result, static_cast<size_t>(result_size),
      [a_piece, b_piece, c_piece, d_piece](char* const begin, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(begin, remaining, a_piece);
        out = Append(out, remaining, b_piece);
        out = Append(out, remaining, c_piece);
        Append(out, remaining, d_piece);
        assert(remaining == 0);
        return buf_size;
      });
  return result;
}

namespace strings_internal {

// Do not call directly - these are not part of the public API.
std::string CatPieces(std::initializer_list<std::string_view> pieces) {
  std::string result;
  // Use uint64_t to prevent size_t overflow. We assume it is not possible for
  // in memory strings to overflow a uint64_t.
  constexpr uint64_t kMaxSize = uint64_t{std::numeric_limits<size_t>::max()};
  uint64_t total_size = 0;
  for (std::string_view piece : pieces) {
    total_size += piece.size();
  }
  ABSL_INTERNAL_CHECK(total_size <= kMaxSize, "size_t overflow");
  absl::StringResizeAndOverwrite(result, static_cast<size_t>(total_size),
                                 [&pieces](char* out, size_t buf_size) {
                                   size_t remaining = buf_size;
                                   for (std::string_view piece : pieces) {
                                     out = Append(out, remaining, piece);
                                   }
                                   assert(remaining == 0);
                                   return buf_size;
                                 });
  return result;
}

// It's possible to call StrAppend with an std::string_view that is itself a
// fragment of the string we're appending to.  However the results of this are
// random. Therefore, check for this in debug mode.  Use unsigned math so we
// only have to do one comparison. Note, there's an exception case: appending an
// empty string is always allowed.
#define ASSERT_NO_OVERLAP(dest, src) \
  assert((src).empty() ||            \
         (uintptr_t((src).data() - (dest).data()) > uintptr_t((dest).size())))

void AppendPieces(std::string* absl_nonnull dest,
                  std::initializer_list<std::string_view> pieces) {
  size_t to_append = 0;
  for (std::string_view piece : pieces) {
    ASSERT_NO_OVERLAP(*dest, piece);
    to_append = SafeAdd(to_append, piece.size());
  }
  StringAppendAndOverwrite(*dest, to_append,
                           [&pieces](char* out, size_t buf_size) {
                             size_t remaining = buf_size;
                             for (std::string_view piece : pieces) {
                               out = Append(out, remaining, piece);
                             }
                             assert(remaining == 0);
                             return buf_size;
                           });
}

std::string SingleArgStrCat(int x) { return IntegerToString(x); }
std::string SingleArgStrCat(unsigned int x) { return IntegerToString(x); }
// NOLINTNEXTLINE
std::string SingleArgStrCat(long x) { return IntegerToString(x); }
// NOLINTNEXTLINE
std::string SingleArgStrCat(unsigned long x) { return IntegerToString(x); }
// NOLINTNEXTLINE
std::string SingleArgStrCat(long long x) { return IntegerToString(x); }
// NOLINTNEXTLINE
std::string SingleArgStrCat(unsigned long long x) { return IntegerToString(x); }
std::string SingleArgStrCat(float x) { return FloatToString(x); }
std::string SingleArgStrCat(double x) { return FloatToString(x); }

}  // namespace strings_internal

void StrAppend(std::string* absl_nonnull dest, const AlphaNum& a) {
  const std::string_view a_piece = a.Piece();
  ASSERT_NO_OVERLAP(*dest, a_piece);
  strings_internal::StringAppendAndOverwrite(
      *dest, a_piece.size(), [a_piece](char* const buf, size_t buf_size) {
        size_t remaining = buf_size;
        Append(buf, remaining, a_piece);
        assert(remaining == 0);
        return buf_size;
      });
}

void StrAppend(std::string* absl_nonnull dest, const AlphaNum& a,
               const AlphaNum& b) {
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  ASSERT_NO_OVERLAP(*dest, a_piece);
  ASSERT_NO_OVERLAP(*dest, b_piece);
  strings_internal::StringAppendAndOverwrite(
      *dest, SafeAdd(a_piece.size(), b_piece.size()),
      [a_piece, b_piece](char* const buf, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(buf, remaining, a_piece);
        Append(out, remaining, b_piece);
        assert(remaining == 0);
        return buf_size;
      });
}

void StrAppend(std::string* absl_nonnull dest, const AlphaNum& a,
               const AlphaNum& b, const AlphaNum& c) {
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  const std::string_view c_piece = c.Piece();
  ASSERT_NO_OVERLAP(*dest, a_piece);
  ASSERT_NO_OVERLAP(*dest, b_piece);
  ASSERT_NO_OVERLAP(*dest, c_piece);
  strings_internal::StringAppendAndOverwrite(
      *dest, SafeAdd({a_piece.size(), b_piece.size(), c_piece.size()}),
      [a_piece, b_piece, c_piece](char* const buf, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(buf, remaining, a_piece);
        out = Append(out, remaining, b_piece);
        Append(out, remaining, c_piece);
        assert(remaining == 0);
        return buf_size;
      });
}

void StrAppend(std::string* absl_nonnull dest, const AlphaNum& a,
               const AlphaNum& b, const AlphaNum& c, const AlphaNum& d) {
  const std::string_view a_piece = a.Piece();
  const std::string_view b_piece = b.Piece();
  const std::string_view c_piece = c.Piece();
  const std::string_view d_piece = d.Piece();
  ASSERT_NO_OVERLAP(*dest, a_piece);
  ASSERT_NO_OVERLAP(*dest, b_piece);
  ASSERT_NO_OVERLAP(*dest, c_piece);
  ASSERT_NO_OVERLAP(*dest, d_piece);
  strings_internal::StringAppendAndOverwrite(
      *dest,
      SafeAdd({a_piece.size(), b_piece.size(), c_piece.size(), d_piece.size()}),
      [a_piece, b_piece, c_piece, d_piece](char* const buf, size_t buf_size) {
        size_t remaining = buf_size;
        char* out = Append(buf, remaining, a_piece);
        out = Append(out, remaining, b_piece);
        out = Append(out, remaining, c_piece);
        Append(out, remaining, d_piece);
        assert(remaining == 0);
        return buf_size;
      });
}

strings_internal::AlphaNumBuffer<numbers_internal::kSixDigitsToBufferSize>
SixDigits(double d) {
  strings_internal::AlphaNumBuffer<numbers_internal::kSixDigitsToBufferSize>
      result;
  result.size = numbers_internal::SixDigitsToBuffer(d, &result.data[0]);
  return result;
}

ABSL_NAMESPACE_END
}  // namespace absl
