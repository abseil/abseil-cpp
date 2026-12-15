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

#include <list>
#include <type_traits>
#include <utility>

#include "gtest/gtest.h"

namespace {

using std::is_same_v;

#define PP_STR_IMPL(...) ("" #__VA_ARGS__)
#define PP_STR(...) PP_STR_IMPL(__VA_ARGS__)
#define PP_TWO_PARAMS(a, ...) a __VA_ARGS__
#define PP_PARENS() ()

TEST(PreprocessorTest, IsEmpty) {
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY() == 1);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(.) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, ) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, 0001) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(0001, .) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., .) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , ) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , .) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(, , , , , , ) == 0);

#if 0  // These test cases are known to not work.
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., .) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., ., .) == 0);
  static_assert(ABSL_INTERNAL_PP_IS_EMPTY(., ., ., ) == 0);
#endif
}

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
  extern int x;

  static_assert(
      is_same_v<int ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(), int>);
  static_assert(
      is_same_v<int ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(()), int>);

  static_assert(
      is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int)),
                int(int)>);
  static_assert(
      is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((int))),
                int(int)>);

  static_assert(
      is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int, int)),
                int(int, int)>);
  static_assert(is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              (int, int))),
                          int(int, int)>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), (0u)))),
                unsigned>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), 0u))),
                unsigned>);

  static_assert(is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              int, int, int)),
                          int(int, int, int)>);
  static_assert(is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              (int, int, int))),
                          int(int, int, int)>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), (x), (0u)))),
                unsigned>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), (x), 0u))),
                unsigned>);

  static_assert(is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              int, int, int, int)),
                          int(int, int, int, int)>);
  static_assert(is_same_v<int(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              (int, int, int, int))),
                          int(int, int, int, int)>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), (x), (x), (0u)))),
                unsigned>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    ((x), (x), (x), 0u))),
                unsigned>);

  static_assert(
      is_same_v<ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int), int>);
  static_assert(
      is_same_v<ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int(int)),
                int(int)>);
  static_assert(
      is_same_v<ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(int(int, int)),
                int(int, int)>);
  static_assert(
      is_same_v<ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((int(int))),
                int(int)>);
  static_assert(is_same_v<ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                              (int(int, int))),
                          int(int, int)>);
  static_assert(
      is_same_v<std::conditional_t<
                    false, ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                               char, int)>,
                int>);
  static_assert(
      is_same_v<std::conditional_t<
                    false, ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                               (char, int))>,
                int>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    (const int&)(0, 0))),
                const int&>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    (const int&)(0, 0), 0)),
                int>);
  static_assert(
      is_same_v<decltype(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                    (*std::declval<std::list<int*>::iterator>())[0])),
                int&>);
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedDoesNotInvokeKeptMacros) {
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (PP_TWO_PARAMS)(a))),
               "(PP_TWO_PARAMS)(a)");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a) + PP_PARENS)),
      "(a) + PP_PARENS");
}

TEST(PreprocessorTest, UnparenthesizeIfParenthesizedKeepsEmptyCalls) {
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED((a)(), ())),
      "(a)(), ()");
}

TEST(PreprocessorTest,
     UnparenthesizeIfParenthesizedKeepsMacroNameThatNeedsArguments) {
#if defined(_MSC_VER) && (!defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL)
  GTEST_SKIP() << "MSVC's traditional preprocessor does not support this.";
#else
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(PP_TWO_PARAMS)),
      "PP_TWO_PARAMS");
  EXPECT_STREQ(
      PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(a PP_TWO_PARAMS)),
      "a PP_TWO_PARAMS");
  EXPECT_STREQ(PP_STR(ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(
                   (a) + PP_TWO_PARAMS)),
               "(a) + PP_TWO_PARAMS");
#endif
}

}  // namespace
