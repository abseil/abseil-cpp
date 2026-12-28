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

#include "absl/base/internal/low_level_alloc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <thread>  // NOLINT(build/c++11)

#include "absl/base/config.h"
#include "absl/container/node_hash_map.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#if !defined(ABSL_LOW_LEVEL_ALLOC_ASYNC_SIGNAL_SAFE_MISSING) && \
    !defined(__Fuchsia__)
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#if defined(__GLIBC__) && defined(__linux__)
#include <stddef.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

// This test doesn't use gtest since it needs to test that everything
// works before main().
#define TEST_ASSERT(x)                                           \
  if (!(x)) {                                                    \
    printf("TEST_ASSERT(%s) FAILED ON LINE %d\n", #x, __LINE__); \
    fflush(stdout);                                              \
    abort();                                                     \
  }

// a block of memory obtained from the allocator
struct BlockDesc {
  char *ptr;      // pointer to memory
  int len;        // number of bytes
  int fill;       // filled with data starting with this
};

// Check that the pattern placed in the block d
// by RandomizeBlockDesc is still there.
static void CheckBlockDesc(const BlockDesc &d) {
  for (int i = 0; i != d.len; i++) {
    TEST_ASSERT((d.ptr[i] & 0xff) == ((d.fill + i) & 0xff));
  }
}

// Fill the block "*d" with a pattern
// starting with a random byte.
static void RandomizeBlockDesc(BlockDesc *d) {
  d->fill = rand() & 0xff;
  for (int i = 0; i != d->len; i++) {
    d->ptr[i] = (d->fill + i) & 0xff;
  }
}

// Use to indicate to the malloc hooks that
// this calls is from LowLevelAlloc.
static bool using_low_level_alloc [[maybe_unused]] = false;

// n times, toss a coin, and based on the outcome
// either allocate a new block or deallocate an old block.
// New blocks are placed in a std::unordered_map with a random key
// and initialized with RandomizeBlockDesc().
// If keys conflict, the older block is freed.
// Old blocks are always checked with CheckBlockDesc()
// before being freed.  At the end of the run,
// all remaining allocated blocks are freed.
// If use_new_arena is true, use a fresh arena, and then delete it.
// If call_malloc_hook is true and user_arena is true,
// allocations and deallocations are reported via the MallocHook
// interface.
static void Test(bool use_new_arena, bool call_malloc_hook, int n) {
  typedef absl::node_hash_map<int, BlockDesc> AllocMap;
  AllocMap allocated;
  AllocMap::iterator it;
  BlockDesc block_desc;
  int rnd;
  LowLevelAlloc::Arena *arena = nullptr;
  if (use_new_arena) {
    int32_t flags = call_malloc_hook ? LowLevelAlloc::kCallMallocHook : 0;
    arena = LowLevelAlloc::NewArena(flags);
  }
  for (int i = 0; i != n; i++) {
    if (i != 0 && i % 10000 == 0) {
      printf(".");
      fflush(stdout);
    }

    switch (rand() & 1) {      // toss a coin
    case 0:     // coin came up heads: add a block
      using_low_level_alloc = true;
      block_desc.len = rand() & 0x3fff;
      block_desc.ptr = reinterpret_cast<char *>(
          arena == nullptr
              ? LowLevelAlloc::Alloc(block_desc.len)
              : LowLevelAlloc::AllocWithArena(block_desc.len, arena));
      using_low_level_alloc = false;
      RandomizeBlockDesc(&block_desc);
      rnd = rand();
      it = allocated.find(rnd);
      if (it != allocated.end()) {
        CheckBlockDesc(it->second);
        using_low_level_alloc = true;
        LowLevelAlloc::Free(it->second.ptr);
        using_low_level_alloc = false;
        it->second = block_desc;
      } else {
        allocated[rnd] = block_desc;
      }
      break;
    case 1:     // coin came up tails: remove a block
      it = allocated.begin();
      if (it != allocated.end()) {
        CheckBlockDesc(it->second);
        using_low_level_alloc = true;
        LowLevelAlloc::Free(it->second.ptr);
        using_low_level_alloc = false;
        allocated.erase(it);
      }
      break;
    }
  }
  // remove all remaining blocks
  while ((it = allocated.begin()) != allocated.end()) {
    CheckBlockDesc(it->second);
    using_low_level_alloc = true;
    LowLevelAlloc::Free(it->second.ptr);
    using_low_level_alloc = false;
    allocated.erase(it);
  }
  if (use_new_arena) {
    TEST_ASSERT(LowLevelAlloc::DeleteArena(arena));
  }
}

// LowLevelAlloc is designed to be safe to call before main().
static struct BeforeMain {
  BeforeMain() {
    Test(false, false, 50000);
    Test(true, false, 50000);
    Test(true, true, 50000);
  }
} before_main;

}  // namespace
}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

