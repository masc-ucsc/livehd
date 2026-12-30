// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "shared_list.hpp"

using livehd::Shared_list;

TEST(SharedList, CopiesAreOneListUntilOneChanges) {
  Shared_list<std::string> list{"a", "b"};
  auto copy = list;
  EXPECT_EQ(&copy.front(), &list.front());
  EXPECT_TRUE(copy.shares(list));

  copy.edit()[1] = "c";
  EXPECT_FALSE(copy.shares(list));
  EXPECT_EQ(list, (std::vector<std::string>{"a", "b"}));
  EXPECT_EQ(copy, (std::vector<std::string>{"a", "c"}));

  copy = list;
  copy.push_back("d");
  EXPECT_EQ(list.size(), 2U);
  EXPECT_EQ(copy, (std::vector<std::string>{"a", "b", "d"}));

  copy = list;
  copy.clear();
  EXPECT_TRUE(copy.empty());
  EXPECT_EQ(list.size(), 2U);
}

TEST(SharedList, TheOnlyOwnerChangesInPlace) {
  Shared_list<int> list{1, 2, 3};
  const auto* items = &list.front();
  {
    const auto copy = list;
    EXPECT_EQ(&copy.front(), items);
  }
  list.edit()[0] = 4;
  EXPECT_EQ(&list.front(), items);
  EXPECT_EQ(list[0], 4);
}

TEST(SharedList, ReadsLikeAConstVector) {
  const Shared_list<int> empty;
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(empty.begin(), empty.end());
  EXPECT_EQ(empty, Shared_list<int>(std::vector<int>{}));

  const Shared_list<int> list{1, 2, 3};
  const std::vector<int>& items = list;
  EXPECT_EQ(&items, &list.get());
  int sum = 0;
  for (const auto item : list) {
    sum += item;
  }
  EXPECT_EQ(sum, 6);
  EXPECT_EQ(list.at(1), 2);
  EXPECT_EQ(list.back(), 3);
  EXPECT_EQ(list, (Shared_list<int>{1, 2, 3}));
  EXPECT_NE(list, (Shared_list<int>{1, 2}));
}
