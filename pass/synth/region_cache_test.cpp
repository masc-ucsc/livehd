// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The lgraph-compare incremental-synthesis cache. The contract
// under test: a region reuses its cached mapped netlist iff its pre-ABC logic is
// STRUCTURALLY IDENTICAL to the cached one (semdiff) AND the resolved ABC recipe
// matches -- across a recompile that shifts nids. A changed region, a changed
// recipe, or a reuse-ineligible boundary must MISS, never reuse the wrong thing.

#include "region_cache.hpp"

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "region_qor.hpp"

using livehd::graph_util::create_typed_node;
using livehd::graph_util::set_bits;
using livehd::partition::Region_body;
using livehd::synth::Region_cache;
using livehd::synth::Region_qor;

namespace {

// A region y = flop((a OP b) & c) plus a stand-in "mapped" body with the same IO.
// `op` and `flop_name` let a test perturb the logic; `bits` the width. src holds
// the pre-ABC logic (what the compare rebuilds + hashes); `mapped` lives in
// `outlib` under `name` (what store snapshots and reuse fills).
struct Fixture {
  std::shared_ptr<hhds::Graph> src;
  std::shared_ptr<hhds::Graph> mapped;
  std::vector<hhds::Node_class> nodes;
  std::vector<Region_body::Port> in, out;
  Region_body rb;
  // The pre-body is the region's original logic as a standalone graph. In
  // production the partitioner builds it (Region_body::pre_body); here `src` IS
  // that standalone graph, so the tests feed it straight to the cache API (which
  // is builder-agnostic -- it takes a pre-body Graph* + its library).
  hhds::GraphLibrary* slib = nullptr;
  std::string src_name;
};

Fixture make_region(const char* srcdir, hhds::GraphLibrary& outlib, const char* name, Ntype_op op = Ntype_op::Xor, const char* flop_name = "st", int bits = 8,
                    std::string_view port_tag = {}, bool permute_inputs = false, bool move_output = false) {
  Fixture f;
  const auto a_name = std::string{"a"} + std::string{port_tag};
  const auto b_name = std::string{"b"} + std::string{port_tag};
  const auto c_name = std::string{"c"} + std::string{port_tag};
  const auto y_name = std::string{"y"} + std::string{port_tag};

  // --- pre-ABC logic in its own library (doubles as the pre-body) ---
  auto& slib = livehd::Hhds_graph_library::instance(srcdir);
  f.slib = &slib;
  f.src_name = name;
  auto sgio = slib.create_io(name);
  sgio->add_input(a_name, 1);
  sgio->add_input(b_name, permute_inputs ? 3 : 2);
  sgio->add_input(c_name, permute_inputs ? 2 : 3);
  sgio->add_output(y_name, move_output ? 7 : 4);
  auto g = sgio->create_graph();
  f.src = g;
  auto ia = g->get_input_pin(a_name);
  auto ib = g->get_input_pin(b_name);
  auto ic = g->get_input_pin(c_name);
  set_bits(ia, bits);
  set_bits(ib, bits);
  set_bits(ic, bits);

  auto x = create_typed_node(*g, op);
  ia.connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
  ib.connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
  auto xd = x.create_driver_pin(0);
  set_bits(xd, bits);

  auto an = create_typed_node(*g, Ntype_op::And);
  xd.connect_sink(livehd::graph_util::setup_sink_pid(an, 0));
  ic.connect_sink(livehd::graph_util::setup_sink_pid(an, 0));
  auto ad = an.create_driver_pin(0);
  set_bits(ad, bits);

  auto fl = create_typed_node(*g, Ntype_op::Flop);
  ad.connect_sink(fl.create_sink_pin(3));  // din
  if (flop_name[0] != '\0') {
    fl.attr(hhds::attrs::name).set(std::string{flop_name});
  }
  auto q = fl.create_driver_pin(0);
  set_bits(q, bits);
  q.connect_sink(g->get_output_pin(y_name));
  g->commit();  // the pre-body must be committed for the structural compare to read it

  f.nodes = {fl, x, an};  // loop-breaks first, like the partitioner
  f.in.push_back({.name = a_name, .src_driver = ia, .bits = bits, .sign = false});
  f.in.push_back({.name = b_name, .src_driver = ib, .bits = bits, .sign = false});
  f.in.push_back({.name = c_name, .src_driver = ic, .bits = bits, .sign = false});
  f.out.push_back({.name = y_name, .src_driver = q, .bits = bits, .sign = false});

  // --- stand-in "mapped" body in outlib with the same IO ---
  auto mgio = outlib.create_io(name);
  mgio->add_input(a_name, 1);
  mgio->add_input(b_name, permute_inputs ? 3 : 2);
  mgio->add_input(c_name, permute_inputs ? 2 : 3);
  mgio->add_output(y_name, move_output ? 7 : 4);
  auto m = mgio->create_graph();
  f.mapped = m;
  auto mk = create_typed_node(*m, Ntype_op::And);  // one marker gate
  m->get_input_pin(a_name).connect_sink(livehd::graph_util::setup_sink_pid(mk, 0));
  m->get_input_pin(b_name).connect_sink(livehd::graph_util::setup_sink_pid(mk, 0));
  auto md = mk.create_driver_pin(0);
  set_bits(md, bits);
  md.connect_sink(m->get_output_pin(y_name));
  m->commit();

  f.rb.body = m.get();
  f.rb.src = g.get();
  f.rb.pre_body = g.get();
  f.rb.pre_lib = &slib;
  f.rb.pre_name = name;
  f.rb.color = 1;
  f.rb.module_name = name;
  f.rb.reuse_eligible = true;
  f.rb.inputs = f.in;
  f.rb.outputs = f.out;
  f.rb.nodes = std::span<const hhds::Node_class>(f.nodes.data(), f.nodes.size());
  return f;
}

[[nodiscard]] size_t node_count(hhds::Graph* g) {
  size_t c = 0;
  for (auto n : g->body().nodes()) {
    (void)n;
    ++c;
  }
  return c;
}

}  // namespace

