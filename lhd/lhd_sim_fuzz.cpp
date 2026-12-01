//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The randomized fluid/pipe harness of `lhd sim --set sim.fuzz.lambda=NAME` (lhd_sim_fuzz.hpp).

#include "lhd_sim_fuzz.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string_view>

#include "file_utils.hpp"
#include "rapidjson/document.h"

namespace lhd::sim_fuzz {

namespace fs = std::filesystem;

namespace {

uint32_t parse_u32(std::string_view key, const std::string& v, uint32_t lo, uint32_t hi) {
  uint32_t out            = 0;
  const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), out);
  if (error != std::errc{} || end != v.data() + v.size() || out < lo || out > hi) {
    throw Lhd_error{"usage", std::format("--set {} expects a whole number in [{}, {}], got '{}'", key, lo, hi, v), ""};
  }
  return out;
}

// One port leaf of a DUT descriptor (pass/lnast_llvm's <stem>.dut.json).
struct Leaf {
  std::string name;  // "x", "x.a", "x.b.c"
  uint32_t    bits = 0;
  bool        sign = false;
};

struct Desc {
  std::string              stem, module;
  std::vector<Leaf>        ins, outs;  // kind 0 / kind 1
  std::vector<std::string> clocks;
};

std::vector<Desc> load_descs(const std::string& simdir) {
  std::vector<Desc> out;
  std::error_code   ec;
  for (const auto& e : fs::directory_iterator(simdir, ec)) {
    const auto p = e.path().string();
    if (!p.ends_with(".dut.json")) {
      continue;
    }
    const auto          text = livehd::file_utils::read_file(p).value_or(std::string{});
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("module") || !doc.HasMember("fields")) {
      continue;
    }
    Desc d;
    d.module = doc["module"].GetString();
    d.stem   = doc.HasMember("stem") ? doc["stem"].GetString() : d.module;
    if (doc.HasMember("clocks") && doc["clocks"].IsArray()) {
      for (const auto& c : doc["clocks"].GetArray()) {
        d.clocks.emplace_back(c.GetString());
      }
    }
    for (const auto& f : doc["fields"].GetArray()) {
      const int kind = f["kind"].GetInt();
      if (kind != 0 && kind != 1) {
        continue;
      }
      Leaf l{f["name"].GetString(), f["bits"].GetUint(), f.HasMember("sign") && f["sign"].GetBool()};
      (kind == 0 ? d.ins : d.outs).push_back(std::move(l));
    }
    out.push_back(std::move(d));
  }
  return out;
}

std::string tail_of(const std::string& m) {
  const auto at = m.find_last_of('.');
  return at == std::string::npos ? m : m.substr(at + 1);
}

const Desc& find_desc(const std::vector<Desc>& descs, const std::string& name, std::string_view key) {
  for (const auto& d : descs) {
    if (d.module == name || d.stem == name) {
      return d;
    }
  }
  const Desc* found = nullptr;
  for (const auto& d : descs) {
    if (tail_of(d.module) == name) {
      if (found != nullptr) {
        throw Lhd_error{"usage",
                        std::format("--set {}={} is ambiguous: both '{}' and '{}' define it", key, name, found->module, d.module),
                        std::format("qualify it, e.g. --set {}={}", key, d.module)};
      }
      found = &d;
    }
  }
  if (found == nullptr) {
    std::string have;
    for (const auto& d : descs) {
      have += (have.empty() ? "" : ", ") + d.module;
    }
    throw Lhd_error{"usage", std::format("--set {}={}: no simulated lambda by that name (simulated: {})", key, name, have), ""};
  }
  return *found;
}

// A token port: its payload leaves plus the two handshake wires <p>_valid / <p>_retry.
struct Token_port {
  std::string       name;
  std::vector<Leaf> leaves;
};

struct Ports {
  std::vector<Token_port> tin, tout;
  std::vector<Leaf>       plain_in;  // neither a token leaf, nor a handshake wire, nor the reset
  bool                    reset = false;
};

bool has_leaf(const std::vector<Leaf>& v, const std::string& n) {
  return std::any_of(v.begin(), v.end(), [&](const Leaf& l) { return l.name == n; });
}

