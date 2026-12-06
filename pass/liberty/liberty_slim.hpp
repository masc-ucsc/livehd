// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

// A Liberty library without the tables no reader here takes anything from.
//
// A library characterized for signoff is gigabytes, nearly all of it current
// waveforms (CCS timing, noise and power), variation tables (LVF) and noise
// immunity curves. LiveHD maps and times with the NLDM tables, and so does the
// ABC library: every reader skips those groups, one byte at a time, on every
// pass it makes over the file. The slim copy is the same library with those
// groups cut out (and its comments dropped, as every reader drops them), made
// in one pass that holds one statement at a time. A reader of the slim copy
// sees what it saw in the file.
namespace livehd::liberty {

// Bump when the set of dropped groups or the text written changes: a kept copy
// made by an older writer is then not taken for this one's.
inline constexpr int kSlimVersion = 2;

// True for the name of a group the slim copy leaves out, wherever it is nested.
bool slim_drops(std::string_view keyword);

struct Slim_stats {
  bool     expressions_resolved = false;
  uint64_t bytes_in             = 0;  // of text (a .gz library decompressed)
  uint64_t bytes_out            = 0;
  uint64_t groups_dropped       = 0;  // outermost dropped groups
};

// Write the slim copy of the Liberty file `path` (a `.gz` one decompressed) to
// `out` (nullptr only collects stats). False, with the reason in `why`, when the file cannot be read to its
// end, when it ends inside a group, a string or a comment (a truncated library
// is left to its readers as it is), or when `out` cannot be written.
bool write_slim(const std::string& path, std::FILE* out, Slim_stats* stats = nullptr, std::string* why = nullptr);

// The same for a text the caller owns, read `block` bytes at a time. nullopt
// when it ends inside a group, a string or a comment.
std::optional<std::string> slim_text(std::string_view liberty, size_t block = size_t{1} << 20);

}  // namespace livehd::liberty