// The same region, stored then rebuilt under different nids, reuses: the whole
// cache-across-recompiles premise.
TEST(AbcIncr, StructuralEqualReuse) {
  auto& out1 = livehd::Hhds_graph_library::instance("lgdb_p2_o1");
  auto f1 = make_region("lgdb_p2_s1", out1, "top__c1");
  auto* pre1 = f1.src.get();
  ASSERT_NE(pre1, nullptr);
  const auto protected_output = f1.mapped->get_output_pin("y").get_driver_pin();
  protected_output.attr(livehd::attrs::preroute_net_exclude).set();
  protected_output.get_master_node().attr(livehd::attrs::preroute_exclude).set();
  f1.mapped->commit();

  Region_cache c1("lgdb_p2_cache", 7);
  Region_qor q;
  q.gates = 5;
  q.area = 2.0;
  q.delay = 1.5;
  q.delay_ps = true;
  q.logic_depth = 3;
  ASSERT_TRUE(c1.store(f1.rb, *f1.slib, f1.src_name, q, "R", &out1));
  c1.save();

  // A fresh run: new libraries + nids, same logic.
  auto& out2 = livehd::Hhds_graph_library::instance("lgdb_p2_o2");
  auto f2 = make_region("lgdb_p2_s2", out2, "top__c1");
  auto* pre2 = f2.src.get();
  ASSERT_NE(pre2, nullptr);

  Region_cache c2("lgdb_p2_cache", 7);  // reloads the saved cache
  auto res = c2.lookup_compare(f2.rb, pre2, "R");
  ASSERT_TRUE(res.hit) << "identical region under new nids must reuse";
  ASSERT_NE(res.row, nullptr);
  EXPECT_EQ(res.row->logic_depth, 3);
  EXPECT_TRUE(res.row->delay_ps);
  EXPECT_EQ(c2.hits(), 0);
  ASSERT_TRUE(c2.reuse_hit(f2.rb, res, &out2));
  EXPECT_EQ(c2.hits(), 1);
  EXPECT_GT(node_count(f2.rb.body), 0) << "reuse fills the region body from the cache";
  const auto reused_output = f2.rb.body->get_output_pin("y").get_driver_pin();
  EXPECT_TRUE(livehd::graph_util::preroute_net_excluded(reused_output));
  EXPECT_TRUE(reused_output.get_master_node().attr(livehd::attrs::preroute_exclude).has());
  EXPECT_FALSE(livehd::graph_util::preroute_net_excluded(f2.rb.body->get_input_pin("a")));
}

// Side by side with others, a region gets the answer that its own lookup would find: the same logic hits, other logic misses, and
// one without a row under its name still finds the row with its logic.
TEST(AbcIncr, ManyRegionsAreProvedAheadOfTheirLookups) {
  constexpr int kRegions = 40;
  const auto changed = [](int i) { return i % 5 == 0; };
  const auto renamed = [](int i) { return i % 7 == 3; };
  const auto name_of = [](int i) { return "top__c" + std::to_string(i); };
  const auto bits_of = [](int i) { return 8 + i; };  // no two regions are alike
  auto& out1 = livehd::Hhds_graph_library::instance("lgdb_ahead_out1");
  {
    Region_cache writer("lgdb_ahead_cache", 5);
    for (int i = 0; i < kRegions; ++i) {
      const auto f = make_region(("lgdb_ahead_src" + std::to_string(i)).c_str(), out1, name_of(i).c_str(), Ntype_op::Xor, "st", bits_of(i));
      ASSERT_TRUE(writer.store(f.rb, *f.slib, f.src_name, Region_qor{}, "R", &out1));
    }
    writer.save();
  }
  for (const unsigned threads : {1U, 8U}) {
    const auto tag = "lgdb_ahead_new" + std::to_string(threads) + "_";
    auto& out2 = livehd::Hhds_graph_library::instance(tag + "out");
    std::vector<std::string> names;
    std::vector<Fixture> fresh;
    for (int i = 0; i < kRegions; ++i) {
      names.push_back(renamed(i) ? "top__new" + std::to_string(i) : name_of(i));
      fresh.push_back(make_region((tag + std::to_string(i)).c_str(), out2, names.back().c_str(), changed(i) ? Ntype_op::Or : Ntype_op::Xor, "st", bits_of(i)));
    }
    std::vector<const Region_body*> regions;
    for (const auto& f : fresh) {
      regions.push_back(&f.rb);
    }
    Region_cache reader("lgdb_ahead_cache", 5);
    std::mutex mutex;
    std::set<std::string> proven;
    reader.prove_ahead(regions, false, threads, [&](const Region_body& rb, const Region_cache::Row& row) {
      EXPECT_EQ(rb.module_name, row.module);
      const std::lock_guard guard(mutex);
      proven.insert(rb.module_name);
    });
    for (int i = 0; i < kRegions; ++i) {
      EXPECT_EQ(proven.contains(names[i]), !changed(i) && !renamed(i)) << i;
      const auto found = reader.lookup_compare(fresh[i].rb, fresh[i].src.get(), "R");
      ASSERT_EQ(found.hit, !changed(i)) << i;
      EXPECT_FALSE(reader.lookup_compare(fresh[i].rb, fresh[i].src.get(), "another recipe").hit) << i;
      EXPECT_EQ(reader.lookup_compare(fresh[i].rb, fresh[i].src.get(), "R").hit, found.hit) << i;
      if (found.hit) {
        EXPECT_EQ(found.row->module, name_of(i));
        EXPECT_TRUE(reader.reuse_hit(fresh[i].rb, found, &out2)) << i;
      }
    }
  }
}

