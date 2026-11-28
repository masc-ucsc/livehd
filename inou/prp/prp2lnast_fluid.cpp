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

#include <algorithm>
#include <format>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "prp2lnast.hpp"
#include "str_tools.hpp"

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
      auto saved = std::move(mod_fluid_names_);
      mod_fluid_names_.clear();
      collect_fluid_names(kid(n, F::f_code));
      for (auto* k : n->kids) {
        strip_nonfluid(k);
      }
      mod_fluid_names_ = std::move(saved);
      return;
    }
    std::vector<Ast*> out;
    bool              grew = false;
    for (auto* k : n->kids) {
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

  // The marker name of a fluid name: tolg looks it up as `___flb_<name>`.
  [[nodiscard]] static std::string marker_name(std::string_view nm) {
    if (nm.size() >= 2 && nm.front() == '`' && nm.back() == '`') {
      return std::format("`___flb_{}`", nm.substr(1, nm.size() - 2));
    }
    return std::format("___flb_{}", nm);
  }

  // The marker statements of a `fluid` declaration (see the file comment): a
  // call result reads its value (which also keeps it alive), a `fluid mut`
  // only marks the name.
  [[nodiscard]] std::vector<std::string> fluid_markers(const Ast* s) const {
    std::vector<std::string> out;
    Ast*                     decl = kid(s, F::f_decl);
    Ast*                     st   = kid(decl, F::f_storage);
    if (st != nullptr && (st->kind == K::stage_decl || st->kind == K::reg_decl || st->kind == K::wire_decl)) {
      return out;  // `fluid stage`/`fluid reg`: rejected until subtask F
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
    }
    for (auto* k : n->kids) {
      collect_fluid_names(k);
    }
  }

  void run(Ast* lam) {
    lam_  = lam;
    code_ = kid(lam, F::f_code);
    if (code_ == nullptr) {
      return;  // a body-less fluid lambda is a lambda type (reject_unlowered_type_words)
    }
    collect_ports();
    scopes_.push_back(Scope{.parent = -1});
    walk_block(code_, 0, 0);
    emit_header_footer();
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
    raw_mode_ = true;
    lam_      = lam;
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
    collect_fluid_names(code_);
    for (const auto& c : cons_) {
      mod_fluid_names_.insert(c.name);
    }
    strip_nonfluid(code_);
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
  Ast*       lam_  = nullptr;
  Ast*       code_ = nullptr;

  struct Cons {  // a fluid value the stage consumes: an input port or a fluid call result
    std::string name;
    std::string text;
    bool        result = false;
    bool        fwd    = false;  // passed whole to a fluid call (its handshake goes there)
    bool        read   = false;
    bool        ov     = false;  // `x.[retry] = c` override used
  };
  struct Out {  // a fluid output port
    std::string              name;
    std::string              text;
    bool                     ov = false;  // `o.[valid] = c` override used
    std::vector<std::string> fields;      // the fields written by a field path (`o.f = …`), in first-write order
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
  absl::flat_hash_set<std::string>              outs_written_;
  std::vector<absl::flat_hash_set<std::string>> try_entry_outs_;  // outputs written before each open try
  std::vector<absl::flat_hash_set<std::string>> try_decls_;       // names declared inside each open try
  std::vector<std::set<std::string>>            try_ov_;          // override flags written inside each open try
  int                                           snap_        = 0;
  bool                                          need_commit_ = false;
  absl::flat_hash_set<std::string>              regs_;            // scalar registers declared in the body
  absl::flat_hash_set<std::string>              regs_written_;    // registers written so far (program order)
  std::vector<absl::flat_hash_set<std::string>> try_entry_regs_;  // registers written before each open try
  absl::flat_hash_set<std::string>              wires_;           // `wire`s declared in the body (no state, never restored)
  std::vector<absl::flat_hash_set<std::string>> try_mem_writes_;  // memories/arrays written inside each open try
  absl::flat_hash_set<std::string>              closed_try_mem_;  // ... inside a try that has closed (no later read)
  std::vector<int>                              else_stack_;      // the tries whose else arm is being walked
  std::vector<int>                              else_cond_;       // per open else arm: if/match/loop bodies entered inside it
  absl::flat_hash_set<std::string>              cond_flags_;      // flags set under control flow inside an else arm
  absl::flat_hash_map<int, int>                 else_parent_;     // try scope -> the else context its statement sits in
  absl::flat_hash_set<std::string>              ax_emitted_;      // `___fl<k>_ax<j>` already in tail_
  std::vector<Ast*>                             tail_;            // the footer statements (emit_header_footer)

  [[nodiscard]] int cur_else() const { return else_stack_.empty() ? -1 : else_stack_.back(); }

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
          continue;
        }
        if (is_in) {
          cons_idx_.emplace(nm, static_cast<int>(cons_.size()));
          cons_.push_back(Cons{.name = nm, .text = raw(id)});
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
    std::vector<std::string> data;
    for (const auto& c : cons_) {
      data.push_back(c.name);
    }
    for (const auto& o : outs_) {
      data.push_back(o.name);
    }
    for (const auto& [nm, at] : all) {
      for (const auto& d : data) {
        if (nm == d + "_valid" || nm == d + "_retry") {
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

  void collect_writes(const Ast* n, absl::flat_hash_set<std::string>& out) const {
    if (n == nullptr || n->kind == K::lambda) {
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
      scopes_[k].rd.insert({i, e});
      note_else_flag(flag_r(k, i, e));
      out.push_back(synth(std::format("{} = true", flag_r(k, i, e)), use));
    }
  }

  // ── statements ───────────────────────────────────────────────────────────
  void walk_block(Ast* block, int k, int depth) {
    std::vector<Ast*> out;
    for (Ast* s : block->kids) {
      if (!s->named || s->kind == K::comment) {
        out.push_back(s);
        continue;
      }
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
        // A plain stage register cannot hold a token the next stage retries
        // (docs 06d "pipe inside a fluid path"): until fluid storage and the
        // pipe-in-fluid check land (subtasks F, G) it is an error, never a
        // silent token loss.
        p_.report_error(node(st),
                        "fluid-plain-stage",
                        "unsupported",
                        "a plain `stage[N]` inside a `fluid` lambda is not supported yet: its register would drop a token the "
                        "next stage retries",
                        "use `fluid stage[N]` once fluid storage lands (subtask F), or move the pipeline into a `mod`");
      }
    }
    if (!try_decls_.empty() && decl != nullptr) {
      collect_decls(s, try_decls_.back());
    }

    std::set<int> rd;
    switch (s->kind) {
      case K::if_expression: {
        const auto conds = kids_of(s, F::f_condition);
        for (size_t j = 0; j < conds.size(); ++j) {
          std::set<int> rj;
          scan(conds[j], rj);
          if (j == 0 || rj.empty()) {
            rd.insert(rj.begin(), rj.end());
            continue;
          }
          // `elif cj`: cj is read only where every earlier condition is false.
          std::string guard;
          for (size_t i = 0; i < j; ++i) {
            guard += std::format("{}!({})", i == 0 ? "" : " and ", raw(conds[i]));
          }
          std::string body;
          for (const int i : rj) {
            scopes_[k].rd.insert({i, cur_else()});
            note_else_flag(flag_r(k, i, cur_else()), /*guarded=*/true);
            body += std::format("{} = true\n", flag_r(k, i, cur_else()));
          }
          out.push_back(synth(std::format("if {} {{\n{}}}", guard, body), conds[j]));
        }
        emit_read_flags(rd, k, s, out);
        for (auto* c : s->kids) {
          walk_nested(c, k, depth);
        }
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
        for (auto* c : s->kids) {
          walk_nested(c, k, depth);
        }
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
        if (!try_entry_outs_.empty() && try_entry_outs_.back().contains(nm)) {
          p_.report_error(node(r),
                          "fluid-try-output",
                          "type",
                          std::format("fluid output `{}` is written inside a `try` and also before it in the same stage", nm),
                          "write it once per stage: inside the `try`, or in its `else`, or after it");
        }
        // `o.f = …` writes one field of a tuple output (decision Q7: the
        // token is written once every field it writes is, or the whole tuple).
        int f = -1;
        if (lv->kind == K::dot_expression && lv->kids.size() >= 2 && lv->kids.front() == r) {
          const Ast* fid = nullptr;
          for (size_t q = 1; q < lv->kids.size() && fid == nullptr; ++q) {
            if (lv->kids[q]->named) {
              fid = lv->kids[q];
            }
          }
          if (fid != nullptr && fid->kind == K::identifier) {
            auto&      fl = outs_[it->second].fields;
            const auto fn = name_of(fid);
            const auto fi = std::find(fl.begin(), fl.end(), fn);
            f             = static_cast<int>(fi - fl.begin());
            if (fi == fl.end()) {
              fl.push_back(fn);
            }
          }
        }
        wr.insert({it->second, f});
        outs_written_.insert(nm);
      }
      if (regs_.contains(nm)) {
        // A register reads its current (flop) value, so a try can restore only
        // that: a register the try writes may not be written before it.
        if (!try_entry_regs_.empty() && try_entry_regs_.back().contains(nm)) {
          p_.report_error(node(r),
                          "fluid-try-rewrite",
                          "type",
                          std::format("register `{}` is written inside a `try` and also before it in the same stage", nm),
                          "write it once per stage: inside the `try`, or in its `else`, or after it");
        }
        regs_written_.insert(nm);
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
    if (decl == nullptr && lv != nullptr && lv->kind == K::member_selection && !roots.empty()) {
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
      scopes_[k].wr.insert({j, f, cur_else()});
      note_else_flag(flag_w(k, j, f, cur_else()));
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
      if (c.fwd) {
        token_shared(arg, c);
      }
      c.ov = true;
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
      outs_[ot->second].ov = true;
      flag                 = std::format("___flov{}", ot->second);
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
    if (st != nullptr && (st->kind == K::stage_decl || st->kind == K::reg_decl)) {
      out.push_back(s);  // `fluid stage`: rejected until subtask F lowers it
      return;
    }
    if (st != nullptr && st->kind == K::mut_decl) {
      p_.report_error(node(kid(decl, F::f_fluid)),
                      "fluid-mut-in-fluid",
                      "unsupported",
                      "a `fluid mut` inside a `fluid` lambda is not supported: the value a stage computes reaches a fluid call "
                      "only through a `fluid stage` (subtask F)",
                      "pass a fluid input or the result of another fluid call, or call the fluid lambda from a `mod`");
    }
    if (k != 0 || depth != 0 || cur_else() >= 0) {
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
    // Each output of the callee is its own token: a destructured result gives
    // each name its own read flags and retry.
    for (const auto* r : roots) {
      const auto pname = name_of(r);
      cons_idx_.emplace(pname, static_cast<int>(cons_.size()));
      cons_.push_back(Cons{.name = pname, .text = raw(r), .result = true});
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
        p_.report_error(node(val),
                        "fluid-call-arg",
                        "type",
                        std::format("`{}` is not a fluid value of this stage: a fluid call inside a fluid lambda takes its fluid "
                                    "inputs or the results of other fluid calls",
                                    nm),
                        "a value the stage computes reaches a fluid call through a `fluid stage` (subtask F)");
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
      return;  // `fluid stage`/`fluid reg`: rejected until subtask F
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

  // ── try ──────────────────────────────────────────────────────────────────
  void expand_try(Ast* s, int k, int depth, std::vector<Ast*>& out) {
    Ast*      t  = kid(s, F::f_code);
    Ast*      e  = kid(s, F::f_else_code);
    const int kt = static_cast<int>(scopes_.size());
    scopes_.push_back(Scope{.parent = k});
    else_parent_[kt] = cur_else();
    absl::flat_hash_set<std::string> writes;
    collect_writes(t, writes);
    try_entry_outs_.push_back(outs_written_);
    try_entry_regs_.push_back(regs_written_);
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
      t += std::format("{}({} and !{}.[valid])", t.empty() ? "" : " or ", flag_r(k, i, e), cons_[i].text);
    }
    for (const auto& [j, f, e] : scopes_[k].wr) {
      t += std::format("{}({} and {}.[retry])", t.empty() ? "" : " or ", flag_w(k, j, f, e), outs_[j].text);
    }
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
      t += std::format("{}({} and !{}.[valid])", t.empty() ? "" : " or ", flag_x(flag_r(k, i, e), e, jx), cons_[i].text);
    }
    for (const auto& [j, f, e] : scopes_[k].wr) {
      if (skips_out(jx, j)) {
        continue;  // its own retry: false
      }
      t += std::format("{}({} and {}.[retry])", t.empty() ? "" : " or ", flag_x(flag_w(k, j, f, e), e, jx), outs_[j].text);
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
  [[nodiscard]] std::string commit_x(int k, int jx) {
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
    std::string t;
    for (int j = k; j >= 0; j = scopes_[j].parent) {
      std::string a;
      bool        dropped = false;
      for (const auto& [i, e] : scopes_[j].rd) {
        if (skips_in(jx, i)) {
          continue;
        }
        if (in_dead_else(e)) {
          dropped = true;
          continue;
        }
        a += std::format("{}({} and !{}.[valid])", a.empty() ? "" : " or ", flag_x(flag_r(j, i, e), e, jx), cons_[i].text);
      }
      for (const auto& [jj, f, e] : scopes_[j].wr) {
        if (skips_out(jx, jj)) {
          continue;
        }
        if (in_dead_else(e)) {
          dropped = true;
          continue;
        }
        a += std::format("{}({} and {}.[retry])", a.empty() ? "" : " or ", flag_x(flag_w(j, jj, f, e), e, jx), outs_[jj].text);
      }
      if (!dropped) {
        a = ax_name(j, jx);  // the shared const
      } else if (a.empty()) {
        continue;
      } else {
        a = std::format("({})", a);
      }
      t += std::format("{}!{}", t.empty() ? "" : " and ", a);
    }
    return t.empty() ? std::string{"true"} : t;
  }

  // o.[valid] for output jx: written (the whole tuple, or every field it ever
  // writes by a field path) and committed, with its own retry as false.
  [[nodiscard]] std::string valid_text(int jx) {
    const auto written = [&](int f) {
      std::string t;
      for (size_t k = 0; k < scopes_.size(); ++k) {
        for (const auto& [j, ff, e] : scopes_[k].wr) {
          if (j != jx || ff != f) {
            continue;
          }
          t += std::format("{}({} and {})",
                           t.empty() ? "" : " or ",
                           flag_x(flag_w(static_cast<int>(k), j, ff, e), e, jx),
                           commit_x(static_cast<int>(k), jx));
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

  void emit_header_footer() {
    std::vector<Ast*> head;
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
        continue;  // its retry comes from the fluid call it was handed to
      }
      // Q9 (subtask M): `i.[retry] = abort_without_i or not read_i`, with
      // i's own valid taken as true everywhere (its read flags in an else arm
      // and the commits included), as an output's valid takes its own retry
      // as false. Retry never depends on the input's own valid, as `!ready`
      // does not; the value is the same whenever i is valid.
      const int   ix = in_excl(static_cast<int>(i));
      std::string consumed;
      for (size_t k = 0; k < scopes_.size(); ++k) {
        for (const auto& [ii, e] : scopes_[k].rd) {
          if (ii != static_cast<int>(i)) {
            continue;
          }
          consumed += std::format("{}({} and {})",
                                  consumed.empty() ? "" : " or ",
                                  flag_x(flag_r(static_cast<int>(k), ii, e), e, ix),
                                  commit_x(static_cast<int>(k), ix));
        }
      }
      // An unread result (or input) is held: retry = true.
      std::string retry = consumed.empty() ? std::string{"true"} : std::format("!({})", consumed);
      if (c.ov) {
        // The override holds where it runs, under isolation: an aborted stage
        // consumes nothing, whatever `x.[retry] = false` says.
        retry = std::format("(___flor{}_s and (___flor{}_v or !({}))) or (!___flor{}_s and ({}))", i, i, commit_x(0, ix), i, retry);
      }
      tail_.push_back(synth(std::format("{}.[retry] = {}", c.text, retry), code_));
    }
    for (size_t j = 0; j < outs_.size(); ++j) {
      const int   jx    = static_cast<int>(j);
      std::string valid = valid_text(jx);
      if (outs_[j].ov) {
        // Under isolation too: an aborted stage presents no valid output.
        valid = std::format("(___flov{}_s and ___flov{}_v and {}) or (!___flov{}_s and ({}))", j, j, commit_x(0, jx), j, valid);
      }
      tail_.push_back(synth(std::format("{}.[valid] = {}", outs_[j].text, valid), code_));
    }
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
  d.strip_nonfluid(root);
  std::vector<prpparse::Ast*> stack{root};
  while (!stack.empty()) {
    auto* a = stack.back();
    stack.pop_back();
    if (is_fluid_definition(a)) {
      Fluid_desugar fd(*this);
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
