// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace str_tools {

// Parse a signed decimal prefix; invalid or out-of-range input returns zero.
// Prefix parsing is also used for numbered pin names such as "12addr".
[[nodiscard]] inline int to_i(std::string_view str) {
  if (str.empty()) {
    return 0;
  }
  int result{};
  std::from_chars(str.data(), str.data() + str.size(), result);
  return result;
}

[[nodiscard]] inline std::string to_s(uint64_t v) {
  std::array<char, std::numeric_limits<uint64_t>::digits10 + 1> str2;
  auto [ptr, ec] = std::to_chars(str2.data(), str2.data() + str2.size(), v, 10);
  (void)ec;
  std::string str(str2.data(), ptr - str2.data());

  return str;
}

[[nodiscard]] inline bool is_string(std::string_view str) {
  if (str.empty()) {
    return false;
  }

  auto ch = str.front();
  if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '-') {
    return false;
  }

  return true;
}

[[nodiscard]] inline bool is_i(std::string_view str) {
  if (str.size() == 0 || !(std::isdigit(static_cast<unsigned char>(str.front())) || str.front() == '-')) {
    return false;
  }

  int result{};
  auto [p, ec] = std::from_chars(str.data(), str.data() + str.size(), result);
  (void)p;
  if (ec == std::errc::invalid_argument || ec == std::errc::result_out_of_range) {
    return false;
  }

  return true;
}

[[nodiscard]] inline std::string_view get_str_after_last_if_exists(std::string_view str, const char chr) {
  auto pos = str.rfind(chr);
  if (pos == std::string_view::npos) {
    return str;
  }

  return str.substr(pos + 1);
}

[[nodiscard]] inline std::string_view get_str_before_first(std::string_view str, const char chr) {
  auto pos = str.find(chr);
  if (pos == std::string_view::npos) {
    return str;
  }

  return str.substr(0, pos);
}

[[nodiscard]] inline bool ends_with(std::string_view str, std::string_view end) { return str.ends_with(end); }

// ---------------------------------------------------------------------------
// ASCII lowercase fold. LiveHD/Pyrope names are matched CASE-SENSITIVELY; this
// helper exists only so passes can detect names that differ solely by letter
// case (e.g. the upass.ssa `name-case-collision` lint) — it is NOT used for
// name lookup. Only 'A'..'Z' fold; all other bytes pass through unchanged.
// ---------------------------------------------------------------------------

[[nodiscard]] inline char ascii_tolower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

[[nodiscard]] inline bool ascii_iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return ascii_tolower(x) == ascii_tolower(y); });
}

// ASCII-lowercased copy of `s`, for case-collision detection only.
[[nodiscard]] inline std::string ascii_fold(std::string_view s) {
  std::string out(s);
  for (auto& c : out) {
    c = ascii_tolower(c);
  }
  return out;
}

// Truthy/falsy pass-option text: empty, "0", "false", "no" and "off" (any
// letter case) read as false; anything else is true. This is the eprp option
// contract, NOT Pyrope boolean-literal semantics (which accept only false/0 —
// see upass_attributes_sticky).
[[nodiscard]] inline bool option_is_true(std::string_view value) {
  return !(value.empty() || value == "0" || ascii_iequals(value, "false") || ascii_iequals(value, "no") || ascii_iequals(value, "off"));
}

// Parse the max_width knob. "0"/"unlimited"/"inf"/"none" (case-insensitive) mean
// no cap -> SIZE_MAX (every `w > max_width` guard is then always-false, so the
// upper bound is disabled while the separate `w == 0` unsized-node check stays).
// A positive integer sets that cap; empty/garbage falls back to the default.
//
// The default is NO CAP. LiveHD's own `bits` attribute is a finite int32, so a
// width ceiling here refuses designs the rest of the tool handles; it is opt-in
// for the proof backends that actually want one, never the out-of-the-box state.
[[nodiscard]] inline size_t parse_max_width(std::string_view s, size_t dflt = std::numeric_limits<size_t>::max()) {
  if (s.empty()) {
    return dflt;
  }
  const auto l = ascii_fold(s);
  if (l == "unlimited" || l == "inf" || l == "none" || l == "0") {
    return std::numeric_limits<size_t>::max();
  }
  try {
    size_t v = std::stoul(l);
    return v == 0 ? std::numeric_limits<size_t>::max() : v;
  } catch (...) {
    return dflt;
  }
}