TEST(AbcIncr, IdenticalRoutingAnnotationsReuseAcrossRebuild) {
  for (bool net_marker : {false, true}) {
    for (bool input_marker : {false, true}) {
      const auto tag = std::string("lgdb_route_equal_") + (net_marker ? "net_" : "cell_") + (input_marker ? "input" : "internal");
      auto& out1 = livehd::Hhds_graph_library::instance(tag + "_out1");
      auto& out2 = livehd::Hhds_graph_library::instance(tag + "_out2");
      auto old = make_region((tag + "_src1").c_str(), out1, "top__c1");
      auto fresh = make_region((tag + "_src2").c_str(), out2, "top__c1");
      for (auto* f : {&old, &fresh}) {
        auto driver = input_marker ? f->src->get_input_pin("a") : f->src->get_output_pin("y").get_driver_pin();
        if (net_marker) {
          driver.attr(livehd::attrs::preroute_net_exclude).set();
        } else {
          driver.get_master_node().attr(livehd::attrs::preroute_exclude).set();
        }
        f->src->commit();
      }
      Region_cache writer(tag + "_cache", 7);
      ASSERT_TRUE(writer.store(old.rb, *old.slib, old.src_name, Region_qor{}, "R", &out1));
      writer.save();
      Region_cache reader(tag + "_cache", 7);
      EXPECT_TRUE(reader.lookup_compare(fresh.rb, fresh.src.get(), "R").hit);
    }
  }
}

TEST(AbcIncr, MovingRoutingAnnotationsInvalidatesReuse) {
  for (bool net_marker : {false, true}) {
    const auto tag = std::string("lgdb_route_moved_") + (net_marker ? "net" : "cell");
    auto& out1 = livehd::Hhds_graph_library::instance(tag + "_out1");
    auto& out2 = livehd::Hhds_graph_library::instance(tag + "_out2");
    auto old = make_region((tag + "_src1").c_str(), out1, "top__c1");
    auto fresh = make_region((tag + "_src2").c_str(), out2, "top__c1");
    for (auto driver : {old.src->get_output_pin("y").get_driver_pin(), fresh.src->get_input_pin("a")}) {
      if (net_marker) {
        driver.attr(livehd::attrs::preroute_net_exclude).set();
      } else {
        driver.get_master_node().attr(livehd::attrs::preroute_exclude).set();
      }
    }
    old.src->commit();
    fresh.src->commit();
    Region_cache writer(tag + "_cache", 7);
    ASSERT_TRUE(writer.store(old.rb, *old.slib, old.src_name, Region_qor{}, "R", &out1));
    writer.save();
    Region_cache reader(tag + "_cache", 7);
    EXPECT_FALSE(reader.lookup_compare(fresh.rb, fresh.src.get(), "R").hit);
  }
}

TEST(AbcIncr, RoutingAnnotationChangesCannotReuseLogicOnlyProof) {
  for (bool old_marked : {false, true}) {
    for (bool net_marker : {false, true}) {
      const auto tag = std::string("lgdb_route_annotation_") + (old_marked ? "remove_" : "add_") + (net_marker ? "net" : "cell");
      auto& out1 = livehd::Hhds_graph_library::instance(tag + "_out1");
      auto& out2 = livehd::Hhds_graph_library::instance(tag + "_out2");
      auto old = make_region((tag + "_src1").c_str(), out1, "top__c1");
      auto fresh = make_region((tag + "_src2").c_str(), out2, "top__c1");
      auto& annotated = old_marked ? old : fresh;
      const auto driver = annotated.src->get_output_pin("y").get_driver_pin();
      if (net_marker) {
        driver.attr(livehd::attrs::preroute_net_exclude).set();
      } else {
        driver.get_master_node().attr(livehd::attrs::preroute_exclude).set();
      }
      annotated.src->commit();
      Region_cache writer(tag + "_cache", 7);
      ASSERT_TRUE(writer.store(old.rb, *old.slib, old.src_name, Region_qor{}, "R", &out1));
      writer.save();
      Region_cache reader(tag + "_cache", 7);
      EXPECT_FALSE(reader.lookup_compare(fresh.rb, fresh.src.get(), "R").hit);
    }
  }
}

// Repeated subblocks can land in different color/module names in one compile.
TEST(AbcIncr, PlacementUpdateKeepsPreBodyAndRecipe) {
  auto& out = livehd::Hhds_graph_library::instance("lgdb_io_update_out");
  auto f = make_region("lgdb_io_update_src", out, "top__c1");
  Region_cache cache("lgdb_io_update_cache", 7);
  ASSERT_TRUE(cache.store(f.rb, *f.slib, f.src_name, Region_qor{}, "original-recipe", &out));
  cache.save();
  for (auto n : f.mapped->body().nodes()) {
    if (!livehd::graph_util::is_builtin_node(n)) {
      n.set_name("placement_remapped");
    }
  }
  f.mapped->commit();
  Region_qor q;
  q.area = 42;
  q.delay = 200;
  q.delay_ps = true;
  ASSERT_TRUE(cache.update_mapped("top__c1", out, q, "placed-io-environment"));
  cache.save();
  Region_cache loaded("lgdb_io_update_cache", 7);
  auto hit = loaded.lookup_compare(f.rb, f.src.get(), "original-recipe");
  ASSERT_TRUE(hit.hit);
  EXPECT_EQ(hit.row->io_env, "placed-io-environment");
  EXPECT_EQ(hit.row->area, 42);
  EXPECT_FALSE(loaded.lookup_compare(f.rb, f.src.get(), "changed-recipe").hit);
  ASSERT_TRUE(loaded.reuse_hit(f.rb, hit, &out));
  bool marker = false;
  for (auto n : f.rb.body->body().nodes()) {
    marker |= n.get_name() == "placement_remapped";
  }
  EXPECT_TRUE(marker);
}