std::vector<Leaf> leaves_of(const std::vector<Leaf>& v, const std::string& p) {
  std::vector<Leaf> out;
  for (const auto& l : v) {
    if (l.name == p || l.name.starts_with(p + ".")) {
      out.push_back(l);
    }
  }
  return out;
}

Ports classify(const Desc& d) {
  Ports                 p;
  std::set<std::string> used;
  for (const auto& l : d.ins) {
    if (l.name.ends_with("_valid") && l.bits == 1) {
      const auto n = l.name.substr(0, l.name.size() - 6);
      if (has_leaf(d.outs, n + "_retry")) {
        p.tin.push_back({n, leaves_of(d.ins, n)});
        used.insert(l.name);
        for (const auto& x : p.tin.back().leaves) {
          used.insert(x.name);
        }
      }
    }
  }
  for (const auto& l : d.outs) {
    if (l.name.ends_with("_valid") && l.bits == 1) {
      const auto n = l.name.substr(0, l.name.size() - 6);
      if (has_leaf(d.ins, n + "_retry")) {
        p.tout.push_back({n, leaves_of(d.outs, n)});
        used.insert(n + "_retry");
      }
    }
  }
  for (const auto& l : d.ins) {
    if (l.name == "reset") {
      p.reset = true;
    } else if (!used.contains(l.name)) {
      p.plain_in.push_back(l);
    }
  }
  return p;
}

// A Pyrope identifier for test locals built from a leaf name.
std::string sanit(std::string_view s) {
  std::string out;
  for (const char c : s) {
    out += std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ? c : '_';
  }
  return out;
}

// x.a as a field path of an instance (a component that is not a plain identifier is backticked).
std::string path_of(std::string_view s) {
  std::string out;
  size_t      i = 0;
  while (i <= s.size()) {
    const auto end   = std::min(s.find('.', i), s.size());
    const auto comp  = s.substr(i, end - i);
    const bool plain = !comp.empty() && (std::isalpha(static_cast<unsigned char>(comp[0])) != 0 || comp[0] == '_')
                       && std::all_of(comp.begin(), comp.end(), [](char c) {
                            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
                          });
    out += (out.empty() ? "" : ".") + (plain ? std::string{comp} : std::format("`{}`", comp));
    i = end + 1;
  }
  return out;
}

std::string type_of(const Leaf& l) { return std::format("{}{}", l.sign ? 'S' : 'U', std::max<uint32_t>(l.bits, 1)); }

