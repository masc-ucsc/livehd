// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lnet_blif.hpp"

#include <array>
#include <format>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace livehd::synth {
namespace {
// The words of the next line that has any, with the lines that continue it. False at the end of the file.
bool next_line(std::istream& in, std::vector<std::string>& words) {
  words.clear();
  std::string line;
  while (std::getline(in, line)) {
    if (line.ends_with('\r')) {
      line.pop_back();
    }
    const bool more = line.ends_with('\\');
    if (more) {
      line.pop_back();
    }
    constexpr std::string_view blank = " \t\r";
    for (size_t at = line.find_first_not_of(blank); at != std::string::npos;) {
      const auto end = line.find_first_of(blank, at);
      words.push_back(line.substr(at, end - at));
      at = line.find_first_not_of(blank, end);
    }
    if (!more && !words.empty()) {
      return true;
    }
  }
  if (!words.empty()) {
    throw std::runtime_error("incomplete BLIF line continuation");
  }
  return false;
}
}  // namespace

void write_blif(const Lnet& net, std::string_view model, std::ostream& out) {
  for (const auto& latch : net.latches()) {
    if (latch.d == Lnet::kNone) {
      throw std::runtime_error(std::format("latch '{}' has no next state", latch.name));
    }
  }
  std::vector<std::string> names(net.size());
  out << ".model " << model << "\n.inputs";
  const auto input = [&](Lid node, char table, size_t index) {
    names[node] = std::format("{}{}", table, index);
    out << " \\\n" << names[node];
  };
  for (size_t i = 0; i < net.inputs().size(); ++i) {
    input(net.inputs()[i].node, 'i', i);
  }
  for (size_t i = 0; i < net.latches().size(); ++i) {
    input(net.latches()[i].q, 'q', i);
  }
  out << "\n.outputs";
  for (size_t i = 0; i < net.outputs().size(); ++i) {
    out << " \\\no" << i;
  }
  for (size_t i = 0; i < net.latches().size(); ++i) {
    out << " \\\nd" << i;
  }
  out << '\n';
  for (Lid id = 0; id < net.size(); ++id) {
    const auto kind = net.kind(id);
    if (kind == Lnet::Kind::source || (kind == Lnet::Kind::constant && net.fanout_count(id) == 0)) {
      continue;
    }
    names[id] = std::format("n{}", id);
    out << ".names";
    for (const auto in : net.fanins(id)) {
      out << ' ' << names[in];
    }
    out << ' ' << names[id] << '\n';
    const auto inputs = net.fanin_count(id);
    for (uint32_t x = 0; x < (1U << inputs); ++x) {
      if (net.eval(id, x)) {
        for (uint32_t i = 0; i < inputs; ++i) {
          out << ((x >> i) & 1U);
        }
        out << (inputs != 0 ? " 1\n" : "1\n");
      }
    }
  }
  const auto output = [&](Lid node, char table, size_t index) { out << ".names " << names[node] << ' ' << table << index << "\n1 1\n"; };
  for (size_t i = 0; i < net.outputs().size(); ++i) {
    output(net.outputs()[i].node, 'o', i);
  }
  for (size_t i = 0; i < net.latches().size(); ++i) {
    output(net.latches()[i].d, 'd', i);
  }
  out << ".end\n";
}

Lnet read_blif(std::istream& in) {
  const auto refuse = [](std::string_view why, std::string_view what) { throw std::runtime_error(std::format("{} '{}'", why, what)); };
  Lnet net;
  std::unordered_map<std::string, Lid> nodes;
  std::vector<std::string> outputs, table, words;  // `table`: the names of the open table, its output last
  std::array<uint64_t, (1U << Lnet::kMaxFanin) / 64> bits{};
  const auto drive = [&](const std::string& name, Lid node) {
    if (!nodes.emplace(name, node).second) {
      refuse("a second driver of", name);
    }
  };
  const auto node_of = [&](const std::string& name) {
    const auto it = nodes.find(name);
    if (it == nodes.end()) {
      refuse("no driver of", name);
    }
    return it->second;
  };
  const auto close_table = [&] {
    if (table.empty()) {
      return;
    }
    std::vector<Lid> fanins;
    for (size_t i = 0; i + 1 < table.size(); ++i) {
      fanins.push_back(node_of(table[i]));
    }
    if (fanins.empty()) {
      drive(table.back(), net.add_constant(bits[0] != 0));
    } else if (fanins.size() == 1 && bits[0] == 0b10) {
      drive(table.back(), fanins[0]);  // another name of the same node
    } else if (fanins.size() <= 6) {
      drive(table.back(), net.add_lut(fanins, bits[0]));
    } else {
      drive(table.back(), net.add_lut(fanins, std::span<const uint64_t>(bits).first(size_t{1} << (fanins.size() - 6))));
    }
    table.clear();
  };
  if (!next_line(in, words) || words.front() != ".model" || words.size() < 2) {
    throw std::runtime_error("missing BLIF model");
  }
  bool ended = false;
  while (!ended && next_line(in, words)) {
    if (words[0].front() != '.') {
      const auto inputs = table.empty() ? 0 : table.size() - 1;
      if (table.empty() || words.size() != (inputs != 0 ? 2 : 1) || words.back() != "1" || (inputs != 0 && words[0].size() != inputs)
          || words[0].find_first_not_of("01") != std::string::npos) {
        refuse("not a line of a table:", words[0]);
      }
      uint32_t x = 0;
      for (uint32_t i = 0; i < inputs; ++i) {
        x |= static_cast<uint32_t>(words[0][i] == '1') << i;
      }
      bits[x / 64] |= uint64_t{1} << (x % 64);
      continue;
    }
    close_table();
    const std::span<const std::string> names = std::span(words).subspan(1);
    if (words[0] == ".inputs") {
      for (const auto& name : names) {
        drive(name, net.add_input(name));
      }
    } else if (words[0] == ".outputs") {
      outputs.insert(outputs.end(), names.begin(), names.end());
    } else if (words[0] == ".names" && !names.empty() && names.size() <= Lnet::kMaxFanin + 1) {
      table.assign(names.begin(), names.end());
      bits = {};
    } else if (words[0] == ".end" && names.empty()) {
      ended = true;
    } else {
      refuse("cannot read", words[0]);
    }
  }
  if (!ended) {
    refuse("the file ends before", ".end");
  }
  if (next_line(in, words)) {
    refuse("unexpected data after .end:", words.front());
  }
  for (const auto& name : outputs) {
    net.add_output(node_of(name), name);
  }
  return net;
}

}  // namespace livehd::synth
