// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// 3f-fluid E: the front-end lowering of a `fluid` lambda.
//
// A fluid body is desugared on the prpparse AST, before it lowers, into an
// ordinary `mod` body plus the handshake attributes tolg maps onto the minted
// `<port>_valid`/`<port>_retry` pins (docs 06d-fluid "The fluid rules", the
// Liam rules of todo/pyrope/3f-fluid.html):
//
//   * every statement that reads a fluid input (or the result of a fluid call)
//     sets a read flag `___fl<k>_r<i> = true` where it runs, so the flag's
//     final value is the path condition of the read (an if/elif chain reads a
//     later condition only where the earlier ones are false);
//   * every write of a fluid output sets a write flag `___fl<k>_w<j> = true`
//     (a field write `o.f = …` its own `___fl<k>_w<j>f<n>`: a tuple output is
//     written when the whole tuple or every field it ever writes is, Q7);
//   * a `try { T } else { E }` is scope k: T's flags give its abort
//     `___fl<k>_abort`, the values T wrote (muts, registers) are restored when
//     it aborts, and E runs under `if ___fl<k>_abort`; a flag set inside E
//     carries the suffix `e<k>` (its else context);
//   * at the end of the body the stage's abort, every output's
//     `o.[valid]` and every input's `i.[retry]` are written from the flags:
//
//       abort     = (input read and not valid) or (output written and retried)
//       o.[valid] = written and no abort of the stage, with o's own retry
//                   taken as false everywhere (also in the aborts that enable
//                   an else arm: `___fl<k>_ax<j>`), so it never depends on it
//       i.[retry] = not (read and not abort), with i's own valid taken as
//                   true everywhere (decision Q9, subtask M: abort_without_i
//                   or not read_i), so it never depends on its own valid
//
//   * isolation: the `mut ___fl0_commit` carries the stage's commit and tolg
//     ANDs it into every register enable; a memory write runs under
//     `if ___fl<k>_go` (a `wire`, read before it is driven), which tolg
//     applies to the physical write enable only (a later read of the stage
//     forwards the write under its path condition, so a payload never depends
//     on the stage's own retry); and a mut or register a try wrote is restored
//     (`x = snapshot`) when the try aborts.
//   * every name bound with `fluid` (a call result, or a `fluid mut` of a mod)
//     gets a marker `mut ___flb_<name> = <name>` (`= true` for a fluid mut):
//     tolg checks that every fluid call result and every data argument of a
//     fluid call is a fluid name, and the marker keeps an unread result (and
//     its handshake) alive.
//
// `x.[retry] = c` on an input and `o.[valid] = c` on an output override the
// inferred bit (docs 06d "Holding a transaction"), still under isolation: an
// aborted stage consumes nothing and presents no valid output. Everything else
// of the body lowers unchanged.
//
// 3f-fluid F: `fluid stage[N] t = e` splits the body into stages (see the
// "fluid stages" section below): every top-level statement belongs to the
// latest stage it reads, each stage is a root scope with its own flags, abort
// and commit, and the N fluid flops between two stages are ordinary registers
// (fflop.v) whose din side is written like an output of the earlier stage and
// whose q side is read like an input of the later one.
//
// 3f-fluid G: `stage[N] r = p(args)` calls a `pipe` (see pipe_stage): the
// call starts an operation when its stage commits and its operands are valid
// (the start is written like an output of the stage), N valid registers
// (`___ffpv<m>`) carry the token, and r is read N stages later like an input
// that cannot be held. A token its stage may provably leave unread is
// `fluid-pipe-drop` (check_pipe_drop); any other loss is a run-time
// invalid-read site (the `___fll_<r>` marker tolg lowers).

#include <algorithm>
#include <optional>
#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "prp2lnast.hpp"
#include "str_tools.hpp"

namespace {
// lhd sim --set sim.fluid.jitter (Prp2lnast::Sim_fluid_jitter): one setting per
// process, written before any conversion runs.
Prp2lnast::Sim_fluid_jitter g_sim_fluid_jitter;

// The jitter LFSR seed of one generated fflop mod: the run seed salted with the
// mod's name (FNV-1a, then a splitmix64 finalizer), never 0 (xorshift32 state).
uint32_t fflop_jitter_seed(std::string_view fname, uint64_t seed) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (const char ch : fname) {
    h = (h ^ static_cast<unsigned char>(ch)) * 0x100000001b3ULL;
  }
  uint64_t z = h + seed + 0x9e3779b97f4a7c15ULL;
  z          = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z          = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  z ^= z >> 31;
  const auto s = static_cast<uint32_t>(z ^ (z >> 32));
  return s == 0 ? 1u : s;
}
}  // namespace

void Prp2lnast::set_sim_fluid_jitter(Sim_fluid_jitter j) { g_sim_fluid_jitter = j; }

Prp2lnast::Sim_fluid_jitter Prp2lnast::sim_fluid_jitter() { return g_sim_fluid_jitter; }

namespace {
using prpparse::Ast;
using K = prpparse::Kind;
using F = prpparse::Field;

Ast* kid(const Ast* n, F f) {
  if (n == nullptr) {
    return nullptr;
  }
  for (auto* k : n->kids) {
    if (k->field == f) {
      return k;
    }
  }
  return nullptr;
}

std::vector<Ast*> kids_of(const Ast* n, F f) {
  std::vector<Ast*> out;
  if (n != nullptr) {
    for (auto* k : n->kids) {
      if (k->field == f) {
        out.push_back(k);
      }
    }
  }
  return out;
}

Ast* fdef_of(const Ast* lam) {
  for (auto* k : lam->kids) {
    if (k->kind == K::function_definition_decl) {
      return k;
    }
  }
  return nullptr;
}

bool is_fluid_definition(const Ast* a) {
  if (a == nullptr || a->kind != K::lambda) {
    return false;
  }
  const auto* ft = kid(a, F::f_func_type);
  return ft != nullptr && ft->kind == K::fluid_lambda;
}

// Block-like statement containers whose statements we rewrite in place.
bool is_block(const Ast* a) { return a != nullptr && (a->kind == K::scope_statement || a->kind == K::stmt_list); }

}  // namespace

class Fluid_desugar {
public:
  Fluid_desugar(Prp2lnast& p) : p_(p) {}

  // r2 (fpu pyrope2): the fluid lambdas of this file that take no generic, by
  // name, with their outputs' declared type texts (`:T`) in port order. An
  // untyped fluid stage of a call result to one of them takes that output's
  // type (a tuple payload needs one: its fluid flops copy it whole).
  using Fluid_out_types                   = Prp2lnast::Fluid_out_types;
  const Fluid_out_types* file_fluid_outs_ = nullptr;
  // Only a file-scope lambda is indexed: a call resolves a bare name to it. A
  // lambda nested in a body (or a second definition of the name) makes the
  // name ambiguous for the rest of the file: its entry becomes empty (no type
  // known, the stage keeps the old rules).
  void index_fluid_outs(Ast* root, Fluid_out_types& outs) const {
    std::vector<std::pair<Ast*, bool>> scan{{root, false}};  // (node, inside a lambda body)
    while (!scan.empty()) {
      auto [a, nested] = scan.back();
      scan.pop_back();
      if (a->kind == K::lambda || is_fluid_definition(a)) {
        if (const Ast* nm = kid(a, F::f_name); nm != nullptr && (nested || outs.contains(name_of(nm)))) {
          outs.insert_or_assign(name_of(nm), std::vector<std::pair<std::string, std::string>>{});
          nested = true;
        }
      }
      if (!nested && is_fluid_definition(a) && kid(a, F::f_name) != nullptr && generics_of(a).empty()) {
        std::vector<std::pair<std::string, std::string>> ports;
        for (const auto* k : kids_of(fdef_of(a), F::f_output)) {
          if (k->kind != K::arg_list) {
            continue;
          }
          for (const auto* c : k->kids) {
            if (c->kind != K::typed_identifier || kid(c, F::f_identifier) == nullptr) {
              continue;
            }
            const Ast* tc = kid(c, F::f_type);
            const Ast* ty = (tc != nullptr && tc->kind == K::type_cast) ? kid(tc, F::f_type) : tc;
            ports.emplace_back(name_of(kid(c, F::f_identifier)), ty == nullptr ? std::string{} : std::format(":{}", raw(ty)));
          }
        }
        outs.insert_or_assign(name_of(kid(a, F::f_name)), std::move(ports));
      }
      const bool inner = nested || a->kind == K::lambda || is_fluid_definition(a);
      for (auto* k : a->kids) {
        scan.emplace_back(k, inner);
      }
    }
  }

  // Owner ruling 2026-12-02: `fluid p = f(…)` assigns f's value, as `const`
  // does, and makes sure `p` is the output of a fluid flop: a fluid f already
  // ends in one, a comb f gets one stage, exactly `fluid stage[1] p = f(…)`.
  // The file's top-level comb lambdas, by name. A callee bound to an import is a
  // comb when the imported unit defines it as one (Prp2lnast::is_imported_comb);
  // tolg rejects any other non-fluid callee (fluid-bind-not-fluid).
  void index_comb_names(Ast* root, absl::flat_hash_set<std::string>& out) const {
    std::vector<std::pair<Ast*, bool>> scan{{root, false}};  // (node, inside a lambda)
    while (!scan.empty()) {
      auto [a, nested] = scan.back();
      scan.pop_back();
      if (a->kind == K::lambda) {
        const Ast* ft = kid(a, F::f_func_type);
        const Ast* nm = kid(a, F::f_name);
        if (!nested && ft != nullptr && nm != nullptr && raw(ft).starts_with("comb")) {
          out.insert(name_of(nm));
        }
        nested = true;
      }
      for (auto* k : a->kids) {
        scan.emplace_back(k, nested);
      }
    }
  }