uint64_t mix64(uint64_t z) {
  z += 0x9e3779b97f4a7c15ULL;
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

uint32_t pipe_latency(const std::vector<std::string>& sources, const std::string& lambda) {
  const std::regex re("\\bpipe\\s*\\[\\s*([0-9]+)\\s*\\]\\s*" + tail_of(lambda) + "\\s*[(<:]");
  for (const auto& s : sources) {
    const auto  text = livehd::file_utils::read_file(s).value_or(std::string{});
    std::smatch m;
    if (std::regex_search(text, m, re)) {
      return static_cast<uint32_t>(std::stoul(m[1].str()));
    }
  }
  throw Lhd_error{"unsupported",
                  std::format("sim.fuzz: '{}' has no handshake ports and no literal `pipe[N] {}` declaration in the sources",
                              lambda,
                              tail_of(lambda)),
                  "the harness drives a `fluid` lambda (or x/x_valid/x_retry ports) or a `pipe[N]` lambda with a literal depth"};
}

class Gen {
public:
  Gen(const Config& cfg, const Desc& dut, const Desc& gold)
      : cfg_(cfg), dut_(dut), gold_(gold), p_(classify(dut)), gp_(classify(gold)) {}

  std::string run(const std::vector<std::string>& sources) {
    if (p_.tin.empty() && p_.tout.empty()) {
      if (cfg_.golden.empty()) {
        throw Lhd_error{"usage",
                        std::format("sim.fuzz.lambda={} has no handshake ports (a `pipe`): it needs a combinational reference",
                                    cfg_.lambda),
                        "add --set sim.fuzz.golden=<comb lambda with the same ports>"};
      }
      mode_    = Mode::pipe;
      latency_ = pipe_latency(sources, cfg_.lambda);
    } else if (!gp_.tout.empty()) {
      mode_ = Mode::stream;
    } else {
      mode_ = Mode::comb;
    }
    check_golden();
    return emit();
  }

private:
  enum class Mode { stream, comb, pipe };

  void check_golden() const {
    std::string missing;
    const auto  need = [&](const std::vector<Leaf>& want, const std::vector<Leaf>& have) {
      for (const auto& l : want) {
        const auto it = std::find_if(have.begin(), have.end(), [&](const Leaf& h) { return h.name == l.name; });
        if (it == have.end() || it->bits != l.bits) {
          missing += (missing.empty() ? "" : ", ") + l.name;
        }
      }
    };
    if (mode_ == Mode::stream) {
      for (const auto& t : p_.tin) {
        need(t.leaves, gold_.ins);
        need({Leaf{t.name + "_valid", 1, false}}, gold_.ins);
      }
      for (const auto& t : p_.tout) {
        need(t.leaves, gold_.outs);
        need({Leaf{t.name + "_valid", 1, false}}, gold_.outs);
      }
    } else if (mode_ == Mode::comb) {
      for (const auto& t : p_.tin) {
        need(t.leaves, gold_.ins);
      }
      for (const auto& t : p_.tout) {
        need(t.leaves, gold_.outs);
      }
    } else {
      need(dut_.outs, gold_.outs);
      for (const auto& l : dut_.ins) {
        if (l.name != "reset" && !l.name.starts_with("__valid")) {
          need({l}, gold_.ins);
        }
      }
    }
    if (!missing.empty()) {
      throw Lhd_error{"usage",
                      std::format("sim.fuzz.golden={} does not match the ports of {} (missing or of another width: {})",
                                  gold_.module,
                                  dut_.module,
                                  missing),
                      "the reference takes the same input and output names as the lambda under test"};
    }
    if (mode_ != Mode::stream && !gold_.clocks.empty()) {
      throw Lhd_error{"usage",
                      std::format("sim.fuzz.golden={} has state (a clock): a reference without handshake ports must be a `comb`",
                                  gold_.module),
                      ""};
    }
  }

  void line(int ind, const std::string& s) { out_ += std::string(static_cast<size_t>(ind) * 2, ' ') + s + "\n"; }

  uint64_t salt() { return mix64((cfg_.seed * 0x100000001b3ULL) ^ mix64(++salt_n_)); }

  // h = mix(idx + salt): a splitmix64 finalizer in test code (U64, wrapping).
  void hash_into(int ind, const std::string& idx, uint64_t s) {
    line(ind, std::format("wrap h = ({} + 0x{:x}) * 0xBF58476D1CE4E5B9", idx, s));
    line(ind, "h = h ^ (h >> 31)");
    line(ind, "wrap h = h * 0x94D049BB133111EB");
    line(ind, "h = h ^ (h >> 29)");
  }

  // Drive one payload leaf of inst with token idx of its port: a pure function of the seed, the leaf and idx.
  void poke(int ind, const std::string& inst, const Leaf& l, const std::string& idx) {
    const auto& ss = leaf_salt_.at(l.name);
    if (ss.size() == 1) {
      hash_into(ind, idx, ss[0]);
      line(ind,
           l.bits == 1 ? std::format("{}.{} = h#[0] == 1", inst, path_of(l.name)) : std::format("{}.{} = h", inst, path_of(l.name)));
      return;
    }
    const auto w = "wide_" + sanit(l.name);
    line(ind, w + " = 0");
    for (size_t i = 0; i < ss.size(); ++i) {
      hash_into(ind, idx, ss[i]);
      line(ind, std::format("{} = {} | (h << {})", w, w, 64 * i));
    }
    line(ind, std::format("{}.{} = {}", inst, path_of(l.name), w));
  }

  // A Clear and the other side inputs stay quiet; a pipe activation (__valid*) stays on.
  void poke_plain(int ind, const std::string& inst, const Ports& ports) {
    for (const auto& l : ports.plain_in) {
      const bool on = l.name.starts_with("__valid");
      line(ind, std::format("{}.{} = {}", inst, path_of(l.name), l.bits == 1 ? (on ? "true" : "false") : "0"));
    }
  }

  std::string emit() {
    const uint32_t T  = cfg_.tokens;
    const uint32_t VT = static_cast<uint32_t>((uint64_t{cfg_.valid} * 65536) / 100);
    const uint32_t RT = static_cast<uint32_t>((uint64_t{cfg_.retry} * 65536) / 100);
    // A generous budget: the expected cycles per token at this valid/retry rate, plus jitter, plus the drain.
    const uint64_t per_tok    = 200 / std::max<uint32_t>(cfg_.valid, 1) + 200 / std::max<uint32_t>(100 - cfg_.retry, 1) + 8
                             + (cfg_.jitter > 0 ? 400 / std::max<uint32_t>(100 - cfg_.jitter, 1) : 0);
    const uint64_t max_cycles = uint64_t{T} * per_tok + 1000;
    constexpr int  kQuiet     = 128;   // idle cycles after the last input token before the drain ends
    constexpr int  kStall     = 2000;  // cycles without any token moving: a deadlock
    const auto     n          = [](const Token_port& t) { return sanit(t.name); };
    const auto     ref_name   = cfg_.golden.empty() ? cfg_.lambda : cfg_.golden;

    std::vector<Token_port> inputs = p_.tin;
    if (mode_ == Mode::pipe) {
      inputs.clear();
      for (const auto& l : dut_.ins) {
        if (l.name != "reset" && !l.name.starts_with("__valid")) {
          inputs.push_back({l.name, {l}});
        }
      }
    }
    for (const auto& t : inputs) {
      for (const auto& l : t.leaves) {
        auto& v = leaf_salt_[l.name];
        for (uint32_t c = 0; c < (l.bits + 63) / 64; ++c) {
          v.push_back(salt());
        }
      }
    }
    std::map<std::string, uint64_t> valid_salt, retry_salt;
    for (const auto& t : p_.tin) {
      valid_salt[t.name] = salt();
    }
    for (const auto& t : p_.tout) {
      retry_salt[t.name] = salt();
    }

    std::string all_done;
    for (const auto& t : p_.tin) {
      all_done += std::format("{}k_{} == {}", all_done.empty() ? "" : " and ", n(t), T);
    }
    if (all_done.empty()) {
      all_done = "true";
    }

    line(0, std::format("// Generated by `lhd sim --set sim.fuzz.lambda={}` (3f-fluid subtask I); rewritten on every setup.", cfg_.lambda));
    line(0,
         std::format("// Reference: {} ({}). {} token(s) per input, valid {}%, retry {}%, seed {}.",
                     ref_name,
                     mode_ == Mode::stream ? "a second instance at another timing"
                     : mode_ == Mode::comb ? "a comb evaluated per output token"
                                           : std::format("a comb, {} cycle(s) behind", latency_),
                     T,
                     cfg_.valid,
                     cfg_.retry,
                     cfg_.seed));
    line(0, std::format("const fuzz_dut_unit = import(\"{}\")", dut_.module));
    line(0, std::format("const fuzz_gold_unit = import(\"{}\")", gold_.module));
    line(0, "");
    line(0, std::format("test fuzz.{} {{", sanit(tail_of(cfg_.lambda))));
    line(1, "mut dut = fuzz_dut_unit");
    std::vector<std::string> insts{"dut"};
    if (mode_ == Mode::comb) {
      for (const auto& t : p_.tout) {
        insts.push_back("gold_" + n(t));
      }
    } else {
      insts.emplace_back("gold");
    }
    for (size_t i = 1; i < insts.size(); ++i) {
      line(1, std::format("mut {} = fuzz_gold_unit", insts[i]));
    }
    line(1, "mut cyc:U32 = 0");
    line(1, "mut h:U64 = 0");
    line(1, "mut quiet:U32 = 0");
    line(1, "mut stall:U32 = 0");
    line(1, "mut moved:Bool = false");
    line(1, "mut failed:Bool = false");
    line(1, "mut cnt_next:U2 = 0");
    for (const auto& t : p_.tin) {
      line(1, std::format("mut k_{}:U32 = 0", n(t)));
      line(1, std::format("mut pres_{}:Bool = false", n(t)));
      if (mode_ == Mode::stream) {
        line(1, std::format("mut kg_{}:U32 = 0", n(t)));
      }
    }
    for (const auto& t : p_.tout) {
      line(1, std::format("mut n_{}:U32 = 0", n(t)));
      line(1, std::format("mut busy_{}:Bool = false", n(t)));
      line(1, std::format("mut fire_{}:Bool = false", n(t)));
      if (mode_ == Mode::stream) {
        // the two-entry queue of reference tokens the design has not produced yet
        line(1, std::format("mut cnt_{}:U2 = 0", n(t)));
        line(1, std::format("mut gfire_{}:Bool = false", n(t)));
        for (const auto& l : t.leaves) {
          line(1, std::format("mut e0_{}:{} = 0", sanit(l.name), type_of(l)));
          line(1, std::format("mut e1_{}:{} = 0", sanit(l.name), type_of(l)));
        }
      }
    }
    for (const auto& t : inputs) {
      for (const auto& l : t.leaves) {
        if (l.bits > 64) {
          line(1, std::format("mut wide_{}:U{} = 0", sanit(l.name), ((l.bits + 63) / 64) * 64));
        }
      }
    }
    // Two tick iterations per cycle. Even: drive, and the step only settles (an explicit clock stays low). Odd: read
    // the settled handshake, score, and the step is the rising edge.
    line(1, std::format("tick {} {{", 2 * max_cycles));
    for (const auto& inst : insts) {
      for (const auto& ck : inst == "dut" ? dut_.clocks : gold_.clocks) {
        line(2, std::format("{}.{} = (clock & 1) == 1", inst, path_of(ck)));
      }
    }
    line(2, "if (clock & 1) == 0 {");
    line(3, "// ---- drive; the step settles, so the reads below see the combinational outputs");
    if (p_.reset) {
      line(3, "dut.reset = cyc < 2");
    }
    poke_plain(3, "dut", p_);
    if (mode_ != Mode::comb) {
      if (gp_.reset) {
        line(3, "gold.reset = cyc < 2");
      }
      poke_plain(3, "gold", gp_);
    }
    if (mode_ == Mode::pipe) {
      for (const auto& t : inputs) {
        for (const auto& l : t.leaves) {
          poke(3, "dut", l, "cyc");
        }
      }
      line(3, std::format("if cyc >= {} {{", latency_));
      for (const auto& t : inputs) {
        for (const auto& l : t.leaves) {
          poke(4, "gold", l, std::format("(cyc - {})", latency_));
        }
      }
      line(3, "}");
    } else {
      for (const auto& t : p_.tin) {
        line(3, std::format("if not pres_{} and cyc >= 2 and k_{} < {} {{", n(t), n(t), T));
        hash_into(4, "cyc", valid_salt.at(t.name));
        line(4, std::format("pres_{} = h#[0..<16] < {}", n(t), VT));
        line(3, "}");
        line(3, std::format("dut.{}_valid = pres_{}", path_of(t.name), n(t)));
        for (const auto& l : t.leaves) {
          poke(3, "dut", l, "k_" + n(t));
        }
        if (mode_ == Mode::stream) {
          line(3, std::format("gold.{}_valid = cyc >= 2 and kg_{} < {}", path_of(t.name), n(t), T));
          for (const auto& l : t.leaves) {
            poke(3, "gold", l, "kg_" + n(t));
          }
        }
      }
      for (const auto& t : p_.tout) {
        hash_into(3, "cyc", retry_salt.at(t.name));
        line(3, std::format("busy_{} = h#[0..<16] < {} and not ({})", n(t), RT, all_done));
        if (mode_ == Mode::stream) {
          line(3, std::format("dut.{}_retry = busy_{} or cnt_{} == 0", path_of(t.name), n(t), n(t)));
          line(3, std::format("gold.{}_retry = cnt_{} == 2", path_of(t.name), n(t)));
        } else {
          line(3, std::format("dut.{}_retry = busy_{}", path_of(t.name), n(t)));
          for (const auto& ti : p_.tin) {
            for (const auto& l : ti.leaves) {
              poke(3, "gold_" + n(t), l, "n_" + n(t));
            }
          }
        }
      }
    }
    line(2, "} else {");
    line(3, "// ---- observe the settled handshake and score it; the step is the rising edge");
    if (mode_ == Mode::pipe) {
      std::string differ, same, holes;
      for (const auto& l : dut_.outs) {
        differ += std::format("{}dut.{} != gold.{}", differ.empty() ? "" : " or ", path_of(l.name), path_of(l.name));
        same += std::format("{}dut.{} == gold.{}", same.empty() ? "" : " and ", path_of(l.name), path_of(l.name));
        holes += std::format("{}{} design={{got_{}}} reference={{exp_{}}}", holes.empty() ? "" : ", ", l.name, sanit(l.name), sanit(l.name));
      }
      line(3, std::format("if cyc >= {} and ({}) {{", latency_ + 2, differ));
      for (const auto& l : dut_.outs) {
        line(4, std::format("const got_{} = dut.{}", sanit(l.name), path_of(l.name)));
        line(4, std::format("const exp_{} = gold.{}", sanit(l.name), path_of(l.name)));
      }
      line(4, std::format("const tok = cyc - {}", latency_));
      line(4, std::format("puts(\"fluid fuzz: first mismatch of `{}`: token {{tok}} (cycle {{cyc}}): {}\")", cfg_.lambda, holes));
      line(4, std::format("assert({}, \"fluid fuzz: a pipe output differs from the reference {} cycle(s) after its input\")", same, latency_));
      line(4, "failed = true");
      line(4, "break");
      line(3, "}");
      line(3, std::format("if cyc >= {} {{", T + latency_ + 2));
      line(4, "break");
      line(3, "}");
    } else {
      line(3, "moved = false");
      for (const auto& t : p_.tin) {
        line(3, std::format("if pres_{} and not dut.{}_retry {{", n(t), path_of(t.name)));
        line(4, std::format("k_{} += 1", n(t)));
        line(4, std::format("pres_{} = false", n(t)));
        line(4, "moved = true");
        line(3, "}");
        if (mode_ == Mode::stream) {
          line(3, std::format("if cyc >= 2 and kg_{} < {} and not gold.{}_retry {{", n(t), T, path_of(t.name)));
          line(4, std::format("kg_{} += 1", n(t)));
          line(3, "}");
        }
      }
      for (const auto& t : p_.tout) {
        const auto ref = [&](const Leaf& l) {
          return mode_ == Mode::stream ? "e0_" + sanit(l.name) : std::format("gold_{}.{}", n(t), path_of(l.name));
        };
        line(3,
             std::format("fire_{} = dut.{}_valid and not busy_{}{}",
                         n(t),
                         path_of(t.name),
                         n(t),
                         mode_ == Mode::stream ? std::format(" and cnt_{} != 0", n(t)) : std::string{}));
        std::string differ, same, holes;
        for (const auto& l : t.leaves) {
          differ += std::format("{}dut.{} != {}", differ.empty() ? "" : " or ", path_of(l.name), ref(l));
          same += std::format("{}dut.{} == {}", same.empty() ? "" : " and ", path_of(l.name), ref(l));
          holes += std::format("{}{} design={{got_{}}} reference={{exp_{}}}", holes.empty() ? "" : ", ", l.name, sanit(l.name), sanit(l.name));
        }
        line(3, std::format("if fire_{} and ({}) {{", n(t), differ));
        for (const auto& l : t.leaves) {
          line(4, std::format("const got_{} = dut.{}", sanit(l.name), path_of(l.name)));
          line(4, std::format("const exp_{} = {}", sanit(l.name), ref(l)));
        }
        line(4,
             std::format("puts(\"fluid fuzz: first mismatch on output `{}` of `{}`: token {{n_{}}} (cycle {{cyc}}): {}\")",
                         t.name,
                         cfg_.lambda,
                         n(t),
                         holes));
        line(4,
             std::format("assert({}, \"fluid fuzz: a token of output `{}` differs from the reference (lost, duplicated, "
                         "reordered or a wrong payload)\")",
                         same,
                         t.name));
        line(4, "failed = true");
        line(4, "break");
        line(3, "}");
        line(3, std::format("if fire_{} {{", n(t)));
        line(4, std::format("n_{} += 1", n(t)));
        line(4, "moved = true");
        line(3, "}");
        if (mode_ == Mode::stream) {
          line(3, std::format("gfire_{} = gold.{}_valid and cnt_{} != 2", n(t), path_of(t.name), n(t)));
          line(3, std::format("cnt_next = cnt_{}", n(t)));
          line(3, std::format("if fire_{} {{", n(t)));
          for (const auto& l : t.leaves) {
            line(4, std::format("e0_{} = e1_{}", sanit(l.name), sanit(l.name)));
          }
          line(4, "cnt_next -= 1");
          line(3, "}");
          line(3, std::format("if gfire_{} {{", n(t)));
          line(4, "if cnt_next == 0 {");
          for (const auto& l : t.leaves) {
            line(5, std::format("e0_{} = gold.{}", sanit(l.name), path_of(l.name)));
          }
          line(4, "} else {");
          for (const auto& l : t.leaves) {
            line(5, std::format("e1_{} = gold.{}", sanit(l.name), path_of(l.name)));
          }
          line(4, "}");
          line(4, "cnt_next += 1");
          line(3, "}");
          line(3, std::format("cnt_{} = cnt_next", n(t)));
        }
      }
      std::string idle = all_done;
      for (const auto& t : p_.tin) {
        if (mode_ == Mode::stream) {
          idle += std::format(" and kg_{} == {}", n(t), T);
        }
      }
      for (const auto& t : p_.tout) {
        idle += std::format(" and not dut.{}_valid", path_of(t.name));
        if (mode_ == Mode::stream) {
          idle += std::format(" and not gold.{}_valid and cnt_{} == 0", path_of(t.name), n(t));
        }
      }
      line(3, std::format("if {} {{", idle));
      line(4, "quiet += 1");
      line(4, std::format("if quiet == {} {{", kQuiet));
      line(5, "break");
      line(4, "}");
      line(3, "} else {");
      line(4, "quiet = 0");
      line(3, "}");
      line(3, "if moved {");
      line(4, "stall = 0");
      line(3, "} else {");
      line(4, "stall += 1");
      line(4, std::format("if stall == {} {{", kStall));
      line(5, "break");
      line(4, "}");
      line(3, "}");
    }
    line(3, "cyc += 1");
    line(2, "}");
    line(2, "step");
    line(1, "}");
    line(1, "if not failed {");
    if (mode_ == Mode::pipe) {
      line(2,
           std::format("puts(\"fluid fuzz: `{}`: {} token(s) matched `{}` {} cycle(s) later (seed {})\")",
                       cfg_.lambda,
                       T,
                       ref_name,
                       latency_,
                       cfg_.seed));
    } else {
      for (const auto& t : p_.tin) {
        line(2, std::format("const taken_{} = k_{}", n(t), n(t)));
        line(2, std::format("puts(\"fluid fuzz: input `{}` of `{}` took {{taken_{}}} of {} token(s)\")", t.name, cfg_.lambda, n(t), T));
        line(2,
             std::format("assert(k_{} == {}, \"fluid fuzz: input `{}` did not take every token (a deadlock, or a token never "
                         "consumed)\")",
                         n(t),
                         T,
                         t.name));
      }
      for (const auto& t : p_.tout) {
        if (mode_ == Mode::stream) {
          line(2,
               std::format("assert(cnt_{} == 0 and not gold.{}_valid, \"fluid fuzz: output `{}` lost a token the reference "
                           "produced\")",
                           n(t),
                           path_of(t.name),
                           t.name));
          line(2,
               std::format("assert(not dut.{}_valid, \"fluid fuzz: output `{}` presents a token the reference never produced "
                           "(a duplicate)\")",
                           path_of(t.name),
                           t.name));
        } else {
          line(2,
               std::format("assert(n_{} == {}, \"fluid fuzz: output `{}` did not give one token per input token (lost or "
                           "duplicated)\")",
                           n(t),
                           T,
                           t.name));
        }
        line(2, std::format("const total_{} = n_{}", n(t), n(t)));
        line(2,
             std::format("puts(\"fluid fuzz: output `{}` of `{}`: {{total_{}}} token(s) matched `{}` (seed {})\")",
                         t.name,
                         cfg_.lambda,
                         n(t),
                         ref_name,
                         cfg_.seed));
      }
    }
    line(1, "}");
    line(0, "}");
    return out_;
  }

  const Config&                                cfg_;
  const Desc&                                  dut_;
  const Desc&                                  gold_;
  Ports                                        p_, gp_;
  Mode                                         mode_    = Mode::stream;
  uint32_t                                     latency_ = 0;
  uint64_t                                     salt_n_  = 0;
  std::map<std::string, std::vector<uint64_t>> leaf_salt_;
  std::string                                  out_;
};

void write_file(const std::string& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(fs::path(path).parent_path(), ec);
  std::ofstream out(path, std::ios::trunc);
  out << text;
  if (!out) {
    throw Lhd_error{"config", std::format("sim.fuzz: could not write {}", path), ""};
  }
}

}  // namespace

