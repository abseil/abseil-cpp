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

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/time/civil_time.h"
#include "absl/time/internal/test_util.h"
#include "absl/time/time.h"

using testing::HasSubstr;

namespace {

// A helper that tests the given format specifier by itself, and with leading
// and trailing characters.  For example: TestFormatSpecifier(t, "%a", "Thu").
void TestFormatSpecifier(absl::Time t, absl::TimeZone tz,
                         const std::string& fmt, const std::string& ans) {
  EXPECT_EQ(ans, absl::FormatTime(fmt, t, tz));
  EXPECT_EQ("xxx " + ans, absl::FormatTime("xxx " + fmt, t, tz));
  EXPECT_EQ(ans + " yyy", absl::FormatTime(fmt + " yyy", t, tz));
  EXPECT_EQ("xxx " + ans + " yyy",
            absl::FormatTime("xxx " + fmt + " yyy", t, tz));
}

//
// Testing FormatTime()
//

TEST(FormatTime, Basics) {
  absl::TimeZone tz = absl::UTCTimeZone();
  absl::Time t = absl::FromTimeT(0);

  // Starts with a couple basic edge cases.
  EXPECT_EQ("", absl::FormatTime("", t, tz));
  EXPECT_EQ(" ", absl::FormatTime(" ", t, tz));
  EXPECT_EQ("  ", absl::FormatTime("  ", t, tz));
  EXPECT_EQ("xxx", absl::FormatTime("xxx", t, tz));
  std::string big(128, 'x');
  EXPECT_EQ(big, absl::FormatTime(big, t, tz));
  // Cause the 1024-byte buffer to grow.
  std::string bigger(100000, 'x');
  EXPECT_EQ(bigger, absl::FormatTime(bigger, t, tz));

  t += absl::Hours(13) + absl::Minutes(4) + absl::Seconds(5);
  t += absl::Milliseconds(6) + absl::Microseconds(7) + absl::Nanoseconds(8);
  EXPECT_EQ("1970-01-01", absl::FormatTime("%Y-%m-%d", t, tz));
  EXPECT_EQ("13:04:05", absl::FormatTime("%H:%M:%S", t, tz));
  EXPECT_EQ("13:04:05.006", absl::FormatTime("%H:%M:%E3S", t, tz));
  EXPECT_EQ("13:04:05.006007", absl::FormatTime("%H:%M:%E6S", t, tz));
  EXPECT_EQ("13:04:05.006007008", absl::FormatTime("%H:%M:%E9S", t, tz));
}

TEST(FormatTime, LocaleSpecific) {
  const absl::TimeZone tz = absl::UTCTimeZone();
  absl::Time t = absl::FromTimeT(0);

  TestFormatSpecifier(t, tz, "%a", "Thu");
  TestFormatSpecifier(t, tz, "%A", "Thursday");
  TestFormatSpecifier(t, tz, "%b", "Jan");
  TestFormatSpecifier(t, tz, "%B", "January");

  // %c should at least produce the numeric year and time-of-day.
  const std::string s =
      absl::FormatTime("%c", absl::FromTimeT(0), absl::UTCTimeZone());
  EXPECT_THAT(s, HasSubstr("1970"));
  EXPECT_THAT(s, HasSubstr("00:00:00"));

  TestFormatSpecifier(t, tz, "%p", "AM");
  TestFormatSpecifier(t, tz, "%x", "01/01/70");
  TestFormatSpecifier(t, tz, "%X", "00:00:00");
}

TEST(FormatTime, ExtendedSeconds) {
  const absl::TimeZone tz = absl::UTCTimeZone();

  // No subseconds.
  absl::Time t = absl::FromTimeT(0) + absl::Seconds(5);
  EXPECT_EQ("05", absl::FormatTime("%E*S", t, tz));
  EXPECT_EQ("05.000000000000000", absl::FormatTime("%E15S", t, tz));

  // With subseconds.
  t += absl::Milliseconds(6) + absl::Microseconds(7) + absl::Nanoseconds(8);
  EXPECT_EQ("05.006007008", absl::FormatTime("%E*S", t, tz));
  EXPECT_EQ("05", absl::FormatTime("%E0S", t, tz));
  EXPECT_EQ("05.006007008000000", absl::FormatTime("%E15S", t, tz));

  // Times before the Unix epoch.
  t = absl::FromUnixMicros(-1);
  EXPECT_EQ("1969-12-31 23:59:59.999999",
            absl::FormatTime("%Y-%m-%d %H:%M:%E*S", t, tz));

  // Here is a "%E*S" case we got wrong for a while.  While the first
  // instant below is correctly rendered as "...:07.333304", the second
  // one used to appear as "...:07.33330499999999999".
  t = absl::FromUnixMicros(1395024427333304);
  EXPECT_EQ("2014-03-17 02:47:07.333304",
            absl::FormatTime("%Y-%m-%d %H:%M:%E*S", t, tz));
  t += absl::Microseconds(1);
  EXPECT_EQ("2014-03-17 02:47:07.333305",
            absl::FormatTime("%Y-%m-%d %H:%M:%E*S", t, tz));
}

TEST(FormatTime, RFC1123FormatPadsYear) {  // locale specific
  absl::TimeZone tz = absl::UTCTimeZone();

  // A year of 77 should be padded to 0077.
  absl::Time t = absl::FromCivil(absl::CivilSecond(77, 6, 28, 9, 8, 7), tz);
  EXPECT_EQ("Mon, 28 Jun 0077 09:08:07 +0000",
            absl::FormatTime(absl::RFC1123_full, t, tz));
  EXPECT_EQ("28 Jun 0077 09:08:07 +0000",
            absl::FormatTime(absl::RFC1123_no_wday, t, tz));
}

TEST(FormatTime, InfiniteTime) {
  absl::TimeZone tz = absl::time_internal::LoadTimeZone("America/Los_Angeles");

  // The format and timezone are ignored.
  EXPECT_EQ("infinite-future",
            absl::FormatTime("%H:%M blah", absl::InfiniteFuture(), tz));
  EXPECT_EQ("infinite-past",
            absl::FormatTime("%H:%M blah", absl::InfinitePast(), tz));
  EXPECT_EQ("infinite-future",
            absl::FormatTime(std::string_view{}, absl::InfiniteFuture(), tz));
  EXPECT_EQ("infinite-past",
            absl::FormatTime(std::string_view{}, absl::InfinitePast(), tz));
}

TEST(FormatTime, Rfc3339Subseconds) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const absl::Time base =
      absl::FromCivil(absl::CivilSecond(2026, 3, 15, 9, 8, 7), utc);

