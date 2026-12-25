// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "path_colors.hpp"

#include <algorithm>
#include <map>

#include "absl/container/flat_hash_set.h"
#include "node_util.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {

using Steps = std::vector<hhds::Hier_attr_step>;

hhds::Attr_key key_of(const hhds::Node_class& node) {
  return hhds::make_node_attr_key(static_cast<uint64_t>(node.get_debug_nid() & ~static_cast<hhds::Nid>(3)));
}

hhds::Hier_attr_step step_of(const hhds::Node_class& instance) {
  const auto site = instance.get_definition_index();
  return {site.gid, site.value, std::nullopt};
}

// The definition an instance opens in the flat view, null for one that stays a node there.
hhds::Graph* opened(const hhds::Node_class& node, const absl::flat_hash_set<const hhds::Graph*>& ours) {
  if (gu::type_op_of(node) != Ntype_op::Sub || node.is_loop_subnode()) {
    return nullptr;
  }
  const auto callee = node.get_subnode_graph();
  return callee && ours.contains(callee.get()) ? callee.get() : nullptr;
}

absl::flat_hash_set<const hhds::Graph*> set_of(Path_colors::Graphs definitions) {
  absl::flat_hash_set<const hhds::Graph*> ours;
  for (const auto& graph : definitions) {
    if (graph) {
      ours.insert(graph.get());
    }
  }
  return ours;
}

}  // namespace

Path_colors::Path_colors(Graphs definitions, Graphs roots) {
  // pass.color colors the design below each root and, on its own, below each definition that stays one.
  absl::flat_hash_set<hhds::Gid> colored;
  for (const auto& graph : definitions) {
    if (const auto* store = graph ? graph->find_attr_store(attrs::hier_color) : nullptr) {
      for (const auto& [key, color] : *store) {
        colored.insert(key.root_gid);
      }
    }
  }
  if (colored.empty()) {
    return;
  }
  const auto ours = set_of(definitions);
  struct Frame {
    hhds::Graph* graph;
    hhds::Gid root;
    Steps steps;
  };
  std::vector<Frame> frames;  // by context
  absl::flat_hash_map<hhds::Hier_attr_key, uint32_t, hhds::Hier_attr_key_hash> context_at;
  const auto open = [&](hhds::Graph* graph, hhds::Gid root, Steps steps) {
    const auto context = static_cast<uint32_t>(contexts_.size());
    const auto* store = graph->find_attr_store(attrs::hier_color);
    contexts_.push_back({.is_root = steps.empty(), .by_path = !steps.empty() && store != nullptr && !store->empty()});
    context_at.emplace(hhds::Hier_attr_key{root, steps, 0}, context);
    frames.push_back({graph, root, std::move(steps)});
    return context;
  };
  const auto open_root = [&](hhds::Graph* graph) {
    const auto [it, added] = roots_.try_emplace(graph->get_gid(), 0);
    if (added) {
      it->second = open(graph, graph->get_gid(), {});
    }
    return it->second;
  };
  size_t at = 0;
  for (const auto& root : roots) {
    if (!root) {
      continue;
    }
    open_root(root.get());
    for (; at < frames.size(); ++at) {
      for (const auto node : frames[at].graph->body().nodes()) {
        if (auto* callee = opened(node, ours)) {
          uint32_t below = 0;
          if (colored.contains(callee->get_gid())) {
            below = open_root(callee);
          } else {
            auto steps = frames[at].steps;
            steps.push_back(step_of(node));
            below = open(callee, frames[at].root, std::move(steps));
          }
          contexts_[at].instances.emplace(node.get_debug_nid(), below);  // open() moved contexts_
        }
      }
    }
  }

  for (const auto& graph : definitions) {
    if (!graph) {
      continue;
    }
    for (const auto node : graph->body().nodes()) {
      if (gu::has_color(node)) {
        first_ = std::max(first_, gu::color_of(node));
      }
    }
    if (const auto* store = graph->find_attr_store(attrs::hier_color)) {
      for (const auto& [key, color] : *store) {
        first_ = std::max(first_, color);
      }
    }
  }
  ++first_;

  std::map<Colors, int32_t> class_of;
  for (const auto& graph : definitions) {
    const auto* store = graph ? graph->find_attr_store(attrs::hier_color) : nullptr;
    if (store == nullptr) {
      continue;
    }
    absl::flat_hash_map<hhds::Attr_key, Colors> colors;
    for (const auto& [key, color] : *store) {
      hhds::Hier_attr_key path{key.root_gid, key.steps, 0};
      auto it = context_at.find(path);
      if ((it == context_at.end() || frames[it->second].graph != graph.get()) && !path.steps.empty()) {
        path.steps.pop_back();  // a node that is itself an instance is colored at its own path
        it = context_at.find(path);
      }
      if (it != context_at.end() && frames[it->second].graph == graph.get()) {
        colors[key.flat_key].emplace_back(it->second, color);
      }
    }
    // Numbered in body order: the store has none.
    for (const auto node : graph->body().nodes()) {
      if (const auto it = colors.find(key_of(node)); it != colors.end()) {
        std::ranges::sort(it->second);
        const auto [cls, added] = class_of.try_emplace(it->second, first_ + static_cast<int32_t>(classes_.size()));
        if (added) {
          classes_.push_back(it->second);
        }
        gu::set_color(node, cls->second);
      }
    }
    graph->attr_clear(attrs::hier_color);
  }
}

