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

#include "absl/base/internal/cpu_detect_internal.h"  // IWYU pragma: keep

#if defined(__linux__) || defined(__ANDROID__)

#include <fcntl.h>
#include <unistd.h>
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
#include <sys/auxv.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "absl/base/config.h"
#include "absl/base/internal/errno_saver.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace cpu_detect_internal {

bool ReadProcSelfAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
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

void QueryLinuxAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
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

}  // namespace cpu_detect_internal
}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // defined(__linux__) || defined(__ANDROID__)
