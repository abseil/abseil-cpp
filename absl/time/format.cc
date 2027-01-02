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

#include <cctype>
#include <chrono>  // NOLINT(build/c++11)
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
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

bool ParseTwoDigits(std::string_view input, size_t pos, int* out) {
  const unsigned int hi =
      static_cast<unsigned int>(static_cast<unsigned char>(input[pos])) - '0';
  const unsigned int lo =
      static_cast<unsigned int>(static_cast<unsigned char>(input[pos + 1])) -
      '0';
  if (hi > 9 || lo > 9) return false;
  *out = static_cast<int>(hi * 10 + lo);
  return true;
}

// Returns days since 1970-01-01 for a validated proleptic Gregorian date in
// [0000-01-01, 9999-12-31] (Howard Hinnant's algorithm, matching cctz).
inline int64_t DaysFromCivil(int year, int month, int day) {
  year -= month <= 2 ? 1 : 0;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const int yoe = year - era * 400;
  const int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + doe - 719468;
}

inline int DaysInMonth(int year, int month) {
  static constexpr int kDays[] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
  if (month == 2 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))) {
    return 29;
  }
  return kDays[month - 1];
}

// Fast path for `RFC3339_sec` ("%Y-%m-%d%ET%H:%M:%S%Ez") on canonical
// 4-digit-year (0000-9999), 2-digit-field inputs with 'Z'/'z' or '+/-HH:MM'.
// Leaves `*time` untouched and returns false for any other input (such as leap
// second :60, compact offsets, or invalid syntax) so `cctz::detail::parse()`
// handles it.
ABSL_ATTRIBUTE_NOINLINE bool TryParseRfc3339Sec(std::string_view input,
                                                absl::Time* time) {
  if (input.size() < 20) return false;
  if (ascii_isspace(static_cast<unsigned char>(input.front()))) {
    input = StripLeadingAsciiWhitespace(input);
    if (input.size() < 20) return false;
  }
  if (ascii_isspace(static_cast<unsigned char>(input.back()))) {
    input = StripTrailingAsciiWhitespace(input);
  }
  if (input.size() != 20 && input.size() != 25) return false;
  if (input[4] != '-' || input[7] != '-' ||
      (input[10] != 'T' && input[10] != 't') || input[13] != ':' ||
      input[16] != ':') {
    return false;
  }

  int century, year_in_century, month, day, hour, minute, second;
  if (!ParseTwoDigits(input, 0, &century) ||
      !ParseTwoDigits(input, 2, &year_in_century) ||
      !ParseTwoDigits(input, 5, &month) || !ParseTwoDigits(input, 8, &day) ||
      !ParseTwoDigits(input, 11, &hour) ||
      !ParseTwoDigits(input, 14, &minute) ||
      !ParseTwoDigits(input, 17, &second)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
      minute > 59 || second > 59) {
    return false;
  }

  int offset_seconds = 0;
  if (input.size() == 20) {
    if (input[19] != 'Z' && input[19] != 'z') return false;
  } else {
    int off_hour, off_minute;
    if ((input[19] != '+' && input[19] != '-') || input[22] != ':' ||
        !ParseTwoDigits(input, 20, &off_hour) ||
        !ParseTwoDigits(input, 23, &off_minute) || off_hour > 23 ||
        off_minute > 59) {
      return false;
    }
    offset_seconds = off_hour * 3600 + off_minute * 60;
    if (input[19] == '-') offset_seconds = -offset_seconds;
  }

  const int year = century * 100 + year_in_century;
  if (day > DaysInMonth(year, month)) return false;

  const int64_t seconds = DaysFromCivil(year, month, day) * 86400 +
                          hour * 3600 + minute * 60 + second - offset_seconds;
  *time = absl::FromUnixSeconds(seconds);
  return true;
}

ABSL_ATTRIBUTE_NOINLINE bool ParseTimeSlowPath(std::string_view format,
                                               std::string_view input,
                                               absl::TimeZone tz,
                                               absl::Time* time,
                                               std::string* err) {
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

}  // namespace

std::string FormatTime(std::string_view format, absl::Time t,
                       absl::TimeZone tz) {
  if (t == absl::InfiniteFuture()) return std::string(kInfiniteFutureStr);
  if (t == absl::InfinitePast()) return std::string(kInfinitePastStr);
  const auto parts = Split(t);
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
  if (format == RFC3339_sec && TryParseRfc3339Sec(input, time)) {
    return true;
  }
  return ParseTimeSlowPath(format, input, tz, time, err);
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
