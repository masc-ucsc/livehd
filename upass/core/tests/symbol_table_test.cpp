
// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "symbol_table.hpp"

#include "bundle.hpp"
#include "call_resolver.hpp"
#include "decl_facts.hpp"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "literal_kind.hpp"
#include "lrand.hpp"

// Dlop no longer defines operator==; same_repr is the structural-identity
// check (including matching unknowns), which is what these tests actually
// want. Wrap it so EXPECT_TRUE prints something readable on mismatch.
#define EXPECT_DLOP_EQ(lhs, rhs) EXPECT_TRUE((lhs).same_repr(*(rhs))) << "  lhs: " << (lhs).to_pyrope() << "\n  rhs: " << (rhs)->to_pyrope()

class Symbol_table_test : public ::testing::Test {
protected:
  void SetUp() override {}

  void TearDown() override {}
};

TEST_F(Symbol_table_test, trivial_constants) {
  Symbol_table st;

  st.function_scope("myfunc");

  {
    EXPECT_FALSE(st.has_trivial("foo"));
    EXPECT_FALSE(st.has_bundle("foo"));
    auto ok = st.var("foo");
    EXPECT_TRUE(ok);
    EXPECT_TRUE(st.has_trivial("foo"));
    EXPECT_FALSE(st.has_bundle("foo.bar"));
  }

  {
    auto ok = st.set("foo", Dlop::create_integer(1));
    EXPECT_TRUE(ok);

    EXPECT_TRUE(st.has_trivial("foo"));
    EXPECT_TRUE(st.has_bundle("foo"));

    EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(1));
  }

  {
    auto ok = st.set("foo", Dlop::create_integer(2));
    EXPECT_TRUE(ok);

    EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(2));
  }

  auto out = st.leave_scope();

  EXPECT_TRUE(out == nullptr);
}

TEST_F(Symbol_table_test, recursion) {
  Symbol_table st;

  //------------------------------------------
  st.function_scope("myfunc");

  EXPECT_FALSE(st.has_trivial("foo"));
  auto ok = st.var("foo");
  EXPECT_TRUE(ok);
  EXPECT_TRUE(st.has_trivial("foo"));

  auto ok1 = st.set("foo", Dlop::create_integer(1));
  EXPECT_TRUE(ok1);
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(1));

  //------------------------------------------
  // 2b/B: reads cross the Function barrier (the outer frame's `foo` is
  // VISIBLE here as a captured read) but it is not writable — a fresh
  // `var` shadows it for this frame.
  st.function_scope("myfunc");
  EXPECT_TRUE(st.has_trivial("foo"));
  auto ok2 = st.var("foo");
  EXPECT_TRUE(ok2);
  EXPECT_TRUE(st.has_trivial("foo"));

  auto ok3 = st.set("foo", Dlop::create_integer(2));
  EXPECT_TRUE(ok3);
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(2));

  //------------------------------------------
  st.function_scope("other_call");
  EXPECT_TRUE(st.has_trivial("foo"));  // 2b/B read-through
  auto ok4 = st.var("foo");
  EXPECT_TRUE(ok4);
  EXPECT_TRUE(st.has_trivial("foo"));

  auto ok5 = st.set("foo", Dlop::create_integer(3));
  EXPECT_TRUE(ok5);
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(3));

  //------------------------------------------
  st.function_scope("myfunc");
  EXPECT_TRUE(st.has_trivial("foo"));  // 2b/B read-through
  auto ok6 = st.var("foo");
  EXPECT_TRUE(ok6);
  EXPECT_TRUE(st.has_trivial("foo"));

  auto ok7 = st.set("foo", Dlop::create_integer(4));
  EXPECT_TRUE(ok7);
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(4));

  //------------------------------------------
  st.leave_scope();
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(3));

  st.leave_scope();
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(2));

  st.leave_scope();
  EXPECT_DLOP_EQ(st.get_trivial("foo"), Dlop::create_integer(1));
}

