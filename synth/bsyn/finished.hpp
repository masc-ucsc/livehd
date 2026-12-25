// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "hhds/graph.hpp"

namespace livehd::bsyn {

// The netlist of each module as the cell rounds left it.
//
// The rounds start from the cells that sizing and buffering chose for the whole design, and any edit moves those. Their
// swaps then find other cells. So a color whose logic did not change takes back the netlist it ended with, as a whole.
//
// The name of a color only tells its registers and outputs. Its logic is the same when the mapper gave it the same
// netlist, because the later steps keep the function of a module over its ports. One of them does not: an edit across two
// colors can move logic from one to the other, and send another signal through an existing port. The modules of such an
// edit are the same when the edits on them are the same too (crossed). Their cells right after it do not tell that: the
// sizes among them follow the whole design.
class Finished {
public:
  using Digests = std::map<std::string, std::string, std::less<>>;
  using Names = std::set<std::string, std::less<>>;

  // A digest of each module of a design as the mapper left it.
  static Digests digests(hhds::GraphLibrary& library);
  // After edits across colors: the modules they changed, with a digest of the edits.
  static void crossed(Digests& mapped, const std::map<std::string, uint64_t, std::less<>>& edits);

  // Without a directory it keeps nothing.
  Finished(std::filesystem::path directory, std::string identity) : directory_(std::move(directory)), identity_(std::move(identity)) {}

  // The recorded modules that the mapper gave the same netlist this time. None: there is no record.
  [[nodiscard]] std::optional<Names> unchanged(const Digests& mapped) const;
  // Puts the recorded netlists of these modules into `library`. One whose ports changed, or that instantiates a module with
  // other ports, stays as it is. Returns the names of the others.
  Names restore(hhds::GraphLibrary& library, const Names& modules) const;
  void save(hhds::GraphLibrary& library, std::string_view top, const Digests& mapped) const;

private:
  std::filesystem::path directory_;
  std::string identity_;
};

}  // namespace livehd::bsyn