  EXPECT_EQ("2026-03-15T09:08:07+00:00",
            absl::FormatTime(absl::RFC3339_full, base, utc));
  EXPECT_EQ("2026-03-15T09:08:07+00:00",
            absl::FormatTime(absl::RFC3339_sec, base, utc));

  EXPECT_EQ("2026-03-15T09:08:07.1+00:00",
            absl::FormatTime(absl::RFC3339_full, base + absl::Milliseconds(100),
                             utc));
  EXPECT_EQ(
      "2026-03-15T09:08:07+00:00",
      absl::FormatTime(absl::RFC3339_sec, base + absl::Milliseconds(100), utc));

  EXPECT_EQ(
      "2026-03-15T09:08:07.006+00:00",
      absl::FormatTime(absl::RFC3339_full, base + absl::Milliseconds(6), utc));
  EXPECT_EQ(
      "2026-03-15T09:08:07.000007+00:00",
      absl::FormatTime(absl::RFC3339_full, base + absl::Microseconds(7), utc));
  EXPECT_EQ(
      "2026-03-15T09:08:07.000000008+00:00",
      absl::FormatTime(absl::RFC3339_full, base + absl::Nanoseconds(8), utc));

  const absl::Duration quarter_ns = absl::Nanoseconds(1) / 4;
  EXPECT_EQ("2026-03-15T09:08:07.00000000025+00:00",
            absl::FormatTime(absl::RFC3339_full, base + quarter_ns, utc));
  EXPECT_EQ("2026-03-15T09:08:07.0000000005+00:00",
            absl::FormatTime(absl::RFC3339_full, base + quarter_ns * 2, utc));
  EXPECT_EQ("2026-03-15T09:08:07.00000000075+00:00",
            absl::FormatTime(absl::RFC3339_full, base + quarter_ns * 3, utc));
  EXPECT_EQ("2026-03-15T09:08:07.99999999975+00:00",
            absl::FormatTime(absl::RFC3339_full,
                             base + absl::Seconds(1) - quarter_ns, utc));