namespace {

// Signals do not exist on Fuchsia, where pthread_sigmask is a no-op.
#if !defined(ABSL_LOW_LEVEL_ALLOC_ASYNC_SIGNAL_SAFE_MISSING) && \
    !defined(__Fuchsia__)
bool IsSignalBlocked(int sig) {
  sigset_t current;
  TEST_ASSERT(pthread_sigmask(SIG_BLOCK, nullptr, &current) == 0);
  return sigismember(&current, sig) == 1;
}

void TestAsyncSignalSafeRestoresMask() {
  std::thread([] {
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    TEST_ASSERT(pthread_sigmask(SIG_BLOCK, &usr1, nullptr) == 0);

    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
#ifdef SIGRTMAX
    const int rtmax = SIGRTMAX;
    sigaddset(&usr2, rtmax);
#endif
    TEST_ASSERT(pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr) == 0);

    TEST_ASSERT(IsSignalBlocked(SIGUSR1));
    TEST_ASSERT(!IsSignalBlocked(SIGUSR2));
#ifdef SIGRTMAX
    TEST_ASSERT(!IsSignalBlocked(rtmax));
#endif

    using absl::base_internal::LowLevelAlloc;
    LowLevelAlloc::Arena *arena =
        LowLevelAlloc::NewArena(LowLevelAlloc::kAsyncSignalSafe);
    TEST_ASSERT(IsSignalBlocked(SIGUSR1));
    TEST_ASSERT(!IsSignalBlocked(SIGUSR2));
#ifdef SIGRTMAX
    TEST_ASSERT(!IsSignalBlocked(rtmax));
#endif

    void *ptr = LowLevelAlloc::AllocWithArena(64, arena);
    TEST_ASSERT(ptr != nullptr);
    TEST_ASSERT(IsSignalBlocked(SIGUSR1));
    TEST_ASSERT(!IsSignalBlocked(SIGUSR2));
#ifdef SIGRTMAX
    TEST_ASSERT(!IsSignalBlocked(rtmax));
#endif

    errno = ENOENT;
    LowLevelAlloc::Free(ptr);
    TEST_ASSERT(errno == ENOENT);
    TEST_ASSERT(IsSignalBlocked(SIGUSR1));
    TEST_ASSERT(!IsSignalBlocked(SIGUSR2));
#ifdef SIGRTMAX
    TEST_ASSERT(!IsSignalBlocked(rtmax));
#endif

    TEST_ASSERT(LowLevelAlloc::DeleteArena(arena));
    TEST_ASSERT(IsSignalBlocked(SIGUSR1));
    TEST_ASSERT(!IsSignalBlocked(SIGUSR2));
#ifdef SIGRTMAX
    TEST_ASSERT(!IsSignalBlocked(rtmax));
#endif
  }).join();
}

#if defined(__GLIBC__) && defined(__linux__) && defined(SYS_rt_sigprocmask) && \
    defined(_NSIG)
// Linux's kernel_sigset_t is an array of `unsigned long` words of total size
// `_NSIG / 8`.
// NOLINTNEXTLINE(google-runtime-int)
using KernelSigsetWord = unsigned long;  // NOLINT(runtime/int)
constexpr size_t kKernelSigsetSize = static_cast<size_t>(_NSIG) / 8;
static_assert(sizeof(sigset_t) >= kKernelSigsetSize,
              "sigset_t smaller than kernel signal mask");
static_assert(kKernelSigsetSize % sizeof(KernelSigsetWord) == 0,
              "kernel sigset size must be a multiple of KernelSigsetWord");

sigset_t KernelSigmask() {
  // Zero-initialize so MSan sees the buffer as initialized after the raw
  // syscall and unused trailing bytes compare equal.
  sigset_t mask = {};
  TEST_ASSERT(syscall(SYS_rt_sigprocmask, SIG_BLOCK, nullptr, &mask,
                      kKernelSigsetSize) == 0);
  return mask;
}

