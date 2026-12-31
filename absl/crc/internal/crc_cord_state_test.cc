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

#include <utility>

#include "gtest/gtest.h"
#include "absl/crc/crc32c.h"

namespace {

TEST(CrcCordState, Default) {
  absl::crc_internal::CrcCordState state;
  const absl::crc_internal::CrcCordState::Rep* empty_rep = &state.rep();
  EXPECT_TRUE(state.IsNormalized());
  EXPECT_EQ(state.Checksum(), absl::crc32c_t{0});
  state.Normalize();
  EXPECT_EQ(&state.rep(), empty_rep);
  EXPECT_EQ(state.Checksum(), absl::crc32c_t{0});
}

TEST(CrcCordState, DefaultSharesEmptyRepAndDetachesOnMutation) {
  absl::crc_internal::CrcCordState a;
  absl::crc_internal::CrcCordState b;
  const absl::crc_internal::CrcCordState::Rep* empty_rep = &a.rep();
  EXPECT_EQ(&b.rep(), empty_rep);

  absl::crc_internal::CrcCordState::Rep* rep = a.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));
  EXPECT_NE(&a.rep(), empty_rep);
  EXPECT_EQ(a.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(b.Checksum(), absl::crc32c_t{0});
}

TEST(CrcCordState, CopyAndAssignEmptyStatesShareEmptyRep) {
  absl::crc_internal::CrcCordState empty;
  const absl::crc_internal::CrcCordState::Rep* empty_rep = &empty.rep();

  absl::crc_internal::CrcCordState non_empty;
  non_empty.mutable_rep()->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState copy = empty;
  EXPECT_EQ(&copy.rep(), empty_rep);

  copy = non_empty;
  EXPECT_EQ(&copy.rep(), &non_empty.rep());

  copy = empty;
  EXPECT_EQ(&copy.rep(), empty_rep);
}

