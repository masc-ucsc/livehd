// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sv_initial.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <utility>

#include "integer_limits.hpp"
#include "llvm/ADT/SmallString.h"
#include "sim_program.hpp"
#include "tb_integer.hpp"

namespace livehd::sim {
namespace {
// A tiny interpreter of core/sim_program.hpp, run once per DUT instance at power-on. Variables are private to the
// program; a `$fatal` (or a failed assert) is the test's error.
struct Sv_val {
  bool        is_str = false;
  int         bits   = 0;  // 0 for a string
  bool        sign   = false;
  llvm::APInt value{1, 0};
  std::string text;
};

Sv_val sv_fit(Sv_val v, int bits, bool sign) {
  if (v.is_str || bits == 0) {
    return v;
  }
  if (bits < 1 || bits > static_cast<int>(livehd::kMaxIntTypeWidth)) {
    throw std::runtime_error("unsupported simulation integer width");
  }
  v.value = v.sign ? v.value.sextOrTrunc(bits) : v.value.zextOrTrunc(bits);
  v.bits  = bits;
  v.sign  = sign;
  return v;
}

struct Sv_env {
  const std::vector<std::string>& tokens;  // every `+...` as given, in order
  std::set<std::string>&          consumed;
  std::map<std::string, Sv_val>   vars;
  bool                            quiet = false;
};

const std::string* sv_match(Sv_env& env, const std::string& prefix) {
  for (const auto& arg : env.tokens) {
    if (arg.size() >= prefix.size() + 1 && arg.compare(1, prefix.size(), prefix) == 0) {
      const auto eq = arg.find('=');
      env.consumed.insert(arg.substr(1, eq == std::string::npos ? eq : eq - 1));
      return &arg;
    }
  }
  return nullptr;
}

std::pair<std::string, char> sv_spec(const std::string& format) {
  std::string prefix;
  for (size_t i = 0; i < format.size(); ++i) {
    if (format[i] != '%') {
      prefix += format[i];
      continue;
    }
    if (++i == format.size()) {
      break;
    }
    if (format[i] == '%') {
      prefix += '%';
      continue;
    }
    if (format[i] == '0' && ++i == format.size()) {
      break;
    }
    const char kind = static_cast<char>(std::tolower(static_cast<unsigned char>(format[i])));
    if (std::string("dbhxos").find(kind) != std::string::npos) {
      return {prefix, kind};
    }
    break;
  }
  throw std::runtime_error("unsupported $value$plusargs format: " + format);
}

std::string sv_format(const std::string& fmt, const std::vector<Sv_val>& args) {
  std::string out;
  size_t      next = 0;
  for (size_t i = 0; i < fmt.size(); ++i) {
    if (fmt[i] != '%') {
      out += fmt[i];
      continue;
    }
    if (++i == fmt.size()) {
      throw std::runtime_error("incomplete SV debug format");
    }
    if (fmt[i] == '%') {
      out += '%';
      continue;
    }
    bool     compact = false;
    unsigned width   = 0;
    if (fmt[i] == '0') {
      compact = true;
      ++i;
    }
    while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i])) != 0) {
      width = width * 10 + unsigned(fmt[i++] - '0');
      if (width > 100000) {
        throw std::runtime_error("SV debug format width too large");
      }
    }
    if (i == fmt.size() || next == args.size()) {
      throw std::runtime_error("SV debug format argument mismatch");
    }
    const char  kind = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt[i])));
    const auto& a    = args[next++];
    std::string text;
    if (kind == 's') {
      if (a.is_str) {
        text = a.text;
      } else {
        for (int bit = ((a.bits + 7) / 8 - 1) * 8; bit >= 0; bit -= 8) {
          const auto available = std::min(8, a.bits - bit);
          const char c         = static_cast<char>(a.value.extractBitsAsZExtValue(available, bit));
          if (c != 0) {
            text += c;
          }
        }
      }
    } else if (kind == 'd') {
      llvm::SmallString<32> digits;
      a.value.toString(digits, 10, a.sign);
      text.assign(digits.begin(), digits.end());
      if (!compact && width == 0) {
        width = unsigned((a.bits * 30103) / 100000 + 1 + (a.sign ? 1 : 0));
      }
    } else if (kind == 'h' || kind == 'x' || kind == 'b' || kind == 'o') {
      const unsigned        shift = kind == 'b' ? 1 : kind == 'o' ? 3 : 4;
      llvm::SmallString<32> digits;
      a.value.toString(digits, 1U << shift, false);
      for (const auto digit : digits) {
        text += static_cast<char>(std::tolower(static_cast<unsigned char>(digit)));
      }
      if (!compact && width == 0) {
        width = unsigned(a.bits + shift - 1) / shift;
      }
      if (text.size() < width) {
        text.insert(0, width - text.size(), '0');
      }
    } else {
      throw std::runtime_error("unsupported SV debug display format");
    }
    if (text.size() < width) {
      text.insert(0, width - text.size(), ' ');
    }
    out += text;
  }
  if (next != args.size()) {
    throw std::runtime_error("extra SV debug format arguments");
  }
  return out;
}

