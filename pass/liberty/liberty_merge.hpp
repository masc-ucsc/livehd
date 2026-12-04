// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace livehd::liberty {

// Several Liberty files given as one list (`synth.liberty=a.lib,b.lib,c.lib`), read in order like repeated
// OpenROAD `read_liberty` calls, as ONE library group per corner: every reader of a Liberty (the mapper, the
// timers, the placer) keeps taking a single file.
//
// Corners are inferred. Two libraries that define the same cell with different models at different operating
// conditions (nom_process / nom_voltage / nom_temperature) belong to different corners, and every library with
// such a cell joins the corner of its own operating condition. A library that conflicts with none (a macro, a
// view only one corner ships) joins every corner. At ONE operating condition a cell has one model: the first
// definition is kept, and a later different one is reported in `warnings`.
//
// The merged group keeps the header of the corner's first library and appends the groups of the others. A table
// template another library defines under the same name with other axes (asap7 SEQ/SIMPLE: delay_template_7x7)
// is renamed for that library, so each table keeps the axes its own library gave it.
struct Liberty_source {
  std::string path, text;
};
struct Liberty_corner {
  std::string              name;              // the operating condition, e.g. P1_V0.77_T0 (corner<N> when the header has none)
  std::vector<std::string> files;             // the sources it holds, in list order
  std::string              text;              // ONE library group; empty when `verbatim`
  bool                     verbatim = false;  // exactly one whole source file: read that file as it is
  std::size_t              cells    = 0;
};
struct Liberty_plan {
  std::vector<Liberty_corner> corners;  // in order of first appearance; one when the list holds one corner
  // Files whose units differ from the standard cells' (a macro in ns/pF beside cells in ps/fF) and that conflict
  // with nothing: not merged, read as their own library by the timers (like synth.macro_liberty).
  std::vector<std::string>    separate;
  std::vector<std::string>    notes;     // files kept separate
  std::vector<std::string>    warnings;  // cells collapsed to their first model, cells a corner lacks
};
// Throws std::invalid_argument on malformed text, or on a library of other units that is corner-specific.
Liberty_plan merge_liberty(const std::vector<Liberty_source>& sources);

}  // namespace livehd::liberty