Config parse(const Options& opts) {
  Config c;
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.fuzz.lambda") {
      c.lambda = v;
    } else if (k == "sim.fuzz.golden") {
      c.golden = v;
    } else if (k == "sim.fuzz.tokens") {
      c.tokens = parse_u32(k, v, 1, 1u << 20);
    } else if (k == "sim.fuzz.valid") {
      c.valid = parse_u32(k, v, 1, 100);
    } else if (k == "sim.fuzz.retry") {
      c.retry = parse_u32(k, v, 0, 99);
    } else if (k == "sim.fluid.jitter") {
      c.jitter = parse_u32(k, v, 0, 99);
    }
  }
  if (!c.golden.empty() && c.lambda.empty()) {
    throw Lhd_error{"usage", "--set sim.fuzz.golden needs --set sim.fuzz.lambda (the lambda under test)", ""};
  }
  uint64_t   seed         = 0;
  const auto [end, error] = std::from_chars(opts.seed.data(), opts.seed.data() + opts.seed.size(), seed);
  if (error == std::errc{} && end == opts.seed.data() + opts.seed.size()) {
    c.seed = seed;
  }
  return c;
}

std::string harness_path(const std::string& simroot, const Config& cfg) {
  return std::format("{}/fuzz/fuzz_{}.prp", simroot, sanit(cfg.lambda));
}

void write_stub(const std::string& path, const Config& cfg) {
  // Only the instances matter here: the compile builds kernels for the lambdas a test instantiates.
  write_file(path,
             std::format("// lhd sim --set sim.fuzz.lambda={}: instance stub; the harness replaces it after the compile\n"
                         "const fuzz_dut_unit = import(\"{}\")\nconst fuzz_gold_unit = import(\"{}\")\n\n"
                         "test fuzz.{} {{\n  mut dut = fuzz_dut_unit\n  mut gold = fuzz_gold_unit\n  step\n}}\n",
                         cfg.lambda,
                         cfg.lambda,
                         cfg.golden.empty() ? cfg.lambda : cfg.golden,
                         sanit(tail_of(cfg.lambda))));
}

void write_harness(const std::string& path, const std::string& simdir, const Config& cfg, const std::vector<std::string>& sources) {
  const auto  descs = load_descs(simdir);
  const auto& dut   = find_desc(descs, cfg.lambda, "sim.fuzz.lambda");
  const auto& gold  = cfg.golden.empty() ? dut : find_desc(descs, cfg.golden, "sim.fuzz.golden");
  Gen         g(cfg, dut, gold);
  write_file(path, g.run(sources));
}

}  // namespace lhd::sim_fuzz
