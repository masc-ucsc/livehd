// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// lhd_net_writers: refuse a net that the importer cannot represent instead of dropping one of its writers.
//
// LiveHD gives every net one driver and has no high impedance. The native slang reader resolves a net with several
// writers into ordinary logic; the importer behind both yosys front ends kept one writer, or none when the front end
// emitted a `$tribuf` cell.

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-compare"

#include <string>
#include <vector>

#include "kernel/sigtools.h"
#include "kernel/yosys.h"

#pragma GCC diagnostic pop

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

constexpr const char* kAdvice = "read the design with --reader slang, which resolves such a net";

std::string source_of(const RTLIL::AttrObject* obj) {
  const auto src = obj->get_src_attribute();
  return src.empty() ? std::string{} : " at " + src;
}

// The name the source gives a net, when it has one: an output port, else the shortest one.
std::string name_of(RTLIL::Module* mod, const SigMap& sigmap, const RTLIL::SigBit& net, const RTLIL::SigBit& bit) {
  std::string best;
  bool best_port = false;
  for (auto* wire : mod->wires()) {
    if (!wire->name.isPublic() || wire->port_input || (best_port && !wire->port_output)) {
      continue;
    }
    for (int i = 0; i < GetSize(wire); ++i) {
      if (sigmap(RTLIL::SigBit(wire, i)) != net) {
        continue;
      }
      std::string name = log_signal(RTLIL::SigBit(wire, i));
      if (best.empty() || (wire->port_output && !best_port) || name.size() < best.size()) {
        best = std::move(name);
        best_port = wire->port_output;
      }
      break;
    }
  }
  return best.empty() ? log_signal(bit) : best;
}

// The names of each net without its constants: SigMap gives every net tied to 0 the same name.
SigMap wire_map(RTLIL::Module* mod) {
  SigMap wires;
  for (const auto& [lhs, rhs] : mod->connections()) {
    for (int i = 0; i < GetSize(lhs); ++i) {
      if (lhs[i].wire != nullptr && rhs[i].wire != nullptr) {
        wires.add(lhs[i], rhs[i]);
      }
    }
  }
  return wires;
}

// The net bits that something reads: a cell, or a port of the module.
pool<RTLIL::SigBit> read_nets(RTLIL::Module* mod, const SigMap& sigmap) {
  pool<RTLIL::SigBit> read;
  const auto add = [&](const RTLIL::SigSpec& sig) {
    for (const auto& bit : sigmap(sig)) {
      if (bit.wire != nullptr) {
        read.insert(bit);
      }
    }
  };
  for (auto* wire : mod->wires()) {
    if (wire->port_output) {
      add(wire);
    }
  }
  for (auto* cell : mod->cells()) {
    for (const auto& [port, sig] : cell->connections()) {
      if (!cell->known() || cell->input(port)) {
        add(sig);
      }
    }
  }
  return read;
}

// Refuse an output port that gets a z constant through multiplexers: `assign y = en ? d : 1'bz` when the front end does not
// emit a `$tribuf` cell.
void check_released_outputs(RTLIL::Module* mod, const SigMap& sigmap) {
  dict<RTLIL::SigBit, std::vector<RTLIL::SigBit>> through;  // a mux data input -> the mux outputs that can take its value
  std::vector<RTLIL::SigBit> work;
  dict<RTLIL::SigBit, RTLIL::Cell*> released;
  const auto release = [&](const RTLIL::SigBit& bit, RTLIL::Cell* by) {
    if (bit.wire != nullptr && released.insert({bit, by}).second) {
      work.push_back(bit);
    }
  };
  for (auto* cell : mod->cells()) {
    if (!cell->type.in(ID($mux), ID($pmux))) {
      continue;
    }
    const auto out = sigmap(cell->getPort(ID::Y));
    const auto data = [&](const RTLIL::SigSpec& in) {
      for (int i = 0; i < GetSize(in); ++i) {
        const auto from = sigmap(in[i]);
        const auto to = out[i % GetSize(out)];
        if (from.wire != nullptr) {
          through[from].push_back(to);
        } else if (from.data == RTLIL::State::Sz) {
          release(to, cell);
        }
      }
    };
    data(cell->getPort(ID::A));
    data(cell->getPort(ID::B));
  }
  while (!work.empty()) {
    const auto bit = work.back();
    work.pop_back();
    if (const auto it = through.find(bit); it != through.end()) {
      for (const auto& to : it->second) {
        release(to, released.at(bit));
      }
    }
  }
  if (released.empty()) {
    return;
  }
  for (auto* wire : mod->wires()) {
    if (!wire->port_output) {
      continue;
    }
    for (const auto& bit : sigmap(wire)) {
      if (const auto it = released.find(bit); it != released.end()) {
        log_error("Module %s: the output port %s can release (high impedance)%s: %s\n", log_id(mod), log_id(wire), source_of(it->second).c_str(), kAdvice);
      }
    }
  }
}

void check(RTLIL::Module* mod) {
  const SigMap sigmap(mod);
  // A net that nothing reads can lose a writer: the front ends give the `integer` of two loops one writer per process.
  const SigMap wires = wire_map(mod);
  const auto read = read_nets(mod, wires);
  dict<RTLIL::SigBit, std::vector<std::string>> writers;
  const auto add = [&](const RTLIL::SigSpec& sig, const std::string& what) {
    for (const auto& bit : sig) {
      if (bit.wire == nullptr) {
        continue;
      }
      if (read.count(wires(bit)) == 0) {
        continue;
      }
      const auto net = sigmap(bit);
      auto& list = writers[net];
      if (list.empty() && net.wire == nullptr) {
        list.push_back("a constant");
      }
      list.push_back(what);
      if (list.size() > 1) {
        log_error("Module %s: the net %s has several writers (%s, and %s): %s\n", log_id(mod), name_of(mod, sigmap, net, bit).c_str(), list[0].c_str(),
                  what.c_str(), kAdvice);
      }
    }
  };
  for (auto* wire : mod->wires()) {
    if (wire->port_input && !wire->port_output) {
      add(wire, std::string("the input port ") + log_id(wire));
    }
  }
  for (auto* cell : mod->cells()) {
    if (cell->type.in(ID($tribuf), ID($_TBUF_))) {
      log_error("Module %s: the net %s can release (high impedance)%s: %s\n", log_id(mod), log_signal(cell->getPort(ID::Y)), source_of(cell).c_str(), kAdvice);
    }
    if (!cell->known()) {
      continue;
    }
    for (const auto& [port, sig] : cell->connections()) {
      if (cell->output(port) && !cell->input(port)) {
        add(sig, std::string("the cell ") + log_id(cell) + source_of(cell));
      }
    }
  }
  check_released_outputs(mod, sigmap);
}

struct Lhd_net_writers_Pass : public Pass {
  Lhd_net_writers_Pass() : Pass("lhd_net_writers", "refuse a net with several writers or with high impedance") {}

  void help() override {
    log("\n");
    log("    lhd_net_writers [selection]\n");
    log("\n");
    log("Run after proc. Stop with an error when a net bit that something reads has more than one writer (cells,\n");
    log("input ports or a constant), when a cell can release its output, or when an output port can get a z\n");
    log("constant: LiveHD's importer would lose a writer or the high impedance.\n");
    log("\n");
  }

  void execute(std::vector<std::string> args, RTLIL::Design* design) override {
    log_header(design, "Executing LHD_NET_WRITERS pass (one writer per net bit).\n");
    extra_args(args, 1, design);
    for (auto* mod : design->selected_modules()) {
      check(mod);
    }
  }
} Lhd_net_writers_Pass;

PRIVATE_NAMESPACE_END
