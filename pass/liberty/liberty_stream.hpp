// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A Liberty library read as a stream: no reader has to hold the file (a
// library with CCS tables is gigabytes, most of it tables nobody here reads).
// The text goes by a block at a time, comments are dropped on the way, and a
// visitor is handed one `cell (name) { body }` at a time plus the little text
// that is not a cell (the library header: units, templates, bus types). The
// largest thing in memory is one cell body, except for a file a caller holds
// through share_liberty_file() (liberty_text.hpp): its text and every cell
// body stay in memory until the last holder releases them.
namespace livehd::liberty {

// The bytes of one Liberty file (a `.gz` one decompressed), or of a text the
// caller already owns, in order.
class Liberty_input {
public:
  // `block`: how much read() returns at a time (a test cuts the text everywhere).
  explicit Liberty_input(std::string_view text, size_t block = size_t{1} << 20) : memory_(text), from_memory_(true), memory_block_(block) {}
  // nullopt when the file cannot be opened.
  static std::optional<Liberty_input> open(const std::string& path);
  Liberty_input(Liberty_input&& other) noexcept;
  Liberty_input& operator=(Liberty_input&&) = delete;
  Liberty_input(const Liberty_input&) = delete;
  ~Liberty_input();

  // The next block; empty at the end of the input, or after a read error.
  std::string_view read();
  // Back to the first byte. False when the file cannot be read again.
  bool rewind();
  // False when the input ended on a read error (a truncated or corrupt .gz).
  [[nodiscard]] bool ok() const { return ok_; }

private:
  Liberty_input() = default;
  std::string_view memory_;
  size_t offset_ = 0;
  bool from_memory_ = false;
  size_t memory_block_ = 0;
  bool ok_ = true;
  std::FILE* plain_ = nullptr;
  void* gz_ = nullptr;  // gzFile
  std::vector<char> block_;
};

// Where the scan is when a visitor is called.
struct Liberty_cursor {
  bool in_library = false;  // inside a `library (...) { }` group
  // Libraries opened so far in this scan (all its files): 0 before the first.
  size_t libraries = 0;
  // The text of the current library that is not a cell (`cell` groups cut
  // out, comments dropped): its attributes, templates, bus types, wire loads.
  // The WHOLE library's, whatever part of it follows the cell being visited
  // (an input whose library states something after a cell is read twice).
  // Empty outside a library.
  std::string_view library_text;
  // The same text as it has been read so far, for a reader that takes an
  // attribute by its position (the nearest `time_unit` before a cell).
  std::string_view library_so_far;
  // The text outside every library group, so far in this file.
  std::string_view file_so_far;
};

// A visitor is a value: scan_liberty() works on a copy and keeps it only when
// the whole input was read.
class Liberty_visitor {
public:
  Liberty_visitor() = default;
  Liberty_visitor(const Liberty_visitor&) = default;
  Liberty_visitor(Liberty_visitor&&) = default;
  Liberty_visitor& operator=(const Liberty_visitor&) = default;
  Liberty_visitor& operator=(Liberty_visitor&&) = default;
  virtual ~Liberty_visitor() = default;
  // False: the cell's body is skipped without being stored, and cell() is not called for it.
  virtual bool wants(std::string_view /*args*/) { return true; }
  // `args` is the text between the parentheses of `cell (args)`, `body` the text between its braces.
  virtual void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) = 0;
  virtual void library_open(const Liberty_cursor& /*at*/, std::string_view /*args*/) {}
  virtual void library_close(const Liberty_cursor& /*at*/) {}
  // The end of one input. `unclosed_library`: it ended inside a library group.
  virtual void input_end(const Liberty_cursor& /*at*/, bool /*unclosed_library*/) {}
  // True: nothing more is needed, the rest of the input is not read.
  [[nodiscard]] virtual bool done() const { return false; }
};

namespace stream_detail {
struct Outcome {
  bool read_ok = true;                     // false: the input failed part way
  bool late = false;                       // a library stated something after its first cell
  size_t libraries = 0;                    // library groups opened
  std::vector<std::string> library_texts;  // the whole non-cell text of each library read to its end, in order
};
// One pass. `known` (from an earlier pass over the same input) supplies each library's whole text from its start.
Outcome scan(Liberty_input& input, Liberty_visitor& visitor, size_t libraries_before, const std::vector<std::string>* known);
// A file held by share_liberty_file, or a view of that exact text.
bool visit_shared_file(const std::string& path, Liberty_visitor& visitor, size_t& libraries);
bool visit_shared_text(std::string_view text, Liberty_visitor& visitor);
}  // namespace stream_detail

// Scan one input into `visitor`. The visitor is a value: it is updated only
// when the whole input was read (an input that fails part way contributes
// nothing, as an unreadable file does). Returns false when it contributed nothing.
template <class Visitor>
bool scan_liberty(Liberty_input& input, Visitor& visitor, size_t& libraries) {
  Visitor trial = visitor;
  auto outcome = stream_detail::scan(input, trial, libraries, nullptr);
  if (outcome.read_ok && outcome.late && !trial.done()) {
    // A library that states an attribute, a template or a bus type after one
    // of its cells: read it again with every library's whole text known.
    if (!input.rewind()) {
      return false;
    }
    trial = visitor;
    const auto known = std::move(outcome.library_texts);
    outcome = stream_detail::scan(input, trial, libraries, &known);
  }
  if (!outcome.read_ok) {
    return false;
  }
  libraries += outcome.libraries;
  visitor = std::move(trial);
  return true;
}

// A text the caller owns.
template <class Visitor>
void scan_liberty_text(std::string_view text, Visitor& visitor) {
  if (stream_detail::visit_shared_text(text, visitor)) {
    return;
  }
  Liberty_input input(text);
  size_t libraries = 0;
  scan_liberty(input, visitor, libraries);
}

// A whitespace-separated list of Liberty files, in order; an unreadable file
// is skipped. Returns how many files were read.
template <class Visitor>
size_t scan_liberty_files(const std::string& lib_files, Visitor& visitor) {
  size_t read = 0, libraries = 0;
  for (size_t at = 0; at < lib_files.size();) {
    const auto from = lib_files.find_first_not_of(" \t\r\n\f\v", at);
    if (from == std::string::npos) {
      break;
    }
    const auto to = lib_files.find_first_of(" \t\r\n\f\v", from);
    at = to == std::string::npos ? lib_files.size() : to;
    if (visitor.done()) {
      break;
    }
    const auto path = lib_files.substr(from, at - from);
    if (stream_detail::visit_shared_file(path, visitor, libraries)) {
      ++read;
    } else if (auto input = Liberty_input::open(path)) {
      read += scan_liberty(*input, visitor, libraries) ? 1 : 0;
    }
  }
  return read;
}

}  // namespace livehd::liberty