  // `lib.inc`: identifiers joined by dots, nothing else (no call, index or slice).
  [[nodiscard]] static bool dotted_name(std::string_view s) {
    if (s.find('.') == std::string_view::npos || s.front() == '.' || s.back() == '.') {
      return false;
    }
    return std::ranges::all_of(s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.'; });
  }

  // Rewrite each `fluid p = f(…)` whose callee is one of `combs` into
  // `fluid stage[1] p = f(…)`, in place, before any fluid body or mod is lowered.
  void comb_binds_to_stage(Ast* n, const absl::flat_hash_set<std::string>& combs) {
    if (n == nullptr) {
      return;
    }
    for (auto& k : n->kids) {
      if (is_fluid_decl_stmt(k)) {
        const Ast* st = kid(kid(k, F::f_decl), F::f_storage);
        const Ast* lv = kid(k, F::f_lvalue);
        const Ast* rv = kid(k, F::f_rvalue);
        const Ast* fn = rv != nullptr && rv->kind == K::function_call_expression ? kid(rv, F::f_function) : nullptr;
        const bool local_comb = fn != nullptr && fn->kind == K::identifier && combs.contains(name_of(fn));
        const bool imported_comb
            = fn != nullptr && !local_comb
              && ((fn->kind == K::identifier && p_.is_imported_comb(name_of(fn)))
                  || (fn->kind != K::identifier && dotted_name(raw(fn)) && p_.is_imported_comb(raw(fn))));
        if (st == nullptr && lv != nullptr && (local_comb || imported_comb)) {
          if (imported_comb) {
            // The conversion depends on the exporter: join it to the streamed
            // lambda's cache fingerprint, so the importer's cached tree changes
            // when the imported f becomes (or stops being) a comb.
            p_.construct_expansions_ += std::format("fluid-comb-stage:{}", raw(fn));
            p_.construct_expansions_.push_back('\0');
          }
          if (Ast* s = p_.parse_synth(std::format("fluid stage[1] {} = {}", raw(lv), raw(rv)), k, /*as_statement=*/true);
              s != nullptr) {
            s->field  = k->field;
            s->parent = n;
            k         = s;
            continue;
          }
        }
      }
      comb_binds_to_stage(k, combs);
    }
  }

  // ── non-fluid bodies: `fluid mut x = nil` and `fluid p = f(args)` in a mod ──
  void strip_nonfluid(Ast* n) {
    if (n == nullptr) {
      return;
    }
    if (is_fluid_definition(n)) {
      return;  // its own desugar
    }
    if (n->kind == K::lambda) {
      // The names a body declares `fluid` (decision Q10: only those may be
      // passed to a fluid call).
      auto saved       = std::move(mod_fluid_names_);
      auto saved_types = std::move(fluid_types_);
      auto saved_muts  = std::move(fluid_muts_);
      mod_fluid_names_.clear();
      fluid_types_.clear();
      fluid_muts_.clear();
      const auto  saved_ctx = stage_ctx_;
      const auto* saved_top = stage_top_;
      const bool  saved_ff  = fflop_cells_;
      const Ast*  ft        = kid(n, F::f_func_type);
      stage_ctx_            = (ft != nullptr && ft->kind == K::mod_lambda) ? Stage_ctx::mod : Stage_ctx::none;
      // A mod's fluid stages hold fflop.v mod instances (`fflop=false` opts out).
      fflop_cells_          = stage_ctx_ != Stage_ctx::mod || take_lambda_bool(n, "fflop").value_or(true);
      stage_top_            = kid(n, F::f_code);
      generic_stack_.push_back(generics_of(n));
      lambda_names_.push_back(kid(n, F::f_name) == nullptr ? std::string{} : name_of(kid(n, F::f_name)));
      auto saved_local_types  = local_types_;  // a nested body sees the enclosing one's
      auto saved_local_consts = local_consts_;
      collect_local_types(kid(n, F::f_code));
      collect_fluid_names(kid(n, F::f_code));
      for (auto* k : n->kids) {
        strip_nonfluid(k);
      }
      generic_stack_.pop_back();
      lambda_names_.pop_back();
      local_types_     = std::move(saved_local_types);
      local_consts_    = std::move(saved_local_consts);
      stage_ctx_       = saved_ctx;
      stage_top_       = saved_top;
      fflop_cells_     = saved_ff;
      mod_fluid_names_ = std::move(saved);
      fluid_types_     = std::move(saved_types);
      fluid_muts_      = std::move(saved_muts);
      return;
    }
    std::vector<Ast*> out;
    bool              grew = false;
    for (auto* k : n->kids) {
      if (stage_ctx_ != Stage_ctx::none && is_fluid_stage_stmt(k)) {
        // Subtask FM: a `fluid stage` in a mod or a raw fluid block is a call
        // to a generated fluid lambda holding the stage (lower_mod_fluid_stage).
        lower_mod_fluid_stage(n, k, out);
        grew = true;
        continue;
      }
      if (is_fluid_decl_stmt(k)) {
        // Before the prefix is dropped: the names it binds and how.
        std::vector<std::string> markers = fluid_markers(k);
        lower_mod_fluid_decl(k);
        strip_nonfluid(k);
        out.push_back(k);
        if (is_block(n)) {
          for (const auto& m : markers) {
            out.push_back(synth(m, k));
            grew = true;
          }
        }
        continue;
      }
      strip_nonfluid(k);
      out.push_back(k);
    }
    if (grew) {
      n->kids = std::move(out);
    }
  }

  [[nodiscard]] static bool is_fluid_decl_stmt(const Ast* n) {
    return n != nullptr && (n->kind == K::assignment || n->kind == K::declaration_statement) && kid(n, F::f_decl) != nullptr
           && kid(kid(n, F::f_decl), F::f_fluid) != nullptr;
  }

  // `<prefix><name>`, keeping the backticks of a quoted name outside.
  [[nodiscard]] static std::string prefixed_name(std::string_view prefix, std::string_view nm) {
    if (nm.size() >= 2 && nm.front() == '`' && nm.back() == '`') {
      return std::format("`{}{}`", prefix, nm.substr(1, nm.size() - 2));
    }
    return std::format("{}{}", prefix, nm);
  }

  // The marker name of a fluid name: tolg looks it up as `___flb_<name>`.
  [[nodiscard]] static std::string marker_name(std::string_view nm) { return prefixed_name("___flb_", nm); }

  // The marker statements of a `fluid` declaration (see the file comment): a
  // call result reads its value (which also keeps it alive), a `fluid mut`
  // only marks the name.
  [[nodiscard]] std::vector<std::string> fluid_markers(const Ast* s) const {
    std::vector<std::string> out;
    Ast*                     decl = kid(s, F::f_decl);
    Ast*                     st   = kid(decl, F::f_storage);
    if (st != nullptr && (st->kind == K::stage_decl || st->kind == K::reg_decl || st->kind == K::wire_decl)) {
      return out;  // `fluid stage`: fluid_stage; `fluid reg`/`fluid wire`: Prp2lnast::reject_fluid_decl
    }
    Ast*                    rv      = kid(s, F::f_rvalue);
    const bool              is_call = rv != nullptr && rv->kind == K::function_call_expression;
    std::vector<const Ast*> roots;
    lvalue_roots(kid(s, F::f_lvalue), roots);
    for (const auto* r : roots) {
      const auto nm = name_of(r);
      out.push_back(std::format("mut {} = {}", marker_name(nm), is_call ? raw(r) : std::string{"true"}));
    }
    return out;
  }

  absl::flat_hash_set<std::string> mod_fluid_names_;
  absl::flat_hash_set<std::string> fluid_muts_;  // the `fluid mut` names among them
  void                             collect_fluid_names(const Ast* n) {
    if (n == nullptr || n->kind == K::lambda) {
      return;
    }
    if ((n->kind == K::assignment || n->kind == K::declaration_statement) && kid(n, F::f_decl) != nullptr
        && kid(kid(n, F::f_decl), F::f_fluid) != nullptr) {
      std::vector<const Ast*> roots;
      lvalue_roots(kid(n, F::f_lvalue), roots);
      for (const auto* r : roots) {
        mod_fluid_names_.insert(name_of(r));
      }
      // The declared payload type of a `fluid mut x:T = nil` (subtask FM: a
      // fluid stage storing x is typed by it).
      if (const auto ty = lvalue_type_text(kid(n, F::f_lvalue)); roots.size() == 1 && !ty.empty()) {
        fluid_types_.emplace(name_of(roots.front()), ty);
      }
      if (const Ast* st = kid(kid(n, F::f_decl), F::f_storage); st != nullptr && st->kind == K::mut_decl) {
        for (const auto* r : roots) {
          fluid_muts_.insert(name_of(r));
        }
      }
    }
    for (auto* k : n->kids) {
      collect_fluid_names(k);
    }
  }

  // Consume a boolean lambda attribute `name=true|false` (removed from the
  // definition, so nothing after the desugar sees it).
  std::optional<bool> take_lambda_bool(Ast* lam, std::string_view name) {
    Ast* fdef = const_cast<Ast*>(fdef_of(lam));
    if (fdef == nullptr) {
      return std::nullopt;  // no attributes: the caller's default
    }
    for (auto* pc : fdef->kids) {
      if (pc->field != F::f_pipe_config || (pc->kind != K::attribute_sq && pc->kind != K::tuple_sq)) {
        continue;
      }
      for (auto it = pc->kids.begin(); it != pc->kids.end(); ++it) {
        if ((*it)->kind != K::attribute_assignment) {
          continue;
        }
        const Ast* lv = kid(*it, F::f_lvalue);
        const Ast* rv = kid(*it, F::f_rvalue);
        if (lv != nullptr && rv != nullptr && raw(lv) == name && (raw(rv) == "true" || raw(rv) == "false")) {
          const bool v = raw(rv) == "true";
          pc->kids.erase(it);
          return v;
        }
      }
    }
    return std::nullopt;
  }

  void run(Ast* lam) {
    lam_  = lam;
    code_ = kid(lam, F::f_code);
    if (code_ == nullptr) {
      return;  // a body-less fluid lambda is a lambda type (reject_unlowered_type_words)
    }
    fflop_cells_ = take_lambda_bool(lam, "fflop").value_or(true);
    collect_ports();
    // fflop_mod: the generics and local types/consts a stage type may name.
    generic_stack_.push_back(generics_of(lam));
    collect_local_types(code_);
    port_outs_ = outs_.size();
    scopes_.push_back(Scope{.parent = -1});
    stage_root_.push_back(0);
    root_stage_[0] = 0;
    assign_stages();
    index_try_writes(code_, nullptr);
    walk_block(code_, 0, 0);
    emit_header_footer();
    generic_stack_.pop_back();
  }

  // ── raw fluid blocks (subtask L, decision Q11) ────────────────────────────
  // `fluid f::[fluidcheck=false](…)`: the ports stay fluid (tolg mints their
  // valid/retry as for any fluid lambda), the body follows the `mod` rules.
  // Nothing is inferred: no read/write flags, no abort, no commit. The body's
  // own `i.[retry] = c` / `o.[valid] = c` writes land in a `mut` (so a write
  // under an `if` keeps its path condition, mod style), and the footer drives
  // the handshake from it once; an input whose retry is never written is held
  // (tolg's default retry = 1), an output whose valid is never written is never
  // valid. Reading the half the body drives (`i.[retry]`, `o.[valid]`, and
  // `.[fire]` of either) reads that `mut` in program order; a half it never
  // writes reads the live handshake (raw_handshake_read). The ports stay fluid
  // (`fluid-input-write`, `fluid-handshake-field`). A `try` has no stage to
  // abort (`fluid-raw-try`).
  [[nodiscard]] bool is_raw(const Ast* lam) const {
    const Ast* fdef = fdef_of(lam);
    if (fdef == nullptr) {
      return false;
    }
    for (const auto* pc : fdef->kids) {
      if (pc->field != F::f_pipe_config || (pc->kind != K::attribute_sq && pc->kind != K::tuple_sq)) {
        continue;
      }
      for (const auto* item : pc->kids) {
        if (item->kind != K::attribute_assignment) {
          continue;
        }
        const Ast* lv = kid(item, F::f_lvalue);
        const Ast* rv = kid(item, F::f_rvalue);
        if (lv != nullptr && rv != nullptr && raw(lv) == "fluidcheck" && raw(rv) == "false") {
          return true;
        }
      }
    }
    return false;
  }

  void run_raw(Ast* lam) {
    raw_mode_    = true;
    lam_         = lam;
    fflop_cells_ = take_lambda_bool(lam, "fflop").value_or(true);
    code_     = kid(lam, F::f_code);
    if (code_ == nullptr) {
      return;
    }
    collect_ports();
    // The halves the body drives, first: a read sees the body's `mut` only for
    // a half it writes somewhere (in program order, so a read before the first
    // write sees the default). A half it never writes reads the live handshake.
    raw_scan_writes(code_);
    raw_walk(code_);
    // A `fluid` declaration in the body follows the mod rules too; the fluid
    // inputs are fluid names a fluid call may take (decision Q10).
    mod_fluid_names_.clear();
    fluid_muts_.clear();
    collect_fluid_names(code_);
    for (const auto& c : cons_) {
      mod_fluid_names_.insert(c.name);
    }
    // Subtask FM: a `fluid stage` in the raw body stores a fluid input or
    // another fluid name, mod style (lower_mod_fluid_stage); a fluid input is
    // typed by its port.
    for (const auto& c : cons_) {
      if (!c.type.empty()) {
        fluid_types_.emplace(c.name, c.type);
      }
    }
    stage_ctx_ = Stage_ctx::raw;
    stage_top_ = code_;
    collect_local_types(code_);
    generic_stack_.push_back(generics_of(lam));
    lambda_names_.push_back(kid(lam, F::f_name) == nullptr ? std::string{} : name_of(kid(lam, F::f_name)));
    strip_nonfluid(code_);
    generic_stack_.pop_back();
    lambda_names_.pop_back();
    stage_ctx_ = Stage_ctx::none;
    std::vector<Ast*> head;
    for (size_t i = 0; i < cons_.size(); ++i) {
      if (cons_[i].ov) {
        head.push_back(synth(std::format("mut ___flrr{} = true", i), code_));
        tail_.push_back(synth(std::format("{}.[retry] = ___flrr{}", cons_[i].text, i), code_));
      }
    }
    for (size_t j = 0; j < outs_.size(); ++j) {
      if (outs_[j].ov) {
        head.push_back(synth(std::format("mut ___flrv{} = false", j), code_));
        tail_.push_back(synth(std::format("{}.[valid] = ___flrv{}", outs_[j].text, j), code_));
      }
    }
    std::vector<Ast*> all;
    all.reserve(head.size() + code_->kids.size() + tail_.size());
    all.insert(all.end(), head.begin(), head.end());
    all.insert(all.end(), code_->kids.begin(), code_->kids.end());
    all.insert(all.end(), tail_.begin(), tail_.end());
    code_->kids = std::move(all);
  }

  void raw_scan_writes(const Ast* n) {
    for (const auto* s : n->kids) {
      if (s->kind == K::lambda) {
        continue;
      }
      if (s->kind == K::assignment) {
        if (const Ast* lv = kid(s, F::f_lvalue); lv != nullptr && lv->kind == K::attribute_read) {
          if (const Ast* nm = single_attr(lv); nm != nullptr) {
            const auto x    = name_of(kid(lv, F::f_argument));
            const auto attr = raw(nm);
            if (auto it = cons_idx_.find(x); it != cons_idx_.end() && attr == "retry") {
              cons_[it->second].ov = true;
            } else if (auto ot = out_idx_.find(x); ot != out_idx_.end() && attr == "valid") {
              outs_[ot->second].ov = true;
            }
          }
        }
      }
      raw_scan_writes(s);
    }
  }

  void raw_walk(Ast* n) {
    for (auto*& s : n->kids) {
      if (s->kind == K::lambda) {
        continue;  // its own rules
      }
      if (s->kind == K::try_statement) {
        p_.report_error(node(s),
                        "fluid-raw-try",
                        "type",
                        "`try` is not valid in a raw fluid block (`fluidcheck=false`): its body has no inferred stage to abort",
                        "drive the handshake explicitly (`i.[retry] = …`, `o.[valid] = …`), or drop `fluidcheck=false` to let the "
                        "compiler infer it");
      }
      if (s->kind == K::assignment) {
        Ast* lv = kid(s, F::f_lvalue);
        if (lv != nullptr && lv->kind == K::attribute_read) {
          field_handshake_check(lv);
          raw_handshake_write(s, lv);
        } else if (lv != nullptr && kid(s, F::f_decl) == nullptr) {
          // The ports stay fluid: an input is the producer's, as in an
          // inferred body.
          std::vector<const Ast*> roots;
          lvalue_roots(lv, roots);
          for (const auto* r : roots) {
            if (const auto nm = name_of(r); cons_idx_.contains(nm)) {
              input_write_error(r, nm);
            }
          }
        }
      }
      if (s->kind == K::attribute_read) {
        if (Ast* r = raw_handshake_read(s); r != nullptr) {
          s = r;
        }
      }
      raw_walk(s);
    }
  }

  // The single attribute name of `x.[attr]` on a plain identifier, or null.
  [[nodiscard]] static Ast* single_attr(const Ast* lv) {
    Ast* arg = kid(lv, F::f_argument);
    if (arg == nullptr || arg->kind != K::identifier) {
      return nullptr;
    }
    Ast* one = nullptr;
    for (auto* al : lv->kids) {
      if (al->kind == K::attribute_list) {
        for (auto* nm : kids_of(al, F::f_name)) {
          if (one != nullptr) {
            return nullptr;
          }
          one = nm;
        }
      }
    }
    return one;
  }

  // A read of the half of a port the raw body drives, in program order like
  // any mod value: `i.[retry]` reads what the body wrote so far (true, held,
  // before any write), `o.[valid]` likewise (false), and `.[fire]` is
  // `valid and !retry` of the port. A half the body never writes is not
  // replaced for an input (tolg reads the live retry: the callee's when the
  // input is handed to a fluid call, mod rule, else held) and is `false` for
  // an output (never valid). Returns the replacement expression.
  Ast* raw_handshake_read(Ast* e) {
    Ast* nm = single_attr(e);
    if (nm == nullptr) {
      return nullptr;
    }
    const auto  x    = name_of(kid(e, F::f_argument));
    const auto  attr = raw(nm);
    std::string text;
    if (auto it = cons_idx_.find(x); it != cons_idx_.end()) {
      if (!cons_[it->second].ov) {
        return nullptr;
      }
      if (attr == "retry") {
        text = std::format("___flrr{}", it->second);
      } else if (attr == "fire") {
        text = std::format("({}.[valid] and !___flrr{})", cons_[it->second].text, it->second);
      } else {
        return nullptr;
      }
    } else if (auto ot = out_idx_.find(x); ot != out_idx_.end()) {
      const bool ov = outs_[ot->second].ov;
      if (attr == "valid") {
        text = ov ? std::format("___flrv{}", ot->second) : std::string{"false"};
      } else if (attr == "fire") {
        text = ov ? std::format("(___flrv{} and !{}.[retry])", ot->second, outs_[ot->second].text) : std::string{"false"};
      } else {
        return nullptr;
      }
    } else {
      return nullptr;
    }
    auto* tmpl = synth(std::format("const ___flt = {}", text), e);
    Ast*  rv   = kid(tmpl, F::f_rvalue);
    if (rv == nullptr) {
      return nullptr;
    }
    rv->field = e->field;
    return rv;
  }

  void raw_handshake_write(Ast* s, Ast* lv) {
    Ast* nm = single_attr(lv);
    if (nm == nullptr) {
      return;
    }
    const std::vector<Ast*> names{nm};
    const auto              x    = name_of(kid(lv, F::f_argument));
    const auto              attr = raw(nm);
    std::string             flag;
    if (auto it = cons_idx_.find(x); it != cons_idx_.end()) {
      if (attr != "retry") {
        handshake_write_error(names.front(), x, attr, /*is_cons=*/true);
      }
      flag = std::format("___flrr{}", it->second);  // ov: raw_scan_writes
    } else if (auto ot = out_idx_.find(x); ot != out_idx_.end()) {
      if (attr != "valid") {
        handshake_write_error(names.front(), x, attr, /*is_cons=*/false);
      }
      flag = std::format("___flrv{}", ot->second);
    } else {
      return;  // a mut's valid (subtask A) or a fluid call result's retry (mod rules)
    }
    auto* tmpl = synth(std::format("{} = true", flag), lv);
    if (Ast* nlv = kid(tmpl, F::f_lvalue); nlv != nullptr) {
      for (auto*& c : s->kids) {
        if (c == lv) {
          nlv->field = F::f_lvalue;
          c          = nlv;
        }
      }
    }
  }

private:
  Prp2lnast& p_;
  bool       raw_mode_ = false;  // `fluidcheck=false`: run_raw
  // `fluid f::[fflop=true](…)`: each typed fluid stage of the body is one
  // instance of a generated fflop.v mod (`___fflop_*`), which
  // livehd::fflop::collapse_instances turns into one Fflop cell.
  bool        fflop_cells_ = true;
  std::string fflop_targs_;  // the last fflop_mod's generic bindings (`<T=T>`), or empty
  Ast*       lam_  = nullptr;
  Ast*       code_ = nullptr;

  struct Cons {  // a fluid value the stage consumes: an input port, a fluid call result or a fluid stage
    std::string name;
    std::string text;
    bool        result = false;
    bool        fwd    = false;  // passed whole to a fluid call (its handshake goes there)
    bool        read   = false;
    bool        ov     = false;  // `x.[retry] = c` override used
    int         ov_root = 0;     // the root scope of the stage whose body holds that override
    int         stage  = -1;     // the stage that consumes it (subtask F: one stage per token)
    int         ff     = -1;     // a fluid stage (`fluid stage[N] t = …`): its ffs_ index
    std::string vtext;           // its valid when not `text.[valid]` (a fluid stage: the fluid flop's q valid)
    std::string type;            // `:T` of a data input port, or empty
    std::string rlhs;            // its retry lands in `const rlhs` instead of `text.[retry]`
    bool        pipe = false;    // a pipe token (`stage[N] r = p(…)`, subtask G): it can never be held
    const Ast*  site = nullptr;  // the first statement that reads it (diagnostics)
    // r8 (fpu pyrope2): where its tokens come from: the fluid call (index in
    // this body) and the local name of that call's result. It is not followed
    // through relays (a fluid stage, a fluid unit): a relay may hold a token,
    // so a token behind it can meet a later token of the other output.
    // -1: an input port (no known origin).
    int         origin_call = -1;
    std::string origin_name;
  };
  struct Out {  // a fluid output port
    std::string              name;
    std::string              text;
    bool                     ov = false;  // `o.[valid] = c` override used
    int                      ov_root = 0;    // the root scope of the stage whose body holds that override
    int                      stage = -1;     // the stage that writes it (subtask F)
    std::string              rtext;          // its retry when not `text.[retry]` (a fluid stage's din side)
    std::string              vlhs;           // its valid lands in `const vlhs` instead of `text.[valid]`
    std::string              vand;           // ANDed into its valid (a pipe token: its operands are valid)
    std::vector<std::string> fields;      // the fields written by a field path (`o.f = …`), in first-write order
    absl::flat_hash_map<std::string, int> field_ix;  // fields: name -> index
  };
  // A flag is keyed by its scope (the map index), its port, and its else
  // context: the innermost `try` whose `else` arm sets it (-1 = none).
  struct Scope {
    int                                 parent = -1;
    std::set<std::pair<int, int>>       rd;  // (input i, else context)
    std::set<std::tuple<int, int, int>> wr;  // (output j, field f or -1 = whole, else context)
    bool                                go = false;
  };
  std::vector<Cons>                             cons_;
  absl::flat_hash_map<std::string, int>         cons_idx_;
  std::vector<Out>                              outs_;
  absl::flat_hash_map<std::string, int>         out_idx_;
  std::vector<Scope>                            scopes_;
  absl::flat_hash_set<std::string>              mem_regs_;  // `reg m:[N]T`: memories
  absl::flat_hash_set<std::string>              arrays_;    // `mut a:[N]T`
  absl::flat_hash_map<std::string, size_t>      outs_written_;    // output -> write sequence of its first write
  size_t                                        write_seq_ = 0;   // next write sequence (outputs and registers)
  std::vector<size_t>                           try_entry_outs_;  // write_seq_ at the entry of each open try
  std::vector<absl::flat_hash_set<std::string>> try_decls_;       // names declared inside each open try
  std::vector<std::set<std::string>>            try_ov_;          // override flags written inside each open try
  int                                           snap_        = 0;
  bool                                          need_commit_ = false;
  absl::flat_hash_set<std::string>              regs_;            // scalar registers declared in the body
  absl::flat_hash_map<std::string, size_t>      regs_written_;    // register -> write sequence of its first write
  std::vector<size_t>                           try_entry_regs_;  // write_seq_ at the entry of each open try
  absl::flat_hash_map<const Ast*, absl::flat_hash_set<std::string>> try_writes_;  // names a try body writes (index_try_writes)
  int                                           elif_guard_n_ = 0;  // `___flg<n>`: running elif guards
  absl::flat_hash_map<std::tuple<int, int, std::string>, std::string> commit_memo_;       // commit_x results
  std::vector<std::vector<std::tuple<int, int, int>>> wr_by_out_;  // output j -> (scope, field, else) in scope order
  std::vector<std::vector<std::pair<int, int>>>        rd_by_in_;  // input i -> (scope, else) in scope order
  absl::flat_hash_set<std::string>              wires_;           // `wire`s declared in the body (no state, never restored)
  std::vector<absl::flat_hash_set<std::string>> try_mem_writes_;  // memories/arrays written inside each open try
  absl::flat_hash_set<std::string>              closed_try_mem_;  // ... inside a try that has closed (no later read)
  std::vector<int>                              else_stack_;      // the tries whose else arm is being walked
  std::vector<int>                              else_cond_;       // per open else arm: if/match/loop bodies entered inside it
  absl::flat_hash_set<std::string>              cond_flags_;      // flags set under control flow inside an else arm
  absl::flat_hash_map<int, int>                 else_parent_;     // try scope -> the else context its statement sits in
  absl::flat_hash_set<std::string>              ax_emitted_;      // `___fl<k>_ax<j>` already in tail_
  // The arms around the statement being walked: (if/match statement, arm
  // index), or (loop statement, -1) inside a loop body (its iterations are not
  // exclusive). flag_paths_ keeps, per flag, the arm stack of every site that
  // sets it (flags_exclusive).
  using Arm_path                                                        = std::vector<std::pair<const Ast*, int>>;
  int                                                     fluid_call_n_ = 0;  // r8: fluid calls of this body, in order
  size_t                                                  port_outs_    = 0;  // r8: outs_[0, port_outs_) are output ports
  absl::flat_hash_map<std::string, const Ast*>            read_site_;         // r8: a read flag -> its first statement
  Arm_path                                                arm_stack_;
  std::vector<std::string>                                valid_guards_;  // r8: the conditions of the if arms around the walk
  absl::flat_hash_set<std::string>                        unguarded_rd_;  // r8: read flags set somewhere not under their own `.[valid]`
  absl::flat_hash_map<std::string, std::vector<Arm_path>> flag_paths_;
  std::vector<Ast*>                             tail_;            // the footer statements (emit_header_footer)

  [[nodiscard]] int cur_else() const { return else_stack_.empty() ? -1 : else_stack_.back(); }

  // The root scope (the stage's own) of scope k.
  [[nodiscard]] int scope_root(int k) const {
    while (scopes_[k].parent >= 0) {
      k = scopes_[k].parent;
    }
    return k;
  }

  [[nodiscard]] static bool written_before(const absl::flat_hash_map<std::string, size_t>& m, const std::string& nm, size_t entry) {
    const auto it = m.find(nm);
    return it != m.end() && it->second < entry;
  }

  // Per-port views of the scopes' flag sets, built once at the footer.
  void build_port_index() {
    if (port_index_built_ && wr_by_out_.size() == outs_.size() && rd_by_in_.size() == cons_.size()) {
      return;
    }
    port_index_built_ = true;
    wr_by_out_.assign(outs_.size(), {});
    rd_by_in_.assign(cons_.size(), {});
    for (size_t k = 0; k < scopes_.size(); ++k) {
      for (const auto& [i, e] : scopes_[k].rd) {
        rd_by_in_[i].emplace_back(static_cast<int>(k), e);
      }
      for (const auto& [j, f, e] : scopes_[k].wr) {
        wr_by_out_[j].emplace_back(static_cast<int>(k), f, e);
      }
    }
  }
  bool port_index_built_ = false;

  // The valid of consumed value i and the retry of produced value j as the
  // equations read them: the port handshake, or (a fluid stage) the fluid
  // flop's own registers.
  [[nodiscard]] std::string cons_valid(int i) const {
    return cons_[i].vtext.empty() ? std::format("{}.[valid]", cons_[i].text) : cons_[i].vtext;
  }
  [[nodiscard]] std::string out_retry(int j) const {
    return outs_[j].rtext.empty() ? std::format("{}.[retry]", outs_[j].text) : outs_[j].rtext;
  }

  [[nodiscard]] TSNode      node(const Ast* a) const { return TSNode{const_cast<Ast*>(a), p_.prp_buf.get()}; }
  [[nodiscard]] std::string raw(const Ast* a) const { return std::string(Prp2lnast::trim(p_.get_raw_text(node(a)))); }
  [[nodiscard]] std::string name_of(const Ast* id) const {
    auto nm = Prp2lnast::trim(p_.get_raw_text(node(id)));
    if (nm.size() >= 3 && nm.front() == '`' && nm.find('\\') != std::string_view::npos) {
      nm = p_.get_text(node(id));
    }
    return std::string(str_tools::canonical_escaped_ident(nm));
  }

  Ast* synth(const std::string& text, const Ast* use) {
    auto* s = p_.parse_synth(text, use, /*as_statement=*/true);
    if (s == nullptr) {
      p_.report_error(node(use),
                      "fluid-internal",
                      "internal",
                      std::format("cannot build the fluid handshake statement `{}`", text),
                      "");
    }
    s->field = F::none;
    return s;
  }

  // ── ports ────────────────────────────────────────────────────────────────
  void collect_ports() {
    auto* fdef = fdef_of(lam_);
    if (fdef == nullptr) {
      return;
    }
    absl::flat_hash_set<std::string>          names;
    std::vector<std::pair<std::string, Ast*>> all;
    const auto                                scan = [&](Ast* list, bool is_in) {
      if (list == nullptr || list->kind != K::arg_list) {
        return;
      }
      for (size_t i = 0; i < list->kids.size(); ++i) {
        Ast* c = list->kids[i];
        if (!c->named && c->field == F::f_mod) {
          p_.report_error(node(c),
                          "fluid-port-modifier",
                          "type",
                          std::format("a `{}` port modifier is not valid on a `fluid` lambda", raw(c)),
                          "every data port of a fluid lambda is a token with a valid/retry handshake: declare it plainly");
        }
        if (c->kind != K::typed_identifier) {
          continue;
        }
        Ast* id = kid(c, F::f_identifier);
        if (id == nullptr) {
          continue;
        }
        const std::string nm = name_of(id);
        names.insert(nm);
        port_names_.insert(nm);
        all.emplace_back(nm, c);
        // Clock, Reset and Clear ports are side signals, never tokens.
        bool data = true;
        if (Ast* tc = kid(c, F::f_type); tc != nullptr) {
          Ast* ty = tc->kind == K::type_cast ? kid(tc, F::f_type) : tc;
          if (ty != nullptr && (ty->kind == K::clock_type || ty->kind == K::reset_type || ty->kind == K::clear_type)) {
            data = false;
          }
        }
        if (!data) {
          if (Ast* tc = kid(c, F::f_type); tc != nullptr) {
            Ast* ty = tc->kind == K::type_cast ? kid(tc, F::f_type) : tc;
            if (ty != nullptr && ty->kind == K::clock_type) {
              clock_ports_.insert(nm);
            }
          }
          continue;
        }
        if (is_in) {
          cons_idx_.emplace(nm, static_cast<int>(cons_.size()));
          Ast* tc = kid(c, F::f_type);
          Ast* ty = (tc != nullptr && tc->kind == K::type_cast) ? kid(tc, F::f_type) : tc;
          cons_.push_back(Cons{.name = nm, .text = raw(id), .type = ty == nullptr ? std::string{} : std::format(":{}", raw(ty))});
        } else {
          out_idx_.emplace(nm, static_cast<int>(outs_.size()));
          outs_.push_back(Out{.name = nm, .text = raw(id)});
        }
      }
    };
    for (auto* k : fdef->kids) {
      if (k->field == F::f_input) {
        scan(k, true);
      } else if (k->field == F::f_output) {
        scan(k, false);
      }
    }
    // Each data port `p` mints `p_valid` and `p_retry`: no declared port may
    // take those names.
    absl::flat_hash_set<std::string> data;
    for (const auto& c : cons_) {
      data.insert(c.name);
    }
    for (const auto& o : outs_) {
      data.insert(o.name);
    }
    for (const auto& [nm, at] : all) {
      // `nm == d + "_valid"` or `d + "_retry"`: strip the suffix, look `d` up.
      for (const std::string_view suffix : {std::string_view{"_valid"}, std::string_view{"_retry"}}) {
        if (nm.size() <= suffix.size() || nm.compare(nm.size() - suffix.size(), suffix.size(), suffix) != 0) {
          continue;
        }
        const std::string d = nm.substr(0, nm.size() - suffix.size());
        if (data.contains(d)) {
          p_.report_error(
              node(at),
              "fluid-port-collision",
              "io",
              std::format("port `{}` clashes with the handshake of the fluid port `{}` (each data port `{}` of a `fluid` "
                          "lambda has the generated ports `{}_valid` and `{}_retry`)",
                          nm,
                          d,
                          d,
                          d,
                          d),
              std::format("rename `{}`; the handshake of `{}` is `{}.[valid]` and `{}.[retry]` in the body", nm, d, d, d));
        }
      }
    }
  }

  // ── lvalues ──────────────────────────────────────────────────────────────
  // r2 (fpu pyrope2): the (local, callee output) pairs a fluid call binding
  // names: `(a=o1, b)` gives (a, o1) and (b, b); a single bare name gives
  // (name, "") (the instance, or the output of a one-output callee).
  void binding_pairs(const Ast* lv, std::vector<std::pair<std::string, std::string>>& out) const {
    if (lv == nullptr) {
      return;
    }
    if (lv->kind == K::identifier || lv->kind == K::typed_identifier) {
      std::vector<const Ast*> r;
      lvalue_roots(lv, r);
      if (r.size() == 1) {
        out.emplace_back(name_of(r.front()), std::string{});
      }
      return;
    }
    const auto item = [&](const Ast* k) {
      if (k->kind == K::named_lvalue) {
        std::vector<const Ast*> parts;
        for (auto* c : k->kids) {
          if (c->named && c->field != F::f_type) {
            parts.push_back(c);
          }
        }
        if (parts.size() == 2) {
          std::vector<const Ast*> a;
          std::vector<const Ast*> b;
          lvalue_roots(parts[0], a);
          lvalue_roots(parts[1], b);
          if (a.size() == 1 && b.size() == 1) {
            out.emplace_back(name_of(a.front()), name_of(b.front()));
          }
        }
        return;
      }
      std::vector<const Ast*> r;
      lvalue_roots(k, r);
      if (r.size() == 1) {
        out.emplace_back(name_of(r.front()), name_of(r.front()));
      }
    };
    if (lv->kind == K::lvalue_list || lv->kind == K::tuple || lv->kind == K::paren_group) {
      for (auto* k : lv->kids) {
        if (!k->named || k->field == F::f_type) {
          continue;
        }
        if (k->kind == K::lvalue_item && k->kids.size() == 1) {
          item(k->kids.front());
        } else if (k->kind == K::lvalue_item) {
          for (auto* c : k->kids) {
            if (c->named && c->field != F::f_type) {
              item(c);
            }
          }
        } else {
          item(k);
        }
      }
      return;
    }
    if (lv->kind == K::named_lvalue) {
      item(lv);
    }
  }

  void lvalue_roots(const Ast* lv, std::vector<const Ast*>& out) const {
    if (lv == nullptr) {
      return;
    }
    switch (lv->kind) {
      case K::identifier      : out.push_back(lv); return;
      case K::typed_identifier:
      case K::timed_identifier:
        if (auto* id = kid(lv, F::f_identifier); id != nullptr) {
          out.push_back(id);
        } else if (!lv->kids.empty()) {
          lvalue_roots(lv->kids.front(), out);
        }
        return;
      case K::dot_expression:
        if (!lv->kids.empty()) {
          lvalue_roots(lv->kids.front(), out);
        }
        return;
      case K::member_selection:
      case K::bit_selection   :
      case K::attribute_read  : lvalue_roots(kid(lv, F::f_argument), out); return;
      case K::named_lvalue:
        // `(local=field)`: the name bound is the first one, the second names
        // the field it takes.
        for (auto* k : lv->kids) {
          if (k->named && k->field != F::f_type) {
            lvalue_roots(k, out);
            return;
          }
        }
        return;
      case K::lvalue_list:
      case K::tuple      :
      case K::paren_group:
      case K::lvalue_item:
        for (auto* k : lv->kids) {
          if (k->named && k->field != F::f_type) {
            lvalue_roots(k, out);
          }
        }
        return;
      default: return;
    }
  }

  // try_writes_[try] = what collect_writes(try body) finds, for every try of the
  // body in one walk: a try's set is merged into the enclosing try's on close.
  // A tuple literal's `(a=x, …)` items name fields, not variables (r3, fpu
  // pyrope2: a tuple literal inside a try was restored as variable `a`).
  [[nodiscard]] static bool is_write_free_expr(const Ast* n) {
    return n->kind == K::tuple || n->kind == K::paren_group || n->kind == K::tuple_sq;
  }

  void index_try_writes(const Ast* n, absl::flat_hash_set<std::string>* cur) {
    if (n == nullptr || n->kind == K::lambda || is_write_free_expr(n)) {
      return;
    }
    if (n->kind == K::try_statement) {
      absl::flat_hash_set<std::string> mine;
      for (const auto* c : n->kids) {
        index_try_writes(c, c->field == F::f_code ? &mine : cur);
      }
      if (cur != nullptr) {
        cur->insert(mine.begin(), mine.end());
      }
      try_writes_[n] = std::move(mine);
      return;
    }
    if (cur != nullptr && n->kind == K::assignment) {
      std::vector<const Ast*> roots;
      lvalue_roots(kid(n, F::f_lvalue), roots);
      for (const auto* r : roots) {
        cur->insert(name_of(r));
      }
    }
    for (const auto* k : n->kids) {
      index_try_writes(k, cur);
    }
  }

  void collect_writes(const Ast* n, absl::flat_hash_set<std::string>& out) const {
    if (n == nullptr || n->kind == K::lambda || is_write_free_expr(n)) {
      return;
    }
    if (n->kind == K::assignment) {
      std::vector<const Ast*> roots;
      lvalue_roots(kid(n, F::f_lvalue), roots);
      for (const auto* r : roots) {
        out.insert(name_of(r));
      }
    }
    for (auto* k : n->kids) {
      collect_writes(k, out);
    }
  }

  void collect_decls(const Ast* n, absl::flat_hash_set<std::string>& out) const {
    if (n == nullptr || n->kind == K::lambda) {
      return;
    }
    if ((n->kind == K::assignment || n->kind == K::declaration_statement) && kid(n, F::f_decl) != nullptr) {
      std::vector<const Ast*> roots;
      lvalue_roots(kid(n, F::f_lvalue), roots);
      for (const auto* r : roots) {
        out.insert(name_of(r));
      }
    }
    if (n->kind == K::for_statement) {
      std::vector<const Ast*> roots;
      lvalue_roots(kid(n, F::f_index), roots);
      for (const auto* r : roots) {
        out.insert(name_of(r));
      }
    }
    for (auto* k : n->kids) {
      collect_decls(k, out);
    }
  }

  // ── reads ────────────────────────────────────────────────────────────────
  void handshake_read(const Ast* at, const std::string& x, std::string_view attr) {
    const bool is_cons = cons_idx_.contains(x);
    const bool is_out  = out_idx_.contains(x);
    if (!is_cons && !is_out) {
      return;
    }
    if (is_cons && attr == "valid") {
      return;  // the producer's valid: a test that never waits
    }
    if (is_out && attr == "retry") {
      return;  // the consumer's back pressure
    }
    if (attr != "valid" && attr != "retry" && attr != "fire") {
      return;  // `.[bits]` and the other comptime attributes
    }
    p_.report_error(
        node(at),
        "fluid-handshake-self",
        "type",
        std::format("`{}.[{}]` is computed by this fluid stage itself, so the stage cannot read it", x, attr),
        is_cons ? std::format("read `{}.[valid]` (the producer's valid); `{}.[retry]` is what the stage answers", x, x)
                : std::format("read `{}.[retry]` (the consumer's back pressure); `{}.[valid]` is what the stage produces", x, x));
  }

  void scan(const Ast* e, std::set<int>& rd) {
    if (e == nullptr || !e->named) {
      return;
    }
    switch (e->kind) {
      case K::identifier: {
        const auto nm = name_of(e);
        if (closed_try_mem_.contains(nm)) {
          // The write did not happen when its try aborted, while this read
          // (outside that try) still sees it in program order.
          p_.report_error(node(e),
                          "fluid-try-mem-read",
                          "type",
                          std::format("`{}` is written inside a `try` and read after it in the same stage", nm),
                          "read it inside that `try` (or before it), or write it outside the `try`");
        }
        if (auto it = cons_idx_.find(nm); it != cons_idx_.end()) {
          auto& c = cons_[it->second];
          if (c.fwd) {
            token_shared(e, c);
          }
          c.read = true;
          rd.insert(it->second);
        }
        return;
      }
      case K::attribute_read: {
        Ast* arg = kid(e, F::f_argument);
        if (arg != nullptr && arg->kind == K::identifier) {
          const auto x = name_of(arg);
          for (auto* al : e->kids) {
            if (al->kind != K::attribute_list) {
              continue;
            }
            for (auto* nm : kids_of(al, F::f_name)) {
              handshake_read(nm, x, raw(nm));
            }
          }
          return;  // an attribute read never reads the payload
        }
        scan(arg, rd);
        return;
      }
      case K::function_call_expression:
        for (auto* k : e->kids) {
          if (k->field == F::f_function && k->kind == K::identifier) {
            continue;
          }
          scan(k, rd);
        }
        return;
      case K::arg_assignment: scan(kid(e, F::f_rvalue), rd); return;
      case K::dot_expression:
        if (!e->kids.empty()) {
          scan(e->kids.front(), rd);
        }
        return;
      case K::lambda   :
      case K::type_cast:
      case K::constant :
      case K::comment  : return;
      default:
        for (auto* k : e->kids) {
          if (k->field == F::f_type) {
            continue;
          }
          scan(k, rd);
        }
        return;
    }
  }

  // The reads of an lvalue: its indices and selects, never the target itself.
  void scan_lvalue(const Ast* lv, std::set<int>& rd) {
    if (lv == nullptr) {
      return;
    }
    switch (lv->kind) {
      case K::member_selection:
      case K::bit_selection:
        for (auto* k : lv->kids) {
          if (k->field == F::f_argument) {
            scan_lvalue(k, rd);
          } else {
            scan(k, rd);
          }
        }
        return;
      case K::lvalue_list:
      case K::tuple      :
      case K::paren_group:
      case K::lvalue_item:
      case K::named_lvalue:
        for (auto* k : lv->kids) {
          scan_lvalue(k, rd);
        }
        return;
      default: return;
    }
  }

  [[noreturn]] void token_shared(const Ast* at, const Cons& c) {
    p_.report_error(node(at),
                    "fluid-token-shared",
                    "type",
                    std::format("the fluid value `{}` is handed to a fluid call, so this stage may not also {} it",
                                c.name,
                                c.fwd ? "read" : "consume"),
                    "a token has one consumer: read it in the stage, or pass it to one fluid call");
  }

  [[nodiscard]] static std::string flag_r(int k, int i, int e) {
    return e < 0 ? std::format("___fl{}_r{}", k, i) : std::format("___fl{}_r{}e{}", k, i, e);
  }
  [[nodiscard]] static std::string flag_w(int k, int j, int f, int e) {
    std::string t = std::format("___fl{}_w{}", k, j);
    if (f >= 0) {
      t += std::format("f{}", f);
    }
    if (e >= 0) {
      t += std::format("e{}", e);
    }
    return t;
  }

  void emit_read_flags(const std::set<int>& rd, int k, const Ast* use, std::vector<Ast*>& out) {
    const int e = cur_else();
    for (const int i : rd) {
      note_consumer(i, k, use);
      scopes_[k].rd.insert({i, e});
      note_else_flag(flag_r(k, i, e));
      note_flag_path(flag_r(k, i, e));
      read_site_.try_emplace(flag_r(k, i, e), use);
      if (!under_own_valid(cons_[i].name)) {
        unguarded_rd_.insert(flag_r(k, i, e));
      }
      out.push_back(synth(std::format("{} = true", flag_r(k, i, e)), use));
    }
  }

  // ── statements ───────────────────────────────────────────────────────────
  void walk_block(Ast* block, int k0, int depth) {
    std::vector<Ast*> out;
    for (Ast* s : block->kids) {
      if (!s->named || s->kind == K::comment) {
        out.push_back(s);
        continue;
      }
      // Subtask F: a top-level statement runs in the root scope of its stage.
      const int k = (block == code_ && !ffs_.empty() && is_top_stmt(s)) ? top_scope(s) : k0;
      if (s->kind == K::try_statement) {
        expand_try(s, k, depth, out);
        continue;
      }
      if (s->kind == K::lambda || s->kind == K::type_statement || s->kind == K::enum_assignment || s->kind == K::import_statement
          || s->kind == K::test_statement) {
        out.push_back(s);
        continue;
      }
      stmt(s, k, depth, out);
    }
    block->kids = std::move(out);
  }

  void walk_nested(Ast* b, int k, int depth) {
    if (is_block(b)) {
      if (!else_cond_.empty()) {
        ++else_cond_.back();
      }
      walk_block(b, k, depth + 1);
      if (!else_cond_.empty()) {
        --else_cond_.back();
      }
    }
  }

  // A flag set inside an else arm: note whether control flow inside that arm
  // guards it (flag_x needs its path then; otherwise the path is the arm's).
  void note_else_flag(const std::string& flag, bool guarded = false) {
    if (!else_cond_.empty() && (guarded || else_cond_.back() > 0)) {
      cond_flags_.insert(flag);
    }
  }

  // r8: an if arm around the walk tests `name.[valid]` in its condition: a
  // read there happens only when that token is there, so it never waits.
  [[nodiscard]] bool under_own_valid(const std::string& name) const {
    const auto pat = name + ".[valid]";
    for (const auto& g : valid_guards_) {
      for (size_t at = g.find(pat); at != std::string::npos; at = g.find(pat, at + 1)) {
        if (at == 0 || !(std::isalnum(static_cast<unsigned char>(g[at - 1])) || g[at - 1] == '_' || g[at - 1] == '.')) {
          return true;
        }
      }
    }
    return false;
  }

  // r1 (fpu pyrope2): where a flag is set, as the arms around the site.
  void note_flag_path(const std::string& flag) { flag_paths_[flag].push_back(arm_stack_); }

  // Two sites never run in one evaluation of the stage: they sit in different
  // arms of one if/elif/else or match, and no loop body encloses that
  // statement (two iterations could take both arms).
  [[nodiscard]] static bool paths_exclusive(const Arm_path& a, const Arm_path& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
      if (a[i] == b[i]) {
        if (a[i].second < 0) {
          return false;  // inside one loop body
        }
        continue;
      }
      return a[i].first == b[i].first && a[i].second >= 0 && b[i].second >= 0;
    }
    return false;  // one site encloses the other (or the same arm)
  }