std::optional<int32_t> Path_colors::color(int32_t cls, uint32_t context) const {
  const auto& colors = classes_[static_cast<size_t>(cls - first_)];
  const auto it = std::ranges::lower_bound(colors, context, {}, &Colors::value_type::first);
  return it != colors.end() && it->first == context ? std::optional{it->second} : std::nullopt;
}

void Path_colors::restore(Graphs definitions, Graphs roots) const {
  if (classes_.empty()) {
    return;
  }
  const auto ours = set_of(definitions);
  absl::flat_hash_set<hhds::Gid> done;
  absl::flat_hash_set<const hhds::Graph*> by_path;
  struct Frame {
    hhds::Graph* graph;
    hhds::Gid root;
    Steps steps;
    uint32_t context;
  };
  std::vector<Frame> work;
  const auto open_root = [&](hhds::Graph* graph, uint32_t context) {
    if (done.insert(graph->get_gid()).second) {
      work.push_back({graph, graph->get_gid(), {}, context});
    }
  };
  for (const auto& root : roots) {
    if (const auto start = root ? roots_.find(root->get_gid()) : roots_.end(); start != roots_.end()) {
      open_root(root.get(), start->second);
    }
    while (!work.empty()) {
      const auto frame = std::move(work.back());
      work.pop_back();
      const auto& context = contexts_[frame.context];
      if (context.by_path) {
        by_path.insert(frame.graph);
      }
      for (const auto node : frame.graph->body().nodes()) {
        if (gu::has_color(node) && gu::color_of(node) >= first_) {
          if (const auto own = color(gu::color_of(node), frame.context)) {
            auto steps = frame.steps;
            if (gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io()) {
              steps.push_back(step_of(node));
            }
            hhds::AttrRef<attrs::hier_color_t>{frame.graph, key_of(node), frame.root, std::move(steps)}.set(*own);
          }
        }
        auto* callee = opened(node, ours);
        const auto it = callee != nullptr ? context.instances.find(node.get_debug_nid()) : context.instances.end();
        if (it == context.instances.end()) {
          continue;
        }
        if (contexts_[it->second].is_root) {
          open_root(callee, it->second);
        } else {
          auto steps = frame.steps;
          steps.push_back(step_of(node));
          work.push_back({callee, frame.root, std::move(steps), it->second});
        }
      }
    }
  }
  // Any other color of a definition colored by path is one of a shared body that was opened into it.
  for (const auto& graph : definitions) {
    if (graph) {
      for (const auto node : graph->body().nodes()) {
        if (gu::has_color(node) && (gu::color_of(node) >= first_ || by_path.contains(graph.get()))) {
          gu::del_color(node);
        }
      }
    }
  }
}

}  // namespace livehd::synth
