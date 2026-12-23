// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag_cleanup.hpp"

#include "xag_satsweep.hpp"

namespace livehd::xag {
Cleanup_result clean_region(const Xag_region& source, const Residual_options& options, Budget& search) {
  Cleanup_result result;
  if (source.status != Status::feasible) {
    result.reason = "invalid region";
    return result;
  }
  // The SAT sweep runs first, on its own allowance: the residual rounds
  // start from the swept network, and a cleanup refused for lack of search
  // credits (admission or residual round) still publishes the sweep. Its sources sit at source_index + 1 like any rebuild.
  std::optional<Xag_region> swept;
  Residual_report sweep_report;
  if (options.sat_sweep) {
    Residual_network net;
    net.graph = source.graph;
    for (const auto& output : source.outputs) {
      net.outputs.push_back(output.signal);
    }
    for (const auto& state : source.state) {
      net.outputs.push_back(state.d);
    }
    const auto rebound = [&](Xsignal old) -> std::optional<Xsignal> {
      if (old.inverted || old.id >= source.graph.size() || source.graph.node(old.id).kind != Xag::Kind::source) {
        return {};
      }
      return Xsignal{source.graph.node(old.id).source_index + 1, false};
    };
    bool bindable = true;
    for (const auto input : source.inputs) {
      bindable &= rebound(input).has_value();
    }
    for (const auto& state : source.state) {
      bindable &= rebound(state.q).has_value();
    }
    if (bindable && sat_sweep_residual(net, options, search, sweep_report)) {
      Xag_region r;
      for (const auto input : source.inputs) {
        r.inputs.push_back(*rebound(input));
      }
      for (size_t i = 0; i < source.state.size(); ++i) {
        const auto& state = source.state[i];
        r.state.push_back({state.name, state.init, *rebound(state.q), net.outputs[source.outputs.size() + i]});
      }
      for (size_t i = 0; i < source.outputs.size(); ++i) {
        r.outputs.push_back({source.outputs[i].name, net.outputs[i]});
      }
      r.graph = std::move(net.graph);
      r.status = Status::feasible;
      swept = std::move(r);
    }
    if (search.resource_exhausted) {
      result.status = Status::search_exhausted;
      result.reason = "SAT sweep process admission";
      return result;
    }
  }
  const auto keep_sweep = [&] {
    result.report.sat_sweep_candidates = sweep_report.sat_sweep_candidates;
    result.report.sat_sweep_calls = sweep_report.sat_sweep_calls;
    result.report.sat_sweep_merged = sweep_report.sat_sweep_merged;
    result.report.sat_sweep_refuted = sweep_report.sat_sweep_refuted;
    result.report.sat_sweep_undecided = sweep_report.sat_sweep_undecided;
    result.report.sat_sweep_work = sweep_report.sat_sweep_work;
    result.report.limits.insert(result.report.limits.end(), sweep_report.limits.begin(), sweep_report.limits.end());
  };
  if (!search.spend(source.inputs.size() + source.state.size() + source.outputs.size())) {
    result.status = Status::search_exhausted;
    result.reason = "region cleanup admission budget";
    if (swept) {
      keep_sweep();
      result.region = std::move(*swept);  // the search remainder is spent; the sweep has its own allowance
    }
    return result;
  }
  const Xag_region& base = swept ? *swept : source;
  std::vector<Xsignal> roots;
  for (const auto& output : base.outputs) {
    roots.push_back(output.signal);
  }
  for (const auto& state : base.state) {
    roots.push_back(state.d);
  }
  auto optimized = optimize_residual(base.graph, roots, options, search);
  result.status = optimized.status;
  result.reason = std::move(optimized.reason);
  result.report = std::move(optimized.report);
  keep_sweep();
  if (!optimized.network) {
    if (swept && optimized.status != Status::invalid && !search.resource_exhausted) {
      result.region = std::move(*swept);  // the residual round was refused; the sweep stands
    }
    return result;
  }
  auto& network = *optimized.network;
  Xag_region region;
  const auto port = [&](Xsignal old) -> std::optional<Xsignal> {
    if (old.inverted || old.id >= base.graph.size() || base.graph.node(old.id).kind != Xag::Kind::source) {
      return {};
    }
    const auto index = base.graph.node(old.id).source_index;
    if (index >= network.graph.input_names().size()) {
      return {};
    }
    // Rebuilds emit every original source first, in its original order.
    const Xsignal signal{index + 1, false};
    if (network.graph.node(signal.id).kind != Xag::Kind::source || network.graph.node(signal.id).source_index != index) {
      return {};
    }
    return signal;
  };
  for (auto input : base.inputs) {
    const auto signal = port(input);
    if (!signal) {
      result.status = Status::invalid;
      result.reason = "invalid region cleanup input correspondence";
      return result;
    }
    region.inputs.push_back(*signal);
  }
  for (size_t i = 0; i < base.state.size(); ++i) {
    const auto& state = base.state[i];
    const auto q = port(state.q);
    if (!q) {
      result.status = Status::invalid;
      result.reason = "invalid region cleanup state correspondence";
      return result;
    }
    region.state.push_back({state.name, state.init, *q, network.outputs[base.outputs.size() + i]});
  }
  for (size_t i = 0; i < base.outputs.size(); ++i) {
    region.outputs.push_back({base.outputs[i].name, network.outputs[i]});
  }
  region.graph = std::move(network.graph);
  region.status = Status::feasible;
  result.region = std::move(region);
  return result;
}
}  // namespace livehd::xag