  // Flags a and b are never both set: every site of one is exclusive with
  // every site of the other. A flag with no recorded site (set outside the
  // statement walk) is exclusive with nothing.
  [[nodiscard]] bool flags_exclusive(const std::string& a, const std::string& b) const {
    if (a == b) {
      return false;
    }
    const auto ia = flag_paths_.find(a);
    const auto ib = flag_paths_.find(b);
    if (ia == flag_paths_.end() || ib == flag_paths_.end()) {
      return false;
    }
    for (const auto& pa : ia->second) {
      for (const auto& pb : ib->second) {
        if (!paths_exclusive(pa, pb)) {
          return false;
        }
      }
    }
    return true;
  }

  // Walk the kids of a branching statement, each block in its arm (if, match)
  // or in a loop body (for, while, loop).
  void walk_arms(Ast* s, int k, int depth) {
    const bool arms  = s->kind == K::if_expression || s->kind == K::match_expression;
    const auto conds = s->kind == K::if_expression ? kids_of(s, F::f_condition) : std::vector<Ast*>{};
    int        arm   = 0;
    for (auto* c : s->kids) {
      if (!is_block(c) || c->field == F::f_init) {
        walk_nested(c, k, depth);
        continue;
      }
      const bool guard = arms && static_cast<size_t>(arm) < conds.size();
      if (guard) {
        valid_guards_.push_back(raw(conds[arm]));
      }
      arm_stack_.emplace_back(s, arms ? arm++ : -1);
      walk_nested(c, k, depth);
      arm_stack_.pop_back();
      if (guard) {
        valid_guards_.pop_back();
      }
    }
  }

  void stmt(Ast* s, int k, int depth, std::vector<Ast*>& out) {
    Ast* decl = (s->kind == K::assignment || s->kind == K::declaration_statement) ? kid(s, F::f_decl) : nullptr;
    if (decl != nullptr && kid(decl, F::f_fluid) != nullptr) {
      fluid_decl(s, decl, k, depth, out);
      return;
    }
    if (s->kind == K::assignment) {
      if (Ast* lv = kid(s, F::f_lvalue); lv != nullptr && lv->kind == K::attribute_read) {
        field_handshake_check(lv);
      }
      if (Ast* lv = kid(s, F::f_lvalue); lv != nullptr && lv->kind == K::attribute_read && override_stmt(s, lv, k, out)) {
        return;
      }
    }
    if (decl != nullptr) {
      if (Ast* st = kid(decl, F::f_storage); st != nullptr && st->kind == K::stage_decl) {
        // Subtask G (docs 06d "pipe inside a fluid path"): a plain `stage[N]`
        // in a fluid body is how a `pipe` is called (`stage[N] r = p(…)`).
        pipe_stage(s, st, k, depth, out);
        return;
      }
    }
    if (!try_decls_.empty() && decl != nullptr) {
      collect_decls(s, try_decls_.back());
    }

    std::set<int> rd;
    switch (s->kind) {
      case K::if_expression: {
        const auto conds = kids_of(s, F::f_condition);
        // An `init` binding (`if const t = a; c elif …`) is visible only inside
        // its own branch, so a guard outside the `if` that re-reads an earlier
        // condition could name an undefined `t`: with an init anywhere the read
        // flag of an `elif` is set unconditionally (an over-approximation).
        const bool  has_init = kid(s, F::f_init) != nullptr;
        std::string gtext;      // every condition of conds[0..gcov) false
        size_t      gcov = 0;
        for (size_t j = 0; j < conds.size(); ++j) {
          std::set<int> rj;
          scan(conds[j], rj);
          if (j == 0 || rj.empty()) {
            rd.insert(rj.begin(), rj.end());
            continue;
          }
          // `elif cj`: cj is read only where every earlier condition is false
          // (a running const, so the guards stay linear in the chain length).
          std::string guard;
          if (!has_init) {
            while (gcov < j) {
              const auto neg = std::format("!({})", raw(conds[gcov]));
              if (gcov == 0) {
                gtext = neg;
              } else {
                const auto nm = std::format("___flg{}", elif_guard_n_++);
                out.push_back(synth(std::format("const {} = {} and {}", nm, gtext, neg), conds[gcov]));
                gtext = nm;
              }
              ++gcov;
            }
            guard = gtext;
          }
          std::string body;
          for (const int i : rj) {
            note_consumer(i, k, conds[j]);
            scopes_[k].rd.insert({i, cur_else()});
            note_else_flag(flag_r(k, i, cur_else()), /*guarded=*/!guard.empty());
            note_flag_path(flag_r(k, i, cur_else()));  // outside the arms of this if: never exclusive with them
            if (!under_own_valid(cons_[i].name)) {
              unguarded_rd_.insert(flag_r(k, i, cur_else()));
            }
            if (guard.empty()) {
              out.push_back(synth(std::format("{} = true", flag_r(k, i, cur_else())), conds[j]));
            } else {
              body += std::format("{} = true\n", flag_r(k, i, cur_else()));
            }
          }
          if (!guard.empty()) {
            out.push_back(synth(std::format("if {} {{\n{}}}", guard, body), conds[j]));
          }
        }
        emit_read_flags(rd, k, s, out);
        walk_arms(s, k, depth);
        out.push_back(s);
        return;
      }
      case K::scope_statement:
        walk_block(s, k, depth + 1);  // a fluid call result would be out of scope at the footer
        out.push_back(s);
        return;
      case K::match_expression:
      case K::for_statement   :
      case K::while_statement :
      case K::loop_statement:
        for (auto* c : s->kids) {
          if (!is_block(c) && c->field != F::f_index) {
            scan(c, rd);
          }
        }
        emit_read_flags(rd, k, s, out);
        walk_arms(s, k, depth);
        out.push_back(s);
        return;
      default: break;
    }

    // A plain statement: reads, then the statement, then its writes.
    Ast* lv = (s->kind == K::assignment || s->kind == K::declaration_statement) ? kid(s, F::f_lvalue) : nullptr;
    for (auto* c : s->kids) {
      if (c == lv) {
        scan_lvalue(c, rd);
      } else if (c->field != F::f_decl && c->field != F::f_operator && c->field != F::f_type) {
        scan(c, rd);
      }
    }
    emit_read_flags(rd, k, s, out);

    std::vector<const Ast*> roots;
    lvalue_roots(lv, roots);
    std::set<std::pair<int, int>> wr;  // (output, field or -1)
    Ast*                          placed = s;
    for (const auto* r : roots) {
      const auto nm = name_of(r);
      if (decl != nullptr) {
        continue;  // a declaration (a redeclared port is prp2lnast's error)
      }
      if (cons_idx_.contains(nm)) {
        input_write_error(r, nm);
      }
      if (auto it = out_idx_.find(nm); it != out_idx_.end()) {
        if (!try_entry_outs_.empty() && written_before(outs_written_, nm, try_entry_outs_.back())) {
          p_.report_error(node(r),
                          "fluid-try-output",
                          "type",
                          std::format("fluid output `{}` is written inside a `try` and also before it in the same stage", nm),
                          "write it once per stage: inside the `try`, or in its `else`, or after it");
        }
        // `o.f = …` writes one field of a tuple output (decision Q7: the
        // token is written once every field it writes is, or the whole tuple).
        int f = -1;
        // The dot expression whose receiver is the root (`o.a.b`, `o.a[1]`,
        // `o.a[1].b` all write the field `a`): found below selections too.
        const Ast* dn = lv;
        while (dn != nullptr && !(dn->kind == K::dot_expression && !dn->kids.empty() && dn->kids.front() == r)) {
          if (dn->kind == K::dot_expression && !dn->kids.empty()) {
            dn = dn->kids.front();
          } else if (dn->kind == K::member_selection || dn->kind == K::bit_selection) {
            dn = kid(dn, F::f_argument);
          } else {
            dn = nullptr;
          }
        }
        if (dn != nullptr && dn->kids.size() >= 2) {
          const Ast* fid = nullptr;
          for (size_t q = 1; q < dn->kids.size() && fid == nullptr; ++q) {
            if (dn->kids[q]->named) {
              fid = dn->kids[q];
            }
          }
          if (fid != nullptr && fid->kind == K::identifier) {
            auto&      o  = outs_[it->second];
            const auto fn = name_of(fid);
            const auto [fx, inserted] = o.field_ix.try_emplace(fn, static_cast<int>(o.fields.size()));
            if (inserted) {
              o.fields.push_back(fn);
            }
            f = fx->second;
          }
        }
        wr.insert({it->second, f});
        outs_written_.try_emplace(nm, write_seq_++);
      }
      if (regs_.contains(nm)) {
        // A register reads its current (flop) value, so a try can restore only
        // that: a register the try writes may not be written before it.
        if (!try_entry_regs_.empty() && written_before(regs_written_, nm, try_entry_regs_.back())) {
          p_.report_error(node(r),
                          "fluid-try-rewrite",
                          "type",
                          std::format("register `{}` is written inside a `try` and also before it in the same stage", nm),
                          "write it once per stage: inside the `try`, or in its `else`, or after it");
        }
        regs_written_.try_emplace(nm, write_seq_++);
      }
    }
    // A memory write obeys isolation: it lands only when its stage (and every
    // enclosing try) completes. tolg applies `___fl<k>_go` to the physical
    // write enable only: a later read of the stage forwards the write under
    // its path condition (that read matters only when the stage commits), so
    // no payload depends on the stage's own retry. A read after the try that
    // wrote it would see an aborted write, so it is an error
    // (fluid-try-mem-read); a `mut` array has no state, so that rule alone
    // isolates it.
    // `m[i].f = v` writes an element field: the selection is the first kid of the dot.
    const Ast* mlv = lv;
    while (mlv != nullptr && mlv->kind == K::dot_expression && !mlv->kids.empty()) {
      mlv = mlv->kids.front();
    }
    if (decl == nullptr && mlv != nullptr && mlv->kind == K::member_selection && !roots.empty()) {
      const auto nm     = name_of(roots.front());
      const bool in_try = !try_decls_.empty() && !try_decls_.back().contains(nm);
      if ((mem_regs_.contains(nm) || arrays_.contains(nm)) && in_try) {
        try_mem_writes_.back().insert(nm);
      }
      if (mem_regs_.contains(nm)) {
        need_go(k);
        auto* w = synth(std::format("if ___fl{}_go {{\n}}", k), s);
        if (Ast* blk = kid(w, F::f_code); blk != nullptr) {
          blk->kids.push_back(s);
        }
        placed = w;
      }
    }
    out.push_back(placed);
    for (const auto& [j, f] : wr) {
      note_producer(j, k, s);
      scopes_[k].wr.insert({j, f, cur_else()});
      note_else_flag(flag_w(k, j, f, cur_else()));
      note_flag_path(flag_w(k, j, f, cur_else()));
      out.push_back(synth(std::format("{} = true", flag_w(k, j, f, cur_else())), s));
    }

    // Register declarations: an array is a memory (its writes run under the
    // stage commit, wrapped above); every register updates only when the stage
    // completes (tolg ANDs `___fl0_commit` into its enable).
    if (decl != nullptr) {
      Ast*       st     = kid(decl, F::f_storage);
      const bool is_reg = st != nullptr && st->kind == K::reg_decl;
      const bool is_mut = st != nullptr && st->kind == K::mut_decl;
      for (const auto* r : roots) {
        const auto nm       = name_of(r);
        bool       is_array = false;
        if (lv != nullptr && lv->kind == K::typed_identifier) {
          if (Ast* tc = kid(lv, F::f_type); tc != nullptr) {
            Ast* ty  = tc->kind == K::type_cast ? kid(tc, F::f_type) : tc;
            is_array = ty != nullptr && ty->kind == K::array_type;
          }
        }
        if (is_reg && !try_decls_.empty()) {
          p_.report_error(
              node(r),
              "fluid-try-reg",
              "unsupported",
              std::format("register `{}` is declared inside a `try`: a register belongs to the stage, not to a try", nm),
              "declare it before the `try` and write it inside");
        }
        if (st != nullptr && st->kind == K::wire_decl) {
          wires_.insert(nm);
        }
        if (is_reg) {
          need_commit_ = true;
          if (is_array) {
            mem_regs_.insert(nm);
          } else {
            regs_.insert(nm);
          }
        } else if (is_mut && is_array) {
          arrays_.insert(nm);
        }
      }
    }
  }

  void need_go(int k) {
    for (int j = k; j >= 0; j = scopes_[j].parent) {
      scopes_[j].go = true;
    }
  }

