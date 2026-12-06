// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sdc_subset.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

#include "pass/timing/sdc.hpp"

namespace livehd::placement::late {
namespace {
namespace fast = livehd::timing::fast;
[[noreturn]] void fail(const std::string& message) { throw std::invalid_argument("saved-SDC subset: " + message); }

// A saved stage has exact pin names and a single arrival/requirement per
// transition. Reject options whose meaning cannot be retained in that model.
class Saved_commands {
public:
  explicit Saved_commands(std::string_view design) : design_(design) {}
  void check(const std::vector<std::string>& words) {
    const auto& command = words.front();
    if (command == "current_design") {
      if (words.size() != 2 || words[1] != design_ || saw_design) {
        fail("current_design does not match the mapped design");
      }
      saw_design = true;
      return;
    }
    if (command == "get_ports" || command == "get_pins" || command == "get_clocks") {
      if (words.size() != 2 || words[1].empty() || words[1].find_first_of("*?") != std::string::npos) {
        fail("expected an exact selector");
      }
      return;
    }
    static const std::map<std::string, std::set<std::string>> options{
        {          "create_clock",                                         {"-name", "-period", "-waveform"}},
        {"create_generated_clock",                                        {"-name", "-source", "-divide_by"}},
        {      "set_clock_groups",                                      {"-name", "-asynchronous", "-group"}},
        {       "set_input_delay",                                                  {"-clock", "-add_delay"}},
        {      "set_output_delay",                                                  {"-clock", "-add_delay"}},
        {              "set_load",                                                             {"-pin_load"}},
        {      "set_driving_cell", {"-lib_cell", "-pin", "-input_transition_rise", "-input_transition_fall"}}
    };
    const auto rule = options.find(command);
    if (rule == options.end()) {
      fail("unsupported command: " + command);
    }
    std::set<std::string_view> specified;
    for (size_t i = 1; i < words.size(); ++i) {
      const auto& arg = words[i];
      if (arg.size() < 2 || arg[0] != '-' || !std::isalpha(static_cast<unsigned char>(arg[1]))) {
        continue;
      }
      if (!rule->second.contains(arg)) {
        fail(command + " unsupported option: " + arg);
      }
      if (!specified.insert(arg).second && arg != "-group") {
        fail("duplicate option: " + arg);
      }
      if (arg == "-name" && command.starts_with("create_") && i + 1 < words.size() && !names_.insert(words[i + 1]).second) {
        fail("duplicate clock");
      }
    }
    if (command == "set_load" && !specified.contains("-pin_load")) {
      fail("only explicit pin loads are supported");
    }
    if (command == "set_clock_groups" && !specified.contains("-asynchronous")) {
      fail("only asynchronous clock groups are supported");
    }
    if (command == "set_driving_cell"
        && (!specified.contains("-input_transition_rise") || !specified.contains("-input_transition_fall")
            || !specified.contains("-pin"))) {
      fail("driving cell needs an output pin and both input transitions");
    }
  }
  bool saw_design = false;

private:
  std::string_view      design_;
  std::set<std::string> names_;
};

std::string pin_name(const fast::Sdc_object& object) {
  auto name = object.name;
  if (object.kind == fast::Sdc_object::Kind::pin) {
    const auto slash = name.rfind('/');
    if (slash == name.npos) {
      fail("cell pin selector requires an instance path");
    }
    name[slash] = ':';
  }
  return name;
}
}  // namespace

Constraints read_saved_sdc(std::string_view text, std::string_view design, Sdc_units units) {
  if (!(units.time_ps > 0 && units.capacitance_ff > 0) || !std::isfinite(units.time_ps) || !std::isfinite(units.capacitance_ff)) {
    fail("invalid unit scale");
  }
  Saved_commands commands(design);
  const auto sdc = fast::read_sdc(text, {units.time_ps, units.capacitance_ff}, [&](const auto& words) { commands.check(words); });
  if (!sdc.unsupported.empty()) {
    fail(sdc.unsupported.front());
  }
  if (!commands.saw_design) {
    fail("missing current_design");
  }
  Constraints result;
  for (const auto& clock : sdc.clocks) {
    std::set<std::string> roots;
    for (const auto& object : clock.sources) {
      roots.insert(pin_name(object));
    }
    if (roots.empty()) {
      fail("clock requires a physical selector");
    }
    if (clock.generated) {
      const auto master = std::ranges::find(sdc.clocks, clock.master, &fast::Sdc::Clock::name);
      if (master == sdc.clocks.end() || master->period_ps != clock.period_ps || master->rise_ps != clock.rise_ps
          || master->fall_ps != clock.fall_ps) {
        fail("only same-waveform generated clocks are supported");
      }
      result.clock_aliases.emplace(clock.name, Clock_alias{clock.master, std::move(roots)});
    } else {
      auto& model     = result.clocks[clock.name];
      model.period_ps = clock.period_ps;
      model.phase_ps  = clock.rise_ps;
      if (clock.waveform_given) {
        if (!(clock.fall_ps > clock.rise_ps && clock.fall_ps < clock.rise_ps + clock.period_ps)) {
          fail("invalid clock waveform");
        }
        model.falling_ps = clock.fall_ps;
      }
      model.roots = std::move(roots);
    }
  }
  for (const auto& groups : sdc.clock_groups) {
    if (groups.groups.size() < 2) {
      fail("expected at least two explicit asynchronous groups");
    }
    for (size_t i = 0; i < groups.groups.size(); ++i) {
      for (size_t j = i + 1; j < groups.groups.size(); ++j) {
        for (const auto& first : groups.groups[i]) {
          for (const auto& second : groups.groups[j]) {
            result.asynchronous.emplace(first, second);
          }
        }
      }
    }
  }
  const Clock_system clocks({}, result.clocks, result.clock_aliases, result.asynchronous);
  for (const auto& delay : sdc.delays) {
    const auto  period = clocks.clocks[clocks.find(delay.clock)].model.period_ps;
    const auto& port   = delay.port.name;
    if (delay.input) {
      if (!result.inputs
               .emplace(port,
                        Input{
                            {delay.delay_ps, delay.delay_ps},
                            {},
                            {},
                            delay.clock
      })
               .second) {
        fail("multiple input-delay references: " + port);
      }
    } else {
      const double required = period - delay.delay_ps;
      if (!result.outputs
               .emplace(port,
                        Output{
                            {required, required},
                            {},
                            delay.clock
      })
               .second) {
        fail("multiple output-delay references: " + port);
      }
    }
  }
  for (const auto& load : sdc.loads) {
    const auto out = result.outputs.find(load.port.name);
    if (out == result.outputs.end() || load.load_ff < 0) {
      fail("invalid output pin load: " + load.port.name);
    }
    out->second.load_ff = {load.load_ff, load.load_ff};
  }
  for (const auto& drive : sdc.drives) {
    const auto in = result.inputs.find(drive.port.name);
    if (in == result.inputs.end()) {
      fail("driving cell without an input-delay boundary: " + drive.port.name);
    }
    in->second.driving_cell = Driving_cell{drive.cell, drive.pin, "", drive.edge_slew_ps};
  }
  result.complete = true;
  return result;
}
}  // namespace livehd::placement::late
