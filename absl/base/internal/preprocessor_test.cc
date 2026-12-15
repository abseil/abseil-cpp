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

#include "absl/base/internal/preprocessor.h"

#include <utility>

#include "gtest/gtest.h"

namespace {

#define PP_STR_IMPL(...) ("" #__VA_ARGS__)
#define PP_STR(...) PP_STR_IMPL(__VA_ARGS__)
#define PP_TWO_PARAMS(a, ...) a __VA_ARGS__
#define PP_PARENS() ()

static_assert(ABSL_INTERNAL_PP_IS_EMPTY() == 1);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(.) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, ) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, 0001) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(0001, .) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., .) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , ) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , .) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , , , , ) == 0);

#if 0  // These test cases are known not to work.
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., .) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., ., .) == 0);
static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., ., ) == 0);
#endif

TEST(PreprocessorTest, Concat) {
  EXPECT_EQ(ABSL_INTERNAL_PP_CONCAT(4, 2), 42);
  EXPECT_EQ(ABSL_INTERNAL_PP_CONCAT(4, ABSL_INTERNAL_PP_REM(2)), 42);
}

TEST(PreprocessorTest, Eat) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_EAT()), "");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_EAT(a, (b))), "");
}

TEST(PreprocessorTest, Rem) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_REM()), "");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_REM(a, (b))), "a, (b)");
}

TEST(PreprocessorTest, ArgSelection) {
  EXPECT_EQ(ABSL_INTERNAL_PP_ARG_3(1, 2, 3, 4), 3);
  EXPECT_EQ(ABSL_INTERNAL_PP_ARG_5(1, 2, 3, 4, 5, 6), 5);
  EXPECT_EQ(ABSL_INTERNAL_PP_GET_ARG_5((1, 2, 3, 4, 5, 6)), 5);
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedRemovesParentheses) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(())),
               "");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a))),
               "a");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a b))),
               "a b");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((*a))),
               "*a");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a(b)))),
               "a(b)");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedRemovesOnlyOuterLayer) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(((a)))),
               "(a)");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(((a), (b)))),
      "(a), (b)");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsCommasInParentheses) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a, b))),
               "a, b");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a, b, c, d))),
      "a, b, c, d");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a<b, c> d))),
      "a<b, c> d");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsUnparenthesizedInput) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED()), "");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a)),
               "a");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a b)),
               "a b");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a(b))),
               "a(b)");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a, b)),
               "a, b");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a, (b))),
               "a, (b)");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsPartialParentheses) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a) + b)),
      "(a) + b");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((*a)[b])),
      "(*a)[b]");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a)(b))),
               "(a)(b)");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a), b)),
               "(a), b");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a), (b))),
      "(a), (b)");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a)(b), c)),
      "(a)(b), c");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsFourArguments) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + b, c, d, e)),
               "(a) + b, c, d, e");
}

// See `IsEmptyIsZeroForFormerMarkers`.
TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsFormerMarkers) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + b, c, 1010101 + 1, d)),
               "(a) + b, c, 1010101 + 1, d");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + b, c, 0001_ + 1, d)),
               "(a) + b, c, 0001_ + 1, d");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + b, c, 0001_MAGIC_TOKEN + 1, d)),
               "(a) + b, c, 0001_MAGIC_TOKEN + 1, d");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedDoesNotInvokeKeptMacros) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (PP_TWO_PARAMS)(a))),
               "(PP_TWO_PARAMS)(a)");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a) + PP_PARENS)),
      "(a) + PP_PARENS");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedWorksInDeclarations) {
  ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((std::pair<int, int> a)) = {
      1, 2};
  ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int b) = 3;
  EXPECT_EQ(a.second, 2);
  EXPECT_EQ(b, 3);
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsEmptyCalls) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a)(), ())),
      "(a)(), ()");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsThreeArguments) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a, b, c)),
      "a, b, c");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a), b, c)),
      "(a), b, c");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a), (b), (c))),
      "(a), (b), (c)");
}

TEST(PreprocessorTest,
     UnparenthesizeIfParenthesizedKeepsThirdArgumentStartingWithOperator) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a, b, -1, d)),
      "a, b, -1, d");
}

TEST(PreprocessorTest,
     UnparenthesizeIfParenthesizedKeepsMacroNameThatNeedsArguments) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(PP_TWO_PARAMS)),
      "PP_TWO_PARAMS");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a PP_TWO_PARAMS)),
      "a PP_TWO_PARAMS");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + PP_TWO_PARAMS)),
               "(a) + PP_TWO_PARAMS");
}

// See `IsEmptyIsZeroForMarker`.
TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsMarker) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + b, c, 0001 + 1, d)),
               "(a) + b, c, 0001 + 1, d");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a)(), 01 + b, 00, d)),
               "(a)(), 01 + b, 00, d");
}

}  // namespace
