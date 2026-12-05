// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"
#include "rapidjson/document.h"

namespace livehd::synth {
class Region_cache;
struct Wire_load {
  double                       capacitance_ff_um = 0, resistance_ohm_um = 0;
  std::map<unsigned, double>   length_um;
  std::map<unsigned, unsigned> samples;
  bool                         empty() const { return length_um.empty() || capacitance_ff_um <= 0; }
};
struct Io_environment {
  std::map<std::string, double> inputs, required;
  Wire_load                     wire;
  // Current timing snapshot only. Workdir feedback records the boundary times.
  struct Critical_ports {
    std::set<std::string> inputs, outputs;
  };
  std::optional<Critical_ports> critical_ports;
  // Every output of the region is on a net with a clock pin (a discrete clock gate, a clock buffer or mux). Such a
  // region is clock network: a remap may buffer the gated clock, and the buffer is then placed like logic, far from
  // the gate's latch (Sky130HD NVDLA partition_a: 1.2 mm, and no clock tree could be built). It is not resynthesized.
  bool                          drives_clock = false;
};
// A physical pin in the region's definition; bus port bits use name[bit].
struct Io_binding {
  std::string port, instance, pin;
  bool        input = false;
};
struct Io_decision {
  std::string             module, decision, input, output;
  bool                    checked = false, fired = false, accepted = false;
  double                  slack_before_ps = 0, slack_after_ps = 0, delta_ps = 0, seconds = 0;
  double                  no_wire_delay_ps = 0, wire_delay_ps = 0;
  double                  required_period_ps = 0, requested_period_ps = 0;
  double                  area  = 0;
  unsigned                gates = 0;
  std::vector<Io_binding> bindings;
};
// One private backend session per flow, shared by stage-level checks only.
struct Io_mapper {
  using Check = std::function<Io_decision(hhds::Graph&, const Io_environment&, const Io_environment&, double, double, bool)>;
  Check                                                        check;
  std::function<std::vector<Io_binding>(hhds::Graph&)>         bindings;
  std::function<void(std::shared_ptr<class Io_store>)>         attach_store;
  std::function<void(hhds::GraphLibrary&, const std::string&)> refine;
  Io_decision operator()(hhds::Graph& graph, const Io_environment& env, const Io_environment& used, double period, double percent,
                         bool apply) const {
    return check(graph, env, used, period, percent, apply);
  }
};
using Io_mapper_factory = std::function<Io_mapper(const std::map<std::string, std::string>&)>;
bool      register_io_mapper(std::string name, Io_mapper_factory factory);
Io_mapper make_io_mapper(const std::string& name, const std::map<std::string, std::string>& options);

// Persistent state is published once per completed placement stage, never in
// the GP timing callback. A cache miss invalidates timing, but not wire loads.
class Io_store {
public:
  // Query a complete private replacement or a staged master-swap proposal
  // before it is published. No reservation is consumed by this callback.
  using Rewrite_admission = std::function<bool(hhds::Graph&, const std::map<uint64_t, std::string>&)>;
  Rewrite_admission admit_physical_rewrite;
  struct Mapping {
    std::string flow;
    double      budget_ps = 0;
    bool        custom    = false;
  };
  std::map<std::string, Mapping> mappings;
  struct Row {
    std::string    netlist, stage, run;
    Io_environment used, placed;
    double         failed_budget_ps   = 0;
    double         required_period_ps = 0, requested_period_ps = 0;
    Io_environment target_environment;
  };
  explicit Io_store(std::string directory, double period_ps, bool persistent = true, std::string timing_identity = {});
  void                       invalidate(const std::string& module);
  void                       mapping(const std::string& module, Mapping value);
  bool                       record(const std::string& module, std::string identity, std::string stage, Io_environment environment);
  void                       used(const std::string& module, std::string identity, const Io_environment& environment);
  // Boundary cell resizing changes a mapped identity without a new synthesis
  // attempt. Keep its target history but discard the old placement sample.
  void                       refined(const std::string& module, std::string identity);
  void                       failed_target(const std::string& module, std::string identity, double budget_ps);
  bool                       target_failed(const std::string& module, const std::string& identity, double budget_ps) const;
  void                       covered_target(const std::string& module, std::string identity, double period_ps, double requested_ps,
                                            const Io_environment& environment);
  bool                       target_covered(const std::string& module, const std::string& identity, double period_ps,
                                            const Io_environment& environment) const;
  void                       save() const;
  // Flow-step checkpoints (lhd/flow_steps.hpp): the whole in-memory store (rows, wire loads, mappings, run id) as one
  // JSON document, persistent or not; restore() replaces this store's content with it, doubles exact.
  std::string                snapshot() const;
  void                       restore(const std::string& text);
  const Wire_load&           wire(const std::string& module) const;
  std::map<std::string, Row> rows;
  std::map<std::string, Wire_load> wires;
  Wire_load                        global_wire;
  std::shared_ptr<Region_cache>    cache;
  std::string                      directory, run_id;
  double                           period_ps;

private:
  void                                load_state(const rapidjson::Document& timing, const rapidjson::Document& wire);
  std::pair<std::string, std::string> documents() const;  // io_timing.json, wire_load.json
  std::mutex  mapping_mutex_;
  bool        persistent_;
  std::string timing_identity_;
};
std::string mapped_identity(hhds::Graph& graph);
std::string environment_identity(const Io_environment& environment);
std::string describe_environment(const Io_environment& environment);
int         io_stage_rank(const std::string& stage);
bool        io_trigger(double slack_ps, double tightening_ps, double period_ps, double percent);
}  // namespace livehd::synth