// Repeated subblocks can land in different color/module names in one compile.
// The canonical digest discovers them, then the exact structural comparison
// proves the reuse before the mapped body is copied under the new name.
TEST(AbcIncr, CrossNameStructuralReuse) {
  auto& out = livehd::Hhds_graph_library::instance("lgdb_p2x_o");
  auto f1 = make_region("lgdb_p2x_s1", out, "top__c1", Ntype_op::Xor, "st", 8, "_left");
  auto f2 = make_region("lgdb_p2x_s2", out, "top__c2", Ntype_op::Xor, "st", 8, "_right");

  Region_cache cache("lgdb_p2x_cache", 7);
  ASSERT_TRUE(cache.store(f1.rb, *f1.slib, f1.src_name, Region_qor{}, "R", &out));
  auto res = cache.lookup_compare(f2.rb, f2.src.get(), "R");
  ASSERT_TRUE(res.hit) << "same logic and boundary under another color must reuse";
  ASSERT_NE(res.row, nullptr);
  EXPECT_EQ(res.row->module, "top__c1");
  ASSERT_TRUE(cache.reuse_hit(f2.rb, res, &out));
  EXPECT_GT(node_count(f2.rb.body), 0);
  EXPECT_TRUE(f2.rb.body->get_io()->has_input("a_right"));
  EXPECT_TRUE(f2.rb.body->get_io()->has_output("y_right"));
}

// Structural equality by IO name is insufficient for an in-place body copy:
// numeric port IDs must still bind those names to the same parent signals.
TEST(AbcIncr, SameNamesWithChangedInputOrOutputPortIdsDoNotReuse) {
  hhds::GraphLibrary original_out;
  auto original = make_region("lgdb_port_layout_original", original_out, "region");
  {
    Region_cache cache("lgdb_port_layout_cache", 7, true);
    ASSERT_TRUE(cache.store(original.rb, *original.slib, original.src_name, Region_qor{}, "R", &original_out));
    cache.save();
  }
  for (bool input_permutation : {false, true}) {
    hhds::GraphLibrary output;
    auto changed = make_region(input_permutation ? "lgdb_port_layout_inputs" : "lgdb_port_layout_outputs", output, "region", Ntype_op::Xor, "st", 8, {},
                               input_permutation, !input_permutation);
    Region_cache cache("lgdb_port_layout_cache", 7, true);
    EXPECT_FALSE(cache.lookup_compare(changed.rb, changed.src.get(), "R").hit);
    EXPECT_TRUE(cache.lookup_compare(original.rb, original.src.get(), "R").hit);
  }
}

TEST(AbcIncr, ChangedNameOwnerDoesNotEvictThePreviousDefinitionBeforeRenamedReuse) {
  hhds::GraphLibrary original_out;
  auto original = make_region("lgdb_name_owner_original", original_out, "lane", Ntype_op::Xor);
  Region_qor original_qor;
  original_qor.area = 17;
  original_qor.evidence = std::make_shared<const std::string>("original witness");
  {
    Region_cache cache("lgdb_name_owner_cache", 7, true);
    ASSERT_TRUE(cache.store(original.rb, *original.slib, original.src_name, original_qor, "R", &original_out));
    cache.save();
  }
  hhds::GraphLibrary current_out;
  auto changed = make_region("lgdb_name_owner_changed", current_out, "lane", Ntype_op::Or);
  auto renamed = make_region("lgdb_name_owner_renamed", current_out, "lane_p1", Ntype_op::Xor);
  Region_cache cache("lgdb_name_owner_cache", 7, true);
  ASSERT_FALSE(cache.lookup_compare(changed.rb, changed.src.get(), "R").hit);
  Region_qor changed_qor;
  changed_qor.area = 23;
  changed_qor.evidence = std::make_shared<const std::string>("changed witness");
  ASSERT_TRUE(cache.store(changed.rb, *changed.slib, changed.src_name, changed_qor, "R", &current_out));
  auto hit = cache.lookup_compare(renamed.rb, renamed.src.get(), "R");
  ASSERT_TRUE(hit.hit);
  ASSERT_NE(hit.row, nullptr);
  EXPECT_EQ(hit.row->area, 17);
  ASSERT_TRUE(cache.read_evidence(*hit.row));
  EXPECT_EQ(*cache.read_evidence(*hit.row), "original witness");
  EXPECT_TRUE(cache.reuse_hit(renamed.rb, hit, &current_out));
  EXPECT_FALSE(cache.lookup_compare(renamed.rb, renamed.src.get(), "different-recipe").hit);
  auto current = cache.lookup_compare(changed.rb, changed.src.get(), "R");
  ASSERT_TRUE(current.hit);
  EXPECT_EQ(current.row->area, 23);
  cache.freeze_pending();
  // Freezing overwrites the mapped library's old owner. A later store must
  // not resurrect old disk metadata and pair it with that new mapped body.
  ASSERT_TRUE(cache.store(changed.rb, *changed.slib, changed.src_name, changed_qor, "R", &current_out));
  EXPECT_FALSE(cache.lookup_compare(renamed.rb, renamed.src.get(), "R").hit);
  ASSERT_TRUE(cache.store(renamed.rb, *renamed.slib, renamed.src_name, original_qor, "R", &current_out));
  cache.save();
  Region_cache reloaded("lgdb_name_owner_cache", 7, true);
  auto old_result = reloaded.lookup_compare(renamed.rb, renamed.src.get(), "R");
  auto new_result = reloaded.lookup_compare(changed.rb, changed.src.get(), "R");
  ASSERT_TRUE(old_result.hit);
  ASSERT_TRUE(new_result.hit);
  EXPECT_EQ(old_result.row->module, "lane_p1");
  EXPECT_EQ(new_result.row->module, "lane");
  EXPECT_EQ(old_result.row->area, 17);
  EXPECT_EQ(new_result.row->area, 23);
}

// A different resolved recipe must never share a cached netlist.
TEST(AbcIncr, RecipeMismatchMiss) {
  auto& out1 = livehd::Hhds_graph_library::instance("lgdb_p2b_o1");
  auto f1 = make_region("lgdb_p2b_s1", out1, "top__c1");
  ASSERT_NE(f1.src.get(), nullptr);
  Region_cache c1("lgdb_p2b_cache", 7);
  ASSERT_TRUE(c1.store(f1.rb, *f1.slib, f1.src_name, Region_qor{}, "R_add", &out1));
  c1.save();

  auto& out2 = livehd::Hhds_graph_library::instance("lgdb_p2b_o2");
  auto f2 = make_region("lgdb_p2b_s2", out2, "top__c1");
  auto* pre2 = f2.src.get();
  Region_cache c2("lgdb_p2b_cache", 7);
  EXPECT_FALSE(c2.lookup_compare(f2.rb, pre2, "R_mul").hit) << "recipe gate";
  EXPECT_TRUE(c2.lookup_compare(f2.rb, pre2, "R_add").hit) << "same recipe hits";
}

