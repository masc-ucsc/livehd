// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "test_ranges.hpp"

#include <algorithm>
#include <set>
#include <utility>

#include "integer_transfer.hpp"

namespace upass {

std::optional<unsigned> indexed_test_width(const Lnast& ln, Lnast_nid stmt, Lnast_nid lo, Lnast_nid hi) {
  using N = Lnast_ntype;
  if (lo.is_invalid() || !N::is_ref(ln.get_type(lo))) {
    return std::nullopt;
  }
  if (hi.is_invalid()) {
    return 1;
  }
  // Both #[i] and #[i..+n] compute the exclusive end immediately
  // before the selection. Require the same index and no intervening write.
  const auto prev = ln.get_sibling_prev(stmt);
  if (!N::is_ref(ln.get_type(hi)) || prev.is_invalid() || !N::is_plus(ln.get_type(prev))) {
    return std::nullopt;
  }
  const auto dst = ln.get_first_child(prev);
  if (dst.is_invalid() || ln.get_name(dst) != ln.get_name(hi) || ln.get_name(dst) == ln.get_name(lo)) {
    return std::nullopt;
  }
  const auto base = ln.get_sibling_next(dst);
  if (base.is_invalid() || !N::is_ref(ln.get_type(base)) || ln.get_name(base) != ln.get_name(lo)) {
    return std::nullopt;
  }
  const auto size = ln.get_sibling_next(base);
  if (size.is_invalid() || ln.get_sibling_next(size).is_valid()) {
    return std::nullopt;
  }
  const auto width = integer_bound(ln, size);
  if (width.kind != Integer_bound::Kind::constant || !width.value.is_just_i64()) {
    return std::nullopt;
  }
  const auto bits = width.value.to_just_i64();
  if (bits <= 0 || bits > kMaxIntTypeWidth) {
    return std::nullopt;
  }
  return static_cast<unsigned>(bits);
}

namespace {

using N = Lnast_ntype;
using Range = std::optional<Bounded_integer>;
using Environment = std::map<std::string_view, Range, std::less<>>;

Range union_range(const Range& a, const Range& b) { return a && b ? Range{join_integer_ranges(*a, *b)} : std::nullopt; }

bool same_range(const Range& a, const Range& b) {
  if (!a || !b) {
    return !a && !b;
  }
  return a->min.same_repr(b->min) && a->max.same_repr(b->max);
}

Range declared_range(const Lnast& ln, Lnast_nid node) {
  if (node.is_invalid()) {
    return std::nullopt;
  }
  if (N::is_prim_type_bool(ln.get_type(node))) {
    return integer_envelope(1, false);
  }
  return integer_range(ln, node).bounded();
}

class Analysis {
public:
  Analysis(const Lnast& ln, const Bound_test_operand& external) : ln_(ln), external_(external) {}

  Test_ranges run() {
    const auto io = ln_.get_first_child(ln_.get_root());
    if (io.is_invalid() || !N::is_io(ln_.get_type(io))) {
      return {};
    }
    const auto ports = ln_.get_first_child(io);
    const auto body = ln_.get_sibling_next(io);
    Environment environment;
    if (ports.is_valid()) {
      for (auto decl : ln_.children(ports)) {
        if (N::is_store(ln_.get_type(decl))) {
          const auto name = ln_.get_first_child(decl);
          const auto type = ln_.get_last_child(decl);
          if (const auto range = declared_range(ln_, type); range && name.is_valid()) {
            declared_.insert_or_assign(ln_.get_name(name), *range);
            assign(environment, ln_.get_name(name), range);
          }
        }
      }
    }
    if (body.is_valid()) {
      for (auto node : ln_.depth_preorder(body)) {
        const auto op = ln_.get_type(node);
        if (N::is_shl(op) && counts_.empty()) {
          const auto count = ln_.get_last_child(node);
          if (count.is_valid() && N::is_ref(ln_.get_type(count)) && !environment.contains(ln_.get_name(count))) {
            const auto zero = *Dlop::create_integer(0);
            stored_.try_emplace(ln_.get_name(count), bounded_integer(zero, zero));
          }
        }
        if (N::is_declare(op) || N::is_type_spec(op)) {
          const auto name = ln_.get_first_child(node);
          if (name.is_valid()) {
            if (const auto range = declared_range(ln_, ln_.get_sibling_next(name))) {
              declared_.insert_or_assign(ln_.get_name(name), *range);
            }
          }
        }
      }
      block(environment, body);
      // The declared width of a saved shift count can be much wider than
      // every value stored in it. Retry with the union of ALL its writes,
      // including the initial zero. A single unconstrained write keeps the
      // original envelope. Never narrow the allocated local or a parameter.
      if (counts_.empty() && !wide_counts_.empty()) {
        Analysis retry(ln_, external_);
        for (auto name : wide_counts_) {
          const auto writes = stored_.find(name);
          if (writes != stored_.end() && writes->second) {
            retry.counts_.emplace(name, *writes->second);
          }
        }
        if (!retry.counts_.empty()) {
          return retry.run();
        }
      }
    }
    return std::move(result_);
  }

private:
  Range operand(const Environment& values, Lnast_nid node) const {
    if (node.is_invalid()) {
      return std::nullopt;
    }
    const auto name = ln_.get_name(node);
    if (N::is_ref(ln_.get_type(node))) {
      const auto hit = values.find(name);
      return hit == values.end() ? std::nullopt : hit->second;
    }
    if (!N::is_const(ln_.get_type(node))) {
      return std::nullopt;
    }
    if (name == "true" || name == "false") {
      const auto value = *Dlop::create_integer(name == "true");
      return bounded_integer(value, value);
    }
    if (const auto value = Dlop::from_pyrope(name); value && value->is_integer()) {
      if (value->has_unknowns()) {
        const bool sign = name.starts_with("0sb");
        const auto bits = sign ? value->get_signed_bits() : value->get_payload_bits();
        return integer_envelope(std::max(1U, static_cast<unsigned>(bits)), sign);
      }
      return bounded_integer(*value, *value);
    }
    return std::nullopt;
  }

