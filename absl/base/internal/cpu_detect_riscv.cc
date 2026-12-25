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

#include "absl/base/internal/cpu_detect.h"  // IWYU pragma: keep

#if defined(ABSL_INTERNAL_CPU_DETECT_RISCV)

#include <cstdint>  // IWYU pragma: keep

#if defined(__linux__)
#if defined(__has_include)
#if __has_include(<sys/hwprobe.h>)
#include <sys/hwprobe.h>
#define ABSL_INTERNAL_HAVE_SYS_HWPROBE_H 1
#endif
#endif
#if !defined(ABSL_INTERNAL_HAVE_SYS_HWPROBE_H)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif  // defined(__linux__)

#include "absl/base/config.h"
#if defined(__linux__)
#include "absl/base/internal/cpu_detect_internal.h"
#include "absl/base/internal/errno_saver.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

CpuFeatures DetectCpuFeatures() noexcept {
  CpuFeatures f;
#if defined(__linux__)
  const ErrnoSaver errno_saver;
#if defined(ABSL_INTERNAL_HAVE_SYS_HWPROBE_H)
  riscv_hwprobe pairs[] = {{RISCV_HWPROBE_KEY_IMA_EXT_0, 0}};
  const int ret = __riscv_hwprobe(pairs, 1, 0, nullptr, 0);
  if (ret == 0 && pairs[0].key == RISCV_HWPROBE_KEY_IMA_EXT_0) {
    cpu_detect_internal::DecodeRiscvLinuxHwprobe(pairs[0].value, &f.has_v,
                                                 &f.has_zbc, &f.has_zbkc,
                                                 &f.has_zvbc, &f.has_zvkned);
  }
#else
  struct RiscvHwprobePair {
    int64_t key;
    uint64_t value;
  };
#ifndef __NR_riscv_hwprobe
  constexpr long kNrRiscvHwprobe = 258;  // NOLINT(runtime/int)
#else
  constexpr long kNrRiscvHwprobe = __NR_riscv_hwprobe;  // NOLINT(runtime/int)
#endif
  constexpr int64_t kHwprobeKeyImaExt0 = 4;

  RiscvHwprobePair pairs[] = {{kHwprobeKeyImaExt0, 0}};
  const long ret =  // NOLINT(runtime/int)
      syscall(kNrRiscvHwprobe, pairs, 1, 0, nullptr, 0);
  if (ret == 0 && pairs[0].key == kHwprobeKeyImaExt0) {
    cpu_detect_internal::DecodeRiscvLinuxHwprobe(pairs[0].value, &f.has_v,
                                                 &f.has_zbc, &f.has_zbkc,
                                                 &f.has_zvbc, &f.has_zvkned);
  }
#endif
#else  // !defined(__linux__)
#if defined(__riscv_v)
  f.has_v = true;
#endif
#if defined(__riscv_zbc)
  f.has_zbc = true;
#endif
#if defined(__riscv_zbkc)
  f.has_zbkc = true;
#endif
#if defined(__riscv_zvbc)
  f.has_zvbc = f.has_v;
#endif
#if defined(__riscv_zvkned)
  f.has_zvkned = f.has_v;
#endif
#endif  // defined(__linux__)
  return f;
}

}  // namespace

CpuFeatures GetCpuFeatures() noexcept {
  static const CpuFeatures kFeatures = DetectCpuFeatures();
  return kFeatures;
}

}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // defined(ABSL_INTERNAL_CPU_DETECT_RISCV)
