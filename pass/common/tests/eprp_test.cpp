
// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <format>
#include <iostream>

#include "absl/base/dynamic_annotations.h"
#include "absl/base/macros.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "gtest/gtest.h"

// Fake lgraph class for testing
class Lgraph {
public:
  int id;

  Lgraph() {
    static int conta = 0;
    id = conta++;
  };
};

#include "eprp.hpp"

static bool is_equal_called = false;

class test1 {
public:
  static void files2(Eprp_var& var) {
    auto files = var.get("nofiles");

    for (const auto& v : absl::StrSplit(files, ',')) {
      std::print(" {}", v);
    }
    std::cout << "\n";

    std::vector<std::string> svector;
    for (const auto s : absl::StrSplit(files, ',')) {
      svector.emplace_back(s);
    }
    EXPECT_EQ(svector.size(), size_t{4});

    EXPECT_EQ(svector[0], "g3xx");
    EXPECT_EQ(svector[1], "./f1/f1.v");
    EXPECT_EQ(svector[2], "xotato/../bar.prp");
    EXPECT_EQ(svector[3], "potato/bar.v");
  }

  static void foo(Eprp_var& var) {
    std::cout << "test1.foo";
    for (const auto& v : var.dict) {
      std::print(" {}:{}", v.first, v.second);
    }
    std::cout << " ::";
    I(var.graphs.empty());
    std::cout << "\n";

    var.add("test1_foo", "field1");
    EXPECT_EQ(var.get("test1_foo"), "field1");
  }

  static void is_equal(Eprp_var& var) {
    EXPECT_EQ(var.get("test1_foo"), "field1");

    EXPECT_EQ(var.get("lgdb"), var.get("check1"));

    EXPECT_NE(var.get("lgdb"), "");

    std::print("var.get = {}\n", var.get("nofield2"));

    EXPECT_EQ(var.get("nofield"), "");

    is_equal_called = true;
  }
  static void pass(Eprp_var& var) {
    (void)var;
    std::cout << "pass called\n";
  }
};

class test2 {
public:
  static void bar(Eprp_var& var) {
    std::cout << "test1.foo";
    for (const auto& v : var.dict) {
      std::print(" {}:{}", v.first, v.second);
    }
    std::cout << " ::";
    I(var.graphs.empty());
    std::cout << "\n";

    var.add("test2_bar", "field2");
  }
};

class Eprp_test : public ::testing::Test {
public:
protected:
  Eprp eprp;
  void SetUp() override {
    Eprp_method m1("test1.xyz.generate", "Generate a random test/method call to foo", &test1::foo);
    m1.add_label_required("lgdb", "lgraph directory");
    m1.add_label_optional("graph_name", "another super duper attribute");

    EXPECT_TRUE(m1.has_label("graph_name"));
    EXPECT_FALSE(m1.has_label("graph_name_not_there"));

    Eprp_var var;

    auto [ok1, txt1] = m1.check_labels(var);
    EXPECT_TRUE(ok1);
    EXPECT_FALSE(txt1.empty());

    var.add("lgdb", "potato");
    auto [ok2, txt2] = m1.check_labels(var);

    EXPECT_FALSE(ok2);
    EXPECT_TRUE(txt2.empty());

    Eprp_method m2("test1.fff.test", "fff::is_equal call", &test1::is_equal);
    m2.add_label_optional("lgdb", "lgraph directory", "lgdb");
    m2.add_label_optional("check1", "check1 super duper attribute", "lgdb");
    m2.add_label_required("check2", "check2 super duper attribute");

    Eprp_method m3("test1.pass", "pass value through", &test1::pass);
    m3.add_label_required("check1", "check1 super duper attribute");
    m3.add_label_required("check2", "check2 super duper attribute");

    eprp.register_method(m1);
    eprp.register_method(m2);
    eprp.register_method(m3);
  }
};

class Eprp_files : public ::testing::Test {
public:
protected:
  Eprp eprp;
  void SetUp() override {
    Eprp_method m1("test1.files2", "Generate a random test/method call to foo", &test1::files2);
    m1.add_label_required("nofiles", "list of files");

    eprp.register_method(m1);
  }
};

TEST_F(Eprp_files, RunMethodFiles) {
  Eprp_var var;
  eprp.run_method_now("test1.files2", var,
                      {
                          {"nofiles", "g3xx,./f1/f1.v,xotato/../bar.prp,potato/bar.v"}
  });
}

// The old `cmd … |> cmd2 …` pipe text is gone; chain run_method_now calls on
// a shared var instead, which is exactly what the lhd kernel does.
TEST_F(Eprp_test, RunMethodPipe) {
  is_equal_called = false;
  Eprp_var var;
  eprp.run_method_now("test1.xyz.generate", var,
                      {
                          {      "lgdb", "./lgdb"},
                          {"graph_name", "chacha"}
  });
  eprp.run_method_now("test1.fff.test", var,
                      {
                          {"check2",   "jeje"},
                          {  "lgdb", "potato"},
                          {"check1", "potato"}
  });
  EXPECT_TRUE(is_equal_called);

  is_equal_called = false;
  Eprp_var var2;
  eprp.run_method_now("test1.pass", var2,
                      {
                          {"test1_foo", "field1"},
                          {   "check2", "chacha"},
                          {   "check1",   "lgdb"}
  });
  eprp.run_method_now("test1.fff.test", var2,
                      {
                          {"check2", "not_used"}
  });
  EXPECT_TRUE(is_equal_called);
}