TEST_F(Symbol_table_test, ordered_check) {
  Symbol_table st;

  st.function_scope("my function with spaces and very log name");

  // Post-bundle_sorted refactor (PR3): ":N:name" is no longer accepted;
  // named entries are stored by their bare name, unnamed entries by their
  // bare decimal index. Decision 1: positional access on named slots
  // (`tup.0` → first-by-position) is no longer supported.
  st.set("foo.bar", Dlop::create_integer(1));
  st.set("foo.xxx", Dlop::create_integer(2));
  st.set("foo.2", Dlop::create_integer(3));
  st.set("foo.99", Dlop::create_integer(4));

  auto bundle = st.get_bundle("foo");
  bundle->dump();

  // Named access — name-only.
  EXPECT_DLOP_EQ(bundle->get_trivial(bundle_path::of_string("bar")), Dlop::create_integer(1));
  EXPECT_DLOP_EQ(bundle->get_trivial(bundle_path::of_string("xxx")), Dlop::create_integer(2));
  // Unnamed access by decimal index — entries stored at their position-key.
  EXPECT_DLOP_EQ(bundle->get_trivial(bundle_path::of_string("2")), Dlop::create_integer(3));
  EXPECT_DLOP_EQ(bundle->get_trivial(bundle_path::of_string("99")), Dlop::create_integer(4));
  // Decision 1: "0" no longer aliases the first named slot.
  EXPECT_FALSE(bundle->has_trivial(bundle_path::of_string("0")));

  // Copy-on-write field stores (Pyrope value semantics — `p2 = p1` copies):
  // a dotted st.set un-shares the varmap slot when the bundle pointer is
  // held elsewhere, so a previously fetched shared_ptr no longer observes
  // later ST writes. Re-fetch after each mutation batch.
  st.set("foo.bar", Dlop::create_integer(4));  // replace stored "bar"
  bundle = st.get_bundle("foo");
  EXPECT_DLOP_EQ(bundle->get_trivial(bundle_path::of_string("bar")), Dlop::create_integer(4));

  st.leave_scope();
}

// bundle_flat_storage Phase 1 — Canonical_less comparator semantics.
TEST_F(Symbol_table_test, canonical_less_segment_category) {
  Bundle::Canonical_less less;

  // attrs first
  EXPECT_TRUE(less("__bits", "a"));
  EXPECT_FALSE(less("a", "__bits"));

  // named before unnamed
  EXPECT_TRUE(less("a", "0"));
  EXPECT_FALSE(less("0", "a"));

  // attrs first vs unnamed
  EXPECT_TRUE(less("__bits", "0"));
  EXPECT_FALSE(less("0", "__bits"));
}

TEST_F(Symbol_table_test, canonical_less_numeric_within_unnamed) {
  Bundle::Canonical_less less;

  // numeric, not lex: "2" < "10"
  EXPECT_TRUE(less("2", "10"));
  EXPECT_FALSE(less("10", "2"));

  // and at nested depth
  EXPECT_TRUE(less("a.2", "a.10"));
  EXPECT_FALSE(less("a.10", "a.2"));
}

TEST_F(Symbol_table_test, canonical_less_alpha_within_named) {
  Bundle::Canonical_less less;

  EXPECT_TRUE(less("alpha", "beta"));
  EXPECT_FALSE(less("beta", "alpha"));
  EXPECT_TRUE(less("a.foo", "a.zzz"));
  EXPECT_FALSE(less("a.zzz", "a.foo"));
}

TEST_F(Symbol_table_test, canonical_less_prefix_orders_first) {
  Bundle::Canonical_less less;

  // shorter prefix sorts before its extensions at the same level
  EXPECT_TRUE(less("a", "a.b"));
  EXPECT_FALSE(less("a.b", "a"));
}

TEST_F(Symbol_table_test, canonical_less_attrs_within_named_subtree) {
  Bundle::Canonical_less less;

  // a.__bits sorts before a.0, a.foo (attrs first within level)
  EXPECT_TRUE(less("a.__bits", "a.foo"));
  EXPECT_TRUE(less("a.__bits", "a.0"));
  EXPECT_FALSE(less("a.foo", "a.__bits"));
}

TEST_F(Symbol_table_test, canonical_less_strict_weak_ordering) {
  Bundle::Canonical_less less;

  // irreflexive
  EXPECT_FALSE(less("a", "a"));
  EXPECT_FALSE(less("a.b.0", "a.b.0"));

  // antisymmetric on a sample
  for (auto k1 : {"__bits", "a", "a.0", "a.10", "a.2", "a.__bits", "a.b.0", "b", "0", "10", "2"}) {
    for (auto k2 : {"__bits", "a", "a.0", "a.10", "a.2", "a.__bits", "a.b.0", "b", "0", "10", "2"}) {
      if (less(k1, k2)) {
        EXPECT_FALSE(less(k2, k1)) << k1 << " vs " << k2;
      }
    }
  }
}