  const absl::Time pre_epoch = absl::FromUnixMicros(-1);
  EXPECT_EQ("1969-12-31T23:59:59.999999+00:00",
            absl::FormatTime(absl::RFC3339_full, pre_epoch, utc));
  EXPECT_EQ("1969-12-31T23:59:59+00:00",
            absl::FormatTime(absl::RFC3339_sec, pre_epoch, utc));
}

TEST(FormatTime, YearBoundaries) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const auto at_year = [&](int64_t y) {
    return absl::FromCivil(absl::CivilSecond(y, 6, 15, 12, 34, 56), utc);
  };

  EXPECT_EQ("-1000|-1000|-1000-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(-1000), utc));
  EXPECT_EQ("-999|-999|-999-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(-999), utc));
  EXPECT_EQ("-1|-001|-1-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(-1), utc));
  EXPECT_EQ("0|0000|0-06-15", absl::FormatTime("%Y|%E4Y|%F", at_year(0), utc));
  EXPECT_EQ("77|0077|77-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(77), utc));
  EXPECT_EQ("999|0999|999-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(999), utc));
  EXPECT_EQ("1000|1000|1000-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(1000), utc));
  EXPECT_EQ("9999|9999|9999-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(9999), utc));
  EXPECT_EQ("10000|10000|10000-06-15",
            absl::FormatTime("%Y|%E4Y|%F", at_year(10000), utc));

  // Boundary cases inside the +/-26h UTC pre-check band exercise FastFormat's
  // post-lookup year range check under both UTC and shifted fixed timezones.
  const absl::TimeZone minus_23h = absl::FixedTimeZone(-23 * 3600);
  const absl::TimeZone plus_23h = absl::FixedTimeZone(23 * 3600);
  EXPECT_EQ(
      "999|0999|999-12-31",
      absl::FormatTime(
          "%Y|%E4Y|%F",
          absl::FromCivil(absl::CivilSecond(999, 12, 31, 23, 59, 59), utc),
          utc));
  EXPECT_EQ("999|0999|999-12-31",
            absl::FormatTime(
                "%Y|%E4Y|%F",
                absl::FromCivil(absl::CivilSecond(1000, 1, 1, 0, 0, 0), utc),
                minus_23h));
  EXPECT_EQ("1000|1000|1000-01-01",
            absl::FormatTime(
                "%Y|%E4Y|%F",
                absl::FromCivil(absl::CivilSecond(999, 12, 31, 1, 0, 0), utc),
                plus_23h));
  EXPECT_EQ(
      "10000|10000|10000-01-01",
      absl::FormatTime(
          "%Y|%E4Y|%F",
          absl::FromCivil(absl::CivilSecond(10000, 1, 1, 0, 0, 0), utc), utc));
  EXPECT_EQ(
      "10000|10000|10000-01-01",
      absl::FormatTime(
          "%Y|%E4Y|%F",
          absl::FromCivil(absl::CivilSecond(9999, 12, 31, 23, 59, 59), utc),
          plus_23h));
  EXPECT_EQ(
      "9999|9999|9999-12-31",
      absl::FormatTime(
          "%Y|%E4Y|%F",
          absl::FromCivil(absl::CivilSecond(10000, 1, 1, 22, 59, 59), utc),
          minus_23h));

  const absl::Time min_t =
      absl::FromUnixSeconds(std::numeric_limits<int64_t>::min());
  const absl::Time max_t =
      absl::FromUnixSeconds(std::numeric_limits<int64_t>::max());
  EXPECT_EQ("-292277022657-01-27T08:29:52+00:00",
            absl::FormatTime(absl::RFC3339_full, min_t, utc));
  EXPECT_EQ("292277026596-12-04T15:30:07+00:00",
            absl::FormatTime(absl::RFC3339_full, max_t, utc));
}

TEST(FormatTime, UtcOffsets) {
  const absl::Time t = absl::FromUnixSeconds(1700000000);

  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::UTCTimeZone()));
  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(56)));
  // Negative sub-minute offsets omit seconds and therefore render as '+'.
  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-56)));
  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-59)));
  EXPECT_EQ("-00:00:56", absl::FormatTime("%E*z", t, absl::FixedTimeZone(-56)));
  EXPECT_EQ("-0001|-00:01|-00:01",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-60)));
  EXPECT_EQ("+0530|+05:30|+05:30",
            absl::FormatTime("%z|%:z|%Ez", t,
                             absl::FixedTimeZone(5 * 3600 + 30 * 60)));
  EXPECT_EQ("-0700|-07:00|-07:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-7 * 3600)));
  EXPECT_EQ("+2400|+24:00|+24:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(24 * 3600)));
  EXPECT_EQ("-2400|-24:00|-24:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-24 * 3600)));
  // FixedTimeZone clamps offsets with |offset| > 24h to UTC (it does not
  // produce an unclamped >= 26h offset).
  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(26 * 3600)));
  EXPECT_EQ("+0000|+00:00|+00:00",
            absl::FormatTime("%z|%:z|%Ez", t, absl::FixedTimeZone(-26 * 3600)));
}