// A real logic edit (Xor -> Or) must miss.
TEST(AbcIncr, EditMiss) {
  auto& out1 = livehd::Hhds_graph_library::instance("lgdb_p2c_o1");
  auto f1 = make_region("lgdb_p2c_s1", out1, "top__c1", Ntype_op::Xor);
  ASSERT_NE(f1.src.get(), nullptr);
  Region_cache c1("lgdb_p2c_cache", 7);
  ASSERT_TRUE(c1.store(f1.rb, *f1.slib, f1.src_name, Region_qor{}, "R", &out1));
  c1.save();

  auto& out2 = livehd::Hhds_graph_library::instance("lgdb_p2c_o2");
  auto f2 = make_region("lgdb_p2c_s2", out2, "top__c1", Ntype_op::Or);  // edited op
  auto* pre2 = f2.src.get();
  Region_cache c2("lgdb_p2c_cache", 7);
  EXPECT_FALSE(c2.lookup_compare(f2.rb, pre2, "R").hit) << "an edited region must not reuse";
}

// The name of a region goes by its registers and the logic behind its outputs, so an edit often changes it.
TEST(AbcIncr, ARenamedRegionFollowsTheRowThatLostItsRegion) {
  auto& out = livehd::Hhds_graph_library::instance("lgdb_follow_out");
  const auto store = [&](Region_cache& cache, const char* source, const char* name, const char* offers, uint32_t form) {
    auto f = make_region(source, out, name);
    Region_qor q;
    q.search = {.offers = offers, .form = form, .later = true, .tight = false, .size = 90};
    ASSERT_TRUE(cache.store(f.rb, *f.slib, f.src_name, q, "R", &out));
  };
  {
    Region_cache cache("lgdb_follow_cache", 7);
    store(cache, "lgdb_follow_s1", "top__a_1", "late", 5);
    store(cache, "lgdb_follow_s2", "top__a_2", "late", 6);
    store(cache, "lgdb_follow_s3", "top__a_0", "small", 7);
    EXPECT_EQ(cache.last_search("top__a_1", "late"), nullptr) << "this run mapped it";
    cache.save();
  }

  auto& next = livehd::Hhds_graph_library::instance("lgdb_follow_next");
  auto f = make_region("lgdb_follow_s4", next, "top__a_3");
  auto kept = make_region("lgdb_follow_s5", next, "top__a_2");
  // The form that a region gets when `shared` of its four ports keep their names.
  const auto followed = [&](const std::string& name, int shared, const char* offers = "late") -> int {
    Region_cache cache("lgdb_follow_cache", 7);
    f.rb.module_name = name;
    f.rb.inputs = f.in;
    f.rb.outputs = f.out;
    for (int i = 3; i >= shared; --i) {
      (i == 3 ? f.rb.outputs.front() : f.rb.inputs[static_cast<size_t>(i)]).name += "_new";
    }
    const std::vector<const Region_body*> regions{&f.rb, &kept.rb};
    cache.follow(regions);
    const auto* search = cache.last_search(name, offers);
    return search ? static_cast<int>(search->form) : -1;
  };
  EXPECT_EQ(followed("top__a_1", 0), 5) << "its own row";
  EXPECT_EQ(followed("top__a_3", 3), 5) << "`top__a_2` still has its region";
  EXPECT_EQ(followed("top__a_3", 3, "small"), 7) << "another request had the same region";
  EXPECT_EQ(followed("top__a_3", 3, "other"), -1);
  EXPECT_EQ(followed("top__a_1", 0, "other"), -1);
  EXPECT_EQ(followed("top__a_3", 2), 5);
  EXPECT_EQ(followed("top__a_3", 1), -1) << "most of the ports are others";
  EXPECT_EQ(followed("unit__a_3", 4), -1) << "a region of another definition";

  Region_cache cache("lgdb_follow_cache", 7);
  const auto* search = cache.last_search("top__a_2", "late");
  ASSERT_NE(search, nullptr);
  EXPECT_EQ(search->form, 6U);
  EXPECT_TRUE(search->later);
  EXPECT_FALSE(search->tight);
  EXPECT_EQ(search->size, 90U);
}

// A reuse-ineligible boundary (automorphic lanes) must miss, never guess a stitch.
TEST(AbcIncr, ReuseIneligibleMiss) {
  auto& out1 = livehd::Hhds_graph_library::instance("lgdb_p2d_o1");
  auto f1 = make_region("lgdb_p2d_s1", out1, "top__c1");
  ASSERT_NE(f1.src.get(), nullptr);
  Region_cache c1("lgdb_p2d_cache", 7);
  ASSERT_TRUE(c1.store(f1.rb, *f1.slib, f1.src_name, Region_qor{}, "R", &out1));
  c1.save();

  auto& out2 = livehd::Hhds_graph_library::instance("lgdb_p2d_o2");
  auto f2 = make_region("lgdb_p2d_s2", out2, "top__c1");
  f2.rb.reuse_eligible = false;  // partitioner refused the boundary
  auto* pre2 = f2.src.get();
  Region_cache c2("lgdb_p2d_cache", 7);
  EXPECT_FALSE(c2.lookup_compare(f2.rb, pre2, "R").hit) << "reuse-ineligible region must not reuse";
}

