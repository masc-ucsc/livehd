// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <set>

#include "backedit.hpp"

namespace livehd::bsyn {

// Includes controls without timing arcs. Iterating the timer's endpoints alone
// would hide the very checks a Liberty or clock binding failed to supply.
bool clock_control(const fast::Netlist& nl, uint32_t pin);
bool clock_checks_complete(Timer& timer);

class Control_audit {
  struct Record {
    std::string seed, selected;
    unsigned visits = 0, eligible_visits = 0, limited = 0;
    unsigned trials = 0, rejected = 0, accepted = 0;
    bool promoted = false;
  };
  std::map<std::string, Record> records;
  std::string conflict;
  // Pin numbers belong to one binding. Trial edits instead refer to
  // (definition, instance) and can touch the paths of several occurrences.
  std::map<uint32_t, Record*> pins;
  std::map<std::pair<std::string, std::string>, std::set<Record*>> roots;

public:
  enum class Event { trial, rejected, accepted };
  void capture(Timer& timer, bool seed);
  const std::string& model_conflict() const { return conflict; }
  void visit(uint32_t pin, bool promoted, bool eligible, bool limited);
  void edits(const Edit& lead, std::span<const Edit> others, Event event);
  std::string json() const;
};

}  // namespace livehd::bsyn
