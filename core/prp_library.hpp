// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The Pyrope library that ships inside the binary: `import("prp/<module>")`.
// Its sources live in inou/prp/lib/prp and //core:prp_library_sources embeds
// them. A module is named by a virtual path (`lhd:/prp/<module>.prp`) that no
// file system call can open: every reader of a Pyrope source goes through
// prp_import::read_unit.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::prp_library {

// The import directory the library owns, in every importing file.
inline constexpr std::string_view kDir = "prp";
// The virtual directory of the library, as it shows in a diagnostic.
inline constexpr std::string_view kRoot = "lhd:/";

// `prp` or `prp/...`: an import string (or stem) only the library can satisfy.
[[nodiscard]] inline bool is_reserved(std::string_view stem) { return stem.starts_with(kDir) && (stem.size() == kDir.size() || stem[kDir.size()] == '/'); }

[[nodiscard]] inline bool is_library_path(std::string_view path) { return path.starts_with(kRoot); }

// The unit name of a library path (`prp/cursor`), whatever the seeds are.
[[nodiscard]] std::string unit_of(std::string_view path);

// The virtual path of module `stem` (`prp/cursor`), or empty.
[[nodiscard]] std::string find(std::string_view stem);

// The text of a virtual path.
[[nodiscard]] std::optional<std::string_view> source(std::string_view path);

// Every module, as it is imported, sorted.
[[nodiscard]] std::vector<std::string_view> modules();

}  // namespace livehd::prp_library