  void assign(Environment& values, std::string_view name, Range range) {
    if (const auto exact = declared_.find(name); exact != declared_.end()) {
      range = exact->second;
    }
    if (range) {
      auto [it, inserted] = result_.storage.try_emplace(name, *range);
      if (!inserted) {
        it->second = join_integer_ranges(it->second, *range);
      }
    }
    values.insert_or_assign(name, std::move(range));
  }

  void block(Environment& values, Lnast_nid stmts) {
    for (auto stmt : ln_.children(stmts)) {
      statement(values, stmt);
    }
  }

  void narrow_operand(Environment& values, Lnast_nid node, const Dlop& lo, const Dlop& hi) const {
    if (N::is_ref(ln_.get_type(node))) {
      values.insert_or_assign(ln_.get_name(node), bounded_integer(lo, hi));
    }
  }

  bool assume(Environment& values, Lnast_nid cond, bool taken) const {
    const auto test = operand(values, cond);
    if (test && test->min.same_repr(test->max)) {
      return taken != test->min.is_known_zero();
    }
    const auto definition = predicates_.find(ln_.get_name(cond));
    if (definition == predicates_.end()) {
      return true;
    }
    const auto op = ln_.get_type(definition->second);
    auto left = ln_.get_sibling_next(ln_.get_first_child(definition->second));
    if (N::is_log_not(op)) {
      return assume(values, left, !taken);
    }
    if (N::is_log_and(op) || N::is_log_or(op)) {
      if (N::is_log_and(op) == taken) {
        for (auto node = left; node.is_valid(); node = ln_.get_sibling_next(node)) {
          if (!assume(values, node, taken)) {
            return false;
          }
        }
      }
      return true;
    }
    auto right = ln_.get_sibling_next(left);
    auto a = operand(values, left);
    auto b = operand(values, right);
    if (!a || !b) {
      return true;
    }
    if (N::is_eq(op) || N::is_ne(op)) {
      if (N::is_eq(op) == taken) {
        const auto& lo = upper_bound(a->min, b->min);
        const auto& hi = lower_bound(a->max, b->max);
        if (lo.gt_op(hi)->is_known_true()) {
          return false;
        }
        narrow_operand(values, left, lo, hi);
        narrow_operand(values, right, lo, hi);
      } else {
        if (a->min.same_repr(a->max)) {
          std::swap(left, right);
          std::swap(a, b);
        }
        // An interval cannot represent a hole in its middle, but it can
        // exclude a singleton at either endpoint (for example n != 0).
        if (b->min.same_repr(b->max)) {
          const auto one = *Dlop::create_integer(1);
          const auto lo = a->min.same_repr(b->min) ? *a->min.add_op(one) : a->min;
          const auto hi = a->max.same_repr(b->min) ? *a->max.sub_op(one) : a->max;
          if (lo.gt_op(hi)->is_known_true()) {
            return false;
          }
          narrow_operand(values, left, lo, hi);
        }
      }
      return true;
    }
    if (taken == (N::is_gt(op) || N::is_ge(op))) {
      std::swap(left, right);
      std::swap(a, b);
    }
    const auto delta = *Dlop::create_integer(taken == (N::is_lt(op) || N::is_gt(op)) ? 1 : 0);
    const auto max_left = b->max.sub_op(delta);
    const auto min_right = a->min.add_op(delta);
    if (a->min.gt_op(*max_left)->is_known_true() || b->max.lt_op(*min_right)->is_known_true()) {
      return false;
    }
    narrow_operand(values, left, a->min, lower_bound(a->max, *max_left));
    narrow_operand(values, right, upper_bound(b->min, *min_right), b->max);
    return true;
  }