// Canonical reset-name test, token-aware so "first"/"burst" don't match.
// negreset (active-low) is inferred from an _n / _ni spelling, or from the token
// itself (`rstn`, `nreset`, the AMBA `aresetn`) wherever it is in the name.
// Shared by the LEC reset harness and the slang reset demotion so the token
// set cannot drift between them.
[[nodiscard]] inline bool reset_name_polarity(std::string_view name, bool& negreset) {
  const auto lc = ascii_fold(name);
  bool tok_match = false;
  bool tok_low = false;
  size_t start = 0;
  for (size_t i = 0; i <= lc.size(); ++i) {
    if (i == lc.size() || lc[i] == '_') {
      std::string_view tok = std::string_view(lc).substr(start, i - start);
      if (tok == "rst" || tok == "reset" || tok == "arst" || tok == "areset" || tok == "por") {
        tok_match = true;
      } else if (tok == "rstn" || tok == "resetn" || tok == "arstn" || tok == "aresetn" || tok == "presetn" || tok == "hresetn" || tok == "nrst"
                 || tok == "nreset") {
        tok_match = true;
        tok_low = true;
      }
      start = i + 1;
    }
  }
  if (!tok_match) {
    return false;
  }
  const auto ends = [&lc](std::string_view s) { return ends_with(lc, s); };
  negreset = tok_low || ends("_n") || ends("_ni") || ends("_n_i") || ends("_ni_i") || ends("nrst") || ends("nreset");
  return true;
}

[[nodiscard]] inline bool is_reset_like_name(std::string_view name) {
  bool negreset = false;
  return reset_name_polarity(name, negreset);
}

// Canonical cross-frontend module identity. Pyrope graph names include a file
// prefix and primitive template widths (`file.foo__U8_Bool`), while an
// elaborated Verilog frontend exposes the same definition as `foo`.
// The result is always a subview of `name`, so the scan runs on string_views
// and allocates exactly once, on return (callers key maps with std::string).
// The uPass mangling this parses is minted in upass_runner (`<base>__U<N>_S<N>_Bool`
// primitive specializations); named/generic-value specializations stay distinct.
[[nodiscard]] inline std::string canonical_entity_name(std::string_view name) {
  const auto dot = name.rfind('.');
  const auto entity = dot == std::string_view::npos ? name : name.substr(dot + 1);
  const auto specialization = entity.find("__");
  if (specialization == std::string_view::npos || specialization == 0 || specialization + 2 >= entity.size()) {
    return std::string(entity);
  }

  size_t pos = specialization + 2;
  while (pos < entity.size()) {
    const auto end = entity.find('_', pos);
    const auto token = entity.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    // Canonical `U<N>`/`S<N>`/`Bool` tokens (the lowercase spellings are the
    // pre-migration names an old library may still carry).
    bool width = token == "Bool" || token == "bool";
    if (!width && token.size() >= 2 && (token.front() == 'U' || token.front() == 'S' || token.front() == 'u' || token.front() == 's')) {
      width = std::all_of(token.begin() + 1, token.end(), [](unsigned char ch) { return std::isdigit(ch); });
    }
    if (!width) {
      return std::string(entity);
    }
    if (end == std::string_view::npos) {
      return std::string(entity.substr(0, specialization));
    }
    pos = end + 1;
  }
  return std::string(entity);
}

// A Pyrope built-in TYPE WORD (docs 07-typesystem "Built-in types"): `U<N>` /
// `S<N>` (`U` or `S` followed by one or more ASCII digits: `U1`, `U8`, `S20`),
// `Unsigned`, `Signed`, `Bool`, `String`, `Clock`, `Reset`, `Clear`. They are reserved:
// a bare one is always the type (or its cast), never a name. Mirrors prpparse
// token.hpp is_type_word (the lexer's reserved-word test) exactly.
[[nodiscard]] inline bool is_pyrope_type_word(std::string_view s) {
  if (s.size() >= 2 && (s[0] == 'U' || s[0] == 'S')) {
    bool digits = true;
    for (size_t i = 1; i < s.size() && digits; ++i) {
      digits = s[i] >= '0' && s[i] <= '9';
    }
    if (digits) {
      return true;
    }
  }
  return s == "Unsigned" || s == "Signed" || s == "Bool" || s == "String" || s == "Clock" || s == "Reset" || s == "Clear";
}

