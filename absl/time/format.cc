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

#include <string.h>

#include <array>
#include <cctype>
#include <chrono>  // NOLINT(build/c++11)
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/optimization.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/time/internal/cctz/include/cctz/time_zone.h"
#include "absl/time/time.h"

namespace cctz = absl::time_internal::cctz;

namespace absl {
ABSL_NAMESPACE_BEGIN

ABSL_DLL extern const char RFC3339_full[] = "%Y-%m-%d%ET%H:%M:%E*S%Ez";
ABSL_DLL extern const char RFC3339_sec[] = "%Y-%m-%d%ET%H:%M:%S%Ez";

ABSL_DLL extern const char RFC1123_full[] = "%a, %d %b %E4Y %H:%M:%S %z";
ABSL_DLL extern const char RFC1123_no_wday[] = "%d %b %E4Y %H:%M:%S %z";

namespace {

constexpr std::string_view kInfiniteFutureStr = "infinite-future";
constexpr std::string_view kInfinitePastStr = "infinite-past";

struct cctz_parts {
  cctz::time_point<cctz::seconds> sec;
  cctz::detail::femtoseconds fem;
};

inline cctz::time_point<cctz::seconds> unix_epoch() {
  return std::chrono::time_point_cast<cctz::seconds>(
      std::chrono::system_clock::from_time_t(0));
}

// Splits a Time into seconds and femtoseconds, which can be used with CCTZ.
// Requires that 't' is finite. See duration.cc for details about rep_hi and
// rep_lo.
cctz_parts Split(absl::Time t) {
  const auto d = time_internal::ToUnixDuration(t);
  const int64_t rep_hi = time_internal::GetRepHi(d);
  const int64_t rep_lo = time_internal::GetRepLo(d);
  const auto sec = unix_epoch() + cctz::seconds(rep_hi);
  const auto fem = cctz::detail::femtoseconds(rep_lo * (1000 * 1000 / 4));
  return {sec, fem};
}

// Joins the given seconds and femtoseconds into a Time. See duration.cc for
// details about rep_hi and rep_lo.
absl::Time Join(const cctz_parts& parts) {
  const int64_t rep_hi = (parts.sec - unix_epoch()).count();
  const uint32_t rep_lo =
      static_cast<uint32_t>(parts.fem.count() / (1000 * 1000 / 4));
  const auto d = time_internal::MakeDuration(rep_hi, rep_lo);
  return time_internal::FromUnixDuration(d);
}

constexpr size_t kFastFormatBufSize = 256;
constexpr size_t kMaxFastFormatSize = 128;
// Max net growth (bytes written minus format bytes read) of any supported
// specifier, including temporary subsecond digits (%E*S writes 14 for 4) and
// %Z abbreviations (up to 12 for 2).
constexpr size_t kMaxSpecGrowth = 10;
constexpr size_t kMaxFastAbbrLen = 12;
// Unix seconds for [1000, 9999] UTC padded by +/-26h for pre-lookup reject.
constexpr int64_t kMinFastUnixSec = -30610224000LL - 26 * 3600;
constexpr int64_t kMaxFastUnixSec = 253402300799LL + 26 * 3600;

alignas(64) constexpr std::array<bool, 128> kSimpleSpec = []() {
  std::array<bool, 128> t{};
  for (char c : std::string_view("%YmdFHMSTzZ")) {
    t[static_cast<unsigned char>(c)] = true;
  }
  return t;
}();

// First pass: validates `format` before tz.lookup() so fallback formats avoid a
// duplicate timezone lookup. Supported: %%, %Y, %E4Y, %m, %d, %F, %H, %M, %S,
// %T, %ET, %E*S, %E<0-9>S, %Ez, %z, %:z, %Z.
bool CanFastFormat(std::string_view format) {
  if (format.size() > kMaxFastFormatSize) return false;
  size_t max_out = format.size();
  const char* cur = format.data();
  const char* const end = cur + format.size();
  while (cur < end) {
    if (*cur++ != '%') continue;
    if (cur == end) return false;
    max_out += kMaxSpecGrowth;
    const unsigned char c = static_cast<unsigned char>(*cur++);
    if (c < 128 && kSimpleSpec[c]) continue;
    if (cur == end) return false;
    if (c == 'E') {
      const char next = *cur++;
      if (next == 'T' || next == 'z') continue;
      if (cur == end) return false;
      const char spec = *cur++;
      if (next == '4' && spec == 'Y') continue;
      if (spec == 'S' && (next == '*' || (next >= '0' && next <= '9'))) {
        continue;
      }
      return false;
    }
    if (c == ':' && *cur++ == 'z') continue;
    return false;
  }
  return max_out <= kFastFormatBufSize;
}

// Writes `N` zero-padded decimal digits of `value` in [0, 10^N).
template <int N>
char* PutDigits(char* out, int value) {
  uint32_t v = static_cast<uint32_t>(value);
  for (int i = N - 1; i > 0; --i) {
    out[i] = static_cast<char>('0' + v % 10);
    v /= 10;
  }
  out[0] = static_cast<char>('0' + v);
  return out + N;
}

// Formats a UTC offset as +HHMM/-HHMM or +HH:MM/-HH:MM (never 'Z'). Matches
// CCTZ: sub-minute negative offsets render with '+'. Requires |offset| < 26h.
char* PutOffset(char* out, int offset, bool colon) {
  const int mins = (offset < 0 ? -offset : offset) / 60;
  *out++ = (offset < 0 && mins != 0) ? '-' : '+';
  out = PutDigits<2>(out, mins / 60);
  if (colon) *out++ = ':';
  return PutDigits<2>(out, mins % 60);
}

// Appends '.' and fractional seconds for %E*S (width < 0, rep_lo != 0) or
// %E<1-9>S (width in 1..9). `rep_lo` is quarter-nanoseconds in [0, 4e9).
// Writes up to 12 bytes. Out of line to stop LICM hoisting above the loop.
ABSL_ATTRIBUTE_NOINLINE char* PutSubseconds(char* out, uint32_t rep_lo,
                                            int width) {
  *out++ = '.';
  const int ns = static_cast<int>(rep_lo / 4);
  PutDigits<3>(out, ns / 1000000);
  const int rem = ns % 1000000;
  const int qns = static_cast<int>(rep_lo % 4);
  int written = 3;
  if (width < 0 ? (rem != 0 || qns != 0) : width > 3) {
    PutDigits<3>(out + 3, rem / 1000);
    PutDigits<3>(out + 6, rem % 1000);
    written = 9;
  }
  if (width > 0) return out + width;
  out += written;
  if (qns != 0) out = PutDigits<2>(out, qns * 25);
  while (out[-1] == '0') --out;
  return out;
}

// Second pass for formats accepted by CanFastFormat. Kept out of line so
// FormatTime avoids the 256-byte stack buffer on infinite and fallback calls.
ABSL_ATTRIBUTE_NOINLINE std::string FastFormat(
    std::string_view format, cctz::time_point<cctz::seconds> sec,
    uint32_t rep_lo, cctz::time_zone tz) {
  auto format_slow = [&]() {
    const auto fem = cctz::detail::femtoseconds(static_cast<int64_t>(rep_lo) *
                                                (1000 * 1000 / 4));
    return cctz::detail::format(std::string(format), sec, fem, tz);
  };
  const cctz::time_zone::absolute_lookup al = tz.lookup(sec);
  // %Y, %E4Y, and %F agree on 4 digits only in [1000, 9999].
  if (ABSL_PREDICT_FALSE(al.cs.year() < 1000 || al.cs.year() > 9999 ||
                         al.offset <= -26 * 3600 || al.offset >= 26 * 3600)) {
    return format_slow();
  }
  const int year = static_cast<int>(al.cs.year());
  char buf[kFastFormatBufSize];
  char* out = buf;
  const char* cur = format.data();
  const char* const end = cur + format.size();
  while (cur < end) {
    const char ch = *cur++;
    if (ch != '%') {
      *out++ = ch;
      continue;
    }
    char c = *cur++;
    bool colon = false;
    if (c == ':' || (c == 'E' && *cur == 'z')) {
      ++cur;
      c = 'z';
      colon = true;
    }
    switch (c) {
      case '%':
        *out++ = '%';
        break;
      case 'Y':
        out = PutDigits<4>(out, year);
        break;
      case 'm':
        out = PutDigits<2>(out, al.cs.month());
        break;
      case 'd':
        out = PutDigits<2>(out, al.cs.day());
        break;
      case 'F':
        out = PutDigits<4>(out, year);
        *out++ = '-';
        out = PutDigits<2>(out, al.cs.month());
        *out++ = '-';
        out = PutDigits<2>(out, al.cs.day());
        break;
      case 'H':
        out = PutDigits<2>(out, al.cs.hour());
        break;
      case 'M':
        out = PutDigits<2>(out, al.cs.minute());
        break;
      case 'S':
        out = PutDigits<2>(out, al.cs.second());
        break;
      case 'T':
        out = PutDigits<2>(out, al.cs.hour());
        *out++ = ':';
        out = PutDigits<2>(out, al.cs.minute());
        *out++ = ':';
        out = PutDigits<2>(out, al.cs.second());
        break;
      case 'z':
        out = PutOffset(out, al.offset, colon);
        break;
      case 'Z': {
        const size_t len =
            al.abbr == nullptr ? kMaxFastAbbrLen + 1 : strlen(al.abbr);
        if (ABSL_PREDICT_FALSE(len > kMaxFastAbbrLen)) return format_slow();
        memcpy(out, al.abbr, len);
        out += len;
        break;
      }
      case 'E': {
        const char next = *cur++;
        if (next == 'T') {
          *out++ = 'T';
        } else if (*cur++ == 'Y') {  // "%E4Y"
          out = PutDigits<4>(out, year);
        } else {  // "%E*S" or "%E<0-9>S"
          out = PutDigits<2>(out, al.cs.second());
          if (next != '0' && (next != '*' || rep_lo != 0)) {
            out = PutSubseconds(out, rep_lo, next == '*' ? -1 : next - '0');
          }
        }
        break;
      }
      default:
        // CanFastFormat validates every specifier reaching FastFormat.
        ABSL_UNREACHABLE();
    }
  }
  return std::string(buf, static_cast<size_t>(out - buf));
}

}  // namespace

std::string FormatTime(std::string_view format, absl::Time t,
                       absl::TimeZone tz) {
  if (t == absl::InfiniteFuture()) return std::string(kInfiniteFutureStr);
  if (t == absl::InfinitePast()) return std::string(kInfinitePastStr);
  if (format.empty()) return std::string();
  const auto d = time_internal::ToUnixDuration(t);
  const int64_t rep_hi = time_internal::GetRepHi(d);
  const auto parts = Split(t);
  if (rep_hi >= kMinFastUnixSec && rep_hi <= kMaxFastUnixSec &&
      CanFastFormat(format)) {
    return FastFormat(format, parts.sec, time_internal::GetRepLo(d),
                      cctz::time_zone(tz));
  }
  return cctz::detail::format(std::string(format), parts.sec, parts.fem,
                              cctz::time_zone(tz));
}

std::string FormatTime(absl::Time t, absl::TimeZone tz) {
  return FormatTime(RFC3339_full, t, tz);
}

std::string FormatTime(absl::Time t) {
  return absl::FormatTime(RFC3339_full, t, absl::LocalTimeZone());
}

bool ParseTime(std::string_view format, std::string_view input,
               absl::Time* time, std::string* err) {
  return absl::ParseTime(format, input, absl::UTCTimeZone(), time, err);
}

// If the input string does not contain an explicit UTC offset, interpret
// the fields with respect to the given TimeZone.
bool ParseTime(std::string_view format, std::string_view input,
               absl::TimeZone tz, absl::Time* time, std::string* err) {
  static constexpr struct Literal {
    std::string_view name;
    absl::Time value;
  } kLiterals[] = {
      {kInfiniteFutureStr, InfiniteFuture()},
      {kInfinitePastStr, InfinitePast()},
  };
  input = StripLeadingAsciiWhitespace(input);
  for (const auto& lit : kLiterals) {
    if (absl::StartsWith(input, lit.name)) {
      std::string_view tail = input.substr(lit.name.size());
      // The trailing portion must be empty or whitespace.
      if (StripLeadingAsciiWhitespace(tail).empty()) {
        *time = lit.value;
        return true;
      }
    }
  }

  std::string error;
  cctz_parts parts;
  const bool b =
      cctz::detail::parse(std::string(format), std::string(input),
                          cctz::time_zone(tz), &parts.sec, &parts.fem, &error);
  if (b) {
    *time = Join(parts);
  } else if (err != nullptr) {
    *err = std::move(error);
  }
  return b;
}

// Functions required to support absl::Time flags.
bool AbslParseFlag(std::string_view text, absl::Time* t, std::string* error) {
  return absl::ParseTime(RFC3339_full, text, absl::UTCTimeZone(), t, error);
}

std::string AbslUnparseFlag(absl::Time t) {
  return absl::FormatTime(RFC3339_full, t, absl::UTCTimeZone());
}

ABSL_NAMESPACE_END
}  // namespace absl