  void branch(Environment& values, Lnast_nid arm) {
    Environment joined;
    auto remaining = values;
    bool first = true;
    const auto join = [&](const Environment& path) {
      if (first) {
        joined = path;
        first = false;
        return;
      }
      for (const auto& [name, range] : path) {
        const auto [it, inserted] = joined.try_emplace(name, range);
        if (!inserted) {
          it->second = union_range(it->second, range);
        }
      }
    };
    while (arm.is_valid()) {
      auto current = remaining;
      if (N::is_stmts(ln_.get_type(arm))) {
        block(current, arm);
        join(current);
        values = std::move(joined);
        return;
      }
      const auto body = ln_.get_sibling_next(arm);
      if (body.is_invalid()) {
        break;
      }
      if (assume(current, arm, true)) {
        block(current, body);
        join(current);
      }
      if (!assume(remaining, arm, false)) {
        values = std::move(joined);
        return;
      }
      arm = ln_.get_sibling_next(body);
    }
    join(remaining);
    values = std::move(joined);
  }

  void tick(Environment& values, Lnast_nid body) {
    if (body.is_invalid()) {
      return;
    }
    const auto enter = values;
    auto current = enter;
    const auto advance = [&](const Environment& before) {
      auto after = before;
      block(after, body);
      Environment at_header;
      for (const auto& [name, range] : enter) {
        at_header.emplace(name, union_range(range, after.at(name)));
      }
      return at_header;
    };
    // Widen increasing carries. A write with an intrinsic bound, such as a
    // masked sum, can recover a finite envelope even from an unknown input.
    std::set<std::string_view, std::less<>> changed;
    // A delay line can take one traversal per carried binding to propagate a
    // port's range all the way to the final stage. Allow those transfers to
    // settle before widening a recurrence that keeps growing.
    for (size_t iteration = 0; iteration < enter.size() + 4; ++iteration) {
      auto next = advance(current);
      changed.clear();
      for (const auto& [name, range] : next) {
        if (!same_range(range, current.at(name))) {
          changed.insert(name);
        }
      }
      current = std::move(next);
      if (changed.empty()) {
        values = std::move(current);
        return;
      }
    }
    for (auto name : changed) {
      current.at(name).reset();
    }
    current = advance(current);
    auto checked = advance(current);
    for (auto name : changed) {
      if (!checked.at(name) || !same_range(current.at(name), checked.at(name))) {
        const auto site = writes_.find(name);
        result_.unbounded_carries.try_emplace(name, site == writes_.end() ? body : site->second);
        checked.at(name).reset();
      }
    }
    values = std::move(checked);
  }

