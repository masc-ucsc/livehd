// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "release_align.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <string_view>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "hlop/dlop.hpp"
#include "node_util.hpp"

namespace livehd::lec {

namespace gu = livehd::graph_util;

namespace {

// The ports of one side, one direction.
struct Side_ports {
  absl::flat_hash_set<std::string> names;
  absl::flat_hash_set<std::string> bases;    // "io" of a port "io.valid"
  std::map<std::string, std::string> pairs;  // value port -> its mask
};

std::map<std::string, std::string> side_pairs(const hhds::Graph& g, const hhds::GraphIO& io, bool input) {
  std::map<std::string, std::string> out;
  absl::flat_hash_map<uint32_t, std::string_view> by_id;
  const auto& decls = input ? io.get_input_pin_decls() : io.get_output_pin_decls();
  for (const auto& d : decls) {
    const auto pin = input ? g.get_input_pin(d.name) : g.get_output_pin(d.name);
    if (pin.is_invalid() || !pin.attr(attrs::drive_port).has()) {
      continue;
    }
    if (by_id.empty()) {
      for (const auto& port : decls) {
        by_id.emplace(static_cast<uint32_t>(port.port_id), port.name);
      }
    }
    if (const auto it = by_id.find(pin.attr(attrs::drive_port).get()); it != by_id.end()) {
      out.emplace(d.name, std::string(it->second));
    }
  }
  return out;
}

Side_ports side_ports(const hhds::GraphIO& io, bool input, std::map<std::string, std::string> pairs) {
  Side_ports out{.names = {}, .bases = {}, .pairs = std::move(pairs)};
  for (const auto& d : input ? io.get_input_pin_decls() : io.get_output_pin_decls()) {
    out.names.insert(d.name);
    for (size_t dot = d.name.find('.'); dot != std::string::npos; dot = d.name.find('.', dot + 1)) {
      out.bases.insert(d.name.substr(0, dot));
    }
  }
  return out;
}

int port_width(const hhds::Graph& g, const hhds::GraphIO& io, const std::string& name, bool input) {
  return std::max(1, gu::real_width(input ? g.get_input_pin(name) : g.get_output_pin(name), io, name));
}

}  // namespace

Release_alignment align_release_pairs(const hhds::Graph& ref, const hhds::Graph& impl) {
  Release_alignment out;
  const auto ref_io = ref.get_io();
  const auto impl_io = impl.get_io();
  if (!ref_io || !impl_io) {
    return out;
  }
  for (const bool input : {true, false}) {
    auto ref_pairs = side_pairs(ref, *ref_io, input);
    auto impl_pairs = side_pairs(impl, *impl_io, input);
    if (ref_pairs == impl_pairs) {
      continue;  // no port that can release, or the same masks
    }
    const auto r = side_ports(*ref_io, input, std::move(ref_pairs));
    const auto i = side_ports(*impl_io, input, std::move(impl_pairs));
    const auto add = [&](std::vector<Release_edit>& edits, const Side_ports& side, const hhds::Graph& other, const hhds::GraphIO& other_io,
                         const std::string& value, const std::string& drive) {
      // A side whose mask lost its attribute still declares it by name.
      if ((side.names.contains(value) || side.bases.contains(value)) && !side.names.contains(drive)) {
        edits.push_back({.value = value, .drive = {}, .name = drive, .width = port_width(other, other_io, value, input), .input = input});
      }
    };
    absl::flat_hash_set<std::string> taken;  // a mask belongs to one port
    for (const auto& [value, drive] : r.pairs) {
      if (const auto it = i.pairs.find(value); it == i.pairs.end()) {
        add(out.impl, i, ref, *ref_io, value, drive);
      } else if (it->second != drive && taken.insert(it->second).second) {
        out.impl.push_back({.value = value, .drive = it->second, .name = drive, .width = port_width(impl, *impl_io, it->second, input), .input = input});
      }
    }
    for (const auto& [value, drive] : i.pairs) {
      if (!r.pairs.contains(value)) {
        add(out.ref, r, impl, *impl_io, value, drive);
      }
    }
  }
  if (out.empty()) {
    return out;
  }

  // A name the other side uses for an unrelated port: both sides take a new one.
  const auto declared = [](const hhds::GraphIO& io, const std::string& name) { return io.has_input(name) || io.has_output(name); };
  const auto renamed = [](const std::vector<Release_edit>& edits, const std::string& name) {
    return std::ranges::any_of(edits, [&](const Release_edit& e) { return e.drive == name; });
  };
  const auto settle = [&](std::vector<Release_edit>& edits, const hhds::GraphIO& io, std::vector<Release_edit>& other_edits, const hhds::GraphIO& other_io) {
    for (size_t k = 0, n = edits.size(); k < n; ++k) {
      if (!declared(io, edits[k].name) || renamed(edits, edits[k].name)) {
        continue;
      }
      const auto old = edits[k].name;
      auto fresh = old;
      do {
        fresh += "_mask";
      } while (declared(io, fresh) || declared(other_io, fresh));
      edits[k].name = fresh;
      other_edits.push_back({.value = edits[k].value, .drive = old, .name = fresh, .width = edits[k].width, .input = edits[k].input});
    }
  };
  settle(out.impl, *impl_io, out.ref, *ref_io);
  settle(out.ref, *ref_io, out.impl, *impl_io);
  return out;
}

void apply_release_edits(hhds::Graph& top, const std::vector<Release_edit>& edits) {
  if (edits.empty()) {
    return;
  }
  const auto io = top.get_io();
  hhds::Port_id next = 0;
  for (const auto& port : io->decls_in_port_order()) {
    next = std::max(next, static_cast<hhds::Port_id>(port.decl->port_id + 1));
  }
  // Take every old name away first: two masks can trade names.
  std::vector<std::vector<hhds::Pin_class>> ends(edits.size());
  for (size_t k = 0; k < edits.size(); ++k) {
    const auto& e = edits[k];
    if (e.drive.empty()) {
      continue;
    }
    if (e.input) {
      const auto pin = top.get_input_pin(e.drive);
      for (const auto& edge : pin.out_edges()) {
        ends[k].push_back(edge.sink);
      }
      for (const auto& sink : ends[k]) {
        sink.del_sink(pin);
      }
      io->delete_input(e.drive);
    } else {
      const auto pin = top.get_output_pin(e.drive);
      for (const auto& driver : pin.get_driver_pins()) {
        ends[k].push_back(driver);
      }
      for (const auto& driver : ends[k]) {
        pin.del_sink(driver);
      }
      io->delete_output(e.drive);
    }
  }
  for (size_t k = 0; k < edits.size(); ++k) {
    const auto& e = edits[k];
    const auto id = next++;
    if (e.input) {
      io->add_input(e.name, id);
    } else {
      io->add_output(e.name, id);
    }
    io->set_bits(e.name, static_cast<uint32_t>(e.width));
    io->set_unsign(e.name, true);
    if (e.input) {
      const auto pin = top.get_input_pin(e.name);
      gu::set_ubits(pin, e.width);
      for (const auto& sink : ends[k]) {
        sink.connect_driver(pin);
      }
    } else {
      const auto pin = top.get_output_pin(e.name);
      if (e.drive.empty()) {
        pin.connect_driver(gu::create_const(top, *Dlop::get_mask_value(e.width)));
      }
      for (const auto& driver : ends[k]) {
        pin.connect_driver(driver);
      }
    }
    // An output without a mask never releases, so its value needs no attribute.
    if (e.input || !e.drive.empty()) {
      if (const auto value = e.input ? top.get_input_pin(e.value) : top.get_output_pin(e.value); !value.is_invalid()) {
        value.attr(attrs::drive_port).set(static_cast<uint32_t>(id));
      }
    }
  }
}

std::string release_alignment_note(const Release_alignment& alignment) {
  std::string out;
  const auto one_side = [&](const std::vector<Release_edit>& edits, std::string_view side) {
    std::string always;
    for (const auto& e : edits) {
      if (!e.input && e.drive.empty()) {
        always += (always.empty() ? "" : ",") + e.value;
      }
    }
    if (!always.empty()) {
      out += std::format("; output(s) {} never release in {}: compared with a drive mask of all ones", always, side);
    }
  };
  one_side(alignment.ref, "ref");
  one_side(alignment.impl, "impl");
  return out;
}

}  // namespace livehd::lec