// The former lowercase type spellings (docs 07-typesystem "Built-in types"):
// `u`/`s`/`i` followed by digits (`u8`, `s4`, `i32`), `bool`, `boolean`,
// `unsigned`, `signed`, `string`. Returns the new spelling a diagnostic names
// (`u8` -> `U8`, `i32` -> `S32`, `boolean` -> `Bool`), or "" when `s` is not a
// former type spelling. These are ordinary names now: diagnose a rename only
// after lookup fails, never reject a declaration just for using one of them.
[[nodiscard]] inline std::string renamed_type_spelling(std::string_view s) {
  if (s.size() >= 2 && (s[0] == 'u' || s[0] == 's' || s[0] == 'i')) {
    bool digits = true;
    for (size_t i = 1; i < s.size() && digits; ++i) {
      digits = s[i] >= '0' && s[i] <= '9';
    }
    if (digits) {
      return std::string(1, s[0] == 'u' ? 'U' : 'S') + std::string(s.substr(1));
    }
  }
  if (s == "bool" || s == "boolean") {
    return "Bool";
  }
  if (s == "unsigned") {
    return "Unsigned";
  }
  if (s == "signed") {
    return "Signed";
  }
  if (s == "string") {
    return "String";
  }
  return {};
}

// Canonical spelling of a Pyrope escaped identifier: `` `name` `` -> `name`
// when the inner text is a plain identifier word (letters -- including non-ASCII
// UTF-8 letters --, digits, underscore) that does not start with a digit;
// anything else (a name that genuinely needs the quotes, e.g.
// `` `a.b` ``) is returned untouched. The result is a subview of `name`.
//
// A backticked TYPE WORD (`` `U4` ``, `` `Clock` ``) keeps its backticks: it is
// a plain name, never the type, and the bare `U4` means the type, so the two
// spellings must stay distinct names (docs 02-basics "Identifiers"). Code
// generators strip the backticks (Verilog sees `U4`).
//
// This is the ONE definition. It is shared because producer and consumer must
// agree exactly: prp2lnast stamps declarations, refs and `pub` entries with the
// canonical spelling, so every lookup keyed by a source-spelled name -- the
// symbol table (uPass_constprop::harvest_pub_values), and the `import("unit.member")`
// member match in upass/core/call_resolver -- has to canonicalize too, or an
// escaped pure-alnum name silently fails to resolve.
[[nodiscard]] inline std::string_view canonical_escaped_ident(std::string_view name) {
  if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
    auto inner = name.substr(1, name.size() - 2);
    bool ok = !inner.empty();
    for (char ch : inner) {
      // A byte >= 0x80 is part of a UTF-8 letter: the Pyrope lexer accepts the
      // same bytes in a bare identifier (grammar: [\p{L}][\p{L}\p{Nd}_$]*), so
      // `` `é` `` and `é` must name the same thing.
      if (!(ch == '_' || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || static_cast<unsigned char>(ch) >= 0x80)) {
        ok = false;
        break;
      }
    }
    if (ok && !(inner[0] >= '0' && inner[0] <= '9') && !is_pyrope_type_word(inner)) {
      return inner;  // substring view of `name` (same backing buffer)
    }
  }
  return name;
}