TEST(CrcCordState, SharedNonEmptyStateDetachesOnMutationAndReusesWhenUnique) {
  absl::crc_internal::CrcCordState orig;
  absl::crc_internal::CrcCordState::Rep* orig_rep = orig.mutable_rep();
  orig_rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState copy = orig;
  EXPECT_EQ(&copy.rep(), orig_rep);

  absl::crc_internal::CrcCordState::Rep* copy_rep = copy.mutable_rep();
  EXPECT_NE(copy_rep, orig_rep);
  EXPECT_EQ(copy.Checksum(), absl::crc32c_t{1000});
  copy_rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(2000, absl::crc32c_t{2000}));

  EXPECT_EQ(orig.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(orig.mutable_rep(), orig_rep);
  EXPECT_EQ(copy.Checksum(), absl::crc32c_t{2000});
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
  const absl::crc_internal::CrcCordState empty;
  absl::crc_internal::CrcCordState state;
  auto* rep = state.mutable_rep();
  rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState moved = std::move(state);
  EXPECT_EQ(moved.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(&state.rep(), &empty.rep());  // NOLINT(bugprone-use-after-move)
}

TEST(CrcCordState, MoveAssign) {
  const absl::crc_internal::CrcCordState empty;
  absl::crc_internal::CrcCordState src;
  absl::crc_internal::CrcCordState::Rep* src_rep = src.mutable_rep();
  src_rep->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(1000, absl::crc32c_t{1000}));

  absl::crc_internal::CrcCordState dst;
  dst.mutable_rep()->prefix_crc.push_back(
      absl::crc_internal::CrcCordState::PrefixCrc(500, absl::crc32c_t{500}));

  dst = std::move(src);
  EXPECT_EQ(dst.mutable_rep(), src_rep);
  EXPECT_EQ(dst.Checksum(), absl::crc32c_t{1000});
  EXPECT_EQ(&src.rep(), &empty.rep());  // NOLINT(bugprone-use-after-move)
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
  const absl::crc_internal::CrcCordState::Rep* empty_rep = &state.rep();
  state.Poison();
  EXPECT_NE(&state.rep(), empty_rep);
  EXPECT_NE(state.Checksum(), absl::crc32c_t{0});

  const absl::crc_internal::CrcCordState fresh;
  EXPECT_EQ(fresh.Checksum(), absl::crc32c_t{0});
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

TEST(CrcCordState, PrefixCrcListFrontEraseCompactionCopyAndMove) {
  using PrefixCrc = absl::crc_internal::CrcCordState::PrefixCrc;
  using PrefixCrcList = absl::crc_internal::CrcCordState::PrefixCrcList;

  PrefixCrcList list;
  EXPECT_TRUE(list.empty());
  EXPECT_EQ(list.size(), 0);

  // Push elements and exercise O(1) front erase and periodic front compaction.
  for (size_t i = 0; i < 64; ++i) {
    list.emplace_back((i + 1) * 10, absl::crc32c_t{static_cast<uint32_t>(i)});
  }
  EXPECT_EQ(list.size(), 64);
  EXPECT_EQ(list[0].length, 10);
  EXPECT_EQ(list.back().length, 640);

  // Partial front erase advances head_ without shifting.
  auto it = list.erase(list.begin(), list.begin() + 40);
  EXPECT_EQ(it, list.begin());
  EXPECT_EQ(list.size(), 24);
  EXPECT_EQ(list[0].length, 410);
  EXPECT_EQ(list.back().length, 640);

  // Alternating push_back + front erase triggers compaction when full with
  // size() <= capacity() / 2.
  for (size_t i = 64; i < 200; ++i) {
    list.push_back(
        PrefixCrc((i + 1) * 10, absl::crc32c_t{static_cast<uint32_t>(i)}));
    list.erase(list.begin(), list.begin() + 1);
  }
  EXPECT_EQ(list.size(), 24);
  EXPECT_EQ(list[0].length, 1770);
  EXPECT_EQ(list.back().length, 2000);

  // Non-front (suffix) erase.
  list.erase(list.begin() + 20, list.end());
  EXPECT_EQ(list.size(), 20);
  EXPECT_EQ(list.back().length, 1960);

  // Copy constructor and copy assignment preserve live slice only.
  PrefixCrcList copied(list);
  EXPECT_EQ(copied.size(), list.size());
  for (size_t i = 0; i < list.size(); ++i) {
    EXPECT_EQ(copied[i].length, list[i].length);
    EXPECT_EQ(copied[i].crc, list[i].crc);
  }
  PrefixCrcList copy_assigned;
  copy_assigned.emplace_back(1, absl::crc32c_t{1});
  copy_assigned = list;
  EXPECT_EQ(copy_assigned.size(), list.size());
  EXPECT_EQ(copy_assigned[0].length, list[0].length);
  EXPECT_EQ(copy_assigned.back().length, list.back().length);

  // Move constructor and move assignment leave moved-from list empty & valid.
  PrefixCrcList move_src(list);
  move_src.erase(move_src.begin(), move_src.begin() + 5);
  PrefixCrcList moved(std::move(move_src));
  EXPECT_TRUE(move_src.empty());  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(move_src.size(), 0);  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(moved.size(), 15);
  EXPECT_EQ(moved[0].length, list[5].length);

  PrefixCrcList move_assigned;
  move_assigned = std::move(moved);
  EXPECT_TRUE(moved.empty());  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(moved.size(), 0);  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(move_assigned.size(), 15);
  EXPECT_EQ(move_assigned[0].length, list[5].length);

  // assign() resets head_ and replaces contents.
  move_assigned.assign(list.begin() + 2, list.begin() + 6);
  EXPECT_EQ(move_assigned.size(), 4);
  EXPECT_EQ(move_assigned[0].length, list[2].length);
  EXPECT_EQ(move_assigned.back().length, list[5].length);

  // Full front erase empties the list and allows reuse.
  move_assigned.erase(move_assigned.begin(), move_assigned.end());
  EXPECT_TRUE(move_assigned.empty());
  EXPECT_EQ(move_assigned.size(), 0);
  move_assigned.emplace_back(42, absl::crc32c_t{7});
  EXPECT_EQ(move_assigned.size(), 1);
  EXPECT_EQ(move_assigned[0].length, 42);
}

}  // namespace