void sv_assign(const livehd::sim_ir::Node& dest, Sv_val v, Sv_env& env) {
  if (dest.op != "var") {
    throw std::runtime_error("simulation assignment target is not a variable");
  }
  auto& slot = env.vars[dest.text];
  slot       = v.is_str ? v : sv_fit(v, dest.bits, dest.sign);
}

llvm::APInt plusarg_integer(std::string_view text, char kind, int bits) {
  if (bits < 1 || bits > static_cast<int>(livehd::kMaxIntTypeWidth)) {
    throw std::runtime_error("unsupported simulation integer width");
  }
  llvm::APInt value(bits, 0);
  if (kind == 's') {
    for (const unsigned char c : text) {
      value = (value << std::min(8, bits)) | c;
    }
  } else if (kind == 'd') {
    const auto start = text.find_first_not_of(" \r\t\n");
    if (start != std::string::npos) {
      const bool neg   = text[start] == '-';
      const auto first = start + (neg || text[start] == '+');
      for (size_t i = first; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
        value = value * llvm::APInt(bits, 10) + llvm::APInt(bits, static_cast<unsigned>(text[i] - '0'));
      }
      if (neg) {
        value = -value;
      }
    }
  } else {
    const unsigned shift = kind == 'b' ? 1 : kind == 'o' ? 3 : 4;
    for (const unsigned char c : text) {
      if (c == '_' || std::isspace(c) != 0) {
        continue;
      }
      unsigned digit;
      if (c >= '0' && c <= '9') {
        digit = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        digit = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        digit = c - 'A' + 10;
      } else if (c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?') {
        digit = 0;
      } else {
        break;
      }
      if (digit >= (1u << shift)) {
        break;
      }
      value = (value << std::min(shift, static_cast<unsigned>(bits))) | digit;
    }
  }
  return value;
}

Sv_val sv_eval(const livehd::sim_ir::Node& n, Sv_env& env) {
  const auto arg = [&](size_t i) { return sv_eval(n.kids.at(i), env); };
  Sv_val     r;
  if (n.op == "str") {
    r.is_str = true;
    r.text   = n.text;
    return r;
  }
  if (n.op == "num") {
    const auto parsed = prp_tb::parse_integer(n.text);
    if (!parsed) {
      throw std::runtime_error("invalid simulation integer");
    }
    r.value = *parsed;
    r.sign  = parsed->isNegative();
    return sv_fit(r, n.bits == 0 ? 64 : n.bits, n.sign);
  }
  if (n.op == "var") {
    return env.vars[n.text];
  }
  if (n.op == "cast") {
    return sv_fit(arg(0), n.bits, n.sign);
  }
  if (n.op == "test") {
    r.value = llvm::APInt(1, sv_match(env, n.text) != nullptr);
    return sv_fit(r, 32, true);
  }
  if (n.op == "value") {
    const auto [prefix, kind] = sv_spec(n.text);
    const auto* match         = sv_match(env, prefix);
    r.value                   = llvm::APInt(1, match != nullptr);
    if (match == nullptr) {
      return sv_fit(r, 32, true);  // the destination stays untouched on a miss
    }
    const std::string text = match->substr(prefix.size() + 1);
    const auto&       dest = n.kids.at(0);
    if (env.vars[dest.text].is_str) {
      if (kind != 's') {
        throw std::runtime_error("string $value$plusargs requires %s");
      }
      Sv_val s;
      s.is_str = true;
      s.text   = text;
      sv_assign(dest, s, env);
      return sv_fit(r, 32, true);
    }
    Sv_val num;
    num.value = plusarg_integer(text, kind, dest.bits);
    sv_assign(dest, num, env);
    return sv_fit(r, 32, true);
  }
  if (n.op == "unary") {
    auto a = arg(0);
    if (n.text == "!") {
      r.value = llvm::APInt(1, a.value.isZero());
      return sv_fit(r, n.bits == 0 ? 64 : n.bits, n.sign);
    }
    a = sv_fit(std::move(a), n.bits == 0 ? 64 : n.bits, n.sign);
    if (n.text == "~") {
      a.value = ~a.value;
    } else if (n.text == "-") {
      a.value = -a.value;
    } else if (n.text != "+") {
      throw std::runtime_error("invalid simulation unary op");
    }
    return a;
  }
  if (n.op == "binary") {
    const Sv_val a = arg(0), b = arg(1);
    if (a.is_str || b.is_str) {
      if (!(a.is_str && b.is_str) || (n.text != "==" && n.text != "!=")) {
        throw std::runtime_error("invalid simulation string operation");
      }
      r.value = llvm::APInt(1, (a.text == b.text) == (n.text == "=="));
      return sv_fit(r, 32, true);
    }
    const bool both_signed = a.sign && b.sign;
    const int  result_bits = n.bits == 0 ? 64 : n.bits;
    const auto width       = std::max({a.bits, b.bits, result_bits});
    const auto lhs         = both_signed ? a.value.sextOrTrunc(width) : a.value.zextOrTrunc(width);
    const auto rhs         = both_signed ? b.value.sextOrTrunc(width) : b.value.zextOrTrunc(width);
    if (n.text == "+") {
      r.value = lhs + rhs;
    } else if (n.text == "-") {
      r.value = lhs - rhs;
    } else if (n.text == "*") {
      r.value = lhs * rhs;
    } else if (n.text == "&") {
      r.value = lhs & rhs;
    } else if (n.text == "|") {
      r.value = lhs | rhs;
    } else if (n.text == "^") {
      r.value = lhs ^ rhs;
    } else if (n.text == "<<") {
      const auto v = sv_fit(a, result_bits, n.sign).value;
      r.value      = v.shl(static_cast<unsigned>(b.value.getLimitedValue(result_bits)));
    } else if (n.text == ">>") {
      const auto v     = sv_fit(a, result_bits, n.sign).value;
      const auto shift = static_cast<unsigned>(b.value.getLimitedValue(result_bits));
      r.value          = a.sign ? v.ashr(shift) : v.lshr(shift);
    } else if (n.text == "==") {
      r.value = llvm::APInt(1, lhs == rhs);
    } else if (n.text == "!=") {
      r.value = llvm::APInt(1, lhs != rhs);
    } else if (n.text == "<") {
      r.value = llvm::APInt(1, both_signed ? lhs.slt(rhs) : lhs.ult(rhs));
    } else if (n.text == "<=") {
      r.value = llvm::APInt(1, both_signed ? lhs.sle(rhs) : lhs.ule(rhs));
    } else if (n.text == ">") {
      r.value = llvm::APInt(1, both_signed ? lhs.sgt(rhs) : lhs.ugt(rhs));
    } else if (n.text == ">=") {
      r.value = llvm::APInt(1, both_signed ? lhs.sge(rhs) : lhs.uge(rhs));
    } else if (n.text == "&&") {
      r.value = llvm::APInt(1, !lhs.isZero() && !rhs.isZero());
    } else if (n.text == "||") {
      r.value = llvm::APInt(1, !lhs.isZero() || !rhs.isZero());
    } else {
      throw std::runtime_error("invalid simulation binary op");
    }
    return sv_fit(r, result_bits, n.sign);
  }
  throw std::runtime_error("unsupported simulation expression " + n.op);
}

