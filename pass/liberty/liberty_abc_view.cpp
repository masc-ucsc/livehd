// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_abc_view.hpp"

#include <algorithm>
#include <array>

#include "liberty_stream.hpp"

namespace livehd::liberty {

namespace {
constexpr auto npos = std::string_view::npos;

// Every key ABC's Liberty reader looks an item up by (sclLiberty.c: Scl_LibertyReadSclStr and what it calls),
// sorted. A key is kept at any depth: the reader asks for each of them under a group that is itself kept.
constexpr std::array<std::string_view, 50> kKept = {
    "area",
    "capacitance",
    "capacitive_load_unit",
    "cell",
    "cell_fall",
    "cell_leakage_power",
    "cell_rise",
    "default_max_transition",
    "default_wire_load",
    "default_wire_load_selection",
    "direction",
    "dont_use",
    "drive_strength",
    "fall_capacitance",
    "fall_power",
    "fall_transition",
    "fanout_length",
    "ff",
    "function",
    "index_1",
    "index_2",
    "internal_power",
    "latch",
    "leakage_power",
    "lu_table_template",
    "max_capacitance",
    "max_transition",
    "nom_voltage",
    "operating_conditions",
    "pin",
    "power",
    "power_lut_template",
    "related_pin",
    "rise_capacitance",
    "rise_power",
    "rise_transition",
    "slope",
    "three_state",
    "time_unit",
    "timing",
    "timing_sense",
    "value",
    "values",
    "variable_1",
    "variable_2",
    "voltage",
    "when",
    "wire_load",
    "wire_load_from_area",
    "wire_load_selection",
};
static_assert(std::ranges::is_sorted(kKept));

bool kept(std::string_view key) { return std::ranges::binary_search(kKept, key); }

// The three scanners of ABC's tokenizer, on a text instead of a buffer.
// Scl_LibertyCharIsSpace: a line continuation is a space.
bool abc_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\\'; }

// Scl_LibertySkipSpaces.
size_t skip_spaces(std::string_view text, size_t at, bool stop_at_newline) {
  for (; at < text.size(); ++at) {
    if ((text[at] == '\n' && stop_at_newline) || !abc_space(text[at])) {
      break;
    }
  }
  return at;
}

// What ends a word of Scl_LibertySkipEntry: a space or one of `:;(){}` (a line continuation does not).
constexpr auto kEndsWord = [] {
  std::array<bool, 256> ends{};
  for (const char c : std::string_view{" \r\n\t:;(){}"}) {
    ends[static_cast<unsigned char>(c)] = true;
  }
  return ends;
}();

// Scl_LibertySkipEntry: a quoted string (no escapes), or a word.
size_t skip_entry(std::string_view text, size_t at) {
  if (text[at] == '"') {
    const auto close = text.find('"', at + 1);
    return close == npos ? text.size() : close + 1;
  }
  while (at < text.size() && !kEndsWord[static_cast<unsigned char>(text[at])]) {
    ++at;
  }
  return at;
}

// Scl_LibertyFindMatch: the closing symbol of the one at `open`, counting only that pair (quotes are not read).
size_t find_match(std::string_view text, size_t open) {
  const char        up = text[open], down = up == '(' ? ')' : '}';
  const char* const data  = text.data();
  size_t            depth = 1;
  for (size_t at = open + 1; at < text.size(); ++at) {  // most of a library goes through this loop
    if (const char c = data[at]; c == down) {
      if (--depth == 0) {
        return at;
      }
    } else if (c == up) {
      ++depth;
    }
  }
  return npos;
}

// The statements of one group body (Scl_LibertyBuildItem), the kept ones appended to `out`.
void filter(std::string_view text, std::string& out) {
  size_t at = 0;
  for (;;) {
    at = skip_spaces(text, at, false);
    if (at >= text.size()) {
      return;
    }
    const size_t item = at;
    // What ABC's tokenizer rejects it rejects in the view too: the text from that statement on, as written.
    const auto rejected = [&] { out.append(text.substr(item)); };
    const size_t key_end = skip_entry(text, at);
    if (key_end >= text.size()) {
      return rejected();
    }
    const auto key = text.substr(item, key_end - item);
    at             = skip_spaces(text, key_end, false);
    if (at >= text.size()) {
      return rejected();
    }
    if (text[at] == ':') {  // key : head ;
      at = skip_spaces(text, at + 1, false);
      if (at >= text.size()) {
        return rejected();
      }
      const size_t head = at;
      at                = skip_entry(text, at);
      if (at >= text.size()) {
        return rejected();
      }
      size_t head_end = at;
      at              = skip_spaces(text, at, true);
      if (at >= text.size()) {
        return rejected();
      }
      while (text[at] == '+' || text[at] == '-' || text[at] == '*' || text[at] == '/') {  // an expression
        at = skip_spaces(text, at + 1, false);
        if (at >= text.size()) {
          return rejected();
        }
        at = skip_entry(text, at);
        if (at >= text.size()) {
          return rejected();
        }
        head_end = at;
        at       = skip_spaces(text, at, true);
        if (at >= text.size()) {
          return rejected();
        }
      }
      if (text[at] != ';' && text[at] != '\n') {
        return rejected();
      }
      ++at;
      if (kept(key)) {
        out.append(key).append(" : ").append(text.substr(head, head_end - head)).append(";\n");
      }
      continue;
    }
    if (text[at] == '(') {  // key (head) { body }  or  key (head) ;
      const size_t close = find_match(text, at);
      if (close == npos) {
        return rejected();
      }
      const auto head  = text.substr(at + 1, close - at - 1);
      size_t     after = skip_spaces(text, close + 1, false);
      if (after < text.size() && text[after] == '{') {
        const size_t end = find_match(text, after);
        if (end == npos) {
          return rejected();
        }
        if (kept(key)) {
          out.append(key).append(" (").append(head).append(") {\n");
          filter(text.substr(after + 1, end - after - 1), out);
          out.append("}\n");
        }
        at = end + 1;
        continue;
      }
      if (after < text.size() && text[after] == ';') {
        ++after;
      }
      if (kept(key)) {
        out.append(key).append(" (").append(head).append(");\n");
      }
      at = after;
      continue;
    }
    if (text[at] == ';') {  // a lone word
      ++at;
      continue;
    }
    return rejected();
  }
}

// The first library group: its cells as they go by, its header when the group closes (ABC looks every header
// item up by key, so where the header stands among the cells does not matter).
class View_visitor final : public Liberty_visitor {
public:
  View_visitor(std::FILE* file, std::string* text) : file_(file), text_(text) {}