TEST(FormatTime, TimeZoneAbbreviation) {
  const absl::TimeZone lax =
      absl::time_internal::LoadTimeZone("America/Los_Angeles");
  const absl::Time winter =
      absl::FromCivil(absl::CivilSecond(2026, 1, 15, 9, 8, 7), lax);
  const absl::Time summer =
      absl::FromCivil(absl::CivilSecond(2026, 7, 15, 9, 8, 7), lax);

  EXPECT_EQ(
      "2026-01-15 17:08:07 UTC",
      absl::FormatTime("%Y-%m-%d %H:%M:%S %Z", winter, absl::UTCTimeZone()));
  EXPECT_EQ("2026-01-15 09:08:07 PST",
            absl::FormatTime("%Y-%m-%d %H:%M:%S %Z", winter, lax));
  EXPECT_EQ("2026-07-15 09:08:07 PDT",
            absl::FormatTime("%Y-%m-%d %H:%M:%S %Z", summer, lax));
  EXPECT_EQ("+0530", absl::FormatTime("%Z", winter,
                                      absl::FixedTimeZone(5 * 3600 + 30 * 60)));
  EXPECT_EQ("-07",
            absl::FormatTime("%Z", winter, absl::FixedTimeZone(-7 * 3600)));
}

TEST(FormatTime, FixedWidthSubsecondsAndAliases) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const absl::Time t =
      absl::FromCivil(absl::CivilSecond(2026, 7, 4, 13, 5, 9), utc) +
      absl::Milliseconds(12) + absl::Microseconds(345) +
      absl::Nanoseconds(678) + absl::Nanoseconds(3) / 4;

  EXPECT_EQ("2026-07-04 13:05:09 T 2026",
            absl::FormatTime("%F %T %ET %E4Y", t, utc));
  EXPECT_EQ("09|09.0|09.01|09.012|09.0123|09.01234",
            absl::FormatTime("%E0S|%E1S|%E2S|%E3S|%E4S|%E5S", t, utc));
  EXPECT_EQ("09.012345|09.0123456|09.01234567|09.012345678",
            absl::FormatTime("%E6S|%E7S|%E8S|%E9S", t, utc));

  const absl::Time whole =
      absl::FromCivil(absl::CivilSecond(2026, 7, 4, 13, 5, 9), utc);
  EXPECT_EQ("09|09.0|09.000|09.000000|09.000000000",
            absl::FormatTime("%E0S|%E1S|%E3S|%E6S|%E9S", whole, utc));
}

TEST(FormatTime, FallbackSpecifiersAndEscaping) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const absl::Time t =
      absl::FromCivil(absl::CivilSecond(2026, 7, 4, 13, 5, 9), utc) +
      absl::Milliseconds(12) + absl::Microseconds(345) +
      absl::Nanoseconds(678) + absl::Nanoseconds(3) / 4;

  // CCTZ-handled fallback specifiers (safe on all platforms).
  EXPECT_EQ("09.012|09.0123456787", absl::FormatTime("%E03S|%E10S", t, utc));
  EXPECT_EQ("+00:00:00|+00", absl::FormatTime("%::z|%:::z", t, utc));
  EXPECT_EQ("01234567875|0123", absl::FormatTime("%E*f|%E4f", t, utc));

  // Escaping and trailing '%'.
  EXPECT_EQ("%|%%|%2026|%Y|%E4Y|%2026",
            absl::FormatTime("%%|%%%%|%%%Y|%%Y|%%E4Y|%%%E4Y", t, utc));
  EXPECT_EQ("%", absl::FormatTime("%", t, utc));
  EXPECT_EQ("%%", absl::FormatTime("%%%", t, utc));
  EXPECT_EQ("2026%", absl::FormatTime("%Y%", t, utc));
  EXPECT_EQ("", absl::FormatTime(std::string_view{}, t, utc));
}

