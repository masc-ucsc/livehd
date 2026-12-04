// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// One way to name objects of a placement scene, shared by every agent command that takes some (find, highlight,
// select, members, trial scopes, try) as `where=...`: `target` already names the session a command addresses (main or
// an exploration). A target is terms joined by '&' (all must hold); a leading '!' negates a term:
//
//   src:FILE.prp:LINE            cells synthesized from that source line
//   regs & hier:core.rob      registers below an instance
//   path & !name:rebuffer     the worst setup path without the placement buffers
//   io & side:south           IO terminals on the south edge
//
// To add a selector, add one row to the table in gui_target.cpp: every command gets it, and `help topic=target` lists it.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gui_session.hpp"

namespace livehd::placement::gui {
struct Target_view {
  const Scene&                    scene;
  std::span<const double>         x = {}, y = {};       // lower-left DBU of a frame of this scene; empty: no geometry terms
  const std::vector<std::string>* selection = nullptr;  // the page's selection
  const std::vector<std::string>* path      = nullptr;  // the worst setup path: "instance:pin" labels, launch to capture
};
struct Target_term {
  std::string key, value;
  bool        negate = false;
};
// Both report a problem in `error` and return nothing useful then.
std::vector<Target_term> parse_target(std::string_view spec, std::string& error);
std::vector<int>         resolve_target(const Target_view& view, const std::vector<Target_term>& terms, std::string& error);
// Grouping of a resolved set (find by=...): the key of one node, or nothing for an unknown `by`.
bool        target_group_known(std::string_view by);
std::string target_group_key(const Scene& scene, int node, std::string_view by);
std::string target_help();  // a JSON object: the syntax and each selector
}  // namespace livehd::placement::gui
