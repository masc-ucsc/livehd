// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// extraction of `formal name.dotted { ... }` blocks from a .prp
// file. A formal block is a declarative verification overlay: its body is
// ordinary Pyrope statement syntax (alias bindings + assert/assume/
// assert_always calls whose expressions read design signals through dotted
// instance paths), every claim holds at EVERY cycle, and it never lowers to
// hardware — prp2lnast skips it; only `lhd formal` consumes it, through this
// extractor.
//
// The extractor does NOT evaluate anything. It rewrites each property
// statement's dotted signal paths (`acc.bar.xxx`) into generated input
// identifiers (`__p_bar_xxx`) and reports the referenced paths, so the driver
// can compile the statements into a tiny comb MONITOR module (real Pyrope
// semantics end to end — no hand-rolled expression evaluator to diverge) whose
// typed inputs the BMC engine binds per cycle to the design's encoded signals.
//
// V2 body subset (anything else = a per-block `error` naming the construct):
//   const X = import("file.mod")   // bind an alias to the verified design
//   mut   X = <alias-or-module>    // secondary alias (test-block style)
//   assert(expr[, "msg"]) / assume(...) / assert_always(...)
// where `expr` uses dotted paths rooted at an alias, literals, and operators —
// but no nested function calls (V2). `allow_nocheck` additionally admits
// `assume_nocheck(...)` — a FREE environment constraint, assumed without check
// (a plain `assume` is a proof obligation: checked as an assert before it is
// used) — plus the fcore spellings `assume_nocheck_formal` /
// `assume_nocheck_synth`.

#include <string>
#include <utility>
#include <vector>

namespace livehd::formal_blocks {

struct Input {
  std::string ident;  // generated monitor input identifier (__p_<sanitized path>)
  std::string path;   // dotted signal path INSIDE the design (alias stripped)
  // HISTORY sample: this port carries `path`'s value `delay` cycles EARLIER
  // (`past(x, delay)`), synthesized by the verify CLI from the property text.
  // 0 = this cycle, the ordinary case. The monitor itself stays combinational —
  // a flop in it would be a fresh free symbol per step — so the ENGINE resolves
  // history by indexing the unroll (livehd::lec::Monitor::Bind::delay).
  int delay = 0;
};

struct Stmt {
  std::string              text;      // property statement with signal paths rewritten to idents
  std::vector<std::string> idents;    // monitor inputs referenced by THIS statement
  int                      line = 0;  // 1-based line in the ORIGINAL file (loc remap)
};

struct Block {
  std::string        name;      // dotted block name (the --formal filter handle)
  std::string        target;    // module the alias chain resolves to ("" = the verified top)
  std::vector<Input> inputs;    // referenced signals, deduped by ident
  std::vector<Stmt>  stmts;     // property statements, source order
  std::string        error;     // non-empty: first unsupported construct ("file:line: why")
  int                line = 0;  // block's own 1-based line (diagnostics)
  bool               helper = false;  // facts for the contract of `target` (see helper_statements); nothing else is set
};

// Parse `path` and return every formal block in it (empty vector when none).
// A file-level parse error is reported as ONE Block whose `error` is set (so
// the caller has a uniform reporting path).
std::vector<Block> extract(const std::string& path, bool allow_nocheck = false);

// A block about a lambda that carries a formal contract, with no
// `assume_nocheck`, states helper facts of that contract: prp2lnast adds its
// statements to the body of the lambda (prp2lnast_goals.cpp), where they read
// anything the body declares, and `extract` marks it `helper`. These are the
// statements of the blocks of `path` about `lambda` of `design_file`, without
// the alias (`q.items.len()` is `items.len()`). An `if` comes one branch at a
// time, since each may read names of a different scope.
std::vector<std::string> helper_statements(const std::string& path, const std::string& design_file, const std::string& lambda);

// The file and the name behind `import("file.name")` in `importer`; the file is
// empty when there is none.
std::pair<std::string, std::string> resolve_import(const std::string& importer, const std::string& spec);

// Does `file` declare `lambda`, and does it with a contract?
bool declares(const std::string& file, const std::string& lambda);
bool has_contract(const std::string& file, const std::string& lambda);

}  // namespace livehd::formal_blocks