// bundle_flat_storage Phase 1 — Top_level_entry collapse rule.
TEST_F(Symbol_table_test, top_levels_collapse_and_has_leafs) {
  auto bundle = std::make_shared<Bundle>("tlcollapse");

  // scalar 'a', single-named-sub 'f.foo', multi-unnamed 'x.0' + 'x.1'.
  bundle->set(bundle_path::of_string("a"), *Dlop::create_integer(3));
  bundle->set(bundle_path::of_string("f.foo"), *Dlop::create_integer(44));
  bundle->set(bundle_path::of_string("x.0"), *Dlop::create_integer(10));
  bundle->set(bundle_path::of_string("x.1"), *Dlop::create_integer(20));

  auto tls = bundle->top_levels();
  ASSERT_EQ(tls.size(), 3u);

  // canonical order: named alphabetical first
  auto it = tls.begin();
  EXPECT_EQ(it->name, "a");
  EXPECT_EQ(it->pos, -1);
  EXPECT_EQ(it->leaf_count, 1u);
  EXPECT_FALSE(it->has_leafs);
  EXPECT_TRUE(it->scalar.same_repr(*Dlop::create_integer(3)));

  ++it;
  EXPECT_EQ(it->name, "f");
  EXPECT_EQ(it->leaf_count, 1u);
  EXPECT_TRUE(it->has_leafs);
  EXPECT_TRUE(it->scalar.same_repr(*Dlop::create_integer(44)));

  ++it;
  EXPECT_EQ(it->name, "x");
  EXPECT_EQ(it->leaf_count, 2u);
  EXPECT_TRUE(it->has_leafs);
  EXPECT_TRUE(it->scalar.is_invalid());
}

TEST_F(Symbol_table_test, top_levels_named_and_unnamed_orthogonal) {
  auto bundle = std::make_shared<Bundle>("orthogonal");

  bundle->set(bundle_path::of_string("b"), *Dlop::create_integer(3));
  bundle->set(bundle_path::of_string("0"), *Dlop::create_integer(0));

  auto tls = bundle->top_levels();
  ASSERT_EQ(tls.size(), 2u);

  // canonical order: named ('b') before unnamed ('0')
  auto it = tls.begin();
  EXPECT_EQ(it->name, "b");
  EXPECT_EQ(it->pos, -1);
  EXPECT_TRUE(it->scalar.same_repr(*Dlop::create_integer(3)));

  ++it;
  EXPECT_EQ(it->pos, 0);
  EXPECT_TRUE(it->name.empty());
  EXPECT_TRUE(it->scalar.same_repr(*Dlop::create_integer(0)));

  EXPECT_TRUE(bundle->has_top_named("b"));
  EXPECT_FALSE(bundle->has_top_named("a"));
  EXPECT_TRUE(bundle->has_top_unnamed(0));
  EXPECT_FALSE(bundle->has_top_unnamed(1));
}

TEST_F(Symbol_table_test, entries_view_skips_attrs) {
  auto bundle = std::make_shared<Bundle>("attrs_skip");

  bundle->set(bundle_path::of_string("a"), *Dlop::create_integer(3));
  bundle->set_attr("a", "bits", *Dlop::create_integer(8));
  bundle->set(bundle_path::of_string("b"), *Dlop::create_integer(5));

  auto all = bundle->entries();
  auto na = bundle->non_attr_entries();
  auto at = bundle->get_attrs();

  EXPECT_EQ(all.size(), 3u);
  EXPECT_EQ(na.size(), 2u);
  EXPECT_EQ(at.size(), 1u);

  auto tls = bundle->top_levels();
  EXPECT_EQ(tls.size(), 2u);  // 'a' and 'b' only
}

// 2b/B — Function scopes are write barriers but read-transparent: a callee
// body walked on the shared table reads outer comptime consts directly
// (closure capture).
TEST_F(Symbol_table_test, function_barrier_read_through_write_block) {
  Symbol_table st;

  st.function_scope("caller");
  EXPECT_TRUE(st.set("outer_const", *Dlop::create_integer(42)));
  EXPECT_TRUE(st.set("outer_var", *Dlop::create_integer(7)));

  st.function_scope("callee");

  // Reads cross the Function barrier (closure capture of outer consts).
  EXPECT_TRUE(st.has_trivial("outer_const"));
  EXPECT_TRUE(st.get_trivial("outer_const").same_repr(*Dlop::create_integer(42)));
  EXPECT_TRUE(st.is_known_const("outer_const"));
  EXPECT_TRUE(st.has_bundle("outer_const"));

  // A callee-local of the same name shadows for both reads and writes...
  EXPECT_TRUE(st.set("outer_var", *Dlop::create_integer(99)));  // anchors in callee (write variant missed)
  EXPECT_TRUE(st.get_trivial("outer_var").same_repr(*Dlop::create_integer(99)));

  // ...and leaving the callee restores the caller's value untouched.
  st.leave_scope();
  EXPECT_TRUE(st.get_trivial("outer_var").same_repr(*Dlop::create_integer(7)));
}

