// Copyright 2022 The Abseil Authors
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

#include "absl/crc/internal/crc_cord_state.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/crc/crc32c.h"

namespace {

TEST(CrcCordState, Default) {
  absl::crc_internal::CrcCordState state;
  EXPECT_TRUE(state.IsNormalized());
  EXPECT_EQ(state.Checksum(), absl::crc32c_t{0});
  state.Normalize();
  EXPECT_EQ(state.Checksum(), absl::crc32c_t{0});
}

TEST(CrcCordState, DefaultSharesEmptyRepAndDetachesOnMutation) {
  absl::crc_internal::CrcCordState a;
  absl::crc_internal::CrcCordState b;
  const absl::crc_internal::CrcCordState::Rep* empty_rep = &a.rep();
  EXPECT_EQ(&b.rep(), empty_rep);

  auto* rep = a.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));
  EXPECT_NE(&a.rep(), empty_rep);
  EXPECT_EQ(&b.rep(), empty_rep);
  EXPECT_EQ(a.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(b.Checksum(), absl::crc32c_t{0});

  b.Poison();
  EXPECT_NE(&b.rep(), empty_rep);
  EXPECT_NE(b.Checksum(), absl::crc32c_t{0});

  absl::crc_internal::CrcCordState c;
  EXPECT_EQ(&c.rep(), empty_rep);
  EXPECT_EQ(c.Checksum(), absl::crc32c_t{0});
}

TEST(CrcCordState, ConcurrentDefaultConstructCopyMoveAndMutate) {
  constexpr int kNumThreads = 8;
  constexpr int kIterations = 1000;
  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([t]() {
      for (int i = 0; i < kIterations; ++i) {
        absl::crc_internal::CrcCordState a;
        absl::crc_internal::CrcCordState b = a;
        absl::crc_internal::CrcCordState c = std::move(b);
        EXPECT_EQ(a.Checksum(), absl::crc32c_t{0});
        EXPECT_EQ(c.Checksum(), absl::crc32c_t{0});

        absl::crc_internal::CrcCordState::Rep* rep = c.mutable_rep();
        const absl::crc32c_t crc{
            static_cast<uint32_t>(t * kIterations + i + 1)};
        rep->prefix_crc.push_back(
            absl::crc_internal::CrcCordState::PrefixCrc(100, crc));
        EXPECT_EQ(c.Checksum(), crc);
        EXPECT_EQ(a.Checksum(), absl::crc32c_t{0});

        c = absl::crc_internal::CrcCordState();
        EXPECT_EQ(c.Checksum(), absl::crc32c_t{0});
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

TEST(CrcCordState, Normalize) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(2000, absl::crc32c_t{2000}));
  rep->removed_prefix =
      absl::crc_internal::CrcCordState::PrefixCrc(500, absl::crc32c_t{500});

  // The removed_prefix means state is not normalized.
  EXPECT_FALSE(state.IsNormalized());

  absl::crc32c_t crc = state.Checksum();
  state.Normalize();
  EXPECT_TRUE(state.IsNormalized());

  // The checksum should not change as a result of calling Normalize().
  EXPECT_EQ(state.Checksum(), crc);
  EXPECT_EQ(rep->removed_prefix.length, 0);
}

TEST(CrcCordState, Copy) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState copy = state;

  EXPECT_EQ(state.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(copy.Checksum(), absl::crc32c_t{1000});
}

TEST(CrcCordState, UnsharedSelfCopy) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  const absl::crc_internal::CrcCordState& ref = state;
  state = ref;

  EXPECT_EQ(state.Checksum(), absl::crc32c_t{1000});
}

TEST(CrcCordState, Move) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState moved = std::move(state);
  EXPECT_EQ(moved.Checksum(), absl::crc32c_t{1000});
}

TEST(CrcCordState, UnsharedSelfMove) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState& ref = state;
  state = std::move(ref);

  EXPECT_EQ(state.Checksum(), absl::crc32c_t{1000});
}

TEST(CrcCordState, PoisonDefault) {
  absl::crc_internal::CrcCordState state;
  state.Poison();
  EXPECT_NE(state.Checksum(), absl::crc32c_t{0});
}

TEST(CrcCordState, PoisonData) {
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(2000, absl::crc32c_t{2000}));
  rep->removed_prefix =
      absl::crc_internal::CrcCordState::PrefixCrc(500, absl::crc32c_t{500});

  absl::crc32c_t crc = state.Checksum();
  state.Poison();
  EXPECT_NE(state.Checksum(), crc);
}

}  // namespace