TEST(FormatTime, EmbeddedNulsAndHighBitBytes) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const absl::Time t =
      absl::FromCivil(absl::CivilSecond(2026, 7, 4, 13, 5, 9), utc);

  EXPECT_EQ(std::string("a\0"
                        "2026\0b",
                        8),
            absl::FormatTime(std::string_view("a\0%Y\0b", 6), t, utc));
  EXPECT_EQ(std::string("%\0", 2),
            absl::FormatTime(std::string_view("%\0", 2), t, utc));
  EXPECT_EQ(std::string("\x80"
                        "2026\xfe\xff"),
            absl::FormatTime("\x80%Y\xfe\xff", t, utc));

#if defined(__linux__) && defined(__GLIBC__)
  // Formats with unknown specifiers reach strftime(); behavior outside glibc
  // is undefined (e.g. MSVC UCRT invokes the invalid-parameter handler).
  EXPECT_EQ(absl::FormatTime("%w" + std::string("%E\0", 3), t, utc).substr(1),
            absl::FormatTime(std::string_view("%E\0", 3), t, utc));
  EXPECT_EQ(absl::FormatTime("%w" + std::string("%:\0", 3), t, utc).substr(1),
            absl::FormatTime(std::string_view("%:\0", 3), t, utc));
  EXPECT_EQ(absl::FormatTime("%w%\x80%\xff", t, utc).substr(1),
            absl::FormatTime("%\x80%\xff", t, utc));
  EXPECT_EQ(absl::FormatTime("%w%E\xff%:\xff", t, utc).substr(1),
            absl::FormatTime("%E\xff%:\xff", t, utc));
  EXPECT_EQ(absl::FormatTime("%w%E/S|%E:S|%E3Y|%E*Y", t, utc).substr(1),
            absl::FormatTime("%E/S|%E:S|%E3Y|%E*Y", t, utc));
#endif
}

TEST(FormatTime, FastPathBufferBoundaries) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  const absl::Time t =
      absl::FromCivil(absl::CivilSecond(2026, 7, 4, 13, 5, 9), utc) +
      absl::Milliseconds(12) + absl::Microseconds(345) +
      absl::Nanoseconds(678) + absl::Nanoseconds(3) / 4;

  // Format size 128 (accepted) vs 129 (fallback).
  EXPECT_EQ(std::string(126, 'x') + "2026",
            absl::FormatTime(std::string(126, 'x') + "%Y", t, utc));
  EXPECT_EQ(std::string(127, 'x') + "2026",
            absl::FormatTime(std::string(127, 'x') + "%Y", t, utc));

  // Tight 256-byte fast-path output bound: 18 * "%E*S" + 4 literals has
  // max_out = 76 + 18 * 10 = 256 (actual output = 18 * 14 + 4 = 256).
  std::string max_fmt = "xxxx";
  std::string max_expected = "xxxx";
  for (int i = 0; i < 18; ++i) {
    max_fmt += "%E*S";
    max_expected += "09.01234567875";
  }
  EXPECT_EQ(max_expected.size(), 256u);
  EXPECT_EQ(max_expected, absl::FormatTime(max_fmt, t, utc));
  EXPECT_EQ("x" + max_expected, absl::FormatTime("x" + max_fmt, t, utc));

  // Transient 9-digit subsecond write near end of the 256-byte stack buffer.
  std::string tail_fmt = "xxxx";
  std::string tail_expected = "xxxx";
  for (int i = 0; i < 17; ++i) {
    tail_fmt += "%E*S";
    tail_expected += "09.01234567875";
  }
  EXPECT_EQ(tail_expected + "09.0123",
            absl::FormatTime(tail_fmt + "%E4S", t, utc));

  // 30 * "%F" = 60 B input -> 300 B output (overflows stack buffer, fallback).
  std::string overflow_fmt;
  std::string overflow_expected;
  for (int i = 0; i < 30; ++i) {
    overflow_fmt += "%F";
    overflow_expected += "2026-07-04";
  }
  EXPECT_EQ(overflow_expected, absl::FormatTime(overflow_fmt, t, utc));
}

//
// Testing ParseTime()
//

