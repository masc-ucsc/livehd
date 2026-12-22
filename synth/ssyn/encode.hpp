// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <set>

#include "window.hpp"
namespace livehd::ssyn {
using Clause = std::vector<int>;
class Cnf {
  void* solver;
  int variables = 0;

public:
  Cnf();
  ~Cnf();
  Cnf(const Cnf&) = delete;
  Cnf& operator=(const Cnf&) = delete;
  int var() { return ++variables; }
  int one;
  void add(const Clause&);
  Clause choice(unsigned n, int enable);
  void limit(const Clause&, unsigned cap, int guard);
  void cell(const Master&, const Clause& pins, const Clause& outputs, int guard);
  int run(const Clause&, unsigned credits);
  bool value(int) const;
  bool failed(int) const;
};
struct Slot {
  int active;
  Clause cells, levels;
  std::vector<Clause> wires;
};
class Encoder {
  const Window& w;
  const Library& lib;
  std::vector<Slot> slots;
  std::vector<Clause> ports;
  std::set<uint32_t> rows;
  void pattern(uint32_t row);

public:
  Cnf sat;
  Clause bounds;
  unsigned max_depth() const { return slots.front().levels.size() - 1; }
  Clause at_depth(unsigned cap) const;
  Encoder(const Window&, const Library&, const Options&);
  int group(const Proposal&, bool open);
  void keep(int, unsigned, const Step&);
  void keep_outputs(int, const Pins&);
  Plan decode();
  int verify(const Plan&, unsigned credits);
  unsigned patterns() const { return rows.size(); }
};
}  // namespace livehd::ssyn