void sv_exec(const livehd::sim_ir::Node& n, Sv_env& env) {
  if (n.op == "seq") {
    for (const auto& k : n.kids) {
      sv_exec(k, env);
    }
  } else if (n.op == "decl") {
    Sv_val v = sv_eval(n.kids.at(0), env);
    if (n.bits == 0) {
      Sv_val s;
      s.is_str         = true;
      s.text           = v.is_str ? v.text : std::string{};
      env.vars[n.text] = s;
    } else {
      env.vars[n.text] = sv_fit(v, n.bits, n.sign);
    }
  } else if (n.op == "set") {
    sv_assign(n.kids.at(0), sv_eval(n.kids.at(1), env), env);
  } else if (n.op == "expr") {
    (void)sv_eval(n.kids.at(0), env);
  } else if (n.op == "if") {
    if (sv_eval(n.kids.at(0), env).value != 0) {
      sv_exec(n.kids.at(1), env);
    } else if (n.kids.size() > 2) {
      sv_exec(n.kids.at(2), env);
    }
  } else if (n.op == "assert") {
    if (sv_eval(n.kids.at(0), env).value == 0) {
      throw std::runtime_error(n.text);
    }
  } else if (n.op == "display" || n.op == "write" || n.op == "fatal") {
    std::vector<Sv_val> args;
    for (const auto& k : n.kids) {
      args.push_back(sv_eval(k, env));
    }
    const std::string text = sv_format(n.text, args);
    if (n.op == "fatal") {
      throw std::runtime_error(text);
    }
    if (!env.quiet) {
      std::fputs(text.c_str(), stdout);
      if (n.op == "display") {
        std::fputc('\n', stdout);
      }
    }
  } else {
    throw std::runtime_error("unsupported simulation statement " + n.op);
  }
}

}  // namespace

void run_sv_initial(std::string_view program, const std::vector<std::string>& tokens, std::set<std::string>& consumed, bool quiet) {
  if (!program.empty()) {
    Sv_env env{.tokens = tokens, .consumed = consumed, .vars = {}, .quiet = quiet};
    sv_exec(sim_ir::decode(program), env);
  }
}
}  // namespace livehd::sim