// Publication-gated clients freeze before context-specific final transforms,
// then commit only after whole-design proof and output replacement succeed.
TEST(AbcIncr, FrozenPrivateRowsStayUnpublishedUntilSave) {
  auto& out = livehd::Hhds_graph_library::instance("lgdb_frozen_out");
  auto f = make_region("lgdb_frozen_src", out, "top__c1");
  Region_cache pending("lgdb_frozen_cache", 7, true);
  ASSERT_TRUE(pending.store(f.rb, *f.slib, f.src_name, Region_qor{}, "R", &out));
  const auto frozen_nodes = node_count(f.rb.body);
  pending.freeze_pending();
  // A later whole-design transform must not contaminate reusable region rows.
  [[maybe_unused]] auto added = create_typed_node(*f.rb.body, Ntype_op::And);
  ASSERT_GT(node_count(f.rb.body), frozen_nodes);
  ASSERT_TRUE(pending.stage_snapshot("lgdb_frozen_staged"));
  {
    Region_cache next("lgdb_frozen_cache", 7, true);
    EXPECT_FALSE(next.lookup_compare(f.rb, f.src.get(), "R").hit);
  }
  {
    Region_cache staged("lgdb_frozen_staged", 7, true);
    EXPECT_TRUE(staged.lookup_compare(f.rb, f.src.get(), "R").hit);
  }
  pending.save();
  Region_cache committed("lgdb_frozen_cache", 7, true);
  auto hit = committed.lookup_compare(f.rb, f.src.get(), "R");
  ASSERT_TRUE(hit.hit);
  ASSERT_TRUE(committed.reuse_hit(f.rb, hit, &out));
  EXPECT_EQ(node_count(f.rb.body), frozen_nodes);
}

TEST(AbcIncr, EvidenceFollowsExactRowThroughRenameAndPrivateSnapshot) {
  auto& out = livehd::Hhds_graph_library::instance("lgdb_evidence_out");
  auto first = make_region("lgdb_evidence_src", out, "original", Ntype_op::Xor, "st", 8, "_a");
  auto renamed = make_region("lgdb_evidence_new", out, "renamed", Ntype_op::Xor, "st", 8, "_b");
  Region_cache cache("lgdb_evidence_cache", 19, true);
  Region_qor q;
  q.evidence = std::make_shared<const std::string>("original decision and witnesses");
  ASSERT_TRUE(cache.store(first.rb, *first.slib, first.src_name, q, "R", &out));
  auto hit = cache.lookup_compare(renamed.rb, renamed.src.get(), "R");
  ASSERT_TRUE(hit.hit);
  ASSERT_EQ(cache.read_evidence(*hit.row), q.evidence);
  ASSERT_TRUE(cache.stage_snapshot("lgdb_evidence_stage"));
  EXPECT_FALSE(std::filesystem::exists("lgdb_evidence_cache/abc_cache.json"));
  Region_cache staged("lgdb_evidence_stage", 19, true);
  hit = staged.lookup_compare(renamed.rb, renamed.src.get(), "R");
  ASSERT_TRUE(hit.hit);
  ASSERT_NE(staged.read_evidence(*hit.row), nullptr);
  EXPECT_EQ(*staged.read_evidence(*hit.row), *q.evidence);
  EXPECT_EQ(hit.row->module, "original");
  const auto path = std::filesystem::path(staged.dir()) / hit.row->evidence_file;
  // Same-size corruption is detected, independently of the intact graph row.
  {
    std::ofstream corrupt(path, std::ios::binary | std::ios::trunc);
    corrupt << std::string(q.evidence->size(), 'X');
  }
  EXPECT_EQ(staged.read_evidence(*hit.row), nullptr);
  std::filesystem::remove(path);
  EXPECT_EQ(staged.read_evidence(*hit.row), nullptr);
  auto invalid = *hit.row;
  invalid.evidence_file = "../outside.json";
  EXPECT_EQ(staged.read_evidence(invalid), nullptr);
  // Repeated writes use distinct attachment generations; an earlier manifest
  // remains readable while a new private snapshot is assembled.
  cache.save();
  cache.save();
  Region_cache committed("lgdb_evidence_cache", 19, true);
  hit = committed.lookup_compare(renamed.rb, renamed.src.get(), "R");
  ASSERT_TRUE(hit.hit);
  ASSERT_NE(committed.read_evidence(*hit.row), nullptr);
  EXPECT_EQ(*committed.read_evidence(*hit.row), *q.evidence);
  auto oversized = *hit.row;
  oversized.evidence_bytes = Region_cache::max_evidence_bytes + 1;
  EXPECT_EQ(committed.read_evidence(oversized), nullptr);
  // A mixed snapshot copies a lazy existing attachment and a freshly mapped
  // row together. Neither may depend on files in the old cache after publish.
  Region_qor q2;
  q2.evidence = std::make_shared<const std::string>("new decision");
  ASSERT_TRUE(committed.store(renamed.rb, *renamed.slib, renamed.src_name, q2, "R", &out));
  ASSERT_TRUE(committed.stage_snapshot("lgdb_evidence_mixed"));
  std::filesystem::remove_all("lgdb_evidence_cache");
  Region_cache mixed("lgdb_evidence_mixed", 19, true);
  auto old_hit = mixed.lookup_compare(first.rb, first.src.get(), "R");
  auto new_hit = mixed.lookup_compare(renamed.rb, renamed.src.get(), "R");
  ASSERT_TRUE(old_hit.hit);
  ASSERT_TRUE(new_hit.hit);
  ASSERT_NE(mixed.read_evidence(*old_hit.row), nullptr);
  ASSERT_NE(mixed.read_evidence(*new_hit.row), nullptr);
  EXPECT_EQ(*mixed.read_evidence(*old_hit.row), *q.evidence);
  EXPECT_EQ(*mixed.read_evidence(*new_hit.row), *q2.evidence);
}