TEST_F(Symbol_table_test, ScalarAliasKeepsTheTargetsDeclaredStorageMode) {
  for (const auto target_mode : {upass::Mode::mut_kind, upass::Mode::const_kind, upass::Mode::reg_kind, upass::Mode::wire_kind, upass::Mode::unknown}) {
    Symbol_table st;
    st.function_scope("aliases");
    const auto source_mode = target_mode == upass::Mode::const_kind ? upass::Mode::mut_kind : upass::Mode::const_kind;
    auto source = std::make_shared<Bundle>("source");
    source->set_mode(source_mode);
    Bundle::Entry entry;
    entry.trivial = *Dlop::create_integer(3);
    entry.kind = upass::Kind::integer;
    entry.mode = source_mode;
    entry.decl_min = *Dlop::create_integer(0);
    entry.decl_max = *Dlop::create_integer(15);
    source->set(bundle_path::of_string("0"), entry);
    ASSERT_TRUE(st.set("source", source));
    auto target = std::make_shared<Bundle>("target");
    target->set_mode(target_mode);
    ASSERT_TRUE(st.set("target", target));
    ASSERT_TRUE(st.set("target", st.get_bundle_for_write("source")));
    const auto facts = upass::decl_facts::lookup(st, nullptr, "target");
    ASSERT_TRUE(facts);
    EXPECT_EQ(facts->mode, target_mode);
    EXPECT_EQ(facts->bits, 4U);
    EXPECT_EQ(st.get_bundle("source")->get_mode(), source_mode);
    EXPECT_EQ(st.get_bundle("source")->get_entry(bundle_path::of_string("0")).mode, source_mode);
    st.leave_scope();
  }
}

TEST_F(Symbol_table_test, AggregateFieldsKeepTheirOwnStorageModes) {
  Symbol_table st;
  st.function_scope("fields");
  auto tuple = std::make_shared<Bundle>("tuple");
  tuple->set_mode(upass::Mode::mut_kind);
  Bundle::Entry entry;
  entry.trivial = *Dlop::create_integer(1);
  entry.mode = upass::Mode::const_kind;
  tuple->set(bundle_path::of_string("fixed"), entry);
  entry.mode = upass::Mode::mut_kind;
  tuple->set(bundle_path::of_string("variable"), entry);
  ASSERT_TRUE(st.set("tuple", tuple));
  const auto fixed = upass::decl_facts::lookup(st, nullptr, "tuple.fixed");
  const auto variable = upass::decl_facts::lookup(st, nullptr, "tuple.variable");
  ASSERT_TRUE(fixed);
  ASSERT_TRUE(variable);
  EXPECT_EQ(fixed->mode, upass::Mode::const_kind);
  EXPECT_EQ(variable->mode, upass::Mode::mut_kind);
  st.leave_scope();
}

TEST(PyropeBindings, DemotionRequiresARecordOnTheCurrentTree) {
  Lnast unit("owner");
  unit.note_ssa_demoted("x__w3", "x");
  EXPECT_EQ(upass::ssa_base_name(&unit, "x__w3___ssa_2"), "x");
  EXPECT_EQ(upass::ssa_base_name(&unit, "x__w2___ssa_1"), "x__w2");
  EXPECT_EQ(upass::ssa_base_name(&unit, "x___ssa_tag"), "x___ssa_tag");
  Lnast sibling("sibling");
  EXPECT_EQ(upass::ssa_base_name(&sibling, "x__w3"), "x__w3");
}

TEST(PyropeBindings, ScopedNullaryFunctionsAndEscapedRegistryNames) {
  absl::flat_hash_map<std::string, std::shared_ptr<Lnast>> registry;
  for (const auto name : {"pkg.outer.h", "pkg.sibling.h", "foo bar"}) {
    registry.emplace(name, std::make_shared<Lnast>(name));
  }
  EXPECT_EQ(upass::call_resolver::lookup_callee(registry, "h", "pkg.outer"), registry.at("pkg.outer.h"));
  EXPECT_EQ(upass::call_resolver::lookup_callee(registry, "h", "elsewhere"), nullptr);
  EXPECT_EQ(upass::call_resolver::lookup_callee(registry, "`foo bar`"), registry.at("foo bar"));
}

TEST(PyropeBindings, LiteralKinds) {
  using upass::Kind;
  EXPECT_EQ(upass::literal_kind("'a'"), Kind::string);
  EXPECT_EQ(upass::literal_kind("1K"), Kind::integer);
  EXPECT_EQ(upass::literal_kind("true"), Kind::boolean);
  EXPECT_EQ(upass::literal_kind("nil"), Kind::nil);
  EXPECT_EQ(upass::literal_kind("0sb?"), Kind::unknown);
  EXPECT_EQ(upass::literal_kind("0sb??"), Kind::integer);
}