// Append the escape starting at the backslash at i. On success i indexes its final byte.
inline bool decode_pyrope_escape(std::string_view inner, size_t& i, std::string& out) {
  const auto hexv = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  };
  if (++i >= inner.size()) {
    return false;
  }
  switch (inner[i]) {
    case '\\': out.push_back('\\'); break;
    case '`' : out.push_back('`'); break;
    case '"' : out.push_back('"'); break;
    case '\'': out.push_back('\''); break;
    case 'n' : out.push_back('\n'); break;
    case 't' : out.push_back('\t'); break;
    case 'r' : out.push_back('\r'); break;
    case '0' : out.push_back('\0'); break;
    case 'x' : {
      if (i + 2 >= inner.size() || hexv(inner[i + 1]) < 0 || hexv(inner[i + 2]) < 0) {
        return false;
      }
      out.push_back(static_cast<char>(hexv(inner[i + 1]) * 16 + hexv(inner[i + 2])));
      i += 2;
      break;
    }
    case 'u': {
      if (i + 1 >= inner.size() || inner[i + 1] != '{') {
        return false;
      }
      const auto close = inner.find('}', i + 2);
      if (close == std::string_view::npos || close == i + 2 || close - (i + 2) > 6) {
        return false;
      }
      uint32_t cp = 0;
      for (size_t k = i + 2; k < close; ++k) {
        const int h = hexv(inner[k]);
        if (h < 0) {
          return false;
        }
        cp = cp * 16 + static_cast<uint32_t>(h);
      }
      if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
      } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else {
        return false;
      }
      i = close;
      break;
    }
    default: return false;
  }
  return true;
}

// Decode a double-quoted string's literal text (docs 02-basics "Strings"): the
// escapes \n \t \r \\ \" \' \` \0 \xNN \u{N}, and a DOUBLED brace is a
// literal brace (`{{` is `{`, `}}` is `}`; `\{` is not an escape). The lexer
// already rejected every other `\c` and a lone `}`, so a malformed sequence
// here is kept verbatim. Single-quoted (raw) strings never reach here.
inline std::string decode_cooked_text(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    if ((c == '{' || c == '}') && i + 1 < raw.size() && raw[i + 1] == c) {
      out.push_back(c);  // `{{` / `}}`: one literal brace
      ++i;
      continue;
    }
    if (c != '\\' || i + 1 >= raw.size()) {
      out.push_back(c);
      continue;
    }
    size_t end = i;
    if (decode_pyrope_escape(raw, end, out)) {
      i = end;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// Decode the string escapes of ONE backtick identifier token `` `...` `` (docs
// 02-basics "Identifiers": a backtick name uses the string escapes -- `\\`,
// `\``, `\n`, `\t`, `\r`, `\"`, `\'`, `\0`, `\xNN`, `\u{N..}`), keeping the
// surrounding backticks: `` `d\\e` `` -> `` `d\e` ``. nullopt when `tok` is not
// exactly one backtick token (an unescaped inner backtick) or an escape is
// malformed (the lexer already rejected those).
[[nodiscard]] inline std::optional<std::string> decode_backtick_ident(std::string_view tok) {
  if (tok.size() < 2 || tok.front() != '`' || tok.back() != '`') {
    return std::nullopt;
  }
  const auto inner = tok.substr(1, tok.size() - 2);
  std::string out = "`";
  for (size_t i = 0; i < inner.size(); ++i) {
    const char c = inner[i];
    if (c == '`') {
      return std::nullopt;
    }
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (!decode_pyrope_escape(inner, i, out)) {
      return std::nullopt;
    }
  }
  out.push_back('`');
  return out;
}

// The inverse for an emitter: the inner text of a backtick name with `\` and
// `` ` `` escaped (a Verilog escaped id `d\e` is written `` `d\\e` ``).
[[nodiscard]] inline std::string escape_backtick_inner(std::string_view inner) {
  std::string out;
  out.reserve(inner.size());
  for (const char c : inner) {
    if (c == '\\' || c == '`') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

// canonical_escaped_ident applied to every `.`-separated segment of a dotted
// name (`` `cnt`.`basic` `` -> `cnt.basic`), so a test/formal block name and a
// user selector compare equal however each spelled its plain segments. A dot
// inside backticks belongs to its segment; a segment that genuinely needs its
// escape (`` `a b` ``) keeps it.
[[nodiscard]] inline std::string canonical_escaped_path(std::string_view path) {
  std::string out;
  size_t pos = 0;
  while (pos <= path.size()) {
    size_t end = pos;
    bool quoted = false;
    while (end < path.size() && (quoted || path[end] != '.')) {
      if (path[end] == '`') {
        quoted = !quoted;
      }
      ++end;
    }
    out.append(canonical_escaped_ident(path.substr(pos, end - pos)));
    if (end >= path.size()) {
      break;
    }
    out += '.';
    pos = end + 1;
  }
  return out;
}

}  // namespace str_tools