TEST(ParseTime, Basics) {
  absl::Time t = absl::FromTimeT(1234567890);
  std::string err;

  // Simple edge cases.
  EXPECT_TRUE(absl::ParseTime("", "", &t, &err)) << err;
  EXPECT_EQ(absl::UnixEpoch(), t);  // everything defaulted
  EXPECT_TRUE(absl::ParseTime(" ", " ", &t, &err)) << err;
  EXPECT_TRUE(absl::ParseTime("  ", "  ", &t, &err)) << err;
  EXPECT_TRUE(absl::ParseTime("x", "x", &t, &err)) << err;
  EXPECT_TRUE(absl::ParseTime("xxx", "xxx", &t, &err)) << err;

  EXPECT_TRUE(absl::ParseTime("%Y-%m-%d %H:%M:%S %z",
                              "2013-06-28 19:08:09 -0800", &t, &err))
      << err;
  const auto ci = absl::FixedTimeZone(-8 * 60 * 60).At(t);
  EXPECT_EQ(absl::CivilSecond(2013, 6, 28, 19, 8, 9), ci.cs);
  EXPECT_EQ(absl::ZeroDuration(), ci.subsecond);
}

TEST(ParseTime, NullErrorString) {
  absl::Time t;
  EXPECT_FALSE(absl::ParseTime("%Q", "invalid format", &t, nullptr));
  EXPECT_FALSE(absl::ParseTime("%H", "12 trailing data", &t, nullptr));
  EXPECT_FALSE(
      absl::ParseTime("%H out of range", "42 out of range", &t, nullptr));
}

TEST(ParseTime, WithTimeZone) {
  const absl::TimeZone tz =
      absl::time_internal::LoadTimeZone("America/Los_Angeles");
  absl::Time t;
  std::string e;

  // We can parse a string without a UTC offset if we supply a timezone.
  EXPECT_TRUE(
      absl::ParseTime("%Y-%m-%d %H:%M:%S", "2013-06-28 19:08:09", tz, &t, &e))
      << e;
  auto ci = tz.At(t);
  EXPECT_EQ(absl::CivilSecond(2013, 6, 28, 19, 8, 9), ci.cs);
  EXPECT_EQ(absl::ZeroDuration(), ci.subsecond);

  // But the timezone is ignored when a UTC offset is present.
  EXPECT_TRUE(absl::ParseTime("%Y-%m-%d %H:%M:%S %z",
                              "2013-06-28 19:08:09 +0800", tz, &t, &e))
      << e;
  ci = absl::FixedTimeZone(8 * 60 * 60).At(t);
  EXPECT_EQ(absl::CivilSecond(2013, 6, 28, 19, 8, 9), ci.cs);
  EXPECT_EQ(absl::ZeroDuration(), ci.subsecond);
}

