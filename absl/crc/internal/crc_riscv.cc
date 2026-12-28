// Copyright 2026 The Abseil Authors.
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

// Runtime dispatch for RISC-V hardware-accelerated CRC32C implementations.
// Prefers vector Zvbc folding (crc_riscv_zvbc.cc) when V + Zvbc are supported,
// falling back to scalar Zbc/Zbkc folding (crc_riscv_zbc.cc, based on PR
// #1986), and finally to portable CRC32.

#include <cstddef>
#include <cstdint>

#include "absl/base/config.h"
#include "absl/base/internal/cpu_detect.h"
#include "absl/crc/internal/crc_internal.h"
#include "absl/crc/internal/crc_riscv_internal.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace crc_internal {

#if defined(__riscv) && (__riscv_xlen == 64)

namespace {

using FoldFn = uint32_t (*)(uint32_t, const unsigned char*, size_t);
using ZeroesFn = uint32_t (*)(uint32_t, size_t);

template <FoldFn kFoldFn, ZeroesFn kExtendZeroesFn, ZeroesFn kUnextendZeroesFn>
class CRC32AcceleratedRISCV final : public CRC32 {
 public:
  CRC32AcceleratedRISCV() = default;
  ~CRC32AcceleratedRISCV() override = default;

  void Extend(uint32_t* crc, const void* bytes, size_t length) const override {
    const unsigned char* buf = static_cast<const unsigned char*>(bytes);
    if (length < 8) {
      CRC32::Extend(crc, buf, length);
      return;
    }

    // Align buf to an 8-byte boundary first so all 64-bit scalar and vector
    // loads are naturally aligned even under strict alignment.
    const size_t align_bytes = (8 - (reinterpret_cast<uintptr_t>(buf) & 7)) & 7;
    if (align_bytes != 0) {
      if (length - align_bytes < 8) {
        CRC32::Extend(crc, buf, length);
        return;
      }
      CRC32::Extend(crc, buf, align_bytes);
      buf += align_bytes;
      length -= align_bytes;
    }

    const size_t tail_length = length & 7;
    const size_t bulk_length = length - tail_length;
    *crc = kFoldFn(*crc, buf, bulk_length);
    if (tail_length != 0) {
      CRC32::Extend(crc, buf + bulk_length, tail_length);
    }
  }

  void ExtendByZeroes(uint32_t* crc, size_t length) const override {
    if (length == 0) return;
    *crc = kExtendZeroesFn(*crc, length);
  }

  void UnextendByZeroes(uint32_t* crc, size_t length) const override {
    if (length == 0) return;
    *crc = kUnextendZeroesFn(*crc, length);
  }
};

}  // namespace

CRCImpl* TryNewCRC32AcceleratedRISCV() {
  if (base_internal::SupportsRiscvZvbc()) {
    if (base_internal::SupportsRiscvClmul() && HasCrc32cRiscvZvbcZbcKernel() &&
        HasCrc32cRiscvZbcKernel()) {
      return new CRC32AcceleratedRISCV<&Crc32cFoldRiscvZvbcZbc,
                                       &Crc32cExtendByZeroesRiscvZbc,
                                       &Crc32cUnextendByZeroesRiscvZbc>();
    }
    if (HasCrc32cRiscvZvbcKernel()) {
      return new CRC32AcceleratedRISCV<&Crc32cFoldRiscvZvbc,
                                       &Crc32cExtendByZeroesRiscvZvbc,
                                       &Crc32cUnextendByZeroesRiscvZvbc>();
    }
  }
  if (base_internal::SupportsRiscvClmul() && HasCrc32cRiscvZbcKernel()) {
    return new CRC32AcceleratedRISCV<&Crc32cFoldRiscvZbc,
                                     &Crc32cExtendByZeroesRiscvZbc,
                                     &Crc32cUnextendByZeroesRiscvZbc>();
  }
  return nullptr;
}

#else

CRCImpl* TryNewCRC32AcceleratedRISCV() { return nullptr; }

#endif

}  // namespace crc_internal
ABSL_NAMESPACE_END
}  // namespace absl