namespace {

// A wrapper-shaped region whose pre-body instantiates child REGIONS by name, as
// the technology-map wrapper <top> instantiates <top>__c<k>. The partitioner
// names a region's boundary ports content-stably, so an edit inside a child can
// keep the child's module name and still change its interface: rename, re-sign
// or re-number its one output (`Kid_out`).
//
//   top : z = top__c1(i = a).q ; y = top__c2(x = b).<kid_out>
//   alt : y = top__c2(x = b).<kid_out>      (another parent of the same child)
//   side: w = top__c1(i = c).q              (a parent of the UNCHANGED child)
//
// Each parent's pre-body lives in the per-generation `pre_lib` (body-less child
// decls, like the partitioner's throwaway library); its stand-in mapped body in
// `outlib`.
struct Child_decls {
  std::shared_ptr<hhds::GraphIO> c1, c2;
};

struct Parent {
  std::shared_ptr<hhds::Graph> pre, mapped;
  std::vector<hhds::Node_class> nodes;
  Region_body rb;
};

constexpr int kBits = 8;

// top__c2's one output port, exactly as its decl declares it.
struct Kid_out {
  const char* name;
  hhds::Port_id pid;
  bool unsign;
};

Child_decls declare_children(hhds::GraphLibrary& pre_lib, const Kid_out& kid_out) {
  Child_decls d;
  d.c1 = pre_lib.create_io("top__c1");
  d.c1->add_input("i", 1);
  d.c1->add_output("q", 2);
  d.c2 = pre_lib.create_io("top__c2");
  d.c2->add_input("x", 1);
  d.c2->add_output(kid_out.name, kid_out.pid);
  for (auto* io : {d.c1.get(), d.c2.get()}) {
    for (const auto& p : io->get_input_pin_decls()) {
      io->set_bits(p.name, kBits);
      io->set_unsign(p.name, true);
    }
    for (const auto& p : io->get_output_pin_decls()) {
      io->set_bits(p.name, kBits);
      io->set_unsign(p.name, true);
    }
  }
  d.c2->set_unsign(kid_out.name, kid_out.unsign);
  return d;
}

// One child instance: parent input -> child input port 1, the child's one
// declared output port -> parent output.
struct Instance {
  const char* in;
  const std::shared_ptr<hhds::GraphIO>* child;
  const char* inst;
  const char* out;
};

Parent make_parent(hhds::GraphLibrary& pre_lib, hhds::GraphLibrary& outlib, const std::string& module, std::initializer_list<Instance> instances) {
  Parent p;
  auto pio = pre_lib.create_io("p_" + module);
  auto mio = outlib.create_io(module);
  int pid = 1;
  for (const auto& w : instances) {
    pio->add_input(w.in, pid);
    mio->add_input(w.in, pid++);
  }
  for (const auto& w : instances) {
    pio->add_output(w.out, pid);
    mio->add_output(w.out, pid++);
  }
  p.pre = pio->create_graph();
  for (const auto& w : instances) {
    auto ip = p.pre->get_input_pin(w.in);
    set_bits(ip, kBits);
    auto sub = create_typed_node(*p.pre, Ntype_op::Sub);
    sub.set_subnode(*w.child);
    sub.attr(hhds::attrs::name).set(std::string{w.inst});
    ip.connect_sink(sub.create_sink_pin(1));
    auto sd = sub.create_driver_pin((*w.child)->get_output_pin_decls().front().port_id);
    set_bits(sd, kBits);
    sd.connect_sink(p.pre->get_output_pin(w.out));
    p.nodes.push_back(sub);
    p.rb.inputs.push_back({.name = w.in, .src_driver = ip, .bits = kBits, .sign = false});
    p.rb.outputs.push_back({.name = w.out, .src_driver = sd, .bits = kBits, .sign = false});
  }
  p.pre->commit();

  p.mapped = mio->create_graph();  // stand-in mapped netlist: one marker gate per output
  for (const auto& w : instances) {
    auto mk = create_typed_node(*p.mapped, Ntype_op::And);
    p.mapped->get_input_pin(w.in).connect_sink(livehd::graph_util::setup_sink_pid(mk, 0));
    auto md = mk.create_driver_pin(0);
    set_bits(md, kBits);
    md.connect_sink(p.mapped->get_output_pin(w.out));
  }
  p.mapped->commit();

  p.rb.body = p.mapped.get();
  p.rb.src = p.pre.get();
  p.rb.pre_body = p.pre.get();
  p.rb.pre_lib = &pre_lib;
  p.rb.pre_name = "p_" + module;
  p.rb.color = 0;
  p.rb.module_name = module;
  p.rb.reuse_eligible = true;
  p.rb.nodes = std::span<const hhds::Node_class>(p.nodes.data(), p.nodes.size());
  return p;
}

// One compile's worth of fresh regions, all against the same child interface.
struct Generation {
  hhds::GraphLibrary pre_lib, outlib;
  Child_decls kids;
  Parent top, alt, side;
  explicit Generation(const Kid_out& kid_out)
      : kids(declare_children(pre_lib, kid_out))
      , top(make_parent(pre_lib, outlib, "top",
                        {
                            {"a", &kids.c1, "u1", "z"},
                            {"b", &kids.c2, "u2", "y"}
  })),
      alt(make_parent(pre_lib, outlib, "alt", {{"b", &kids.c2, "u2", "y"}})),
      side(make_parent(pre_lib, outlib, "side", {{"c", &kids.c1, "u3", "w"}})) {}
  bool store(Region_cache& cache, Parent& p) { return cache.store(p.rb, pre_lib, p.rb.pre_name, Region_qor{}, "R", &outlib); }
};

bool hits(Region_cache& cache, const Parent& p) { return cache.lookup_compare(p.rb, p.pre.get(), "R").hit; }

TEST(AbcIncr, CacheChecksInstanceProtectionAndClockRoles) {
  constexpr Kid_out output{.name = "o", .pid = 2, .unsign = true};
  const std::string directory = "lgdb_protection_cache";
  const auto protect = [](Parent& parent) { parent.nodes.front().attr(livehd::attrs::user_cell).set({}); };
  const auto clock = [](Parent& parent) { livehd::graph_util::add_signal_roles(parent.pre->get_input_pin("a"), livehd::attrs::signal_clock); };
  const auto publish = [](Parent& parent) { parent.pre->get_output_pin("y").get_driver_pin().attr(livehd::attrs::pcrs_clock_driver).set(1); };
  {
    Generation old(output);
    protect(old.top);
    clock(old.top);
    publish(old.top);
    Region_cache writer(directory, 7, true);
    ASSERT_TRUE(old.store(writer, old.top));
    writer.save();
  }
  Region_cache reader(directory, 7, true);
  for (const auto missing : {"instance", "role", "driver", "none"}) {
    Generation fresh(output);
    const std::string_view change(missing);
    if (change != "instance") {
      protect(fresh.top);
    }
    if (change != "role") {
      clock(fresh.top);
    }
    if (change != "driver") {
      publish(fresh.top);
    }
    const Region_body* regions[] = {&fresh.top.rb};
    reader.prove_ahead(regions, false, 2, {});
    EXPECT_EQ(hits(reader, fresh.top), change == "none") << missing;
    EXPECT_EQ(hits(reader, fresh.top), change == "none") << missing;
  }
}

// An edit inside a child region can keep the child's module name and still
// change its interface. The parent must miss once, and then HIT on the next
// unchanged run: the cached pre library must not keep the child's OLD decl,
// which the stored parent pre-body would otherwise resolve forever (the tmap
// wrapper re-mapped on every run after an edit). A row that still depends on
// the old interface must never hit through the refreshed decl, and the rows
// sharing only an unchanged child keep hitting. Checked in both library modes:
// the scoped per-cache libraries (tmap) and the process-wide singletons
// (pass.abc), each under its own directory so no process-wide singleton is
// shared with another test. Each mode is its own call, so a fatal ASSERT in one
// mode returns from that mode only and the other mode still runs.
void check_child_interface_change_in(const char* tag, const Kid_out& before, const Kid_out& after, bool scoped) {
  SCOPED_TRACE(scoped ? "scoped libraries (tmap)" : "shared libraries (pass.abc)");
  const std::string dir = std::string{"lgdb_child_iface_"} + tag + (scoped ? "_scoped" : "_shared");
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(dir + "_pre");
  {  // cold: every parent stored against the child's first interface
    Generation g(before);
    Region_cache cache(dir, 7, scoped);
    ASSERT_TRUE(g.store(cache, g.top));
    ASSERT_TRUE(g.store(cache, g.alt));
    ASSERT_TRUE(g.store(cache, g.side));
    cache.save();
  }
  {  // the edit: top__c2 keeps its name, changes its output's interface
    Generation g(after);
    Region_cache cache(dir, 7, scoped);
    EXPECT_FALSE(hits(cache, g.top)) << "a changed child interface must miss";
    EXPECT_TRUE(hits(cache, g.side)) << "a parent of the unchanged child must hit";
    ASSERT_TRUE(g.store(cache, g.top));  // refreshes the cached top__c2 decl
    // alt's cached pre-body was built against `before`: read through the
    // refreshed decl it could look identical, but it was never mapped for it.
    EXPECT_FALSE(hits(cache, g.alt)) << "a row built against the old child interface must not ride the new decl";
    EXPECT_TRUE(hits(cache, g.side)) << "the refresh must not disturb the unchanged child's rows";
    EXPECT_TRUE(hits(cache, g.top)) << "the parent stored this run hits";
    cache.save();
  }
  {  // the persisted child decl is exactly the current interface
    hhds::GraphLibrary saved;
    saved.load(dir + "_pre");
    auto kid = saved.find_io("top__c2");
    ASSERT_NE(kid, nullptr);
    const auto& outs = kid->get_output_pin_decls();
    ASSERT_EQ(outs.size(), 1u);
    EXPECT_EQ(outs[0].name, after.name) << "the cached child decl follows the current interface";
    EXPECT_EQ(outs[0].port_id, after.pid);
    EXPECT_EQ(outs[0].unsign, after.unsign);
    EXPECT_EQ(outs[0].bits, static_cast<uint32_t>(kBits));
    auto same = saved.find_io("top__c1");
    ASSERT_NE(same, nullptr);
    EXPECT_TRUE(same->has_output("q"));
  }
  {  // unchanged re-run: the parent must hit now
    Generation g(after);
    Region_cache cache(dir, 7, scoped);
    auto res = cache.lookup_compare(g.top.rb, g.top.pre.get(), "R");
    ASSERT_TRUE(res.hit) << "the parent must hit on the next unchanged run";
    EXPECT_TRUE(cache.reuse_hit(g.top.rb, res, &g.outlib));
    EXPECT_TRUE(hits(cache, g.side));
    EXPECT_FALSE(hits(cache, g.alt)) << "the stale row was dropped, not persisted under the new decl";
    Generation old(before);
    EXPECT_FALSE(hits(cache, old.top)) << "the old interface must not match the refreshed decl";
  }
}

void check_child_interface_change(const char* tag, const Kid_out& before, const Kid_out& after) {
  check_child_interface_change_in(tag, before, after, /*scoped=*/true);
  check_child_interface_change_in(tag, before, after, /*scoped=*/false);
}

}  // namespace