  // `x.[retry] = c` / `o.[valid] = c`: the override of an inferred bit.
  bool override_stmt(Ast* s, Ast* lv, int k, std::vector<Ast*>& out) {
    Ast* arg = kid(lv, F::f_argument);
    if (arg == nullptr || arg->kind != K::identifier) {
      return false;
    }
    std::vector<Ast*> names;
    for (auto* al : lv->kids) {
      if (al->kind == K::attribute_list) {
        for (auto* nm : kids_of(al, F::f_name)) {
          names.push_back(nm);
        }
      }
    }
    if (names.size() != 1) {
      return false;
    }
    const auto  x    = name_of(arg);
    const auto  attr = raw(names.front());
    std::string flag;
    if (auto it = cons_idx_.find(x); it != cons_idx_.end()) {
      auto& c = cons_[it->second];
      if (attr != "retry") {
        handshake_write_error(names.front(), x, attr, /*is_cons=*/true);
      }
      if (c.pipe) {
        p_.report_error(node(names.front()),
                        "fluid-pipe-retry",
                        "type",
                        std::format("`{}` is the result of a `pipe`, which keeps moving: its token cannot be held with "
                                    "`{}.[retry]`",
                                    x,
                                    x),
                        "store it in a `fluid stage[1]` first and hold that, or stall the pipe with a gated Clock");
      }
      if (c.fwd) {
        token_shared(arg, c);
      }
      c.ov = true;
      c.ov_root = scope_root(k);
      flag = std::format("___flor{}", it->second);
    } else if (auto ot = out_idx_.find(x); ot != out_idx_.end()) {
      if (attr != "valid") {
        handshake_write_error(names.front(), x, attr, /*is_cons=*/false);
      }
      if (cur_else() >= 0) {
        // The else arm runs under its try's abort, which may hold `x`'s own
        // retry: the override would make x's valid depend on it.
        p_.report_error(node(names.front()),
                        "fluid-valid-override-else",
                        "type",
                        std::format("`{}.[valid] = …` inside the `else` of a `try`: an output's valid may not depend on its own "
                                    "retry, and the else arm runs when the try aborts",
                                    x),
                        "override the valid before the `try` or inside it");
      }
      outs_[ot->second].ov      = true;
      outs_[ot->second].ov_root = scope_root(k);
      flag                      = std::format("___flov{}", ot->second);
    } else {
      return false;  // a mut's valid (subtask A) or a mod-side binding
    }
    std::set<int> rd;
    scan(kid(s, F::f_rvalue), rd);
    emit_read_flags(rd, k, s, out);
    // Replace the attribute lvalue by the override value flag.
    auto* tmpl = synth(std::format("{}_v = true", flag), lv);
    if (Ast* nlv = kid(tmpl, F::f_lvalue); nlv != nullptr) {
      for (auto*& c : s->kids) {
        if (c == lv) {
          nlv->field = F::f_lvalue;
          c          = nlv;
        }
      }
    }
    out.push_back(s);
    out.push_back(synth(std::format("{}_s = true", flag), s));
    if (!try_ov_.empty()) {
      try_ov_.back().insert(flag + "_s");
      try_ov_.back().insert(flag + "_v");
    }
    return true;
  }

  void input_write_error(const Ast* r, const std::string& nm) {
    if (auto it = cons_idx_.find(nm); it != cons_idx_.end() && cons_[it->second].ff >= 0) {
      p_.report_error(node(r),
                      "fluid-input-write",
                      "type",
                      std::format("`{}` is a fluid stage of this lambda and cannot be assigned again", nm),
                      std::format("copy it into a `mut` first (`mut x = {}`)", nm));
    }
    p_.report_error(node(r),
                    "fluid-input-write",
                    "type",
                    std::format("`{}` is a fluid input of this lambda and cannot be assigned", nm),
                    std::format("copy it into a `mut` first (`mut t = {}`)", nm));
  }

  // `p.f.[valid] = …` / `p.f.[retry] = …` on a fluid port: a tuple port is one
  // transaction (decision Q7), so its handshake belongs to the whole port.
  void field_handshake_check(const Ast* lv) {
    const Ast* arg = kid(lv, F::f_argument);
    if (arg == nullptr || arg->kind == K::identifier) {
      return;
    }
    std::vector<const Ast*> roots;
    lvalue_roots(arg, roots);
    if (roots.size() != 1) {
      return;
    }
    const auto nm = name_of(roots.front());
    if (!cons_idx_.contains(nm) && !out_idx_.contains(nm)) {
      return;
    }
    for (const auto* al : lv->kids) {
      if (al->kind != K::attribute_list) {
        continue;
      }
      for (const auto* a : kids_of(al, F::f_name)) {
        const auto attr = raw(a);
        if (attr == "valid" || attr == "retry" || attr == "fire") {
          p_.report_error(node(lv),
                          "fluid-handshake-field",
                          "type",
                          std::format("`{}.[{}]` names a field of the fluid port `{}`: a tuple port is one token, so its "
                                      "handshake belongs to the whole port",
                                      raw(arg),
                                      attr,
                                      nm),
                          std::format("write `{}.[{}]` on the whole port", nm, attr));
        }
      }
    }
  }

  [[noreturn]] void handshake_write_error(const Ast* at, const std::string& x, const std::string& attr, bool is_cons) {
    // A raw body (`fluidcheck=false`) drives its half of each port; an
    // inferred one only overrides it.
    const std::string_view verb = raw_mode_ ? "driven by this block" : "overridden";
    p_.report_error(node(at),
                    "fluid-handshake-write",
                    "type",
                    std::format("`{}.[{}]` cannot be written: {} `{}` only its {} may be {}",
                                x,
                                attr,
                                is_cons ? "for the fluid input" : "for the fluid output",
                                x,
                                is_cons ? "retry" : "valid",
                                verb),
                    is_cons ? std::format("write `{}.[retry] = cond` to hold the token", x)
                    : raw_mode_
                        ? std::format("write `{}.[valid] = cond` to present the token; `{}.[retry]` is the consumer's", x, x)
                        : std::format("write `{}.[valid] = cond` to replace the inferred valid", x));
  }

  // `fluid p = f(args)` in a fluid body: p is a fluid value the stage consumes,
  // each argument a fluid value handed whole to the callee.
  void fluid_decl(Ast* s, Ast* decl, int k, int depth, std::vector<Ast*>& out) {
    Ast* st = kid(decl, F::f_storage);
    if (st != nullptr && st->kind == K::stage_decl) {
      fluid_stage(s, st, k, depth, out);
      return;
    }
    if (st != nullptr && st->kind == K::reg_decl) {
      out.push_back(s);  // `fluid reg`: Prp2lnast::reject_fluid_decl (storage is `fluid stage[N]`)
      return;
    }
    if (st != nullptr && st->kind == K::mut_decl) {
      p_.report_error(node(kid(decl, F::f_fluid)),
                      "fluid-mut-in-fluid",
                      "unsupported",
                      "a `fluid mut` inside a `fluid` lambda is not supported: the value a stage computes reaches a fluid call "
                      "only through a `fluid stage`",
                      "store it with `fluid stage[1] t = …` and pass `t`, pass a fluid input or the result of another fluid call, "
                      "or call the fluid lambda from a `mod`");
    }
    if (scopes_[k].parent != -1 || depth != 0 || cur_else() >= 0) {
      p_.report_error(
          node(s),
          "fluid-call-conditional",
          "type",
          "a fluid call must be at the top level of the body (not inside an `if`, a loop, a `try` or a `{ }` block): its "
          "instance always exists and the handshake says when a token moves",
          "move the call to the top level of the body; steer the token with an `if` around its use");
    }
    Ast* rv = kid(s, F::f_rvalue);
    if (rv == nullptr || rv->kind != K::function_call_expression) {
      p_.report_error(node(s),
                      "fluid-decl-not-call",
                      "type",
                      "a `fluid` binding inside a fluid lambda names the result of a fluid call (`fluid p = f(a)`)",
                      "read the fluid value directly: an input port needs no `fluid` copy");
    }
    Ast*                    lvn = kid(s, F::f_lvalue);
    std::vector<const Ast*> roots;
    lvalue_roots(lvn, roots);
    if (roots.empty()) {
      p_.report_error(node(s),
                      "fluid-decl-not-call",
                      "type",
                      "a `fluid` call result binds a name (`fluid p = f(a)`) or one name per output (`fluid (o1, o2) = f(a)`)",
                      "write `fluid p = f(a)`");
    }
    const auto markers = fluid_markers(s);
    check_call_args(rv, /*in_fluid=*/true);
    emit_ff_handoffs(rv, s, out);
    // r8: the results of this call share its origin (a relay through another
    // call does not keep the origin: that unit may hold a token).
    const int call_id = fluid_call_n_++;
    // Each output of the callee is its own token: a destructured result gives
    // each name its own read flags and retry.
    for (const auto* r : roots) {
      const auto pname = name_of(r);
      cons_idx_.emplace(pname, static_cast<int>(cons_.size()));
      cons_.push_back(Cons{.name = pname, .text = raw(r), .result = true, .origin_call = call_id, .origin_name = pname});
    }
    make_const_decl(s, decl);
    out.push_back(s);
    for (const auto& m : markers) {
      out.push_back(synth(m, s));
    }
  }

  // The data arguments of a fluid call (decision Q10). Positional arguments are
  // data; a named one (`a=x`) is data when it names a fluid value of this
  // stage, otherwise it may be a side binding (a Clock, Reset or Clear): tolg,
  // which knows the callee's ports, rejects a non-fluid value bound to a data
  // port (fluid-call-arg).
  void check_call_args(Ast* rv, bool in_fluid) {
    Ast* args = kid(rv, F::f_argument);
    if (args == nullptr) {
      return;
    }
    for (auto* item : args->kids) {
      if (!item->named || item->kind == K::comment) {
        continue;
      }
      const bool named = item->kind == K::arg_assignment;
      Ast*       val   = named ? kid(item, F::f_rvalue) : item;
      if (val == nullptr) {
        continue;
      }
      if (val->kind != K::identifier) {
        if (named) {
          // `clear=kill` and other side bindings: no fluid value may hide inside.
          if (in_fluid) {
            std::set<int> rd;
            scan(val, rd);
            if (!rd.empty()) {
              bad_arg(val);
            }
          }
          continue;
        }
        bad_arg(val);
      }
      const auto nm = name_of(val);
      if (!in_fluid) {
        if (!named && !mod_fluid_names_.contains(nm)) {
          p_.report_error(
              node(val),
              "fluid-call-arg",
              "type",
              std::format("`{}` is not a `fluid` variable: every data argument of a fluid call is an explicit fluid "
                          "variable or port",
                          nm),
              std::format("declare it `fluid mut {}:T = nil` and assign it under the condition that makes it valid", nm));
        }
        continue;
      }
      auto it = cons_idx_.find(nm);
      if (it == cons_idx_.end()) {
        if (named) {
          continue;  // a side binding by name, or a data port tolg rejects
        }
        p_.report_error(
            node(val),
            "fluid-call-arg",
            "type",
            std::format("`{}` is not a fluid value of this stage: a fluid call inside a fluid lambda takes its fluid "
                        "inputs or the results of other fluid calls",
                        nm),
            "a value the stage computes reaches a fluid call through a `fluid stage` (`fluid stage[1] t = …`, then pass `t`)");
      }
      auto& c = cons_[it->second];
      if (c.fwd || c.read) {
        token_shared(val, c);
      }
      c.fwd = true;
    }
  }

  [[noreturn]] void bad_arg(const Ast* val) {
    p_.report_error(node(val),
                    "fluid-call-arg",
                    "type",
                    "every data argument of a fluid call must be a fluid variable or port, not an expression",
                    "bind the value to a `fluid mut` first (in a `mod`), or pass the fluid input itself");
  }

  void make_const_decl(Ast* s, Ast* decl) {
    // `fluid p = …` -> `const p = …`: the fluid prefix has done its job here.
    auto* tmpl = synth("const ___flc = 0", decl);
    Ast*  nd   = kid(tmpl, F::f_decl);
    if (nd == nullptr) {
      return;
    }
    nd->field = F::f_decl;
    for (auto*& c : s->kids) {
      if (c == decl) {
        c = nd;
      }
    }
  }

  void lower_mod_fluid_decl(Ast* s) {
    Ast* decl = kid(s, F::f_decl);
    Ast* st   = kid(decl, F::f_storage);
    if (st != nullptr && (st->kind == K::stage_decl || st->kind == K::reg_decl || st->kind == K::wire_decl)) {
      return;  // `fluid stage` in a mod, `fluid reg`: Prp2lnast::reject_fluid_decl
    }
    if (Ast* rv = kid(s, F::f_rvalue); rv != nullptr && rv->kind == K::function_call_expression) {
      check_call_args(rv, /*in_fluid=*/false);
    }
    if (st == nullptr) {
      make_const_decl(s, decl);
      return;
    }
    // `fluid mut x:T = nil` / `fluid const p = f(…)`: drop the prefix.
    decl->kids.erase(std::remove_if(decl->kids.begin(), decl->kids.end(), [](const Ast* c) { return c->field == F::f_fluid; }),
                     decl->kids.end());
  }

  // ── fluid stage in a mod or a raw fluid block (subtask FM) ───────────────
  // `fluid stage[N] t = x` in a `mod` (or a raw block, `fluidcheck=false`)
  // stores the fluid name x whole, mod style: the stage takes x's valid (its
  // path condition), x.[retry] reads the stage's retry (fflop.v's dinRetry:
  // the shadow is full, reset or clear is high), and t is the stored token:
  // t.[valid] says a token is held, t.[retry] = c holds it (never written: always
  // accepted) and t can be handed whole to a fluid call or another fluid stage.
  // It lowers as a call to a generated fluid lambda holding the same fluid stage
  // (subtask F's fflop.v decomposition, decision Q6), so every mod rule for a
  // fluid call (markers, clear auto-wiring, `clock=`/`reset=`/`clear=` binds)
  // applies unchanged:
  //
  //   fluid ___fstage<i>_t(din:T) -> (q:T) { fluid stage[N] t:T = din; q = t }
  //   fluid (t=q) = ___fstage<i>_t(x)
  //
  // T is the stage's declared type, else x's (a `fluid mut x:T`, a fluid input
  // port, an earlier stage); din keeps x's own type, so a wider x is a
  // bitwidth-overflow of the stage. The generated lambda sits at file scope:
  // the body's local type aliases are spelled out, and the generics of the
  // enclosing lambda and the body's local consts T names become its own (bound
  // by name at the call). When T is unknown (a call result) it is a generic
  // one (`<___fsT>(din:___fsT) -> (q:___fsT)`, specialized per call).
  enum class Stage_ctx { none, mod, raw };
  Stage_ctx                                     stage_ctx_ = Stage_ctx::none;
  const Ast*                                    stage_top_ = nullptr;  // the body block a fluid stage may sit in
  std::vector<absl::flat_hash_set<std::string>> generic_stack_;        // generics of the enclosing lambdas
  std::vector<std::string>                      lambda_names_;         // names of the enclosing lambdas
  absl::flat_hash_map<std::string, std::string> local_types_;          // `type X = …` of the body: X -> its text

  absl::flat_hash_set<std::string> local_consts_;  // `const K = …` of the body

  // The plain `type X = …` and `const K = …` statements of a body: the
  // generated stage lambda sits at file scope, where they do not exist, so a
  // payload type naming an alias spells it out and one naming a const takes it
  // as a generic, bound at the call.
  void collect_local_types(const Ast* code) {
    if (code == nullptr) {
      return;
    }
    for (const auto* k : code->kids) {
      if ((k->kind == K::assignment || k->kind == K::declaration_statement) && kid(k, F::f_decl) != nullptr
          && kid(kid(k, F::f_decl), F::f_fluid) == nullptr) {
        const Ast* st = kid(kid(k, F::f_decl), F::f_storage);
        const Ast* lv = kid(k, F::f_lvalue);
        if (st != nullptr && st->kind == K::const_decl && lv != nullptr) {
          const Ast* id = lv->kind == K::typed_identifier ? kid(lv, F::f_identifier) : lv;
          if (id != nullptr && id->kind == K::identifier) {
            local_consts_.insert(name_of(id));
          }
        }
        continue;
      }
      if (k->kind != K::type_statement || kid(k, F::f_generic) != nullptr) {
        continue;
      }
      const Ast* nm = kid(k, F::f_name);
      const Ast* al = kid(k, F::f_alias);
      if (nm != nullptr && al != nullptr) {
        local_types_.insert_or_assign(name_of(nm), raw(al));
      }
    }
  }