  void library_open(const Liberty_cursor& /*at*/, std::string_view args) override {
    chunk_.assign("library (").append(args).append(") {\n");
    put();
    opened_ = true;
  }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    if (!at.in_library) {
      return;  // not a child of the library group: ABC never sees it
    }
    chunk_.assign("cell (").append(args).append(") {\n");
    filter(body, chunk_);
    chunk_.append("}\n");
    put();
  }
  void library_close(const Liberty_cursor& at) override {
    chunk_.clear();
    filter(at.library_so_far, chunk_);
    chunk_.append("}\n");
    put();
    closed_ = true;
  }
  [[nodiscard]] bool done() const override { return closed_; }

  [[nodiscard]] bool opened() const { return opened_; }
  [[nodiscard]] bool closed() const { return closed_; }
  [[nodiscard]] bool written() const { return written_; }

private:
  void put() {
    if (text_ != nullptr) {
      text_->append(chunk_);
    } else if (std::fwrite(chunk_.data(), 1, chunk_.size(), file_) != chunk_.size()) {
      written_ = false;
    }
  }

  std::FILE*   file_;
  std::string* text_;
  std::string  chunk_;
  bool         opened_ = false, closed_ = false, written_ = true;
};

bool scan(Liberty_input& input, View_visitor& visitor, std::string* why) {
  const auto fail = [&](std::string_view reason) {
    if (why != nullptr) {
      *why = reason;
    }
    return false;
  };
  size_t libraries = 0;
  if (!scan_liberty(input, visitor, libraries)) {
    return fail("the file could not be read to its end");
  }
  if (!visitor.closed()) {
    return fail(visitor.opened() ? "the library group is not closed" : "the file holds no library group");
  }
  if (!visitor.written()) {
    return fail("the library ABC reads could not be written");
  }
  return true;
}
}  // namespace

bool write_abc_view(const std::string& path, std::FILE* out, std::string* why) {
  auto input = Liberty_input::open(path);
  if (!input) {
    if (why != nullptr) {
      *why = "the file cannot be opened";
    }
    return false;
  }
  View_visitor visitor(out, nullptr);
  return scan(*input, visitor, why);
}

std::optional<std::string> abc_view(std::string_view liberty) {
  std::string   text;
  Liberty_input input(liberty);
  View_visitor  visitor(nullptr, &text);
  if (!scan(input, visitor, nullptr)) {
    return std::nullopt;
  }
  return text;
}

}  // namespace livehd::liberty
