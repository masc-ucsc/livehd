// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"
#include "liberty_dff.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/tmap/match_library.hpp"

namespace livehd::bsyn {

// The netlist of each module as the cell rounds left it.
//
// The rounds start from the cells that sizing and buffering chose for the whole design, and any edit moves those. Their
// swaps then find other cells. So a color whose logic did not change takes back the netlist it ended with, as a whole.
//
// The name of a color only tells one of its registers or outputs. Its logic is the same when the mapper gave it the same
// netlist, because the later steps keep the function of a module over its ports. One of them does not: an edit across two
// colors can move logic from one to the other, and send another signal through an existing port. The modules of such an
// edit are the same when the edits on them are the same too (crossed). Their cells right after it do not tell that: the
// sizes among them follow the whole design.
class Finished {
public:
  using Names = std::set<std::string, std::less<>>;
  // What tells the logic of a module.
  struct Logic {
    std::string mapped;  // a digest of the netlist that the mapper gave it. Empty: unknown, so it is never the same
    // Of the edits across colors that changed it. `group` is the same number for all modules whose logic such edits link. The
    // module around them has no group when the edits only changed its wires. 0: there are none.
    uint64_t edits = 0, group = 0;
    [[nodiscard]] bool same_netlist(const Logic& other) const { return !mapped.empty() && mapped == other.mapped; }
  };
  using Modules = std::map<std::string, Logic, std::less<>>;
  // Of the modules that edits across colors changed: `edits` and `group`.
  using Crossings = std::map<std::string, std::pair<uint64_t, uint64_t>, std::less<>>;

  // What a design has of the last run.
  struct Carried {
    timing::fast::Design_part part;  // whole modules, and cells of edited ones that no new cell is near
    size_t kept = 0, fresh = 0;      // cells of the edited modules: from the last run, and as this mapping made them
    size_t cells = 0;                // of the whole design
    bool exceeds_area = false;       // at least one edited module needs the full search
  };

  static Modules digests(hhds::GraphLibrary& library);
  // After edits across colors.
  static void crossed(Modules& mapped, const Crossings& edits);

  // Without a directory it keeps nothing. `mapper` is the directory of the modules as the mapper left them (save_mapper).
  Finished(std::filesystem::path directory, std::string identity, std::filesystem::path mapper = {})
      : directory_(std::move(directory)), identity_(std::move(identity)), mapper_(std::move(mapper)) {}

  // The recorded modules with the same logic this time. None: there is no record.
  [[nodiscard]] std::optional<Modules> unchanged(const Modules& now) const;
  // Puts the recorded netlists of these modules into `library`. One whose ports changed, or that instantiates a module with
  // other ports, stays as it is, with those that edits across colors link to it. Returns the names of the others.
  Names restore(hhds::GraphLibrary& library, const Modules& modules) const;
  // For a design as the mapper left it, which gets no edits across colors any more: these come back too, with the ports that
  // they added. All modules that they link come back together, or none: each relies on the signals that the others send it.
  // Every other module of the last run takes back the part of its logic that is the same (keep_logic).
  // `mapped` are the modules of `library`. It gets the edits that came back.
  Carried carry(hhds::GraphLibrary& library, Modules& mapped, const tmap::Match_library& cells,
                std::span<const std::vector<liberty::Dff_cell>> registers = {}, unsigned threads = 1) const;
  void save(hhds::GraphLibrary& library, std::string_view top, const Modules& mapped) const;
  // The design as the mapper left it, once for all records of a run. Without it a later run cannot take back a part of a module.
  static void save_mapper(const std::filesystem::path& directory, hhds::GraphLibrary& library, std::string_view top, const Modules& mapped);

private:
  std::filesystem::path directory_;
  std::string identity_;
  std::filesystem::path mapper_;
};

}  // namespace livehd::bsyn