TEST(ParseTime, ErrorCases) {
  absl::Time t = absl::FromTimeT(0);
  std::string err;

  EXPECT_FALSE(absl::ParseTime("%S", "123", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // Can't parse an illegal format specifier.
  err.clear();
  EXPECT_FALSE(absl::ParseTime("%Q", "x", &t, &err)) << err;
  // Exact contents of "err" are platform-dependent because of
  // differences in the strptime implementation between macOS and Linux.
  EXPECT_FALSE(err.empty());

  // Fails because of trailing, unparsed data "blah".
  EXPECT_FALSE(absl::ParseTime("%m-%d", "2-3 blah", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // Feb 31 requires normalization.
  EXPECT_FALSE(absl::ParseTime("%m-%d", "2-31", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Out-of-range"));

  // Check that we cannot have spaces in UTC offsets.
  EXPECT_TRUE(absl::ParseTime("%z", "-0203", &t, &err)) << err;
  EXPECT_FALSE(absl::ParseTime("%z", "- 2 3", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_TRUE(absl::ParseTime("%Ez", "-02:03", &t, &err)) << err;
  EXPECT_FALSE(absl::ParseTime("%Ez", "- 2: 3", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));

  // Check that we reject other malformed UTC offsets.
  EXPECT_FALSE(absl::ParseTime("%Ez", "+-08:00", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%Ez", "-+08:00", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));

  // Check that we do not accept "-0" in fields that allow zero.
  EXPECT_FALSE(absl::ParseTime("%Y", "-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%E4Y", "-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%H", "-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%M", "-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%S", "-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%z", "+-000", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%Ez", "+-0:00", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
  EXPECT_FALSE(absl::ParseTime("%z", "-00-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));
  EXPECT_FALSE(absl::ParseTime("%Ez", "-00:-0", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // Check that we do not accept strings with embedded NULs.
  EXPECT_FALSE(
      absl::ParseTime("%Y", std::string("2026\0payload", 12), &t, &err));
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // High-bit character test for sign-extension bugs.
  for (int i = 128; i < 256; ++i) {
    char c = static_cast<char>(i);
    std::string input = std::string(1, c) + "2015-01-02";
    EXPECT_FALSE(absl::ParseTime("%Y-%m-%d", input, &t, &err));
  }
}

TEST(ParseTime, ExtendedSeconds) {
  std::string err;
  absl::Time t;

  // Here is a "%E*S" case we got wrong for a while.  The fractional
  // part of the first instant is less than 2^31 and was correctly
  // parsed, while the second (and any subsecond field >=2^31) failed.
  t = absl::UnixEpoch();
  EXPECT_TRUE(absl::ParseTime("%E*S", "0.2147483647", &t, &err)) << err;
  EXPECT_EQ(absl::UnixEpoch() + absl::Nanoseconds(214748364) +
                absl::Nanoseconds(1) / 2,
            t);
  t = absl::UnixEpoch();
  EXPECT_TRUE(absl::ParseTime("%E*S", "0.2147483648", &t, &err)) << err;
  EXPECT_EQ(absl::UnixEpoch() + absl::Nanoseconds(214748364) +
                absl::Nanoseconds(3) / 4,
            t);

  // We should also be able to specify long strings of digits far
  // beyond the current resolution and have them convert the same way.
  t = absl::UnixEpoch();
  EXPECT_TRUE(absl::ParseTime(
      "%E*S", "0.214748364801234567890123456789012345678901234567890123456789",
      &t, &err))
      << err;
  EXPECT_EQ(absl::UnixEpoch() + absl::Nanoseconds(214748364) +
                absl::Nanoseconds(3) / 4,
            t);
}

TEST(ParseTime, ExtendedOffsetErrors) {
  std::string err;
  absl::Time t;

  // %z against +-HHMM.
  EXPECT_FALSE(absl::ParseTime("%z", "-123", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // %z against +-HH.
  EXPECT_FALSE(absl::ParseTime("%z", "-1", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));

  // %Ez against +-HH:MM.
  EXPECT_FALSE(absl::ParseTime("%Ez", "-12:3", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // %Ez against +-HHMM.
  EXPECT_FALSE(absl::ParseTime("%Ez", "-123", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Illegal trailing data"));

  // %Ez against +-HH.
  EXPECT_FALSE(absl::ParseTime("%Ez", "-1", &t, &err)) << err;
  EXPECT_THAT(err, HasSubstr("Failed to parse"));
}

TEST(ParseTime, InfiniteTime) {
  absl::Time t;
  std::string err;
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "infinite-future", &t, &err));
  EXPECT_EQ(absl::InfiniteFuture(), t);

  // Surrounding whitespace.
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "  infinite-future", &t, &err));
  EXPECT_EQ(absl::InfiniteFuture(), t);
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "infinite-future  ", &t, &err));
  EXPECT_EQ(absl::InfiniteFuture(), t);
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "  infinite-future  ", &t, &err));
  EXPECT_EQ(absl::InfiniteFuture(), t);

  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "infinite-past", &t, &err));
  EXPECT_EQ(absl::InfinitePast(), t);

  // Surrounding whitespace.
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "  infinite-past", &t, &err));
  EXPECT_EQ(absl::InfinitePast(), t);
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "infinite-past  ", &t, &err));
  EXPECT_EQ(absl::InfinitePast(), t);
  EXPECT_TRUE(absl::ParseTime("%H:%M blah", "  infinite-past  ", &t, &err));
  EXPECT_EQ(absl::InfinitePast(), t);

  // "infinite-future" as literal string
  absl::TimeZone tz = absl::UTCTimeZone();
  EXPECT_TRUE(absl::ParseTime("infinite-future %H:%M", "infinite-future 03:04",
                              &t, &err));
  EXPECT_NE(absl::InfiniteFuture(), t);
  EXPECT_EQ(3, tz.At(t).cs.hour());
  EXPECT_EQ(4, tz.At(t).cs.minute());

  // "infinite-past" as literal string
  EXPECT_TRUE(
      absl::ParseTime("infinite-past %H:%M", "infinite-past 03:04", &t, &err));
  EXPECT_NE(absl::InfinitePast(), t);
  EXPECT_EQ(3, tz.At(t).cs.hour());
  EXPECT_EQ(4, tz.At(t).cs.minute());

  // The input doesn't match the format.
  EXPECT_FALSE(absl::ParseTime("infinite-future %H:%M", "03:04", &t, &err));
  EXPECT_FALSE(absl::ParseTime("infinite-past %H:%M", "03:04", &t, &err));
}

TEST(ParseTime, FailsOnUnrepresentableTime) {
  const absl::TimeZone utc = absl::UTCTimeZone();
  absl::Time t;
  EXPECT_FALSE(
      absl::ParseTime("%Y-%m-%d", "-292277022657-01-27", utc, &t, nullptr));
  EXPECT_TRUE(
      absl::ParseTime("%Y-%m-%d", "-292277022657-01-28", utc, &t, nullptr));
  EXPECT_TRUE(
      absl::ParseTime("%Y-%m-%d", "292277026596-12-04", utc, &t, nullptr));
  EXPECT_FALSE(
      absl::ParseTime("%Y-%m-%d", "292277026596-12-05", utc, &t, nullptr));
}

//
// Roundtrip test for FormatTime()/ParseTime().
//

TEST(FormatParse, RoundTrip) {
  const absl::TimeZone lax =
      absl::time_internal::LoadTimeZone("America/Los_Angeles");
  const absl::Time in =
      absl::FromCivil(absl::CivilSecond(1977, 6, 28, 9, 8, 7), lax);
  const absl::Duration subseconds = absl::Nanoseconds(654321);
  std::string err;

  // RFC3339, which renders subseconds.
  {
    absl::Time out;
    const std::string s =
        absl::FormatTime(absl::RFC3339_full, in + subseconds, lax);
    EXPECT_TRUE(absl::ParseTime(absl::RFC3339_full, s, &out, &err))
        << s << ": " << err;
    EXPECT_EQ(in + subseconds, out);  // RFC3339_full includes %Ez
  }

  // RFC1123, which only does whole seconds.
  {
    absl::Time out;
    const std::string s = absl::FormatTime(absl::RFC1123_full, in, lax);
    EXPECT_TRUE(absl::ParseTime(absl::RFC1123_full, s, &out, &err))
        << s << ": " << err;
    EXPECT_EQ(in, out);  // RFC1123_full includes %z
  }

  // `absl::FormatTime()` falls back to strftime() for "%c", which appears to
  // work. On Windows, `absl::ParseTime()` falls back to std::get_time() which
  // appears to fail on "%c" (or at least on the "%c" text produced by
  // `strftime()`). This makes it fail the round-trip test.
  //
  // Under the emscripten compiler `absl::ParseTime() falls back to
  // `strptime()`, but that ends up using a different definition for "%c"
  // compared to `strftime()`, also causing the round-trip test to fail
  // (see https://github.com/kripken/emscripten/pull/7491).
#if !defined(_MSC_VER) && !defined(__EMSCRIPTEN__)
  // Even though we don't know what %c will produce, it should roundtrip,
  // but only in the 0-offset timezone.
  {
    absl::Time out;
    const std::string s = absl::FormatTime("%c", in, absl::UTCTimeZone());
    EXPECT_TRUE(absl::ParseTime("%c", s, &out, &err)) << s << ": " << err;
    EXPECT_EQ(in, out);
  }
#endif  // !_MSC_VER && !__EMSCRIPTEN__
}

TEST(FormatParse, RoundTripDistantFuture) {
  const absl::TimeZone tz = absl::UTCTimeZone();
  const absl::Time in =
      absl::FromUnixSeconds(std::numeric_limits<int64_t>::max());
  std::string err;

  absl::Time out;
  const std::string s = absl::FormatTime(absl::RFC3339_full, in, tz);
  EXPECT_TRUE(absl::ParseTime(absl::RFC3339_full, s, &out, &err))
      << s << ": " << err;
  EXPECT_EQ(in, out);
}

TEST(FormatParse, RoundTripDistantPast) {
  const absl::TimeZone tz = absl::UTCTimeZone();
  const absl::Time in =
      absl::FromUnixSeconds(std::numeric_limits<int64_t>::min());
  std::string err;

  absl::Time out;
  const std::string s = absl::FormatTime(absl::RFC3339_full, in, tz);
  EXPECT_TRUE(absl::ParseTime(absl::RFC3339_full, s, &out, &err))
      << s << ": " << err;
  EXPECT_EQ(in, out);
}

}  // namespace