bool SigmasksEqual(const sigset_t &a, const sigset_t &b) {
  return memcmp(&a, &b, kKernelSigsetSize) == 0;
}

// glibc's SIGEV_THREAD timer helper thread blocks SIGTIMER with a raw syscall;
// pthread_sigmask(SIG_SETMASK) cannot restore it.
void TestAsyncSignalSafePreservesSigtimer() {
  std::thread([] {
    // glibc uses the first real-time signal as SIGTIMER (and SIGCANCEL), and
    // newer glibc versions reject it in sigaddset() with EINVAL. Populate a
    // sigset_t buffer using Linux's `unsigned long[]` kernel_sigset_t layout so
    // 32-bit big-endian and 16-byte (MIPS) masks have the right bit order.
    constexpr size_t kBitsPerWord = sizeof(KernelSigsetWord) * 8;
    constexpr size_t kSigIndex = static_cast<size_t>(__SIGRTMIN - 1);
    constexpr size_t kWordIndex = kSigIndex / kBitsPerWord;
    constexpr KernelSigsetWord kSigBit =
        static_cast<KernelSigsetWord>(1) << (kSigIndex % kBitsPerWord);
    KernelSigsetWord sigtimer_words[kKernelSigsetSize /
                                    sizeof(KernelSigsetWord)] = {};
    sigtimer_words[kWordIndex] |= kSigBit;
    sigset_t sigtimer = {};
    memcpy(&sigtimer, sigtimer_words, sizeof(sigtimer_words));

    TEST_ASSERT(syscall(SYS_rt_sigprocmask, SIG_BLOCK, &sigtimer, nullptr,
                        kKernelSigsetSize) == 0);
    const sigset_t before = KernelSigmask();
    KernelSigsetWord before_words[kKernelSigsetSize /
                                  sizeof(KernelSigsetWord)] = {};
    memcpy(before_words, &before, sizeof(before_words));
    TEST_ASSERT((before_words[kWordIndex] & kSigBit) != 0);

    using absl::base_internal::LowLevelAlloc;
    LowLevelAlloc::Arena *arena =
        LowLevelAlloc::NewArena(LowLevelAlloc::kAsyncSignalSafe);
    TEST_ASSERT(SigmasksEqual(KernelSigmask(), before));

    void *ptr = LowLevelAlloc::AllocWithArena(64, arena);
    TEST_ASSERT(ptr != nullptr);
    TEST_ASSERT(SigmasksEqual(KernelSigmask(), before));

    LowLevelAlloc::Free(ptr);
    TEST_ASSERT(SigmasksEqual(KernelSigmask(), before));

    TEST_ASSERT(LowLevelAlloc::DeleteArena(arena));
    TEST_ASSERT(SigmasksEqual(KernelSigmask(), before));
  }).join();
}
#endif  // __GLIBC__ && __linux__ && SYS_rt_sigprocmask && _NSIG
#endif  // !ABSL_LOW_LEVEL_ALLOC_ASYNC_SIGNAL_SAFE_MISSING && !__Fuchsia__

}  // namespace

int main(int argc, char *argv[]) {
  // Most of the test runs in the global constructor of `before_main`.
#if !defined(ABSL_LOW_LEVEL_ALLOC_ASYNC_SIGNAL_SAFE_MISSING) && \
    !defined(__Fuchsia__)
  TestAsyncSignalSafeRestoresMask();
#if defined(__GLIBC__) && defined(__linux__) && defined(SYS_rt_sigprocmask) && \
    defined(_NSIG)
  TestAsyncSignalSafePreservesSigtimer();
#endif
#endif
  printf("PASS\n");
#ifdef __EMSCRIPTEN__
  // clang-format off
// This is JS here. Don't try to format it.
    MAIN_THREAD_EM_ASM({
      if (ENVIRONMENT_IS_WEB) {
        if (typeof TEST_FINISH === 'function') {
          TEST_FINISH($0);
        } else {
          console.error('Attempted to exit with status ' + $0);
          console.error('But TEST_FINSIHED is not a function.');
        }
      }
    }, 0);
// clang-format on
#endif
  return 0;
}
