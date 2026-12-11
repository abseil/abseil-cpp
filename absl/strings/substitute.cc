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

#include "absl/strings/substitute.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>

#include "absl/algorithm/container.h"
#include "absl/base/config.h"
#include "absl/base/internal/hardening.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/nullability.h"
#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/internal/append_and_overwrite.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace substitute_internal {

// Checked addition to avoid overflow on 32-bit. (In 64-bit the callers wouldn't
// get anywhere close to the limit given that 2^64 bytes of memory is beyond
// anything physically possible.)
// Note that we don't declare the parameters as size_t in order to avoid
// accidental implicit conversions.
template <int&..., typename T>
[[nodiscard]] std::enable_if_t<std::is_same_v<T, size_t>, T> CheckedAdd(T a,
                                                                        T b) {
  ABSL_INTERNAL_CHECK(b <= (std::numeric_limits<T>::max)() - a,
                      "unsigned integer overflow");
  return a + b;
}

void SubstituteAndAppendArray(std::string* absl_nonnull output,
                              absl::string_view format,
                              const absl::string_view* absl_nullable args_array,
                              size_t num_args) {
  // Determine total size needed.
  size_t size = 0;
  for (size_t i = 0; i < format.size(); i++) {
    if (format[i] == '$') {
      if (i + 1 >= format.size()) {
#ifndef NDEBUG
        ABSL_RAW_LOG(FATAL,
                     "Invalid absl::Substitute() format string: \"%s\".",
                     absl::CEscape(format).c_str());
#endif
        return;
      } else if (absl::ascii_isdigit(
                     static_cast<unsigned char>(format[i + 1]))) {
        int index = format[i + 1] - '0';
        if (static_cast<size_t>(index) >= num_args) {
#ifndef NDEBUG
          ABSL_RAW_LOG(
              FATAL,
              "Invalid absl::Substitute() format string: asked for \"$"
              "%d\", but only %d args were given.  Full format string was: "
              "\"%s\".",
              index, static_cast<int>(num_args), absl::CEscape(format).c_str());
#endif
          return;
        }
        size = CheckedAdd(size, args_array[index].size());
        ++i;  // Skip next char.
      } else if (format[i + 1] == '$') {
        size = CheckedAdd(size, size_t{1});
        ++i;  // Skip next char.
      } else {
#ifndef NDEBUG
        ABSL_RAW_LOG(FATAL,
                     "Invalid absl::Substitute() format string: \"%s\".",
                     absl::CEscape(format).c_str());
#endif
        return;
      }
    } else {
      size = CheckedAdd(size, size_t{1});
    }
  }

  if (size == 0) return;

  // Build the string.
  ABSL_INTERNAL_CHECK(size <= output->max_size() - output->size(),
                      "Exceeds std::string::max_size()");
  strings_internal::StringAppendAndOverwrite(
      *output, size, [format, args_array](char* const buf, size_t buf_size) {
        char* target = buf;
        size_t remaining = buf_size;
        for (size_t i = 0; i < format.size(); i++) {
          if (format[i] == '$') {
            if (absl::ascii_isdigit(
                    static_cast<unsigned char>(format[i + 1]))) {
              const absl::string_view src = args_array[format[i + 1] - '0'];
              absl::base_internal::HardeningAssertLE(src.size(), remaining);
              target = absl::c_copy(src, target);
              remaining -= src.size();
              ++i;  // Skip next char.
            } else if (format[i + 1] == '$') {
              absl::base_internal::HardeningAssertGE(remaining, size_t{1});
              target = std::fill_n(target, 1, '$');
              --remaining;
              ++i;  // Skip next char.
            }
          } else {
            absl::base_internal::HardeningAssertGE(remaining, size_t{1});
            target = std::fill_n(target, 1, format[i]);
            --remaining;
          }
        }
        assert(remaining == 0);
        return buf_size;
      });
}

Arg::Arg(const void* absl_nullable value) {
  static_assert(sizeof(scratch_) >= sizeof(value) * 2 + 2,
                "fix sizeof(scratch_)");
  if (value == nullptr) {
    piece_ = "NULL";
  } else {
    size_t pos = sizeof(scratch_);
    uintptr_t num = reinterpret_cast<uintptr_t>(value);
    do {
      scratch_[--pos] = absl::numbers_internal::kHexChar[num & 0xf];
      num >>= 4;
    } while (num != 0);
    scratch_[--pos] = 'x';
    scratch_[--pos] = '0';
    piece_ = absl::string_view(scratch_, sizeof(scratch_)).substr(pos);
  }
}

// TODO(jorg): Don't duplicate so much code between here and str_cat.cc
Arg::Arg(Hex hex) {
  size_t writer = sizeof(scratch_);
  uint64_t value = hex.value;
  do {
    scratch_[--writer] = absl::numbers_internal::kHexChar[value & 0xF];
    value >>= 4;
  } while (value != 0);

  size_t beg;
  if (sizeof(scratch_) - writer < hex.width) {
    assert(hex.width <= sizeof(scratch_));
    beg = sizeof(scratch_) - hex.width;
    for (size_t i = beg; i < writer; ++i) {
      scratch_[i] = hex.fill;
    }
  } else {
    beg = writer;
  }

  piece_ = absl::string_view(scratch_, sizeof(scratch_)).substr(beg);
}

// TODO(jorg): Don't duplicate so much code between here and str_cat.cc
Arg::Arg(Dec dec) {
  assert(dec.width <= numbers_internal::kFastToBufferSize);
  const size_t minfill = sizeof(scratch_) - dec.width;
  size_t writer = sizeof(scratch_);
  uint64_t value = dec.value;
  bool neg = dec.neg;
  while (value > 9) {
    scratch_[--writer] = '0' + (value % 10);
    value /= 10;
  }
  scratch_[--writer] = '0' + static_cast<char>(value);
  if (neg) scratch_[--writer] = '-';

  if (writer > minfill) {
    const size_t fillers = writer - minfill;
    // Tricky: if the fill character is ' ', then it's <fill><+/-><digits>
    // But...: if the fill character is '0', then it's <+/-><fill><digits>
    bool add_sign_again = false;
    if (neg && dec.fill == '0') {  // If filling with '0',
      ++writer;                    // ignore the sign we just added
      add_sign_again = true;       // and re-add the sign later.
    }
    writer -= fillers;
    for (size_t i = 0; i < fillers; ++i) {
      scratch_[writer + i] = dec.fill;
    }
    if (add_sign_again) scratch_[--writer] = '-';
  }

  piece_ = absl::string_view(scratch_, sizeof(scratch_)).substr(writer);
}

}  // namespace substitute_internal
ABSL_NAMESPACE_END
}  // namespace absl