  void statement(Environment& values, Lnast_nid stmt) {
    const auto op = ln_.get_type(stmt);
    if (N::is_stmts(op)) {
      block(values, stmt);
      return;
    }
    const auto dst = ln_.get_first_child(stmt);
    if (dst.is_invalid()) {
      return;
    }
    if (N::is_if(op) || N::is_unique_if(op)) {
      branch(values, dst);
      return;
    }
    const auto first = ln_.get_sibling_next(dst);
    if (N::is_tick(op)) {
      tick(values, first);
      return;
    }
    if (!N::is_ref(ln_.get_type(dst))) {
      return;
    }
    const auto name = ln_.get_name(dst);
    const auto second = first.is_invalid() ? first : ln_.get_sibling_next(first);
    if (N::is_declare(op) || N::is_type_spec(op)) {
      assign(values, name, declared_range(ln_, first));
      return;
    }
    if (!stored_.empty()) {
      if (auto it = stored_.find(name); it != stored_.end() && it->second) {
        const auto decl = declared_.find(name);
        const auto value = N::is_store(op) && second.is_invalid() ? operand(values, first) : Range{};
        if (!value || value->is_signed || decl == declared_.end() || decl->second.is_signed || value->max.gt_op(decl->second.max)->is_known_true()) {
          it->second.reset();
        } else {
          it->second = join_integer_ranges(*it->second, *value);
        }
      }
    }
    if (N::is_store(op) && second.is_invalid()) {
      writes_.insert_or_assign(name, stmt);
      assign(values, name, operand(values, first));
      if (first.is_valid() && N::is_ref(ln_.get_type(first))) {
        if (const auto array = arrays_.find(ln_.get_name(first)); array != arrays_.end()) {
          arrays_.insert_or_assign(name, array->second);
        }
      }
    } else if (N::is_tuple_add(op)) {
      Range bounds = operand(values, first);
      for (auto lane = second; lane.is_valid(); lane = ln_.get_sibling_next(lane)) {
        bounds = union_range(bounds, operand(values, lane));
      }
      arrays_.insert_or_assign(name, bounds);
    } else if (N::is_tuple_get(op)) {
      const auto array = first.is_valid() ? arrays_.find(ln_.get_name(first)) : arrays_.end();
      assign(values, name, array == arrays_.end() ? external_(stmt) : array->second);
    } else if (N::is_sim_cycle(op)) {
      const auto high = operand(values, first);
      if (high) {
        assign(values, name, bounded_integer(*Dlop::create_integer(0), high->max));
      }
    } else if (N::is_get_mask(op)) {
      auto end = second.is_invalid() ? second : ln_.get_sibling_next(second);
      if (const auto window = selection_window(ln_, second, end, true)) {
        assign(values, name, integer_envelope(window->hi - window->lo, false));
      } else if (const auto width = indexed_test_width(ln_, stmt, second, end)) {
        assign(values, name, integer_envelope(*width, false));
      }
    } else if (N::is_func_has(op)) {
      assign(values, name, external_(stmt).value_or(integer_envelope(1, false)));
    } else if (N::is_func_call(op)) {
      if (const auto range = external_(stmt)) {
        assign(values, name, range);
      } else if (first.is_valid() && second.is_valid()) {
        const auto callee = ln_.get_name(first);
        if (const auto cast = classify_typecast(callee);
            cast && cast->kind == Typecast_kind::to_sized && cast->sized_bits > 0 && cast->sized_bits <= kMaxIntTypeWidth) {
          assign(values, name, integer_envelope(static_cast<unsigned>(cast->sized_bits), cast->sized_signed));
        } else if (callee == "Bool" || callee == "std.testplusarg") {
          assign(values, name, integer_envelope(1, false));
        } else if ((callee == "wrap" || callee == "sat") && N::is_store(ln_.get_type(second))) {
          const auto input = ln_.get_sibling_next(ln_.get_first_child(second));
          const auto target_store = ln_.get_sibling_next(second);
          const auto target = target_store.is_invalid() ? target_store : ln_.get_sibling_next(ln_.get_first_child(target_store));
          const auto type = target.is_invalid() ? declared_.end() : declared_.find(ln_.get_name(target));
          assign(values, name, type == declared_.end() ? operand(values, input) : Range{type->second});
        }
      }
    } else if (N::is_eq(op) || N::is_ne(op) || N::is_lt(op) || N::is_le(op) || N::is_gt(op) || N::is_ge(op) || N::is_log_and(op) || N::is_log_or(op)
               || N::is_log_not(op)) {
      predicates_.insert_or_assign(name, stmt);
      assign(values, name, integer_envelope(1, false));
    } else if (second.is_valid()) {
      auto range = operand(values, first);
      for (auto input = second; input.is_valid(); input = ln_.get_sibling_next(input)) {
        auto other = operand(values, input);
        if (N::is_shl(op) && N::is_ref(ln_.get_type(input))) {
          const auto count = ln_.get_name(input);
          if (const auto hit = counts_.find(count); hit != counts_.end() && other && hit->second.max.lt_op(other->max)->is_known_true()) {
            other = hit->second;
          }
        }
        if (range && other) {
          range = integer_transfer(op, *range, *other);
          if (!range && N::is_shl(op) && N::is_ref(ln_.get_type(input))) {
            wide_counts_.insert(ln_.get_name(input));
          }
        } else if (N::is_bit_and(op) && ((range && !range->is_signed) || (other && !other->is_signed))) {
          const auto& bounded = range && !range->is_signed ? *range : *other;
          range = bounded_integer(*Dlop::create_integer(0), bounded.max);
        } else {
          range.reset();
        }
      }
      assign(values, name, range);
    }
  }

  const Lnast& ln_;
  const Bound_test_operand& external_;
  std::map<std::string_view, Bounded_integer, std::less<>> declared_;
  std::map<std::string_view, Bounded_integer, std::less<>> counts_;
  std::set<std::string_view, std::less<>> wide_counts_;
  Environment stored_;
  std::map<std::string_view, Lnast_nid, std::less<>> writes_;
  std::map<std::string_view, Lnast_nid, std::less<>> predicates_;
  Environment arrays_;
  Test_ranges result_;
};

}  // namespace

Test_ranges analyze_test_ranges(const Lnast& ln, const Bound_test_operand& external_range) { return Analysis(ln, external_range).run(); }

}  // namespace upass