  // The identifier words of a type text (not a tuple field name, `x` of
  // `x:T`), each with its offset.
  [[nodiscard]] static std::vector<std::pair<size_t, std::string>> type_words(std::string_view ty) {
    const auto ident = [](char ch, bool first) {
      return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' || (!first && ch >= '0' && ch <= '9');
    };

    std::vector<std::pair<size_t, std::string>> out;
    for (size_t i = 0; i < ty.size();) {
      if (!ident(ty[i], true) || (i > 0 && (ident(ty[i - 1], false) || ty[i - 1] == '.'))) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < ty.size() && ident(ty[j], false)) {
        ++j;
      }
      size_t k = j;
      while (k < ty.size() && ty[k] == ' ') {
        ++k;
      }
      const bool field = k < ty.size() && ty[k] == ':' && (k + 1 >= ty.size() || ty[k + 1] != ':');
      if (!field) {
        out.emplace_back(i, std::string(ty.substr(i, j - i)));
      }
      i = j;
    }
    return out;
  }

  // A payload type with the body's local type aliases spelled out (also inside
  // a tuple, and an alias of an alias).
  [[nodiscard]] std::string spell_local_types(std::string ty) const {
    for (int round = 0; round < 8 && !local_types_.empty(); ++round) {
      bool changed = false;
      auto words   = type_words(ty);
      for (auto it = words.rbegin(); it != words.rend(); ++it) {
        if (const auto lt = local_types_.find(it->second); lt != local_types_.end()) {
          ty.replace(it->first, it->second.size(), lt->second);
          changed = true;
        }
      }
      if (!changed) {
        break;
      }
    }
    return ty;
  }
  absl::flat_hash_map<std::string, std::string> fluid_types_;  // fluid name -> `:T` of its declaration

  [[nodiscard]] absl::flat_hash_set<std::string> generics_of(const Ast* lam) const {
    absl::flat_hash_set<std::string> out;
    const Ast*                       fdef = lam == nullptr ? nullptr : fdef_of(lam);
    for (const auto* g : kids_of(fdef, F::f_generic)) {
      for (const auto* item : g->kids) {
        if (item->kind == K::typed_identifier) {
          if (const Ast* id = kid(item, F::f_identifier); id != nullptr) {
            out.insert(name_of(id));
          }
        } else if (item->kind == K::identifier) {
          out.insert(name_of(item));
        }
      }
    }
    return out;
  }

  // The generics of the enclosing lambdas a type text names, in order.
  [[nodiscard]] std::vector<std::string> generics_in(std::string_view ty) const {
    std::vector<std::string> out;
    for (size_t i = 0; i < ty.size();) {
      const auto ident = [](char ch, bool first) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' || (!first && ch >= '0' && ch <= '9');
      };
      if (!ident(ty[i], true)) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < ty.size() && ident(ty[j], false)) {
        ++j;
      }
      const std::string word(ty.substr(i, j - i));
      for (const auto& g : generic_stack_) {
        if (g.contains(word) && std::find(out.begin(), out.end(), word) == out.end()) {
          out.push_back(word);
        }
      }
      i = j;
    }
    return out;
  }

  // The checks a `fluid stage` declaration gets wherever it sits: one literal
  // depth, one declared name, its register attributes and a value.
  void stage_decl_checks(Ast* s, Ast* st) {
    if (const int n = stage_depth(st); n < 0) {
      p_.report_error(node(st),
                      "fluid-stage-count",
                      "type",
                      std::format("a `fluid stage` depth is at most {}: each level is a fluid flop", kMaxFluidStageDepth),
                      "a deeper buffer is a queue written as a `fluid` lambda");
    } else if (n < 1) {
      p_.report_error(node(st),
                      "fluid-stage-count",
                      "type",
                      "a `fluid stage` needs one literal depth (`fluid stage[N] t = …`, N >= 1)",
                      "write `fluid stage[1] t = …` for one fluid flop");
    }
    Ast*                    lv = kid(s, F::f_lvalue);
    std::vector<const Ast*> roots;
    lvalue_roots(lv, roots);
    if (roots.size() != 1 || (lv->kind != K::identifier && lv->kind != K::typed_identifier)) {
      p_.report_error(node(lv != nullptr ? lv : s),
                      "fluid-stage-lvalue",
                      "type",
                      "a `fluid stage` declares one name (`fluid stage[1] t = …`): the token it stores",
                      "store each value in its own `fluid stage` (the later stage joins them), or pack them into one integer");
    }
    stage_attr_checks(lv);
    if (kid(s, F::f_rvalue) == nullptr) {
      p_.report_error(node(s),
                      "fluid-stage-value",
                      "type",
                      "a `fluid stage` needs a value (`fluid stage[1] t = e`)",
                      "write the token it stores: `fluid stage[1] t = e`");
    }
  }

  void lower_mod_fluid_stage(Ast* n, Ast* s, std::vector<Ast*>& out) {
    const bool  raw_ctx = stage_ctx_ == Stage_ctx::raw;
    const char* where   = raw_ctx ? "raw fluid block" : "`mod`";
    if (n != stage_top_) {
      p_.report_error(node(s),
                      "fluid-stage-conditional",
                      "type",
                      std::format("a `fluid stage` must be at the top level of the {} body (not inside an `if`, a loop or a "
                                  "`{{ }}` block): its fluid flops always exist and the handshake says when a token moves",
                                  where),
                      "move it to the top level; steer the token with the `if` that assigns the `fluid mut` it stores");
    }
    Ast* decl = kid(s, F::f_decl);
    Ast* st   = kid(decl, F::f_storage);
    stage_decl_checks(s, st);
    Ast*                    lv = kid(s, F::f_lvalue);
    Ast*                    rv = kid(s, F::f_rvalue);
    std::vector<const Ast*> roots;
    lvalue_roots(lv, roots);
    const std::string x = rv->kind == K::identifier ? name_of(rv) : std::string{};
    if (x.empty() || !mod_fluid_names_.contains(x)) {
      p_.report_error(node(rv),
                      "fluid-stage-arg",
                      "type",
                      std::format("in a {} a `fluid stage` stores a fluid variable whole (a `fluid mut`, a fluid call result, "
                                  "another fluid stage{}), not {}",
                                  where,
                                  raw_ctx ? " or a fluid input" : "",
                                  x.empty() ? "an expression" : std::format("`{}`", x)),
                      "declare the token `fluid mut x:T = nil`, assign it under the condition that makes it valid, and "
                      "store `x` (its `.[retry]` then reads the stage's retry)");
    }
    const std::string nm   = name_of(roots.front());
    const std::string text = raw(roots.front());
    const int         n_ff = std::max(1, stage_depth(st));
    // Its payload type: declared on the stage, else the stored name's. The din
    // port keeps the stored name's type, so a wider value does not narrow
    // silently: the stage's own declaration checks it (bitwidth-overflow).
    std::string       xty;

    if (auto it = fluid_types_.find(x); it != fluid_types_.end()) {
      xty = it->second;
    }
    std::string ty = lvalue_type_text(lv);
    if (ty.empty()) {
      ty = xty;
    }
    if (ty.empty() && fluid_muts_.contains(x)) {
      p_.report_error(node(rv),
                      "fluid-stage-type",
                      "type",
                      std::format("the `fluid mut {}` this `fluid stage` stores has no declared type: its fluid flops need "
                                  "the payload's width",
                                  raw(rv)),
                      std::format("declare it: `fluid mut {}:T = nil`, or type the stage: `fluid stage[{}] {}:T = {}`",
                                  raw(rv),
                                  std::max(1, stage_depth(st)),
                                  text,
                                  raw(rv)));
      return;
    }
    // The generated lambda sits at file scope: the body's local type aliases are
    // spelled out (inside a tuple too).
    std::string dty = spell_local_types(xty.empty() ? ty : xty);

    ty                            = spell_local_types(ty);
    // Unknown (a call result): a generic lambda specialized by the actual. A
    // generic of the enclosing lambda or a local `const` the type names becomes
    // the generated lambda's own generic, bound by name at the call.
    std::vector<std::string> gens = generics_in(ty + " " + dty);
    for (const auto& [pos, w] : type_words(ty + " " + dty)) {
      if (local_consts_.contains(w) && std::find(gens.begin(), gens.end(), w) == gens.end()) {
        gens.push_back(w);
      }
    }
    if (const auto own = lvalue_type_text(lv); !own.empty() || !xty.empty()) {
      fluid_types_.insert_or_assign(nm, own.empty() ? xty : own);  // a later stage storing t is typed by it
    }
    // The attributes: `async` and `clear_pin=false` stay on the inner stage;
    // `clock_pin`, `reset_pin` and `clear_pin=<sig>` bind the generated
    // lambda's Clock, Reset and Clear at the call.
    std::string inner_attrs;
    std::string binds;
    if (const Ast* blk = stage_attr_block(lv); blk != nullptr) {
      for (const auto* item : blk->kids) {
        if (item->kind != K::attribute_assignment) {
          continue;
        }
        const Ast* alv = kid(item, F::f_lvalue);
        const Ast* arv = kid(item, F::f_rvalue);
        if (alv == nullptr || arv == nullptr) {
          continue;
        }
        const auto an = raw(alv);
        const auto av = raw(arv);
        if (an == "clock_pin") {
          binds += std::format(", clock={}", av);
        } else if (an == "reset_pin") {
          binds += std::format(", reset={}", av);
        } else if (an == "clear_pin" && av != "false") {
          binds += std::format(", clear={}", av);
        } else if (an == "clear_pin" || an == "async") {
          inner_attrs += std::format("{}{}={}", inner_attrs.empty() ? "" : ", ", an, av);
        }
      }
    }
    // The ports of the generated lambda (fflop.v's din/q unless the stage is
    // named like one of them or their handshake).
    const auto clash = [&](std::string_view port) {
      return nm == port || nm == std::format("{}_valid", port) || nm == std::format("{}_retry", port);
    };
    const std::string din   = clash("din") || clash("q") ? "___fsdin" : "din";
    const std::string q     = clash("din") || clash("q") ? "___fsq" : "q";
    // `___fstage_<lambda>_<t>`: its netlist module name, unique in the design
    // as the enclosing lambda's name is (a counter breaks a tie in the file).
    const auto        plain = [](std::string_view w) {
      return !w.empty() && std::all_of(w.begin(), w.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
      });
    };
    std::string base = "___fstage";
    for (const auto& ln : lambda_names_) {
      base += plain(ln) ? std::format("_{}", ln) : std::string{};
    }
    base              += plain(nm) ? std::format("_{}", nm) : std::string{};
    std::string fname  = base;
    for (int i = 1; p_.fluid_stage_lambdas_.contains(fname); ++i) {
      fname = std::format("{}_{}", base, i);
    }
    p_.fluid_stage_lambdas_.insert(fname);
    const bool        untyped = ty.empty();
    const std::string pty     = untyped ? std::string{":___fsT"} : ty;
    const std::string dpty    = untyped ? std::string{":___fsT"} : dty;
    std::string       inner   = std::format("{}{}", text, untyped ? std::string{} : ty);
    if (!inner_attrs.empty()) {
      inner += untyped ? std::format("::[{}]", inner_attrs) : std::format(":[{}]", inner_attrs);
    }
    std::string gdecl = untyped ? std::string{"<___fsT>"} : std::string{};
    std::string targs;
    for (const auto& g : gens) {
      gdecl += std::format("{}{}", gdecl.empty() ? "<" : ", ", g);
      targs += std::format("{}{}={}", targs.empty() ? "<" : ", ", g, g);
    }
    if (!gens.empty()) {
      gdecl += ">";
      targs += ">";
    }
    // The generated lambda's stage is an fflop.v mod instance too
    // (Fluid_desugar::fflop_mod) unless this body opted out or the payload is
    // the lambda's own untyped generic.
    if (!fflop_cells_ || untyped) {
      gdecl += "::[fflop=false]";
    }
    const std::string lam_text = std::format("fluid {}{}({}{}) -> ({}{}) {{\n  fluid stage[{}] {} = {}\n  {} = {}\n}}",
                                             fname,
                                             gdecl,
                                             din,
                                             dpty,
                                             q,
                                             pty,
                                             n_ff,
                                             inner,
                                             din,
                                             q,
                                             text);

    Ast*          lam = synth(lam_text, s);
    // At file scope: a generic lambda nested in a generic one does not
    // specialize, and a tuple field typed by an alias does not resolve in a
    // nested one. It is desugared here (the construct walk has passed).
    Fluid_desugar fd(p_);
    fd.run(lam);
    p_.top_prelude_.push_back(lam);
    // The token by name: a tuple actual is never spread over the ports.
    Ast*       cs      = synth(std::format("fluid ({}={}) = {}{}({}={}{})", text, q, fname, targs, din, raw(rv), binds), s);
    const auto markers = fluid_markers(cs);
    lower_mod_fluid_decl(cs);
    out.push_back(cs);
    for (const auto& m : markers) {
      out.push_back(synth(m, s));
    }
  }

  // ── fluid stages (subtask F, R6) ─────────────────────────────────────────
  // `fluid stage[N] t = e` inserts N fluid flops between two stages of the body:
  // writing t is an output of stage s (the din side: dinValid is the inferred
  // valid of that write, dinRetry the first flop's registered retry), reading t
  // is an input of stage s+N (the q side: qValid is the last flop's valid, qRetry
  // the inferred retry of the reads). Each flop follows fflop.v (USE_SELF_W2R1,
  // decision Q6) in ordinary registers: q + shadow payloads (no reset), q valid
  // and shadow valid (reset, and emptied by the unit's clear), dinRetry =
  // shadowValid or reset. Every value of the body belongs to a stage: the latest
  // fluid stage its statement reads (0 when none), so a stage boundary is crossed
  // only through a fluid stage (fluid-stage-cross), and a token is consumed by
  // one stage (fluid-stage-split).
  struct Ff {  // one fluid stage declaration: fluid flop cells first..first+n-1
    std::string       name;
    std::string       text;      // the name as written
    std::string       type;      // `:T` of a typed declaration, or empty
    std::string       attr_all;  // the declaration's register attributes (`clock_pin=c, clear_pin=false`), or empty
    std::string       attr_clk;  // only its `clock_pin=c` (the payload registers have no reset), or empty
    std::string       rst;       // what retries the producer while reset is high: `___flrst` or `___flrst<i>__<pin>`
    const Ast*        stmt  = nullptr;
    int               first = 0;
    int               n     = 1;
    // Subtask G: a pipe token (`stage[N] r = p(…)`). Its cells are only the
    // valid chain (`___ffpv<m>`); the pipe holds the payload. `clk` is the
    // Clock bound to the pipe (a `clock_pin=` on the declaration, else a
    // Clock named in the call), `adv` the enable of a gated Clock built in the
    // body (`Clock(clock_pin=c, enable=e)`): the pipe advances only then.
    bool              pipe  = false;
    std::string       clk;
    std::string       adv;
    std::string       vattr;  // the valid chain's register attributes (its `clock_pin` is the ungated Clock)
    [[nodiscard]] int last() const { return first + n - 1; }
  };
  // The register attributes a fluid stage passes to its fluid flops.
  static constexpr std::array<std::string_view, 4> kFluidStageAttrs{"clock_pin", "reset_pin", "clear_pin", "async"};
  static constexpr int                             kMaxFluidStageDepth = 1024;
  absl::flat_hash_set<std::string>                 port_names_;  // every port of the lambda, side ports too
  std::vector<Ff>                                  ffs_;
  absl::flat_hash_map<std::string, int>            ff_by_name_;
  absl::flat_hash_set<std::string>                 tuple_locals_;  // untyped top-level locals holding a tuple literal

  // A tuple literal: `(a, b)`, `(x=a, y=b)` (a one-item paren group is a
  // parenthesized expression).
  [[nodiscard]] static bool is_tuple_literal(const Ast* rv) {
    if (rv == nullptr || (rv->kind != K::tuple && rv->kind != K::paren_group)) {
      return false;
    }
    int items = 0;
    for (const auto* item : rv->kids) {
      items += (item->named && item->kind != K::comment) ? 1 : 0;
    }
    return rv->kind == K::tuple || items > 1;
  }
  absl::flat_hash_map<const Ast*, int>             stmt_stage_;   // top-level statement -> stage (-1: free)
  absl::flat_hash_map<std::string, int>            name_stage_;   // local, output or register -> the stage that writes it
  absl::flat_hash_set<std::string>                 state_names_;  // registers and memories: any stage reads their state
  std::vector<int>                                 stage_root_;   // stage -> its root scope
  absl::flat_hash_map<int, int>                    root_stage_;   // root scope -> stage

  [[nodiscard]] static bool is_fluid_stage_stmt(const Ast* s) {
    if (!is_fluid_decl_stmt(s)) {
      return false;
    }
    const Ast* st = kid(kid(s, F::f_decl), F::f_storage);
    return st != nullptr && st->kind == K::stage_decl;
  }

  // Subtask G: a plain `stage[N] r = …` (no `fluid` prefix) in an inferred
  // fluid body: a pipe token when its value is a call (pipe_stage).
  [[nodiscard]] static bool is_pipe_stage_stmt(const Ast* s) {
    if (s == nullptr || (s->kind != K::assignment && s->kind != K::declaration_statement) || is_fluid_decl_stmt(s)) {
      return false;
    }
    const Ast* decl = kid(s, F::f_decl);
    const Ast* st   = decl == nullptr ? nullptr : kid(decl, F::f_storage);
    return st != nullptr && st->kind == K::stage_decl;
  }

  // The Clocks a pipe token may be bound to: the lambda's `Clock` ports and the
  // top-level locals declared `Clock` (`const g = Clock(clock_pin=c,
  // enable=e)`, `wire g:Clock`), each with the enable text of a gated one.
  absl::flat_hash_set<std::string> clock_ports_;
  struct Clock_local {
    std::string enable;  // the enable text of a gate built here ("" = not one)
    std::string base;    // its `clock_pin=` (the ungated Clock), or empty
  };
  absl::flat_hash_map<std::string, Clock_local> clock_locals_;
  void                                          collect_clock_locals() {
    for (const auto* s : code_->kids) {
      if ((s->kind != K::assignment && s->kind != K::declaration_statement) || kid(s, F::f_decl) == nullptr) {
        continue;
      }
      const Ast*              lv = kid(s, F::f_lvalue);
      std::vector<const Ast*> roots;
      lvalue_roots(lv, roots);
      if (roots.size() != 1) {
        continue;
      }
      bool        is_clock = false;
      std::string enable;
      std::string base;
      if (lv != nullptr && lv->kind == K::typed_identifier) {
        const Ast* tc = kid(lv, F::f_type);
        const Ast* ty = (tc != nullptr && tc->kind == K::type_cast) ? kid(tc, F::f_type) : tc;
        is_clock      = ty != nullptr && ty->kind == K::clock_type;
      }
      if (const Ast* rv = kid(s, F::f_rvalue); rv != nullptr && rv->kind == K::function_call_expression) {
        const Ast* fn = kid(rv, F::f_function);
        if (fn != nullptr && raw(fn) == "Clock") {
          is_clock = true;
          if (const Ast* args = kid(rv, F::f_argument); args != nullptr) {
            for (const auto* item : args->kids) {
              if (item->kind == K::arg_assignment && kid(item, F::f_lvalue) != nullptr && kid(item, F::f_rvalue) != nullptr
                  && raw(kid(item, F::f_lvalue)) == "enable") {
                enable = raw(kid(item, F::f_rvalue));
              } else if (item->kind == K::arg_assignment && kid(item, F::f_lvalue) != nullptr && kid(item, F::f_rvalue) != nullptr
                         && raw(kid(item, F::f_lvalue)) == "clock_pin" && kid(item, F::f_rvalue)->kind == K::identifier) {
                base = name_of(kid(item, F::f_rvalue));
              }
            }
          }
        }
      }
      if (is_clock) {
        clock_locals_[name_of(roots.front())] = Clock_local{.enable = enable, .base = base};
      }
    }
  }

  // The Clock a pipe token runs on (see Ff::clk): a Clock named by a call
  // argument (a `clock_pin=` on the declaration is rejected by pipe_stage:
  // the pipe's Clock is bound at the call).
  void pipe_clock(Ff& f, const Ast* s) {
    const Ast* rv = kid(s, F::f_rvalue);
    if (rv != nullptr && rv->kind == K::function_call_expression) {
      if (const Ast* args = kid(rv, F::f_argument); args != nullptr) {
        for (const auto* item : args->kids) {
          const Ast* val = item->kind == K::arg_assignment ? kid(item, F::f_rvalue) : item;
          if (val == nullptr || val->kind != K::identifier) {
            continue;
          }
          if (const auto nm = name_of(val); clock_ports_.contains(nm) || clock_locals_.contains(nm)) {
            f.clk         = nm;
            const auto cp = std::format("clock_pin={}", nm);
            f.attr_clk    = cp;
            f.attr_all    = f.attr_all.empty() ? cp : std::format("{}, {}", cp, f.attr_all);
            break;
          }
        }
      }
    }
    f.vattr = f.attr_all;
    if (auto it = clock_locals_.find(f.clk); it != clock_locals_.end() && !it->second.enable.empty()) {
      f.adv = it->second.enable;
      // The valid bits run on the UNGATED Clock and move only when the pipe
      // advances, so reset and clear always empty them (a reset is active
      // whatever the clock gating), and a token taken while the pipe is
      // stalled leaves the last bit (emit_fluid_flops).
      if (!it->second.base.empty()) {
        f.vattr = std::format("clock_pin={}", it->second.base);
        if (const auto rest = f.attr_all.find(", "); rest != std::string::npos) {
          f.vattr += f.attr_all.substr(rest);
        }
      }
    }
  }

  [[nodiscard]] static bool is_top_stmt(const Ast* s) {
    return s->named && s->kind != K::comment && s->kind != K::lambda && s->kind != K::type_statement
           && s->kind != K::enum_assignment && s->kind != K::import_statement && s->kind != K::test_statement;
  }

  // The identifiers an expression or statement names (its reads, and the
  // targets it writes), never a type, an attribute name, a field name, a callee
  // or a named argument's port.
  void ident_nodes(const Ast* n, std::vector<const Ast*>& out) const {
    if (n == nullptr || !n->named) {
      return;
    }
    switch (n->kind) {
      case K::identifier    : out.push_back(n); return;
      case K::lambda        :
      case K::comment       :
      case K::type_cast     :
      case K::constant      :
      case K::attribute_list: return;
      case K::attribute_read: {
        // The handshake of a port (`r.[retry]`, `a.[valid]`) is a signal of
        // the current cycle, not a read of the payload: it ties a statement to
        // no stage (subtask G: `enable=!r.[retry]` of a gated pipe Clock).
        const Ast* arg = kid(n, F::f_argument);
        if (arg != nullptr && arg->kind == K::identifier && port_names_.contains(name_of(arg))) {
          bool handshake = true;
          for (const auto* al : n->kids) {
            if (al->kind == K::attribute_list) {
              for (const auto* nm : kids_of(al, F::f_name)) {
                const auto a = raw(nm);
                handshake    = handshake && (a == "valid" || a == "retry" || a == "fire");
              }
            }
          }
          if (handshake) {
            return;
          }
        }
        ident_nodes(arg, out);
        return;
      }
      case K::dot_expression:
        if (!n->kids.empty()) {
          ident_nodes(n->kids.front(), out);
        }
        return;
      case K::arg_assignment: ident_nodes(kid(n, F::f_rvalue), out); return;
      default               : break;
    }
    for (auto* k : n->kids) {
      if (k->field == F::f_type || k->field == F::f_decl || k->field == F::f_operator) {
        continue;
      }
      if (k->field == F::f_function && k->kind == K::identifier) {
        continue;
      }
      ident_nodes(k, out);
    }
  }

  void collect_state_names(const Ast* n) {
    if (n == nullptr || n->kind == K::lambda) {
      return;
    }
    if ((n->kind == K::assignment || n->kind == K::declaration_statement) && kid(n, F::f_decl) != nullptr) {
      const Ast* st = kid(kid(n, F::f_decl), F::f_storage);
      if (st != nullptr && st->kind == K::reg_decl && kid(kid(n, F::f_decl), F::f_fluid) == nullptr) {
        std::vector<const Ast*> roots;
        lvalue_roots(kid(n, F::f_lvalue), roots);
        for (const auto* r : roots) {
          state_names_.insert(name_of(r));
        }
      }
    }
    for (auto* k : n->kids) {
      collect_state_names(k);
    }
  }

  // The depth N of `fluid stage[N]`, 0 when it is not one literal count, -1
  // when it is above kMaxFluidStageDepth.
  [[nodiscard]] int stage_depth(const Ast* st) {
    const auto [mn, mx] = p_.parse_stage_slot(node(st));
    if (mn != mx || mn.empty() || !std::all_of(mn.begin(), mn.end(), [](char c) { return c >= '0' && c <= '9'; })) {
      return 0;
    }
    int        n   = 0;
    const auto res = std::from_chars(mn.data(), mn.data() + mn.size(), n);
    if (res.ec != std::errc{} || n > kMaxFluidStageDepth) {
      return -1;
    }
    return n;
  }

  // The attribute block of a fluid stage declaration (`t:T:[…]`, `t::[…]`), or null.
  [[nodiscard]] static const Ast* stage_attr_block(const Ast* lv) {
    if (lv == nullptr || lv->kind != K::typed_identifier) {
      return nullptr;
    }
    const Ast* tc = kid(lv, F::f_type);
    if (tc == nullptr || tc->kind != K::type_cast) {
      return nullptr;
    }
    for (const auto* k : tc->kids) {
      if (k->kind == K::attribute_sq) {
        return k;
      }
    }
    return nullptr;
  }

  // The fluid flop attributes of a declaration (see Ff); fluid_stage rejects
  // any other attribute.
  void stage_attrs(Ff& f, int idx) const {
    f.rst          = "___flrst";
    const Ast* blk = stage_attr_block(f.stmt == nullptr ? nullptr : kid(f.stmt, F::f_lvalue));
    if (blk == nullptr) {
      return;
    }
    std::vector<std::string> all;
    for (const auto* item : blk->kids) {
      if (item->kind != K::attribute_assignment) {
        continue;
      }
      const Ast* lv = kid(item, F::f_lvalue);
      const Ast* rv = kid(item, F::f_rvalue);
      if (lv == nullptr || rv == nullptr
          || std::find(kFluidStageAttrs.begin(), kFluidStageAttrs.end(), raw(lv)) == kFluidStageAttrs.end()) {
        continue;
      }
      all.push_back(raw(item));
      if (raw(lv) == "clock_pin") {
        f.attr_clk = raw(item);
      } else if (raw(lv) == "reset_pin") {
        f.rst = std::format("___flrst{}__{}", idx, raw(rv));
      }
    }
    for (const auto& a : all) {
      f.attr_all += f.attr_all.empty() ? a : std::format(", {}", a);
    }
  }

  [[nodiscard]] std::string lvalue_type_text(const Ast* lv) const {
    if (lv == nullptr || lv->kind != K::typed_identifier) {
      return {};
    }
    const Ast* tc = kid(lv, F::f_type);
    const Ast* ty = (tc != nullptr && tc->kind == K::type_cast) ? kid(tc, F::f_type) : tc;
    return ty == nullptr ? std::string{} : std::format(":{}", raw(ty));
  }

  // `t.[valid]` of a fluid stage reads the last fluid flop's q valid.
  void rewrite_ff_valid_reads(Ast* n) {
    for (auto*& k : n->kids) {
      if (k->kind == K::lambda) {
        continue;
      }
      if (k->kind == K::attribute_read && k->field != F::f_lvalue) {
        if (Ast* nm = single_attr(k); nm != nullptr && raw(nm) == "valid") {
          if (auto it = ff_by_name_.find(name_of(kid(k, F::f_argument))); it != ff_by_name_.end()) {
            auto* tmpl = synth(std::format("const ___flt = {}", fv(ffs_[it->second].last())), k);
            if (Ast* rv = kid(tmpl, F::f_rvalue); rv != nullptr) {
              rv->field = k->field;
              k         = rv;
              continue;
            }
          }
        }
      }
      rewrite_ff_valid_reads(k);
    }
  }

  // The stage of every top-level statement: the latest stage of what it reads
  // (a fluid stage t declared in stage s is read from stage s+N on, a fluid call
  // result from the stage of its arguments, a local from the stage that writes
  // it; registers are state, readable anywhere) and of what it writes (every
  // write of a local, an output or a register moves to the latest stage that
  // writes it). A fixed point: stages only grow.
  void assign_stages() {
    int cells = 0;
    collect_clock_locals();
    absl::flat_hash_map<std::string, std::string> local_decl_types;  // `const v:T = …` above the stage
    absl::flat_hash_map<std::string, std::string> call_out_types;    // r2: a fluid call result -> its output's type
    absl::flat_hash_map<std::string, std::string> imported_results;  // r2: a result of an imported fluid call -> the callee
    for (auto* s : code_->kids) {
      if (file_fluid_outs_ != nullptr && is_top_stmt(s) && is_fluid_decl_stmt(s) && !is_fluid_stage_stmt(s)) {
        const Ast* rv = kid(s, F::f_rvalue);
        const Ast* fn = rv != nullptr && rv->kind == K::function_call_expression ? kid(rv, F::f_function) : nullptr;
        const auto fname = fn != nullptr ? raw(fn).substr(0, raw(fn).find('<')) : std::string{};
        if (fn != nullptr && fname.find('.') != std::string::npos) {
          std::vector<std::pair<std::string, std::string>> pairs;
          binding_pairs(kid(s, F::f_lvalue), pairs);
          for (const auto& pr : pairs) {
            imported_results.insert_or_assign(pr.first, fname);
          }
        } else if (fn != nullptr) {
          if (const auto ci = file_fluid_outs_->find(name_of(fn)); ci != file_fluid_outs_->end()) {
            std::vector<std::pair<std::string, std::string>> pairs;
            binding_pairs(kid(s, F::f_lvalue), pairs);
            for (const auto& [local, field] : pairs) {
              for (const auto& [o, ty] : ci->second) {
                if ((field.empty() && ci->second.size() == 1) || o == field) {
                  if (!ty.empty()) {
                    call_out_types.insert_or_assign(local, ty);
                  }
                }
              }
            }
          }
        }
      }
      if (is_top_stmt(s) && !is_fluid_stage_stmt(s) && !is_pipe_stage_stmt(s)
          && (s->kind == K::assignment || s->kind == K::declaration_statement) && kid(s, F::f_decl) != nullptr) {
        // Subtask FM: a typed local types an untyped fluid stage storing it; an
        // untyped one holding a tuple literal leaves the stage without a type.
        const Ast* lv = kid(s, F::f_lvalue);
        const Ast* rv = kid(s, F::f_rvalue);
        if (lv != nullptr && lv->kind == K::typed_identifier) {
          if (const Ast* id = kid(lv, F::f_identifier); id != nullptr) {
            local_decl_types.insert_or_assign(name_of(id), lvalue_type_text(lv));
            tuple_locals_.erase(name_of(id));
          }
        } else if (lv != nullptr && lv->kind == K::identifier) {
          local_decl_types.erase(name_of(lv));
          if (rv != nullptr && is_tuple_literal(rv)) {
            tuple_locals_.insert(name_of(lv));
          } else {
            tuple_locals_.erase(name_of(lv));
          }
        }
      }
      if (!is_top_stmt(s) || (!is_fluid_stage_stmt(s) && !is_pipe_stage_stmt(s))) {
        continue;
      }
      std::vector<const Ast*> roots;
      lvalue_roots(kid(s, F::f_lvalue), roots);
      if (roots.size() != 1) {
        continue;  // fluid_stage reports it
      }
      Ff f;
      f.name  = name_of(roots.front());
      f.text  = raw(roots.front());
      f.first = cells;
      f.n     = std::max(1, stage_depth(kid(kid(s, F::f_decl), F::f_storage)));
      f.type  = lvalue_type_text(kid(s, F::f_lvalue));
      f.stmt  = s;
      f.pipe  = is_pipe_stage_stmt(s);
      if (const Ast* rv = kid(s, F::f_rvalue); f.type.empty() && !f.pipe && rv != nullptr && rv->kind == K::identifier) {
        // Subtask FM: an untyped fluid stage of an input port takes the port's
        // declared type (the same width and sign; a tuple payload needs one).
        if (auto it = cons_idx_.find(name_of(rv)); it != cons_idx_.end()) {
          f.type = cons_[it->second].type;
        } else if (auto lt = local_decl_types.find(name_of(rv)); lt != local_decl_types.end()) {
          f.type = lt->second;  // a typed local of the body
        } else if (auto fs = ff_by_name_.find(name_of(rv)); fs != ff_by_name_.end()) {
          f.type = ffs_[fs->second].type;  // an earlier fluid stage
        } else if (auto ct = call_out_types.find(name_of(rv)); ct != call_out_types.end()) {
          f.type = ct->second;  // r2: a fluid call result of a fluid lambda of this file
        } else if (auto ir = imported_results.find(name_of(rv)); ir != imported_results.end()) {
          // r2: the output types of an imported fluid lambda are not known
          // while this file lowers; its result may be a tuple.
          p_.report_error(node(rv),
                          "fluid-stage-tuple",
                          "type",
                          std::format("a `fluid stage` holding `{}`, a result of the imported fluid `{}`, needs a declared "
                                      "type: its fluid flops copy the payload whole, and that output's type is not known here",
                                      raw(rv),
                                      ir->second),
                          std::format("declare it: `fluid stage[N] {}:T = {}` with the output's type T", f.name, raw(rv)));
        }
      }
      stage_attrs(f, static_cast<int>(ffs_.size()));
      if (f.pipe) {
        pipe_clock(f, s);
      }
      cells += f.n;
      ff_by_name_.emplace(f.name, static_cast<int>(ffs_.size()));
      ffs_.push_back(std::move(f));
    }
    if (ffs_.empty()) {
      return;  // one stage: every statement in scope 0
    }
    collect_state_names(code_);
    name_fluid_flops();
    rewrite_ff_valid_reads(code_);
    // Without a cycle every stage is at most `cells` (the sum of every N); a
    // local written from the fluid stage that reads it grows without bound.
    for (int round = 0;; ++round) {
      bool                                  changed = false;
      absl::flat_hash_map<std::string, int> fs_min;
      absl::flat_hash_map<std::string, int> res_min;
      for (auto* s : code_->kids) {
        if (!is_top_stmt(s)) {
          continue;
        }
        const bool              fs = is_fluid_stage_stmt(s) || (is_pipe_stage_stmt(s) && ff_by_name_.contains(stage_name(s)));
        const bool              fc = !fs && is_fluid_decl_stmt(s);
        std::vector<const Ast*> rd;
        ident_nodes((fs || fc) ? kid(s, F::f_rvalue) : s, rd);
        int st = -1;
        for (const auto* r : rd) {
          const auto nm = name_of(r);
          if (auto it = fs_min.find(nm); it != fs_min.end()) {
            st = std::max(st, it->second);
          } else if (auto rt = res_min.find(nm); rt != res_min.end()) {
            st = std::max(st, rt->second);
          } else if (cons_idx_.contains(nm)) {
            st = std::max(st, 0);
          } else if (state_names_.contains(nm)) {
            // state: any stage reads it
          } else if (auto nt = name_stage_.find(nm); nt != name_stage_.end()) {
            st = std::max(st, nt->second);
          }
        }
        absl::flat_hash_set<std::string> wr;
        if (!fs && !fc) {
          collect_writes(s, wr);
          collect_decls(s, wr);
        }
        for (const auto& w : wr) {
          if (auto nt = name_stage_.find(w); nt != name_stage_.end()) {
            st = std::max(st, nt->second);
          }
        }
        stmt_stage_[s] = st;
        if (st > cells || round > (1 << 16)) {
          stage_cycle_error(s, wr, rd);
        }
        if (st >= 0) {
          for (const auto& w : wr) {
            auto [it, inserted] = name_stage_.try_emplace(w, st);
            if (inserted || it->second < st) {
              it->second = st;
              changed    = true;
            }
          }
        }
        std::vector<const Ast*> roots;
        lvalue_roots(kid(s, F::f_lvalue), roots);
        if (fs && roots.size() == 1) {
          const auto nm = name_of(roots.front());
          fs_min[nm]    = std::max(st, 0) + ffs_[ff_by_name_.at(nm)].n;
        }
        if (fc) {
          for (const auto* r : roots) {
            res_min[name_of(r)] = std::max(st, 0);
          }
        }
      }
      if (!changed) {
        break;
      }
    }
  }

  // The one name a stage declaration declares, or "".
  [[nodiscard]] std::string stage_name(const Ast* s) const {
    std::vector<const Ast*> roots;
    lvalue_roots(kid(s, F::f_lvalue), roots);
    return roots.size() == 1 ? name_of(roots.front()) : std::string{};
  }

  [[noreturn]] void stage_cycle_error(const Ast* s, const absl::flat_hash_set<std::string>& wr, const std::vector<const Ast*>& rd) {
    std::string nm;
    if (!wr.empty()) {
      nm = *std::min_element(wr.begin(), wr.end());
    } else {
      for (const auto* r : rd) {
        if (name_stage_.contains(name_of(r))) {
          nm = name_of(r);
          break;
        }
      }
    }
    p_.report_error(node(s),
                    "fluid-stage-cycle",
                    "type",
                    std::format("`{}` is written from a fluid stage that reads it: a value cannot feed its own fluid stage "
                                "(every write of a variable belongs to the latest stage that writes it)",
                                nm),
                    "give the later value its own name (`const y = t`), or keep the state in a `reg`, which every stage reads");
  }

  [[nodiscard]] int root_of(int stage) {
    while (static_cast<int>(stage_root_.size()) <= stage) {
      const int idx = static_cast<int>(scopes_.size());
      scopes_.push_back(Scope{.parent = -1});
      root_stage_[idx] = static_cast<int>(stage_root_.size());
      stage_root_.push_back(idx);
    }
    return stage_root_[stage];
  }

  [[nodiscard]] int stage_of_scope(int k) const {
    while (scopes_[k].parent >= 0) {
      k = scopes_[k].parent;
    }
    const auto it = root_stage_.find(k);
    return it == root_stage_.end() ? 0 : it->second;
  }

  // The root scope of a top-level statement's stage, after checking that it
  // reads no value of an earlier stage.
  [[nodiscard]] int top_scope(const Ast* s) {
    const auto              it = stmt_stage_.find(s);
    const int               st = it == stmt_stage_.end() ? 0 : std::max(it->second, 0);
    std::vector<const Ast*> rd;
    ident_nodes(s, rd);
    for (const auto* r : rd) {
      const auto nm = name_of(r);
      if (cons_idx_.contains(nm) || ff_by_name_.contains(nm) || state_names_.contains(nm)) {
        continue;
      }
      if (auto nt = name_stage_.find(nm); nt != name_stage_.end() && nt->second < st) {
        p_.report_error(
            node(r),
            "fluid-stage-cross",
            "type",
            std::format("`{}` is computed in stage {} of this fluid lambda and read in stage {}: a value crosses a "
                        "stage boundary only through a `fluid stage`",
                        nm,
                        nt->second,
                        st),
            std::format("compute it in stage {}, or store it too (`fluid stage[1] {}_s = {}`) and read that", st, nm, nm));
      }
    }
    return root_of(st);
  }

  // A token is consumed by one stage, and produced by one.
  void note_consumer(int i, int k, const Ast* at) {
    if (ffs_.empty()) {
      return;
    }
    auto&     c  = cons_[i];
    const int st = stage_of_scope(k);
    if (c.site == nullptr) {
      c.site = at;
    }
    if (c.stage < 0) {
      c.stage = st;
    } else if (c.stage != st) {
      p_.report_error(node(at),
                      "fluid-stage-split",
                      "type",
                      std::format("the fluid value `{}` is read in stage {} and in stage {}: a token is consumed by one stage",
                                  c.name,
                                  c.stage,
                                  st),
                      "read it in one stage (carry what a later stage needs in a `fluid stage`)");
    }
  }
  void note_producer(int j, int k, const Ast* at) {
    if (ffs_.empty()) {
      return;
    }
    auto&     o  = outs_[j];
    const int st = stage_of_scope(k);
    if (o.stage < 0) {
      o.stage = st;
    } else if (o.stage != st) {
      p_.report_error(node(at),
                      "fluid-stage-split",
                      "type",
                      std::format("the fluid output `{}` is written in stage {} and in stage {}: a token is produced by one stage",
                                  o.name,
                                  o.stage,
                                  st),
                      "write it in one stage");
    }
  }

  // The register attributes of a `fluid stage` or a pipe token: only those
  // its registers take (kFluidStageAttrs), and `reset_pin` names a signal.
  void stage_attr_checks(const Ast* lv) {
    if (const Ast* blk = stage_attr_block(lv); blk != nullptr) {
      for (const auto* item : blk->kids) {
        if (!item->named || item->kind == K::comment) {
          continue;
        }
        const Ast* alv = item->kind == K::attribute_assignment ? kid(item, F::f_lvalue) : item;
        if (item->kind == K::attribute_assignment && alv != nullptr && kid(item, F::f_rvalue) != nullptr
            && std::find(kFluidStageAttrs.begin(), kFluidStageAttrs.end(), raw(alv)) != kFluidStageAttrs.end()) {
          if (raw(alv) == "reset_pin"
              && (raw(kid(item, F::f_rvalue)) == "false" || kid(item, F::f_rvalue)->kind != K::identifier)) {
            p_.report_error(node(item),
                            "fluid-stage-attr",
                            "type",
                            "`reset_pin` of a `fluid stage` names a reset signal: its valid bits always reset (empty)",
                            "write `reset_pin=rst` with a `Reset` input of the lambda, or drop it for the implicit reset");
          }
          continue;
        }
        p_.report_error(node(item),
                        "fluid-stage-attr",
                        "type",
                        std::format("`{}` is not an attribute of a `fluid stage`: its fluid flops take only {}",
                                    raw(alv != nullptr ? alv : item),
                                    "`clock_pin`, `reset_pin`, `clear_pin` and `async`"),
                        "drop the attribute, or keep the value in a `reg` of your own");
      }
    }
  }

  // `fluid stage[N] t = e` in stage k: e is the din payload (`const ___ffd<first>`),
  // written like an output of the stage; t is the q payload, consumed like an
  // input by the stage that reads it.
  void fluid_stage(Ast* s, Ast* st, int k, int depth, std::vector<Ast*>& out) {
    if (scopes_[k].parent != -1 || depth != 0 || cur_else() >= 0) {
      p_.report_error(node(s),
                      "fluid-stage-conditional",
                      "type",
                      "a `fluid stage` must be at the top level of the fluid body (not inside an `if`, a loop, a `try` or a "
                      "`{ }` block): its fluid flops always exist and the handshake says when a token moves",
                      "move it to the top level; steer the token with an `if` in the stage that reads it");
    }
    stage_decl_checks(s, st);
    Ast*                    lv = kid(s, F::f_lvalue);
    std::vector<const Ast*> roots;
    lvalue_roots(lv, roots);
    Ast*       rv = kid(s, F::f_rvalue);
    const auto nm = name_of(roots.front());
    const auto fi = ff_by_name_.at(nm);
    const Ff&  ff = ffs_[fi];
    if (is_tuple_literal(rv) && ff.type.empty()) {
      // Subtask FM (Q7): a tuple payload is one token, its fluid flops copy it
      // whole; a tuple literal names no type for them.
      p_.report_error(node(rv),
                      "fluid-stage-tuple",
                      "type",
                      "a `fluid stage` holding a tuple literal needs a declared type: its fluid flops copy the tuple whole",
                      std::format("declare it: `fluid stage[N] {}:T = (…)` with a tuple type T", nm));
    } else if (rv->kind == K::identifier && tuple_locals_.contains(name_of(rv)) && ff.type.empty()) {
      p_.report_error(
          node(rv),
          "fluid-stage-tuple",
          "type",
          std::format("a `fluid stage` holding `{}`, an untyped tuple, needs a declared type: its fluid flops "
                      "copy the tuple whole",
                      raw(rv)),
          std::format("declare it: `fluid stage[N] {}:T = {}` (or `const {}:T = (…)`) with a tuple type T", nm, raw(rv), raw(rv)));
    }
    if (cons_idx_.contains(nm) || out_idx_.contains(nm)) {
      p_.report_error(node(roots.front()),
                      "fluid-stage-lvalue",
                      "type",
                      std::format("`{}` is already a fluid value of this lambda", nm),
                      "give the fluid stage its own name");
    }
    std::set<int> rd;
    scan(rv, rd);
    emit_read_flags(rd, k, s, out);
    // The din side: the stage's write of ___ffd<first>.
    const int j = static_cast<int>(outs_.size());
    outs_.push_back(
        Out{.name = nm, .text = nm, .rtext = flop_retry_text(ff, ff.first), .vlhs = std::format("___ffdv{}", ff.first)});
    auto* tmpl = synth(std::format("const ___ffd{}{} = 0", ff.first, ff.type), s);  // keeps a declared type
    Ast*  nd   = kid(tmpl, F::f_decl);
    Ast*  nlv  = kid(tmpl, F::f_lvalue);
    for (auto*& c : s->kids) {
      if (c->field == F::f_decl && nd != nullptr) {
        nd->field = F::f_decl;
        c         = nd;
      } else if (c == lv && nlv != nullptr) {
        nlv->field = F::f_lvalue;
        c          = nlv;
      }
    }
    out.push_back(s);
    note_producer(j, k, s);
    scopes_[k].wr.insert({j, -1, -1});
    out.push_back(synth(std::format("{} = true", flag_w(k, j, -1, -1)), s));
    // The q side: t reads the last fluid flop's q payload.
    out.push_back(synth(std::format("mut {}{} = {}", ff.text, ff.type, fq(ff.last())), s));
    cons_idx_.emplace(nm, static_cast<int>(cons_.size()));
    cons_.push_back(
        Cons{.name = nm, .text = ff.text, .ff = fi, .vtext = fv(ff.last()), .rlhs = std::format("___ffr{}", ff.last())});
  }

  // Subtask G (R7, docs 06d "pipe inside a fluid path"): `stage[N] r = p(…)`
  // in stage k of an inferred fluid body. The call starts an operation when the
  // stage commits: its start is written like an output of the stage (valid
  // `___ffdv<first>` = the inferred valid of that write; retry = the pipe is
  // stalled, `!adv`, when it runs on a gated Clock built in the body, else
  // never), and N valid bits (`___ffpv<m>`, Ff::pipe) carry the token to stage
  // k+N, where r is read like an input that cannot be held: a token the
  // stage leaves unread is lost. That is a compile error where the arrival
  // stage can wait on a signal the lambda does not control (a fluid input's
  // valid, a fluid output's retry) and the pipe never stalls (check_pipe_drop),
  // otherwise a run-time check (the `___fll_<r>` marker, an invalid-read site).
  // The call itself lowers as `const r = p(…)`: tolg times a pipe called from
  // an inferred fluid body as untimed (the fluid stage is the timing), checks
  // that N is its latency (the `___flp<N>_<r>` marker), and keeps
  // `fluid-pipe-call` for any other pipe call.
  void pipe_stage(Ast* s, Ast* st, int k, int depth, std::vector<Ast*>& out) {
    Ast*       lv      = kid(s, F::f_lvalue);
    Ast*       rv      = kid(s, F::f_rvalue);
    const auto nm      = stage_name(s);
    auto       it      = ff_by_name_.find(nm);
    // A builtin cast (`U16(a)`, `Bool(x)`) is no pipe (tolg claim_fluid_pipe_call
    // rejects any other non-pipe callee).
    const auto is_cast = [](std::string_view f) {
      return f == "Bool" || (f.size() > 1 && (f[0] == 'U' || f[0] == 'S') && std::all_of(f.begin() + 1, f.end(), [](char c) {
                               return c >= '0' && c <= '9';
                             }));
    };
    if (rv == nullptr || rv->kind != K::function_call_expression
        || (kid(rv, F::f_function) != nullptr && is_cast(raw(kid(rv, F::f_function))))) {
      p_.report_error(node(st),
                      "fluid-plain-stage",
                      "type",
                      "a plain `stage[N]` inside a `fluid` lambda calls a `pipe` (`stage[N] r = p(…)`): its registers cannot "
                      "hold a token the next stage retries",
                      "store a computed token in a `fluid stage[N]` (a retry-aware fluid register)");
    }
    // One name first: a tuple lvalue has no fluid stage entry (assign_stages
    // skips it), which the top-level check below would misreport.
    std::vector<const Ast*> roots;
    lvalue_roots(lv, roots);
    if (roots.size() != 1 || (lv->kind != K::identifier && lv->kind != K::typed_identifier)) {
      p_.report_error(node(lv != nullptr ? lv : s),
                      "fluid-stage-lvalue",
                      "type",
                      "a `stage` pipe call declares one name (`stage[3] r = p(…)`): the result token",
                      "bind the pipe result to one name");
    }
    if (scopes_[k].parent != -1 || depth != 0 || cur_else() >= 0 || it == ff_by_name_.end() || ffs_[it->second].stmt != s) {
      p_.report_error(node(s),
                      "fluid-stage-conditional",
                      "type",
                      "a `stage[N]` pipe call must be at the top level of the fluid body (not inside an `if`, a loop, a "
                      "`try` or a `{ }` block): its valid chain always exists and the stage commit says when an operation starts",
                      "move it to the top level; start an operation only for a valid operand (an operand that is `nil` starts "
                      "none)");
    }
    if (const int n = stage_depth(st); n < 1) {
      p_.report_error(node(st),
                      "fluid-stage-count",
                      "type",
                      n < 0 ? std::format("a `stage` depth in a fluid body is at most {}", kMaxFluidStageDepth)
                            : "a `stage` pipe call in a fluid body needs one literal depth, the pipe's latency (`stage[3] r = "
                              "p(…)`)",
                      "write the latency of the pipe as a literal");
    }
    stage_attr_checks(lv);
    if (const Ast* blk = stage_attr_block(lv); blk != nullptr) {
      for (const auto* item : blk->kids) {
        if (item->kind == K::attribute_assignment && kid(item, F::f_lvalue) != nullptr
            && raw(kid(item, F::f_lvalue)) == "clock_pin") {
          p_.report_error(node(item),
                          "fluid-stage-attr",
                          "type",
                          "`clock_pin` on a `stage` pipe call: the Clock of a pipe is bound at the call, and the valid bits "
                          "that carry its tokens follow it",
                          "bind the Clock at the call: `stage[N] r = p(…, clock=g)`");
        }
      }
    }
    if (cons_idx_.contains(nm) || out_idx_.contains(nm)) {
      p_.report_error(node(roots.front()),
                      "fluid-stage-lvalue",
                      "type",
                      std::format("`{}` is already a fluid value of this lambda", nm),
                      "give the pipe result its own name");
    }
    const auto fi = it->second;
    const Ff&  ff = ffs_[fi];
    // The valid chain: reset (and cleared) to empty, on the pipe's Clock, or
    // for a gated Clock built in the body on its ungated Clock, moving only
    // when the pipe advances (Ff::vattr, emit_fluid_flops). Declared here since
    // that Clock may be a local of the body.
    for (int m = ff.first; m <= ff.last(); ++m) {
      out.push_back(
          synth(std::format("reg {}{} = false", fv(m), ff.vattr.empty() ? std::string{} : std::format("::[{}]", ff.vattr)), s));
    }
    std::set<int> rd;
    scan(rv, rd);
    emit_read_flags(rd, k, s, out);
    if (!ff.adv.empty()) {
      out.push_back(synth(std::format("const ___ffa{}:Bool = {}", ff.first, ff.adv), s));
    }
    // An operation starts only for valid operands (decision R5: a `nil` value
    // is no token): every local the arguments name, other than a fluid value of
    // the stage (its valid is a wait, in the abort) or a Clock.
    std::string operands;
    {
      std::vector<const Ast*> ids;
      ident_nodes(kid(rv, F::f_argument), ids);
      absl::flat_hash_set<std::string> seen;
      for (const auto* id : ids) {
        const auto an = name_of(id);
        if (cons_idx_.contains(an) || port_names_.contains(an) || clock_locals_.contains(an) || !seen.insert(an).second) {
          continue;
        }
        operands += std::format("{}{}.[valid]", operands.empty() ? "" : " and ", raw(id));
      }
    }
    if (!operands.empty()) {
      out.push_back(synth(std::format("const ___ffo{}:Bool = {}", ff.first, operands), s));
    }
    // The start: an output of this stage, retried only while the pipe stalls.
    const int j = static_cast<int>(outs_.size());
    outs_.push_back(Out{.name  = nm,
                        .text  = nm,
                        .rtext = ff.adv.empty() ? std::string{"false"} : std::format("!___ffa{}", ff.first),
                        .vlhs  = std::format("___ffdv{}", ff.first),
                        .vand  = operands.empty() ? std::string{} : std::format("___ffo{}", ff.first)});
    // `const r:T = p(…)`: the pipe result, read by stage k+N.
    auto* tmpl = synth(std::format("const {}{} = 0", ff.text, ff.type), s);
    Ast*  nd   = kid(tmpl, F::f_decl);
    Ast*  nlv  = kid(tmpl, F::f_lvalue);
    for (auto*& c : s->kids) {
      if (c->field == F::f_decl && nd != nullptr) {
        nd->field = F::f_decl;
        c         = nd;
      } else if (c == lv && nlv != nullptr) {
        nlv->field = F::f_lvalue;
        c          = nlv;
      }
    }
    out.push_back(s);
    out.push_back(synth(std::format("mut {} = {}", prefixed_name(std::format("___flp{}_", ff.n), nm), ff.text), s));
    note_producer(j, k, s);
    scopes_[k].wr.insert({j, -1, -1});
    out.push_back(synth(std::format("{} = true", flag_w(k, j, -1, -1)), s));
    cons_idx_.emplace(nm, static_cast<int>(cons_.size()));
    cons_.push_back(Cons{.name  = nm,
                         .text  = ff.text,
                         .ff    = fi,
                         .vtext = fv(ff.last()),
                         .rlhs  = std::format("___ffr{}", ff.last()),
                         .pipe  = true});
  }

  // Subtask G: a pipe token the arrival stage can provably leave unread. With a
  // pipe that never stalls (no gated Clock built in the body), the token is
  // lost when it is never read, or when the stage that reads it may wait on a
  // signal the lambda does not control: a fluid input's valid or a fluid
  // output's retry (in the stage's own scope, outside any `try`). Anything
  // else (a fluid call result, a fluid stage, a try) is checked at run time.
  void check_pipe_drop() {
    // What makes a stage wait, once per root scope (not once per token): the
    // first waiting output, and the first two waiting inputs (one of them may
    // be the token's own).
    struct Root_cause {
      std::string wr;
      int         rd1 = -1;
      int         rd2 = -1;
    };
    absl::flat_hash_map<int, Root_cause> root_causes;
    const auto                           cause_of = [&](int root) -> const Root_cause& {
      auto [rit, fresh] = root_causes.try_emplace(root);
      if (fresh) {
        auto& rc = rit->second;
        for (const auto& [j, fld, e] : scopes_[root].wr) {
          if (e < 0 && outs_[j].vlhs.empty()) {
            rc.wr = std::format("when `{}` is retried", outs_[j].name);
            break;
          }
        }
        for (const auto& [i, e] : scopes_[root].rd) {
          if (e < 0 && cons_[i].ff < 0 && !cons_[i].result) {
            if (rc.rd1 < 0) {
              rc.rd1 = i;
            } else {
              rc.rd2 = i;
              break;
            }
          }
        }
      }
      return rit->second;
    };
    for (const auto& f : ffs_) {
      if (!f.pipe || f.stmt == nullptr) {
        continue;
      }
      const auto ci = cons_idx_.find(f.name);
      if (ci == cons_idx_.end()) {
        continue;
      }
      const auto& c = cons_[ci->second];
      if (!c.read && !c.fwd) {
        p_.report_error(node(f.stmt),
                        "fluid-pipe-drop",
                        "type",
                        std::format("the `pipe` result `{}` is never read: a pipe cannot hold its result, so every token it "
                                    "carries is lost",
                                    f.name),
                        std::format("read `{}` in the stage it arrives in, or drop the call", f.name));
      }
      if (!f.adv.empty() || c.stage < 0 || c.stage >= static_cast<int>(stage_root_.size())) {
        continue;
      }
      const int   root = stage_root_[c.stage];
      const auto& rc    = cause_of(root);
      std::string cause = rc.wr;
      if (cause.empty()) {
        const int wi = rc.rd1 != ci->second ? rc.rd1 : rc.rd2;
        if (wi >= 0) {
          cause = std::format("when `{}` is not valid", cons_[wi].name);
        }
      }
      if (cause.empty()) {
        continue;
      }
      p_.report_error(node(c.site != nullptr ? c.site : f.stmt),
                      "fluid-pipe-drop",
                      "type",
                      std::format("{} the stage waits and the token in `{}` is lost: a `pipe` result cannot wait (its "
                                  "pipe keeps moving)",
                                  cause,
                                  f.name),
                      "stall the pipe with a gated Clock (`const g = Clock(clock_pin=clock, enable=e)`, then "
                      "`stage[N] r = p(…, clock=g)` and hold its inputs while `!e`), or start an operation only when its "
                      "result is sure to be accepted (store it in a `fluid stage` whose space you reserve)");
    }
  }

  // Subtask G: the run-time residue of check_pipe_drop: `mut ___fll_<r>`
  // holds "a token of r arrived and was not taken" (the token's valid, the
  // retry its stage answers, and the pipe advancing); tolg lowers it as an
  // invalid-read site (a simulation error, `validcheck=false` opts out).
  void emit_pipe_lost_checks() {
    for (const auto& f : ffs_) {
      if (!f.pipe) {
        continue;
      }
      const auto ci = cons_idx_.find(f.name);
      if (ci == cons_idx_.end()) {
        continue;
      }
      const auto& c    = cons_[ci->second];
      std::string lost = std::format("{} and ___ffr{}", fv(f.last()), f.last());
      if (!f.adv.empty()) {
        lost += std::format(" and ___ffa{}", f.first);
      }
      tail_.push_back(
          synth(std::format("mut {} = {}", prefixed_name("___fll_", f.name), lost), c.site != nullptr ? c.site : f.stmt));
    }
  }

  // A fluid stage handed whole to a fluid call: it is a fluid name (its
  // `___flb_` marker) whose valid is the last fluid flop's q valid (its
  // `___flv_` marker); the call's retry is read back after it
  // (emit_header_footer).
  void emit_ff_handoffs(Ast* rv, const Ast* use, std::vector<Ast*>& out) {
    Ast* args = kid(rv, F::f_argument);
    if (args == nullptr) {
      return;
    }
    for (auto* item : args->kids) {
      if (!item->named || item->kind == K::comment) {
        continue;
      }
      Ast* val = item->kind == K::arg_assignment ? kid(item, F::f_rvalue) : item;
      if (val == nullptr || val->kind != K::identifier) {
        continue;
      }
      auto it = cons_idx_.find(name_of(val));
      if (it == cons_idx_.end() || cons_[it->second].ff < 0 || !cons_[it->second].fwd) {
        continue;
      }
      auto& c = cons_[it->second];
      if (c.site == nullptr) {
        c.site = use;  // a pipe token's lost check points at the call that takes it
      }
      out.push_back(synth(std::format("mut {} = true", marker_name(c.name)), use));
      out.push_back(synth(std::format("mut {} = {}", valid_marker_name(c.name), c.vtext), use));
    }
  }

  // The fluid flop registers (the header).
  void emit_fluid_flop_decls(std::vector<Ast*>& head) {
    if (ffs_.empty()) {
      return;
    }
    // The unit's reset (0 without one; tolg finalize_wires drives it): a fluid
    // flop retries its input while reset is high, as fflop.v does.
    // A declaration's `reset_pin=` gives its fluid flops their own reset wire
    // (`___flrst<i>__<pin>`, also driven by tolg).
    absl::flat_hash_set<std::string> rsts;
    for (const auto& f : ffs_) {
      if (!f.pipe && rsts.insert(f.rst).second) {
        head.push_back(synth(std::format("wire {}:Bool", f.rst), code_));
      }
    }
    // `:T:[attrs]`, `:T`, `::[attrs]` or nothing.
    const auto decl = [](const std::string& type, const std::string& attrs) {
      if (attrs.empty()) {
        return type;
      }
      return type.empty() ? std::format("::[{}]", attrs) : std::format("{}:[{}]", type, attrs);
    };
    for (const auto& f : ffs_) {
      const Ast* at = f.stmt != nullptr ? f.stmt : code_;  // diagnostics on the user's declaration
      if (f.pipe) {
        continue;  // its valid chain is declared where the call is (pipe_stage): its Clock may be a local
      }
      if (fflop_cell(f)) {
        // The fluid flop is an instance (emit_fluid_flops): its q, q valid
        // and dinRetry come back on wires.
        for (int m = f.first; m <= f.last(); ++m) {
          head.push_back(synth(std::format("wire {}{} = nil", fq(m), f.type), at));
          head.push_back(synth(std::format("wire {}:Bool = nil", fv(m)), at));
          head.push_back(synth(std::format("wire {}:Bool = nil", fsv(m)), at));
        }
        continue;
      }
      for (int m = f.first; m <= f.last(); ++m) {
        head.push_back(synth(std::format("reg {}{} = nil", fq(m), decl(f.type, f.attr_clk)), at));
        head.push_back(synth(std::format("reg {}{} = nil", fsq(m), decl(f.type, f.attr_clk)), at));
        head.push_back(synth(std::format("reg {}{} = false", fsv(m), decl("", f.attr_all)), at));
        head.push_back(synth(std::format("reg {}{} = false", fv(m), decl("", f.attr_all)), at));
      }
    }
  }

  // The register names of fluid flop cell m: `___ff<role><m>`, and when the
  // body does not use it, `__<label>` after it, the name the flop gets in the
  // netlist (tolg fluid_flop_label: `t_q`, `t_valid`, `t_shadow`,
  // `t_shadow_valid`; `t_s<i>_…` for flop i of a `fluid stage[N]`).
  std::vector<std::array<std::string, 4>> cell_names_;  // [q, shadow, shadow valid, valid]
  [[nodiscard]] const std::string&        fq(int m) const { return cell_names_[m][0]; }
  [[nodiscard]] const std::string&        fsq(int m) const { return cell_names_[m][1]; }
  [[nodiscard]] const std::string&        fsv(int m) const { return cell_names_[m][2]; }
  [[nodiscard]] const std::string&        fv(int m) const { return cell_names_[m][3]; }
  // fflop.v's dinRetry of fluid flop cell m: its shadow is full, or its reset
  // is high. A clear empties both entries but never retries the producer
  // (owner ruling R-B, 2026-11-29: a token presented in the clear cycle is
  // dropped, exactly as fflop.v does).
  [[nodiscard]] std::string flop_retry_text(const Ff& f, int m) const { return std::format("({} or {})", fsv(m), f.rst); }

  void name_fluid_flops() {
    absl::flat_hash_set<std::string> taken(port_names_.begin(), port_names_.end());  // Clock/Reset/Clear ports too
    collect_decls(code_, taken);
    for (const auto& c : cons_) {
      taken.insert(c.name);
    }
    for (const auto& o : outs_) {
      taken.insert(o.name);
    }
    for (const auto& f : ffs_) {
      taken.insert(f.name);
    }
    const auto plain = [](std::string_view nm) {
      return !nm.empty() && std::all_of(nm.begin(), nm.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
      });
    };
    constexpr std::array<std::string_view, 4> roles{"q", "sq", "sv", "v"};
    constexpr std::array<std::string_view, 4> suffix{"_q", "_shadow", "_shadow_valid", "_valid"};
    for (const auto& f : ffs_) {
      for (int m = f.first; m <= f.last(); ++m) {
        const auto                 p = f.n == 1 ? f.name : std::format("{}_s{}", f.name, m - f.first);
        std::array<std::string, 4> names;
        if (f.pipe) {
          // A pipe token's cell is one valid bit (the pipe holds the payload).
          names[3]        = std::format("___ffpv{}", m);
          const auto want = std::format("{}_valid", p);
          if (plain(want) && !taken.contains(want)) {
            taken.insert(want);
            names[3] += "__" + want;
          }
          cell_names_.push_back(std::move(names));
          continue;
        }
        for (size_t r = 0; r < roles.size(); ++r) {
          names[r]        = std::format("___ff{}{}", roles[r], m);
          const auto want = std::format("{}{}", p, suffix[r]);
          if (plain(want) && !taken.contains(want)) {
            taken.insert(want);
            names[r] += "__" + want;
          }
        }
        cell_names_.push_back(std::move(names));
      }
    }
  }

  // A fluid stage lowered to fflop.v mod instances (`fflop=true`): it needs
  // its payload type (the wires carry it) and no register attribute (the
  // instance takes the unit's implicit clock and reset).
  [[nodiscard]] bool fflop_cell(const Ff& f) const {
    // clock_pin / reset_pin / clear_pin bind the mod's clock / reset / clear
    // at the call (fflop_binds); async goes on the mod's two valids.
    return fflop_cells_ && !f.pipe && !f.type.empty();
  }
  // The value of attribute `key` in a stage's register attributes, or empty.
  [[nodiscard]] static std::string fflop_attr(const Ff& f, std::string_view key) {
    size_t i = 0;
    while (i < f.attr_all.size()) {
      size_t end = f.attr_all.find(',', i);
      if (end == std::string::npos) {
        end = f.attr_all.size();
      }
      auto item = std::string_view{f.attr_all}.substr(i, end - i);
      i         = end + 1;
      while (!item.empty() && item.front() == ' ') {
        item.remove_prefix(1);
      }
      if (const auto eq = item.find('='); eq != std::string_view::npos && item.substr(0, eq) == key) {
        auto v = item.substr(eq + 1);
        while (!v.empty() && v.back() == ' ') {
          v.remove_suffix(1);
        }
        return std::string{v};
      }
    }
    return {};
  }
  // `clock_pin=c, reset_pin=r` of a stage -> `, clock=c, reset=r` call binds.
  [[nodiscard]] static std::string fflop_binds(const Ff& f) {
    std::string out;
    if (const auto v = fflop_attr(f, "clock_pin"); !v.empty()) {
      out += std::format(", clock={}", v);
    }
    if (const auto v = fflop_attr(f, "reset_pin"); !v.empty()) {
      out += std::format(", reset={}", v);
    }
    if (const auto v = fflop_attr(f, "clear_pin"); !v.empty()) {
      out += std::format(", clear={}", v);
    }
    return out;
  }

  // The fflop.v mod a fluid flop instance calls (file scope, one per stage
  // label): exactly fflop.v USE_SELF_W2R1, both payload entries loaded every
  // cycle they are free, as the Fflop cell defines it (graph/fflop.hpp). Its
  // registers carry fflop.v's names (q, shadowq, shadowValid, priv_qValidla2),
  // so they pair by name with a Verilog fflop instance.
  std::string fflop_mod(const Ff& f, int m) {
    const auto plain = [](std::string_view w) {
      return !w.empty() && std::all_of(w.begin(), w.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
      });
    };
    std::string base = "___fflop";
    for (const auto& ln : lambda_names_) {
      base += plain(ln) ? std::format("_{}", ln) : std::string{};
    }
    const auto label = f.n == 1 ? f.name : std::format("{}_s{}", f.name, m - f.first);
    base += plain(label) ? std::format("_{}", label) : std::string{};
    std::string fname = base;
    for (int i = 1; p_.fluid_stage_lambdas_.contains(fname); ++i) {
      fname = std::format("{}_{}", base, i);
    }
    p_.fluid_stage_lambdas_.insert(fname);
    // At file scope: local type aliases are spelled out, and a generic of the
    // enclosing lambda or a local const the type names becomes the mod's own
    // generic, bound by name at the call (fflop_targs_).
    const auto               t    = spell_local_types(f.type);
    std::vector<std::string> gens = generics_in(t);
    for (const auto& [pos, w] : type_words(t)) {
      if (local_consts_.contains(w) && std::find(gens.begin(), gens.end(), w) == gens.end()) {
        gens.push_back(w);
      }
    }
    std::string gdecl;
    fflop_targs_.clear();
    for (const auto& g : gens) {
      gdecl += std::format("{}{}", gdecl.empty() ? "<" : ", ", g);
      fflop_targs_ += std::format("{}{}={}", fflop_targs_.empty() ? "<" : ", ", g, g);
    }
    if (!gens.empty()) {
      gdecl += ">";
      fflop_targs_ += ">";
    }
    // A clear_pin binds a declared clear (false: none), async goes on the valids.
    const std::string clear_port = fflop_attr(f, "clear_pin").empty() ? std::string{} : std::string{", clear:Clear"};
    const std::string vattr      = fflop_attr(f, "async") == "true" ? std::string{":[async=true]"} : std::string{};
    // `lhd sim --set sim.fluid.jitter=P` (subtask I): a simulation-only random
    // hold. With probability P% a cycle (an xorshift32 per mod, seeded from
    // lhd.seed and the mod's name) the flop withholds its token: qValid is low
    // to the consumer and the flop resends inside (c1), exactly as if the
    // consumer had retried a token it never saw; dinRetry stays fflop.v's, so
    // the shadow takes the producer's token as for any retry. A token already
    // presented and retried in the previous cycle is never withdrawn
    // (jitter_shown), so the flop still keeps a presented token on its output
    // until it fires. Legal fluid behaviour: only the latency grows.
    if (const auto jit = Prp2lnast::sim_fluid_jitter(); jit.percent > 0) {
      const auto thresh = static_cast<uint32_t>((uint64_t{jit.percent} * 65536) / 100);
      const auto jtext  = std::format(
          "mod {}{}::[timecheck=false, validcheck=false](fflop_din{}, fflop_din_valid:Bool, fflop_q_retry:Bool, reset:Reset{}) -> "
          "(fflop_dout{}@[], fflop_dout_valid:Bool@[], fflop_din_retry:Bool@[]) {{\n"
          "  reg q{} = nil\n  reg shadowq{} = nil\n  reg shadowValid:Bool{} = false\n  reg priv_qValidla2:Bool{} = false\n"
          "  reg jitter_lfsr:U32 = {}\n  reg jitter_shown:Bool = false\n"
          "  const qo{} = q\n  const sqo{} = shadowq\n  const svo = shadowValid\n  const qvo = priv_qValidla2\n"
          "  const jl = jitter_lfsr\n  const jhold = jl#[0..<16] < {} and !jitter_shown\n"
          "  const c1 = qvo and (fflop_q_retry or jhold)\n  const c2 = fflop_din_valid or svo\n"
          "  fflop_dout = qo\n  fflop_dout_valid = qvo and !jhold\n  fflop_din_retry = svo or reset\n"
          "  if !c1 {{\n    q = if svo {{ sqo }} else {{ fflop_din }}\n  }}\n"
          "  if !svo {{\n    shadowq = fflop_din\n  }}\n"
          "  shadowValid = c1 and c2\n  priv_qValidla2 = c1 or c2\n"
          "  jitter_shown = qvo and !jhold and fflop_q_retry\n"
          "  const jt1 = jl ^ (jl << 13)\n  const jx1 = jt1#[0..<32]\n  const jx2 = jx1 ^ (jx1 >> 17)\n"
          "  const jt3 = jx2 ^ (jx2 << 5)\n  jitter_lfsr = jt3#[0..<32]\n}}",
          fname, gdecl, t, clear_port, t, t, t, vattr, vattr, fflop_jitter_seed(fname, jit.seed), t, t, thresh);
      p_.top_prelude_.push_back(synth(jtext, f.stmt != nullptr ? f.stmt : code_));
      return fname;
    }
    const auto  text = std::format(
        "mod {}{}::[timecheck=false, validcheck=false](fflop_din{}, fflop_din_valid:Bool, fflop_q_retry:Bool, reset:Reset{}) -> "
        "(fflop_dout{}@[], fflop_dout_valid:Bool@[], fflop_din_retry:Bool@[]) {{\n"
        "  reg q{} = nil\n  reg shadowq{} = nil\n  reg shadowValid:Bool{} = false\n  reg priv_qValidla2:Bool{} = false\n"
        "  const qo{} = q\n  const sqo{} = shadowq\n  const svo = shadowValid\n  const qvo = priv_qValidla2\n"
        "  const c1 = qvo and fflop_q_retry\n  const c2 = fflop_din_valid or svo\n"
        "  fflop_dout = qo\n  fflop_dout_valid = qvo\n  fflop_din_retry = svo or reset\n"
        "  if !c1 {{\n    q = if svo {{ sqo }} else {{ fflop_din }}\n  }}\n"
        "  if !svo {{\n    shadowq = fflop_din\n  }}\n"
        "  shadowValid = c1 and c2\n  priv_qValidla2 = c1 or c2\n}}",
        fname, gdecl, t, clear_port, t, t, t, vattr, vattr, t, t);
    p_.top_prelude_.push_back(synth(text, f.stmt != nullptr ? f.stmt : code_));
    return fname;
  }

  // The fluid flop next-state logic (fflop.v, USE_SELF_W2R1), after every valid
  // and retry is known. Every register value is read into a const before any
  // register is written; tolg never gates a `___ff` register by a stage commit.
  // A register written in a later stage updates under that stage's commit
  // (`mut ___flc_<reg>`, read by tolg instead of `___fl0_commit`).
  void emit_fluid_flops() {
    if (ffs_.empty()) {
      return;
    }
    std::vector<Ast*> writes;
    for (const auto& f : ffs_) {
      if (f.pipe) {
        // The valid chain moves every cycle of the pipe's clock: a token
        // started in stage s (`___ffdv<first>`) is valid at stage s+N. With a
        // gated Clock built in the body the bits run on the ungated Clock
        // (Ff::vattr) and move only when the pipe advances (`___ffa`); while
        // it is stalled they hold, except that a token the arrival stage takes
        // (`!___ffr<last>`) leaves the last bit: the pipe's frozen output is
        // presented once, never twice.
        for (int m = f.first; m <= f.last(); ++m) {
          tail_.push_back(
              synth(std::format("const ___ffpi{} = {}", m, m == f.first ? std::format("___ffdv{}", m) : fv(m - 1)), code_));
          if (f.adv.empty()) {
            writes.push_back(synth(std::format("{} = ___ffpi{}", fv(m), m), code_));
            continue;
          }
          tail_.push_back(synth(
              std::format("const ___ffph{} = {}{}", m, fv(m), m == f.last() ? std::format(" and ___ffr{}", m) : std::string{}),
              code_));
          writes.push_back(
              synth(std::format("{} = if ___ffa{} {{ ___ffpi{} }} else {{ ___ffph{} }}", fv(m), f.first, m, m), code_));
        }
        continue;
      }
      if (fflop_cell(f)) {
        for (int m = f.first; m <= f.last(); ++m) {
          const auto din   = m == f.first ? std::format("___ffd{}", m) : fq(m - 1);
          const auto dinv  = m == f.first ? std::format("___ffdv{}", m) : fv(m - 1);
          const auto qret  = m == f.last() ? std::format("___ffr{}", m) : flop_retry_text(f, m + 1);
          const auto mname = fflop_mod(f, m);
          const auto label = f.n == 1 ? f.name : std::format("{}_s{}", f.name, m - f.first);
          tail_.push_back(synth(std::format("const ___ffi{}{} = {}", m, f.type, din), code_));
          // A generic call takes no `::[name=…]` (the grammar has no spelling
          // for both); its instance keeps the default name.
          const auto call = fflop_targs_.empty() ? std::format("{}::[name={}]", mname, label) : mname + fflop_targs_;
          tail_.push_back(synth(std::format("const ___ffo{} = {}(fflop_din=___ffi{}, fflop_din_valid={}, fflop_q_retry={}{})",
                                            m, call, m, dinv, qret, fflop_binds(f)),
                                code_));
          writes.push_back(synth(std::format("{} = ___ffo{}.fflop_dout", fq(m), m), code_));
          writes.push_back(synth(std::format("{} = ___ffo{}.fflop_dout_valid", fv(m), m), code_));
          writes.push_back(synth(std::format("{} = ___ffo{}.fflop_din_retry", fsv(m), m), code_));
        }
        continue;
      }
      for (int m = f.first; m <= f.last(); ++m) {
        const auto din  = m == f.first ? std::format("___ffd{}", m) : fq(m - 1);
        const auto dinv = m == f.first ? std::format("___ffdv{}", m) : fv(m - 1);
        const auto qret = m == f.last() ? std::format("___ffr{}", m) : flop_retry_text(f, m + 1);
        // Typed like the payload registers (a tuple payload is copied whole).
        tail_.push_back(synth(std::format("const ___ffi{}{} = {}", m, f.type, din), code_));
        tail_.push_back(synth(std::format("const ___ffsqv{}{} = {}", m, f.type, fsq(m)), code_));
        tail_.push_back(synth(std::format("const ___ffc1_{} = {} and {}", m, fv(m), qret), code_));
        tail_.push_back(synth(std::format("const ___ffc2_{} = {} or {}", m, dinv, fsv(m)), code_));
        tail_.push_back(synth(std::format("const ___ffse{} = !{}", m, fsv(m)), code_));
        // Subtask H: each payload register loads only when it will hold a
        // token next cycle (fflop.v loads it every cycle it is not resending):
        // the main entry when it is not resending and a token is pending
        // (c2), the shadow when it captures a token the retry turns back
        // (c1 and c2 while it is empty). Their valids are fflop.v's.
        writes.push_back(
            synth(std::format("if !___ffc1_{} and ___ffc2_{} {{\n{} = if ___ffse{} {{ ___ffi{} }} else {{ ___ffsqv{} }}\n}}",
                              m,
                              m,
                              fq(m),
                              m,
                              m,
                              m),
                  code_));
        writes.push_back(
            synth(std::format("if ___ffse{} and ___ffc1_{} and ___ffc2_{} {{\n{} = ___ffi{}\n}}", m, m, m, fsq(m), m), code_));
        writes.push_back(synth(std::format("{} = ___ffc1_{} and ___ffc2_{}", fsv(m), m, m), code_));
        writes.push_back(synth(std::format("{} = ___ffc1_{} or ___ffc2_{}", fv(m), m, m), code_));
      }
    }
    tail_.insert(tail_.end(), writes.begin(), writes.end());
    std::vector<std::string> later(regs_.begin(), regs_.end());
    std::sort(later.begin(), later.end());
    for (const auto& r : later) {
      const auto it = name_stage_.find(r);
      if (it == name_stage_.end() || it->second <= 0) {
        continue;
      }
      tail_.push_back(synth(std::format("mut {} = {}", commit_marker_name(r), commit_text(root_of(it->second))), code_));
    }
  }

  // `mut ___flv_<name>`: the valid tolg presents for a fluid stage handed to a
  // fluid call (instead of the A valid of the name, which would track the
  // fluid flop's payload register as an empty register).
  [[nodiscard]] static std::string valid_marker_name(std::string_view nm) { return prefixed_name("___flv_", nm); }

  [[nodiscard]] static std::string commit_marker_name(std::string_view nm) { return prefixed_name("___flc_", nm); }

  // ── try ──────────────────────────────────────────────────────────────────
  void expand_try(Ast* s, int k, int depth, std::vector<Ast*>& out) {
    Ast*      t  = kid(s, F::f_code);
    Ast*      e  = kid(s, F::f_else_code);
    const int kt = static_cast<int>(scopes_.size());
    scopes_.push_back(Scope{.parent = k});
    else_parent_[kt] = cur_else();
    // The names the body writes: indexed once for the whole fluid body
    // (index_try_writes), so a nested try does not re-walk its parent's body.
    absl::flat_hash_set<std::string>        local_writes;
    const absl::flat_hash_set<std::string>* writes_p = &local_writes;
    if (const auto wt = try_writes_.find(static_cast<const Ast*>(s)); wt != try_writes_.end()) {
      writes_p = &wt->second;
    } else {
      collect_writes(t, local_writes);
    }
    const auto& writes = *writes_p;
    try_entry_outs_.push_back(write_seq_);
    try_entry_regs_.push_back(write_seq_);
    try_decls_.emplace_back();
    try_ov_.emplace_back();
    try_mem_writes_.emplace_back();
    if (t != nullptr) {
      walk_block(t, kt, depth + 1);
    }
    auto decls = std::move(try_decls_.back());
    auto ovs   = std::move(try_ov_.back());
    try_decls_.pop_back();
    try_entry_outs_.pop_back();
    try_entry_regs_.pop_back();
    try_ov_.pop_back();
    closed_try_mem_.insert(try_mem_writes_.back().begin(), try_mem_writes_.back().end());
    try_mem_writes_.pop_back();
    if (!try_ov_.empty()) {
      try_ov_.back().insert(ovs.begin(), ovs.end());
    }
    if (!try_decls_.empty()) {
      try_decls_.back().insert(decls.begin(), decls.end());  // an inner try's locals are the outer try's too
    }
    // Values the try body writes that outlive it are restored when it aborts.
    std::vector<std::pair<std::string, std::string>> snaps;  // (name text, snapshot)
    std::set<std::string>                            names(ovs.begin(), ovs.end());
    for (const auto& w : writes) {
      if (decls.contains(w) || out_idx_.contains(w) || cons_idx_.contains(w) || mem_regs_.contains(w) || arrays_.contains(w)
          || wires_.contains(w)) {
        continue;  // a wire has no state to restore, a memory/array write is isolated (stmt)
      }
      names.insert(w);
    }
    for (const auto& nm : names) {
      const auto snap = std::format("___fls{}", snap_++);
      snaps.emplace_back(nm, snap);
      out.push_back(synth(std::format("const {} = {}", snap, nm), s));
    }
    if (t != nullptr) {
      t->field = F::none;
      out.push_back(t);
    }
    const auto abort = std::format("___fl{}_abort", kt);
    out.push_back(synth(std::format("const {} = {}", abort, abort_text(kt)), s));
    for (const auto& [nm, snap] : snaps) {
      out.push_back(synth(std::format("if {} {{\n{} = {}\n}}", abort, nm, snap), s));
    }
    if (e != nullptr) {
      else_stack_.push_back(kt);
      else_cond_.push_back(0);
      walk_block(e, k, depth + 1);
      else_cond_.pop_back();
      else_stack_.pop_back();
      auto* w = synth(std::format("if {} {{\n}}", abort), e);
      for (auto*& c : w->kids) {
        if (c->field == F::f_code) {
          e->field = F::f_code;
          c        = e;
        }
      }
      out.push_back(w);
    }
  }

  // ── equations ────────────────────────────────────────────────────────────
  // The abort of scope k as the stage sees it (the flags hold their real path
  // conditions, else arms included).
  [[nodiscard]] std::string abort_text(int k) const {
    std::string t;
    for (const auto& [i, e] : scopes_[k].rd) {
      t += std::format("{}({} and !{})", t.empty() ? "" : " or ", flag_r(k, i, e), cons_valid(i));
    }
    for (const auto& [j, f, e] : scopes_[k].wr) {
      t += std::format("{}({} and {})", t.empty() ? "" : " or ", flag_w(k, j, f, e), out_retry(j));
    }
    // A clear is not an abort cause (owner ruling R-B, 2026-11-29, which
    // reverted the cleanup round's item 13): a token taken in the clear cycle
    // is dropped with the state the clear empties, exactly as fflop.v drops one.
    return t.empty() ? std::string{"false"} : t;
  }

  [[nodiscard]] std::string commit_text(int k) const {
    std::string t;
    for (int j = k; j >= 0; j = scopes_[j].parent) {
      const auto a = abort_text(j);
      if (a == "false") {
        continue;
      }
      t += std::format("{}!({})", t.empty() ? "" : " and ", a);
    }
    return t.empty() ? std::string{"true"} : t;
  }

  // An excluded port `jx` (decision Q9: the two wires of a port never depend
  // on each other): jx >= 0 is output jx, whose retry is taken as false;
  // jx <= -2 is input -jx-2, whose valid is taken as true (subtask M: an
  // input's own missing valid is not an abort cause for its own retry).
  [[nodiscard]] static int  in_excl(int i) { return -i - 2; }
  [[nodiscard]] static bool skips_in(int jx, int i) { return jx <= -2 && i == -jx - 2; }
  [[nodiscard]] static bool skips_out(int jx, int j) { return jx >= 0 && j == jx; }

  // The same with output jx's retry taken as false everywhere (decision Q9 /
  // Semantic cleanups: an output's valid never depends on its own retry), or
  // with input -jx-2's valid taken as true (its retry, subtask M). A
  // flag set in the else arm of try e is (path and abort_e and the aborts of
  // the else arms around e); with jx's retry false each abort can only turn
  // false (the terms are monotone in the retries), so the flag becomes
  // (path and ax_e and …), `___fl<e>_ax<jx>` emitted once into the footer.
  // The path is the arm's own unless control flow inside the arm guards the
  // flag: then it is taken from the flag itself (`flag and ax_e …`, the same
  // value), which keeps a structural (never a logical) dependence on the abort.
  [[nodiscard]] std::string flag_x(const std::string& flag, int e, int jx) {
    if (e < 0) {
      return flag;
    }
    std::string t = cond_flags_.contains(flag) ? flag : std::string{};
    for (int c = e; c >= 0; c = else_parent_.at(c)) {
      t += std::format("{}{}", t.empty() ? "" : " and ", ax_name(c, jx));
    }
    return std::format("({})", t);
  }

  [[nodiscard]] std::string ax_name(int k, int jx) {
    auto name = jx >= 0 ? std::format("___fl{}_ax{}", k, jx) : std::format("___fl{}_ai{}", k, -jx - 2);
    if (ax_emitted_.contains(name)) {
      return name;
    }
    std::string t;
    for (const auto& [i, e] : scopes_[k].rd) {
      if (skips_in(jx, i)) {
        continue;  // its own valid: true
      }
      t += std::format("{}({} and !{})", t.empty() ? "" : " or ", flag_x(flag_r(k, i, e), e, jx), cons_valid(i));
    }
    for (const auto& [j, f, e] : scopes_[k].wr) {
      if (skips_out(jx, j)) {
        continue;  // its own retry: false
      }
      t += std::format("{}({} and {})", t.empty() ? "" : " or ", flag_x(flag_w(k, j, f, e), e, jx), out_retry(j));
    }
    // The dependencies are emitted by the flag_x calls above, before this one
    // (they always name a try whose body ends earlier: no cycle).
    ax_emitted_.insert(name);
    tail_.push_back(synth(std::format("const {} = {}", name, t.empty() ? std::string{"false"} : t), code_));
    return name;
  }

  // The commit of scope k with jx's retry as false. The else arm of a try on
  // k's chain runs only when that try aborts, which this commit excludes, so
  // the terms of a flag set in such an arm are left out of the other aborts
  // (the value is the same; without them o1's valid in `try { o1 = a } else
  // { o2 = a }` would still name o2's retry, a structural path that closes a
  // loop when both outputs feed one consumer).
  //
  // With a `site` flag (the write flag of the output whose valid this is, or
  // the read flag of the input whose retry it is), a term whose flag is never
  // set together with `site` (flags_exclusive: the other arm of an if or a
  // match) is left out too: it is false wherever the commit is ANDed with
  // `site`. Without that, `if c { a = i } else { b = i }` gives a.[valid] a
  // structural path from b.[retry], which closes a false loop when a and b
  // meet again in one consumer (a priority merge).
  [[nodiscard]] std::string commit_x(int k, int jx, const std::string& site = {}) {
    auto key = std::make_tuple(k, jx, site);
    if (const auto it = commit_memo_.find(key); it != commit_memo_.end()) {
      return it->second;
    }
    auto t = commit_x_build(k, jx, site);
    commit_memo_.emplace(std::move(key), t);
    return t;
  }

  [[nodiscard]] std::string commit_x_build(int k, int jx, const std::string& site) {
    std::set<int> chain;
    for (int j = k; j >= 0; j = scopes_[j].parent) {
      chain.insert(j);
    }
    const auto in_dead_else = [&](int e) {
      for (int c = e; c >= 0; c = else_parent_.at(c)) {
        if (chain.contains(c)) {
          return true;
        }
      }
      return false;
    };
    const auto  excl = [&](const std::string& fl) { return !site.empty() && flags_exclusive(site, fl); };
    std::string t;
    for (int j = k; j >= 0; j = scopes_[j].parent) {
      std::string a;
      bool        dropped = false;
      for (const auto& [i, e] : scopes_[j].rd) {
        if (!skips_in(jx, i) && (in_dead_else(e) || excl(flag_r(j, i, e)))) {
          dropped = true;
          break;
        }
      }
      if (!dropped) {
        for (const auto& [jj, f, e] : scopes_[j].wr) {
          if (!skips_out(jx, jj) && (in_dead_else(e) || excl(flag_w(j, jj, f, e)))) {
            dropped = true;
            break;
          }
        }
      }
      if (!dropped) {
        a = ax_name(j, jx);  // the shared const (it emits the flags' own dependencies)
      } else {
        for (const auto& [i, e] : scopes_[j].rd) {
          if (skips_in(jx, i) || in_dead_else(e) || excl(flag_r(j, i, e))) {
            continue;
          }
          a += std::format("{}({} and !{})", a.empty() ? "" : " or ", flag_x(flag_r(j, i, e), e, jx), cons_valid(i));
        }
        for (const auto& [jj, f, e] : scopes_[j].wr) {
          if (skips_out(jx, jj) || in_dead_else(e) || excl(flag_w(j, jj, f, e))) {
            continue;
          }
          a += std::format("{}({} and {})", a.empty() ? "" : " or ", flag_x(flag_w(j, jj, f, e), e, jx), out_retry(jj));
        }
        if (a.empty()) {
          continue;
        }
        a = std::format("({})", a);
      }
      t += std::format("{}!{}", t.empty() ? "" : " and ", a);
    }
    return t.empty() ? std::string{"true"} : t;
  }

  // o.[valid] for output jx: written (the whole tuple, or every field it ever
  // writes by a field path) and committed, with its own retry as false.
  [[nodiscard]] std::string valid_text(int jx) {
    build_port_index();
    std::map<int, std::vector<std::pair<int, int>>> by_field;  // field -> (scope, else) in scope order
    for (const auto& [k, ff, e] : wr_by_out_[jx]) {
      by_field[ff].emplace_back(k, e);
    }
    const auto written = [&](int f) {
      std::string t;
      if (const auto fit = by_field.find(f); fit != by_field.end()) {
        for (const auto& [k, e] : fit->second) {
          t += std::format("{}({} and {})",
                           t.empty() ? "" : " or ",
                           flag_x(flag_w(k, jx, f, e), e, jx),
                           commit_x(k, jx, flag_w(k, jx, f, e)));
        }
      }
      return t.empty() ? std::string{"false"} : std::format("({})", t);
    };
    const auto& fl    = outs_[jx].fields;
    std::string whole = written(-1);
    if (fl.empty()) {
      return whole;
    }
    std::string all;
    for (size_t f = 0; f < fl.size(); ++f) {
      all += std::format("{}{}", all.empty() ? "" : " and ", written(static_cast<int>(f)));
    }
    return whole == "false" ? all : std::format("{} or ({})", whole, all);
  }

  // r8 (fpu pyrope2): a stage that reads two exclusive outputs of one
  // dispatcher (a switch writes them in different arms, so they are never
  // valid together) is a join that never fires: a silent deadlock. Two markers
  // let tolg see it across units (it has the callee's LNAST at the call):
  //   * `mut ___flx_<a>__<b> = true`: outputs a and b of THIS lambda are
  //     exclusive (every write of one is in another arm than every write of
  //     the other);
  //   * `mut ___flj_<p>__<q> = true` (at the second read): this stage joins
  //     tokens of the call results p and q of one fluid call, read directly
  //     (not through a relay that may hold a token) and not under an `if`
  //     that tests that token's own `.[valid]` (a merge).
  // tolg warns (fluid-join-exclusive) when the callee marked that pair.
  void emit_exclusive_markers() {
    build_port_index();
    const auto flags_of = [&](int j) {
      std::vector<std::string> fl;
      for (const auto& [k, f, e] : wr_by_out_[j]) {
        fl.push_back(flag_w(k, j, f, e));
      }
      return fl;
    };
    for (size_t a = 0; a < port_outs_; ++a) {
      const auto fa = flags_of(static_cast<int>(a));
      for (size_t b = a + 1; b < port_outs_ && !fa.empty(); ++b) {
        const auto fb = flags_of(static_cast<int>(b));
        bool       ex = !fb.empty();
        for (const auto& x : fa) {
          for (const auto& y : fb) {
            ex = ex && flags_exclusive(x, y);
          }
        }
        if (ex) {
          tail_.push_back(synth(std::format("mut ___flx_{}__{} = true", outs_[a].name, outs_[b].name), code_));
        }
      }
    }
    std::set<std::pair<std::string, std::string>> done;
    for (size_t k = 0; k < scopes_.size(); ++k) {
      for (auto i1 = scopes_[k].rd.begin(); i1 != scopes_[k].rd.end(); ++i1) {
        for (auto i2 = std::next(i1); i2 != scopes_[k].rd.end(); ++i2) {
          const auto& c1 = cons_[i1->first];
          const auto& c2 = cons_[i2->first];
          if (i1->second != i2->second || c1.origin_call < 0 || c1.origin_call != c2.origin_call
              || c1.origin_name == c2.origin_name) {
            continue;
          }
          const auto f1 = flag_r(static_cast<int>(k), i1->first, i1->second);
          const auto f2 = flag_r(static_cast<int>(k), i2->first, i2->second);
          if (flags_exclusive(f1, f2) || !unguarded_rd_.contains(f1) || !unguarded_rd_.contains(f2)) {
            continue;  // a merge: never both read in one evaluation, or a read waits for its own valid
          }
          auto key = std::minmax(c1.origin_name, c2.origin_name);
          if (!done.insert({key.first, key.second}).second) {
            continue;
          }
          const auto s2   = read_site_.find(f2);
          const Ast* site = s2 != read_site_.end() ? s2->second : code_;
          tail_.push_back(synth(std::format("mut ___flj_{}__{} = true", key.first, key.second), site));
        }
      }
    }
  }

  void emit_header_footer() {
    check_pipe_drop();
    std::vector<Ast*> head;
    emit_fluid_flop_decls(head);
    for (size_t k = 0; k < scopes_.size(); ++k) {
      for (const auto& [i, e] : scopes_[k].rd) {
        head.push_back(synth(std::format("mut {} = false", flag_r(static_cast<int>(k), i, e)), code_));
      }
      for (const auto& [j, f, e] : scopes_[k].wr) {
        head.push_back(synth(std::format("mut {} = false", flag_w(static_cast<int>(k), j, f, e)), code_));
      }
      if (scopes_[k].go) {
        head.push_back(synth(std::format("wire ___fl{}_go:Bool", k), code_));
      }
    }
    for (size_t i = 0; i < cons_.size(); ++i) {
      if (cons_[i].ov) {
        head.push_back(synth(std::format("mut ___flor{}_s = false", i), code_));
        head.push_back(synth(std::format("mut ___flor{}_v = false", i), code_));
      }
    }
    for (size_t j = 0; j < outs_.size(); ++j) {
      if (outs_[j].ov) {
        head.push_back(synth(std::format("mut ___flov{}_s = false", j), code_));
        head.push_back(synth(std::format("mut ___flov{}_v = false", j), code_));
      }
    }

    for (size_t k = 0; k < scopes_.size(); ++k) {
      if (scopes_[k].go) {
        tail_.push_back(synth(std::format("___fl{}_go = {}", k, commit_text(static_cast<int>(k))), code_));
      }
    }
    if (need_commit_) {
      // A `mut` (a DCE root) assigned once: tolg ANDs it into every register enable.
      tail_.push_back(synth(std::format("mut ___fl0_commit = {}", commit_text(0)), code_));
    }
    for (size_t i = 0; i < cons_.size(); ++i) {
      const auto& c = cons_[i];
      if (c.fwd) {
        if (c.ff >= 0) {
          // A fluid stage handed whole to a fluid call: the call's retry is the
          // fluid flop's qRetry (the mod rule for a fluid name, read after it).
          tail_.push_back(synth(std::format("const {} = {}.[retry]", c.rlhs, c.text), code_));
        }
        continue;  // its retry comes from the fluid call it was handed to
      }
      // Q9 (subtask M): `i.[retry] = abort_without_i or not read_i`, with
      // i's own valid taken as true everywhere (its read flags in an else arm
      // and the commits included), as an output's valid takes its own retry
      // as false. Retry never depends on the input's own valid, as `!ready`
      // does not; the value is the same whenever i is valid.
      const int   ix = in_excl(static_cast<int>(i));
      std::string consumed;
      build_port_index();
      for (const auto& [k, e] : rd_by_in_[i]) {
        consumed += std::format("{}({} and {})",
                                consumed.empty() ? "" : " or ",
                                flag_x(flag_r(k, static_cast<int>(i), e), e, ix),
                                commit_x(k, ix, flag_r(k, static_cast<int>(i), e)));
      }
      // An unread result (or input) is held: retry = true.
      std::string retry = consumed.empty() ? std::string{"true"} : std::format("!({})", consumed);
      if (c.ov) {
        // The override holds where it runs, under isolation: an aborted stage
        // consumes nothing, whatever `x.[retry] = false` says.
        retry = std::format("(___flor{}_s and (___flor{}_v or !({}))) or (!___flor{}_s and ({}))", i, i, commit_x(c.ov_root, ix), i, retry);
      }
      if (c.rlhs.empty()) {
        tail_.push_back(synth(std::format("{}.[retry] = {}", c.text, retry), code_));
      } else {
        tail_.push_back(synth(std::format("const {} = {}", c.rlhs, retry), code_));  // a fluid stage's qRetry
      }
    }
    for (size_t j = 0; j < outs_.size(); ++j) {
      const int   jx    = static_cast<int>(j);
      std::string valid = valid_text(jx);
      if (outs_[j].ov) {
        // Under isolation too: an aborted stage presents no valid output.
        valid = std::format("(___flov{}_s and ___flov{}_v and {}) or (!___flov{}_s and ({}))", j, j, commit_x(outs_[j].ov_root, jx), j, valid);
      }
      if (!outs_[j].vand.empty()) {
        valid = std::format("({}) and {}", valid, outs_[j].vand);
      }
      if (outs_[j].vlhs.empty()) {
        tail_.push_back(synth(std::format("{}.[valid] = {}", outs_[j].text, valid), code_));
      } else {
        tail_.push_back(synth(std::format("const {} = {}", outs_[j].vlhs, valid), code_));  // a fluid stage's dinValid
      }
    }
    emit_exclusive_markers();
    emit_fluid_flops();
    emit_pipe_lost_checks();
    std::vector<Ast*> all;
    all.reserve(head.size() + code_->kids.size() + tail_.size());
    all.insert(all.end(), head.begin(), head.end());
    all.insert(all.end(), code_->kids.begin(), code_->kids.end());
    all.insert(all.end(), tail_.begin(), tail_.end());
    code_->kids = std::move(all);
  }
};

void Prp2lnast::desugar_fluid(prpparse::Ast* root) {
  if (root == nullptr) {
    return;
  }
  Fluid_desugar d(*this);
  d.index_comb_names(root, file_comb_names_);
  d.comb_binds_to_stage(root, file_comb_names_);
  d.strip_nonfluid(root);
  // r2: the declared output types of the file's non-generic fluid lambdas
  // (this construct's added to the earlier ones).
  d.index_fluid_outs(root, fluid_out_types_);
  std::vector<prpparse::Ast*> stack{root};
  while (!stack.empty()) {
    auto* a = stack.back();
    stack.pop_back();
    if (is_fluid_definition(a)) {
      Fluid_desugar fd(*this);
      fd.file_fluid_outs_ = &fluid_out_types_;
      if (fd.is_raw(a)) {
        fd.run_raw(a);  // `fluidcheck=false` (subtask L): fluid ports, a mod-rules body
      } else {
        fd.run(a);
      }
    }
    for (auto* k : a->kids) {
      stack.push_back(k);
    }
  }
}