// A renamed boundary output.
TEST(AbcIncr, ChildInterfaceChangeRefreshesItsDeclSoTheParentHitsAgain) {
  check_child_interface_change("rename", {.name = "o_old", .pid = 2, .unsign = true}, {.name = "o_new", .pid = 2, .unsign = true});
}

// Same name, id and width; only the sign flips. The blackbox Sub seed folds the
// sign, so read through the refreshed decl a stale row looks identical: only
// the stale-row guard keeps `alt` from hitting.
TEST(AbcIncr, ChildOutputSignOnlyChangeRefreshesItsDeclSoTheParentHitsAgain) {
  check_child_interface_change("sign", {.name = "o", .pid = 2, .unsign = true}, {.name = "o", .pid = 2, .unsign = false});
}

// Same name, width and sign; only the numeric port id moves. The blackbox Sub
// seed keys ports by NAME and never sees this edit: the parent misses on its
// rewired driver pin id, and same_io_decls must see it or the persisted decl
// keeps the old id. A stale row's Sub still drives the old id, which the
// refreshed decl no longer declares.
TEST(AbcIncr, ChildOutputPortIdOnlyChangeRefreshesItsDeclSoTheParentHitsAgain) {
  check_child_interface_change("port_id", {.name = "o", .pid = 2, .unsign = true}, {.name = "o", .pid = 3, .unsign = true});
}
