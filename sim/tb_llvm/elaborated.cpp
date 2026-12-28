// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "elaborated.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "array_dim.hpp"
#include "file_utils.hpp"
#include "fnv1a.hpp"
#include "integer_transfer.hpp"
#include "lnast_ranges.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "sim_native_abi.hpp"
#include "sim_tb_module.hpp"
#include "tb_abi.hpp"
#include "tb_integer.hpp"
#include "test_ranges.hpp"

namespace livehd::sim::tb_llvm {
namespace {

using N = Lnast_ntype;
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;
using llvm::BasicBlock;
using llvm::Function;
using llvm::Value;

void text(Writer& w, std::string_view value) { w.String(value.empty() ? "" : value.data(), static_cast<rapidjson::SizeType>(value.size())); }

void text(Writer& w, const char* key, std::string_view value) {
  w.Key(key);
  text(w, value);
}

struct Type {
  unsigned bits;
  bool sign;
  bool string = false;
  const Lnast_io_entry* packed = nullptr;
  size_t depth = 0;
};

struct Scalar {
  Value* ir;
  Type type;
};

struct Local {
  Value* slot;
  Type type;
  std::optional<size_t> array_size = std::nullopt;
};

struct Array {
  Value* slot;
  Type element;
  size_t size;
  unsigned lane_bits = 0;  // set for the copy of a packed output: its lanes are also one number
};

struct Instance {
  enum class Clock { automatic, tied_low, tied_high, waveform };
  const Dut& dut;
  size_t base;
  Clock clock = Clock::automatic;
  Value* level = nullptr;
  Value* previous = nullptr;
};

struct Cell_ref {
  const Instance* instance;
  const Dut_field* field;
};

struct Assert_site {
  livehd::diag::Span span;
  std::string condition;
  std::string message;
  struct Operand {
    std::string spelling;
    unsigned bits = 0;
    bool literal = false;
  };
  Operand left = {};
  Operand right = {};
  std::string comparison = {};
};

struct Format_segment {
  std::string literal;
  char base = 'd';
  unsigned bits = 0;
  unsigned digits = 0;
  bool separators = false;
};

struct Format_site {
  std::string prefix;
  bool newline = false;
  std::vector<Format_segment> segments;
};

struct Unknown_site {
  unsigned bits;
  bool is_signed;
  uint64_t key;
  std::string known;
  std::string mask;
};

std::string hex_words(const llvm::APInt& value) {
  std::string text;
  for (unsigned bit = 0; bit < value.getBitWidth(); bit += 64) {
    text += std::format("{}{:x}", bit == 0 ? "" : ",", value.extractBitsAsZExtValue(std::min(64U, value.getBitWidth() - bit), bit));
  }
  return text;
}

void write_format_sites(Writer& out, const char* name, const std::vector<Format_site>& sites) {
  out.Key(name);
  out.StartArray();
  for (const auto& site : sites) {
    out.StartObject();
    text(out, "prefix", site.prefix);
    out.Key("newline");
    out.Bool(site.newline);
    out.Key("segs");
    out.StartArray();
    for (const auto& segment : site.segments) {
      out.StartObject();
      out.Key("hole");
      out.Bool(segment.bits != 0);
      text(out, "text", segment.literal);
      text(out, "base", std::string_view(&segment.base, 1));
      out.Key("bits");
      out.Uint(segment.bits);
      out.Key("width");
      out.Uint(segment.digits);
      out.Key("sep");
      out.Bool(segment.separators);
      out.EndObject();
    }
    out.EndArray();
    out.EndObject();
  }
  out.EndArray();
}

std::optional<std::string> string_literal(const Lnast& ln, Lnast_nid node) {
  if (node.is_valid() && N::is_const(ln.get_type(node))) {
    if (const auto val = Dlop::from_pyrope(ln.get_name(node)); val && val->is_string()) {
      return val->to_string();
    }
  }
  return std::nullopt;
}

std::optional<Type> scalar_type(const Lnast& ln, Lnast_nid node) {
  if (node.is_valid() && N::is_prim_type_bool(ln.get_type(node))) {
    return Type{1, false};
  }
  if (node.is_valid() && N::is_prim_type_string(ln.get_type(node))) {
    return Type{64, false, true};
  }
  if (const auto range = upass::integer_range(ln, node).bounded()) {
    return Type{range->bits, range->is_signed};
  }
  return std::nullopt;
}

class Test {
public:
  Test(Module_gen& module, const Lnast& ln, const Elaborated_request& request, std::set<std::string>& used_duts, bool trace)
      : module_(module), b_(module.b()), ln_(ln), duts_(request.duts), design_(request.design), used_duts_(used_duts), trace_(trace) {}

  void emit(const std::string& symbol, Writer& out) {
    const auto root = ln_.get_root();
    if (!ln_.is_test() || ln_.test_name().empty()) {
      fail(root, "expected a named elaborated test root");
    }
    auto io = ln_.get_first_child(root);
    if (io.is_invalid() || !N::is_io(ln_.get_type(io))) {
      fail(root, "elaborated test has no parameter signature");
    }
    auto stmts = ln_.get_sibling_next(io);
    if (stmts.is_invalid() || !N::is_stmts(ln_.get_type(stmts))) {
      fail(root, "elaborated test has no statement body");
    }

    auto* type = llvm::FunctionType::get(module_.i64_, {module_.ptr_, module_.ptr_, module_.ptr_}, false);
    auto* fn = Function::Create(type, Function::ExternalLinkage, symbol, module_.mod());
    // The runtime supplies separate storage for its context, DUT state and arguments.
    for (unsigned arg = 0; arg < fn->arg_size(); ++arg) {
      fn->addParamAttr(arg, llvm::Attribute::NoAlias);
    }
    entry_ = BasicBlock::Create(module_.ctx(), "entry", fn);
    b_.SetInsertPoint(entry_);
    rt_ = fn->getArg(0);
    state_ = fn->getArg(1);
    args_ = fn->getArg(2);
    failures_ = b_.CreateAlloca(module_.i64_);
    b_.CreateStore(i64(0), failures_);
    tick_period_ = b_.CreateAlloca(module_.i64_);
    b_.CreateStore(i64(-1), tick_period_);
    failed_stop_ = nullptr;

    out.StartObject();
    text(out, "name", ln_.test_name());
    text(out, "symbol", symbol);
    out.Key("params");
    out.StartArray();
    const auto executable = params(ln_.get_first_child(io), stmts, out);
    out.EndArray();

    const auto bindings = test_dut_bindings(ln_);
    if (!bindings) {
      throw bindings.error();
    }
    std::vector<std::string> modules;
    modules.reserve(duts_.size());
    for (const auto& dut : duts_) {
      modules.push_back(dut.module);
    }
    for (const auto& binding : *bindings) {
      const auto module_name = resolve_dut_module(modules, binding.artifact);
      const auto found = std::ranges::find(duts_, module_name, &Dut::module);
      if (found == duts_.end()) {
        fail(binding.declaration, std::format("DUT '{}' has no prepared descriptor", binding.artifact));
      }
      instance(binding.declaration, binding.name, *found);
    }
    ranges_ = upass::analyze_test_ranges(ln_, [&](Lnast_nid node) { return external_range(node); });
    if (!ranges_.unbounded_carries.empty()) {
      const auto& [name, site] = *ranges_.unbounded_carries.begin();
      throw Elaboration_error{ln_.span_of_nearest(site), std::format("cannot bound test local '{}' across tick iterations; add a type", name),
                              "test-local-needs-type", "type"};
    }
    configure_clocks(stmts);

    bool restartable = false;
    for (auto stmt = executable; stmt.is_valid(); stmt = ln_.get_sibling_next(stmt)) {
      restartable |= N::is_tick(ln_.get_type(stmt));
    }
    size_t index = 0;
    for (auto stmt = executable; stmt.is_valid(); stmt = ln_.get_sibling_next(stmt)) {
      if (!restartable) {
        statement(stmt);
        continue;
      }
      auto* run = BasicBlock::Create(module_.ctx(), "top.run", fn);
      auto* next = BasicBlock::Create(module_.ctx(), "top.next", fn);
      const auto saved = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtResumeStmt));
      b_.CreateCondBr(b_.CreateICmpSGT(saved, i64(index)), next, run);
      b_.SetInsertPoint(run);
      guarded_stmt_ = stmt;
      statement(stmt, index++);
      guarded_stmt_ = {};
      b_.CreateBr(next);
      b_.SetInsertPoint(next);
    }
    b_.CreateRet(b_.CreateLoad(module_.i64_, failures_));

    out.Key("state_words");
    out.Uint64(state_words_);
    out.Key("frame_words");
    out.Uint64(frame_words_);
    text(out, "code", std::to_string(code_hash(root, frames_)));
    out.Key("instances");
    out.StartArray();
    for (const auto& name : instance_order_) {
      const auto& instance = instances_.at(name);
      out.StartObject();
      text(out, "var", name);
      text(out, "stem", instance.dut.stem);
      out.Key("base");
      out.Uint64(instance.base);
      if (module_.eval_counts) {
        out.Key("eval_word");
        out.Uint64(instance.base + instance.dut.words + 1);
        out.Key("eval_kernel_count");
        out.Uint64(instance.dut.kernel_names().size());
      }
      out.EndObject();
    }
    out.EndArray();
    out.Key("asserts");
    out.StartArray();
    for (const auto& site : asserts_) {
      out.StartObject();
      out.Key("line");
      out.Uint(site.span.start_line.value_or(0));
      text(out, "loc", std::format("{}:{}", std::filesystem::path(site.span.file).filename().string(), site.span.start_line.value_or(0)));
      text(out, "cond", site.condition);
      text(out, "msg", site.message);
      text(out, "lhs", site.left.spelling);
      text(out, "rhs", site.right.spelling);
      text(out, "op", site.comparison);
      out.Key("cmp");
      out.Bool(!site.comparison.empty());
      out.Key("lhs_lit");
      out.Bool(site.left.literal);
      out.Key("rhs_lit");
      out.Bool(site.right.literal);
      out.Key("lhs_bits");
      out.Uint(site.left.bits);
      out.Key("rhs_bits");
      out.Uint(site.right.bits);
      out.EndObject();
    }
    out.EndArray();
    write_format_sites(out, "prints", prints_);
    write_format_sites(out, "strings", strings_);
    out.Key("unknowns");
    out.StartArray();
    for (const auto& site : unknowns_) {
      out.StartObject();
      out.Key("bits");
      out.Uint(site.bits);
      out.Key("sign");
      out.Bool(site.is_signed);
      out.Key("key");
      out.Uint64(site.key);
      text(out, "known", site.known);
      text(out, "mask", site.mask);
      out.EndObject();
    }
    out.EndArray();
    out.EndObject();
  }

private:
  struct Tuple_entry {
    std::string name;
    Scalar value{};
    std::vector<Tuple_entry> members;
  };

  [[noreturn]] void fail(Lnast_nid n, std::string message) const { throw Elaboration_error{ln_.span_of_nearest(n), std::move(message)}; }

  uint64_t code_hash(Lnast_nid node, uint64_t hash) const {
    hash = hash_util::fnv1a64(std::format("({}:{}", static_cast<int>(ln_.get_type(node)), ln_.get_name(node)), hash);
    for (auto child : ln_.children(node)) {
      hash = code_hash(child, hash);
    }
    return hash_util::fnv1a64(")", hash);
  }

  Value* i64(uint64_t v) { return llvm::ConstantInt::get(module_.i64_, v); }

  Value* word(Value* base, size_t n) { return b_.CreateGEP(module_.i64_, base, {i64(n)}); }

  Value* resize(Scalar value, unsigned width) { return b_.CreateIntCast(value.ir, module_.ity(width), value.type.sign); }

  std::string read_string(Lnast_nid n) {
    if (auto value = string_literal(ln_, n)) {
      return std::move(*value);
    }
    fail(n, "expected an elaborated string literal");
  }

  Scalar read(Lnast_nid n) {
    if (n.is_invalid()) {
      fail(ln_.get_root(), "missing test operand");
    }
    const auto name = ln_.get_name(n);
    if (N::is_ref(ln_.get_type(n))) {
      if (const auto known = static_booleans_.find(name); known != static_booleans_.end()) {
        return {
            llvm::ConstantInt::get(module_.i1_, known->second), {1, false}
        };
      }
      if (const auto ref = references_.find(name); ref != references_.end()) {
        return read_field(*ref->second.instance, *ref->second.field);
      }
      if (const auto piece = in_place_.find(name); piece != in_place_.end()) {
        auto [site, values] = std::move(piece->second);
        in_place_.erase(piece);
        assign(name, format_string(std::move(site), values));
      }
      if (const auto local = locals_.find(name); local != locals_.end()) {
        const auto t = local->second.type;
        return {b_.CreateLoad(module_.ity(t.bits), local->second.slot), t};
      }
      if (const auto array = arrays_.find(name); array != arrays_.end() && array->second.lane_bits != 0) {
        return packed_value(array->second);
      }
      fail(n, std::format("test value '{}' has no runtime binding", name));
    }
    if (name == "true" || name == "false") {
      return {
          llvm::ConstantInt::get(module_.i1_, name == "true"), {1, false}
      };
    }
    if (name == "nil") {
      return {
          llvm::ConstantInt::get(module_.i1_, 0), {1, false}
      };
    }
    if (auto literal = string_literal(ln_, n)) {
      Format_site site;
      site.segments.push_back({.literal = std::move(*literal)});
      return format_string(std::move(site), {});
    }
    const auto spelling = livehd::parse_pyrope_integer_spelling(name);
    if (spelling && spelling->unknown()) {
      return unknown(n, *spelling);
    }
    const auto literal = spelling ? prp_tb::integer_value(*spelling) : std::nullopt;
    if (!literal) {
      fail(n, std::format("test operand '{}' is not a known integer", name));
    }
    const bool sign = literal->isNegative();
    const unsigned bits = sign ? literal->getSignificantBits() : std::max(1U, literal->getActiveBits());
    return {
        llvm::ConstantInt::get(module_.ctx(), literal->sextOrTrunc(bits)), {bits, sign}
    };
  }

  Scalar unknown(Lnast_nid node, const livehd::Pyrope_integer_spelling& spelling) {
    const auto per = spelling.bits_per_digit();
    if (spelling.negate || spelling.digits.size() > livehd::kMaxIntTypeWidth / per) {
      fail(node, "unsupported simulation unknown literal");
    }
    const unsigned bits = static_cast<unsigned>(spelling.digits.size()) * per;
    const auto radix = static_cast<uint8_t>(spelling.radix);
    auto digits = spelling.digits;
    std::string mask(digits.size(), '0');
    for (size_t i = 0; i < digits.size(); ++i) {
      if (digits[i] == '?') {
        digits[i] = '0';
        mask[i] = "0123456789abcdef"[radix - 1];
      }
    }
    const auto id = unknowns_.size();
    unknowns_.push_back({bits, spelling.signed_pattern, std::hash<std::string_view>{}(ln_.get_name(node)), hex_words(llvm::APInt(bits, digits, radix)),
                         hex_words(llvm::APInt(bits, mask, radix))});
    const auto storage = module_.ity(((bits + 63) / 64) * 64);
    llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
    auto* slot = entry_builder.CreateAlloca(storage);
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, i32, module_.ptr_}, false);
    auto* pointer = entry_builder.CreateConstGEP1_64(module_.i64_, rt_, prp_tb::kRtUnknown);
    auto* callback = entry_builder.CreateLoad(module_.ptr_, pointer);
    entry_builder.CreateCall(type, callback, {rt_, llvm::ConstantInt::get(i32, id), slot});
    const auto value = b_.CreateAlignedLoad(storage, slot, llvm::Align(8));
    return {
        b_.CreateIntCast(value, module_.ity(bits), false), {bits, spelling.signed_pattern}
    };
  }

  std::optional<Type> range_type(std::string_view name) const {
    if (const auto range = ranges_.storage.find(name); range != ranges_.storage.end()) {
      return Type{range->second.bits, range->second.is_signed};
    }
    const auto& ranges = ln_.bw_meta().ranges;
    if (const auto it = ranges.find(name); it != ranges.end() && !it->second.is_unbounded()) {
      const auto min = *Dlop::create_integer(it->second.min);
      const auto max = *Dlop::create_integer(it->second.max);
      return Type{static_cast<unsigned>(std::max<int64_t>(1, upass::range_bits(max, min))), min.is_negative()};
    }
    return std::nullopt;
  }

  upass::Bounded_integer operand_range(Lnast_nid node, Scalar value) const {
    if (N::is_const(ln_.get_type(node))) {
      const auto d = upass::integer_bound(ln_, node);
      if (d.kind == upass::Integer_bound::Kind::constant) {
        return upass::bounded_integer(d.value, d.value);
      }
    }
    return upass::integer_envelope(value.type.bits, value.type.sign);
  }

  void declare(std::string_view name, Type type) {
    llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
    auto* slot = entry_builder.CreateAlloca(module_.ity(type.bits), nullptr, name);
    entry_builder.CreateStore(llvm::ConstantInt::get(module_.ity(type.bits), 0), slot);
    locals_.emplace(name, Local{slot, type});
  }

  bool terminated() const {
    const auto* block = b_.GetInsertBlock();
    return !block->empty() && block->back().isTerminator();
  }

  template <typename Iteration>
  void counted_loop(Scalar count, std::string_view kind, Iteration iterate, Value* start = nullptr) {
    auto* predecessor = b_.GetInsertBlock();
    auto* fn = predecessor->getParent();
    auto* header = BasicBlock::Create(module_.ctx(), std::string(kind) + ".head", fn);
    auto* body = BasicBlock::Create(module_.ctx(), std::string(kind) + ".body", fn);
    auto* latch = BasicBlock::Create(module_.ctx(), std::string(kind) + ".next", fn);
    auto* exit = BasicBlock::Create(module_.ctx(), std::string(kind) + ".exit", fn);
    auto* zero = llvm::ConstantInt::get(module_.ity(count.type.bits), 0);
    b_.CreateBr(header);
    b_.SetInsertPoint(header);
    auto* index = b_.CreatePHI(module_.ity(count.type.bits), 2);
    index->addIncoming(start == nullptr ? zero : start, predecessor);
    const auto pred = count.type.sign ? llvm::CmpInst::ICMP_SLT : llvm::CmpInst::ICMP_ULT;
    b_.CreateCondBr(b_.CreateICmp(pred, index, count.ir), body, exit);
    b_.SetInsertPoint(body);
    iterate(
        Scalar{
            index, {count.type.bits, false}
    },
        latch, exit);
    if (!terminated()) {
      b_.CreateBr(latch);
    }
    b_.SetInsertPoint(latch);
    auto* next = b_.CreateAdd(index, llvm::ConstantInt::get(module_.ity(count.type.bits), 1));
    index->addIncoming(next, latch);
    b_.CreateBr(header);
    b_.SetInsertPoint(exit);
  }

  void assign(std::string_view name, Scalar value) {
    auto it = locals_.find(name);
    if (it == locals_.end()) {
      auto type = value.type;
      if (!type.string) {
        if (const auto planned = ranges_.storage.find(name); planned != ranges_.storage.end()) {
          const auto joined = upass::join_integer_ranges(planned->second, upass::integer_envelope(type.bits, type.sign));
          if (!type.packed) {
            type = {joined.bits, joined.is_signed};
          }
        }
      }
      declare(name, type);
      it = locals_.find(name);
    }
    b_.CreateStore(resize(value, it->second.type.bits), it->second.slot);
  }

  llvm::ArrayType* array_type(const Array& array) { return llvm::ArrayType::get(module_.ity(array.element.bits), std::max<size_t>(1, array.size)); }

  Value* array_lane(const Array& array, Value* index) { return b_.CreateInBoundsGEP(array_type(array), array.slot, {i64(0), index}); }

  const Array& declare_array(std::string_view name, Type element, size_t size) {
    if (const auto found = arrays_.find(name); found != arrays_.end()) {
      return found->second;
    }
    Array shape{nullptr, element, size};
    const auto type = array_type(shape);
    llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
    shape.slot = entry_builder.CreateAlloca(type, nullptr, name);
    entry_builder.CreateStore(llvm::Constant::getNullValue(type), shape.slot);
    return arrays_.try_emplace(std::string(name), shape).first->second;
  }

  // The copy of a packed output, lane 0 in the low bits.
  Scalar packed_value(const Array& array) {
    const auto bits = static_cast<unsigned>(array.size * array.lane_bits);
    Value* all = llvm::ConstantInt::get(module_.ity(bits), 0);
    for (size_t i = 0; i < array.size; ++i) {
      auto* lane = b_.CreateLoad(module_.ity(array.element.bits), array_lane(array, i64(i)));
      auto* part = b_.CreateZExt(resize({lane, array.element}, array.lane_bits), module_.ity(bits));
      all = b_.CreateOr(all, b_.CreateShl(part, i * array.lane_bits));
    }
    return {
        all, {bits, false}
    };
  }

  void make_array(Lnast_nid stmt, std::string_view name, Lnast_nid first) {
    bool structured = false;
    for (auto node = first; node.is_valid(); node = ln_.get_sibling_next(node)) {
      if (N::is_store(ln_.get_type(node)) || tuples_.contains(ln_.get_name(node))) {
        structured = true;
        break;
      }
    }
    if (structured) {
      std::vector<Tuple_entry> entries;
      for (auto node = first; node.is_valid(); node = ln_.get_sibling_next(node)) {
        Tuple_entry entry;
        auto value = node;
        if (N::is_store(ln_.get_type(node))) {
          const auto key = ln_.get_first_child(node);
          entry.name = ln_.get_name(key);
          value = ln_.get_sibling_next(key);
        }
        if (const auto nested = tuples_.find(ln_.get_name(value)); nested != tuples_.end()) {
          entry.members = nested->second;
        } else {
          entry.value = read(value);
        }
        entries.push_back(std::move(entry));
      }
      tuples_.insert_or_assign(std::string(name), std::move(entries));
      return;
    }
    std::vector<Scalar> values;
    for (auto node = first; node.is_valid(); node = ln_.get_sibling_next(node)) {
      if (!N::is_ref(ln_.get_type(node)) && !N::is_const(ln_.get_type(node))) {
        fail(stmt, "test array needs positional scalar elements");
      }
      values.push_back(read(node));
    }
    const bool sign = std::ranges::any_of(values, [](const auto& v) { return v.type.sign; });
    const bool string = !values.empty() && values.front().type.string;
    unsigned width = 1;
    for (const auto& value : values) {
      if (string != value.type.string) {
        fail(stmt, "test array elements must share one value kind");
      }
      width = std::max(width, value.type.bits + (sign && !value.type.sign));
    }
    const auto& array = declare_array(name, {width, sign, string}, values.size());
    if (values.size() != array.size) {
      fail(stmt, "test array assignment changes its length");
    }
    for (size_t i = 0; i < values.size(); ++i) {
      b_.CreateStore(resize(values[i], array.element.bits), array_lane(array, i64(i)));
    }
  }

  void copy_array(Lnast_nid stmt, std::string_view name, const Array& source) {
    const auto& target = declare_array(name, source.element, source.size);
    if (target.size != source.size) {
      fail(stmt, "test array assignment changes its length");
    }
    for (size_t i = 0; i < target.size; ++i) {
      const auto v = b_.CreateLoad(module_.ity(source.element.bits), array_lane(source, i64(i)));
      b_.CreateStore(resize({v, source.element}, target.element.bits), array_lane(target, i64(i)));
    }
    arrays_.find(name)->second.lane_bits = source.lane_bits;
  }

  std::pair<Value*, Value*> array_index(const Array& array, Scalar offset) {
    const auto bits = std::max<unsigned>(offset.type.bits, std::bit_width(array.size));
    const auto index = resize(offset, bits);
    auto* valid = b_.CreateICmpULT(index, llvm::ConstantInt::get(module_.ity(bits), array.size));
    if (offset.type.sign) {
      valid = b_.CreateAnd(valid, b_.CreateICmpSGE(index, llvm::ConstantInt::get(module_.ity(bits), 0)));
    }
    const auto safe = b_.CreateSelect(valid, resize(offset, 64), i64(0));
    return {valid, array_lane(array, safe)};
  }

  Lnast_nid params(Lnast_nid signature, Lnast_nid stmts, Writer& out) {
    if (signature.is_invalid()) {
      fail(ln_.get_root(), "missing test parameter tuple");
    }
    struct Default {
      Lnast_nid first;
      Lnast_nid store;
      Lnast_nid value;
    };
    std::map<std::string_view, Default> defaults;
    auto executable = ln_.get_first_child(stmts);
    for (auto stmt : ln_.children(stmts)) {
      if (!N::is_store(ln_.get_type(stmt))) {
        continue;
      }
      const auto dst = ln_.get_child(stmt);
      if (dst.is_valid()) {
        const auto pname = Lnast_io_entry::default_value_param(ln_.get_name(dst));
        if (!pname.empty()) {
          defaults.emplace(pname, Default{executable, Lnast_nid(stmt), ln_.get_sibling_next(dst)});
          executable = ln_.get_sibling_next(stmt);
        }
      }
    }
    size_t offset = 0;
    for (auto parameter : ln_.children(signature)) {
      if (N::is_ref(ln_.get_type(parameter)) && ln_.get_name(parameter) == "__empty_tuple") {
        continue;
      }
      const auto name = ln_.get_child(parameter);
      const auto init = name.is_invalid() ? name : ln_.get_sibling_next(name);
      const auto type_node = init.is_invalid() ? init : ln_.get_sibling_next(init);
      const auto type = scalar_type(ln_, type_node);
      if (!type) {
        fail(parameter, "test parameter needs a bounded scalar type");
      }
      const auto pname = ln_.get_name(name);
      const bool boolean = N::is_prim_type_bool(ln_.get_type(type_node));
      const bool required = ln_.get_name(init) == "nil";
      const unsigned abi_bits = type->bits + (!type->sign && !boolean && !type->string);
      std::string_view default_text;
      std::optional<std::string> default_string;
      const Default* dynamic = nullptr;
      if (!required) {
        auto value = init;
        if (ln_.get_name(init) == "__default") {
          const auto found = defaults.find(pname);
          if (found == defaults.end() || found->second.value.is_invalid()) {
            fail(parameter, std::format("parameter '{}' has no elaborated default", pname));
          }
          value = found->second.value;
          if (!N::is_const(ln_.get_type(value))) {
            dynamic = &found->second;
          }
        }
        if (dynamic == nullptr) {
          if (value.is_invalid() || !N::is_const(ln_.get_type(value))) {
            fail(parameter, std::format("parameter '{}' has an invalid elaborated default", pname));
          }
          default_text = ln_.get_name(value);
          if (type->string) {
            default_string = read_string(value);
          }
        }
      }

      out.StartObject();
      text(out, "name", pname);
      text(out, "type", type->string ? "String" : boolean ? "Bool" : std::format("{}{}", type->sign ? 'S' : 'U', type->bits));
      out.Key("required");
      out.Bool(required);
      text(out, "default", default_text);
      out.Key("string");
      out.Bool(type->string);
      out.Key("dynamic");
      out.Bool(dynamic != nullptr);
      out.Key("bits");
      out.Uint(abi_bits);
      out.Key("string_default");
      if (default_string) {
        text(out, *default_string);
      } else {
        out.Null();
      }
      out.EndObject();

      auto* arg = b_.CreateAlignedLoad(module_.ity(type->bits), word(args_, offset), llvm::Align(8));
      declare(pname, *type);
      assign(pname, {arg, *type});
      const auto words = (abi_bits + 63) / 64;
      if (dynamic != nullptr) {
        auto* fn = b_.GetInsertBlock()->getParent();
        auto* compute = BasicBlock::Create(module_.ctx(), "param.default", fn);
        auto* bound = BasicBlock::Create(module_.ctx(), "param.bound", fn);
        const auto supplied = b_.CreateLoad(module_.i64_, word(args_, offset + words));
        b_.CreateCondBr(b_.CreateIsNotNull(supplied), bound, compute);
        b_.SetInsertPoint(compute);
        expected_default_ = *type;
        for (auto stmt = dynamic->first; stmt != dynamic->store; stmt = ln_.get_sibling_next(stmt)) {
          statement(stmt);
        }
        expected_default_.reset();
        const auto value = read(dynamic->value);
        const auto narrowed = resize(value, type->bits);
        if (!boolean && !type->string) {
          const auto common = std::max(type->bits, value.type.bits) + 1;
          const auto fits = b_.CreateICmpEQ(resize(value, common), resize({narrowed, *type}, common));
          const auto declared = type->sign ? 'S' : 'U';
          check_assertion({ln_.span_of_nearest(dynamic->store), std::format("default for {} fits {}{}", pname, declared, type->bits),
                           std::format("test parameter '{}' is outside {}{} range", pname, declared, type->bits)},
                          fits);
        }
        assign(pname, {narrowed, *type});
        const auto resolved = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtResolvedParams));
        b_.CreateAlignedStore(resize({narrowed, *type}, words * 64), word(resolved, offset), llvm::Align(8));
        b_.CreateBr(bound);
        b_.SetInsertPoint(bound);
      }
      offset += words + 1;
    }
    return executable;
  }

  void block(Lnast_nid stmts) {
    for (auto stmt : ln_.children(stmts)) {
      statement(stmt);
      if (terminated()) {
        break;
      }
    }
  }

  void instance(Lnast_nid stmt, std::string_view name, const Dut& dut) {
    if (!instances_.try_emplace(std::string(name), Instance{dut, state_words_}).second) {
      fail(stmt, std::format("DUT instance '{}' is already bound", name));
    }
    instance_order_.emplace_back(name);
    state_words_ += dut.words + 1;
    if (module_.eval_counts) {
      state_words_ += 2 + 2 * dut.kernel_names().size();
    }
    used_duts_.insert(dut.stem);
  }

  bool clock_port(const Instance& instance, std::string_view path) const {
    return !instance.dut.find(path) && std::ranges::find(instance.dut.clocks, path) != instance.dut.clocks.end();
  }

  std::string field_path(Lnast_nid first, Lnast_nid end) const {
    std::string path;
    for (auto leaf = first; leaf.is_valid() && leaf != end; leaf = ln_.get_sibling_next(leaf)) {
      if (!N::is_const(ln_.get_type(leaf))) {
        return {};
      }
      if (!path.empty()) {
        path += '.';
      }
      auto name = ln_.get_name(leaf);
      if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
        name = name.substr(1, name.size() - 2);
      }
      path += name;
    }
    return path;
  }

  std::optional<upass::Bounded_integer> external_range(Lnast_nid stmt) const {
    const auto op = ln_.get_type(stmt);
    if (N::is_func_call(op)) {
      const auto callee = ln_.get_sibling_next(ln_.get_first_child(stmt));
      if (callee.is_valid() && ln_.get_name(callee) == "__sim_regref") {
        const auto target = ln_.get_sibling_next(callee);
        const auto unit = string_literal(ln_, target);
        const auto path = string_literal(ln_, ln_.get_sibling_next(target));
        if (const auto ref = unit && path ? cell_reference(*unit, *path) : std::nullopt) {
          return upass::integer_envelope(ref->field->bits, ref->field->sign);
        }
      }
      return std::nullopt;
    }
    if (!N::is_tuple_get(op) && !N::is_func_has(op)) {
      return std::nullopt;
    }
    const auto handle = ln_.get_sibling_next(ln_.get_first_child(stmt));
    if (handle.is_invalid()) {
      return std::nullopt;
    }
    const auto found = instances_.find(ln_.get_name(handle));
    if (found == instances_.end()) {
      return std::nullopt;
    }
    const auto& instance = found->second;
    const auto first = ln_.get_sibling_next(handle);
    if (N::is_func_has(op)) {
      if (const auto path = string_literal(ln_, first)) {
        const auto field = instance.dut.find(*path);
        const auto value = *Dlop::create_integer((field && field->kind != Dut_field::memory) || clock_port(instance, *path));
        return upass::bounded_integer(value, value);
      }
      return std::nullopt;
    }
    const auto path = field_path(first, {});
    if (const auto field = instance.dut.find(path); field && field->kind != Dut_field::memory) {
      return upass::integer_envelope(field->bits, field->sign);
    }
    return clock_port(instance, path) ? std::optional{upass::integer_envelope(64, false)} : std::nullopt;
  }

  void configure_clocks(Lnast_nid stmts) {
    std::set<std::string_view> cycle_names;
    for (auto node : ln_.depth_preorder(stmts)) {
      if (N::is_sim_cycle(ln_.get_type(node))) {
        cycle_names.insert(ln_.get_name(ln_.get_first_child(node)));
      }
    }
    for (auto node : ln_.depth_preorder(stmts)) {
      if (!N::is_store(ln_.get_type(node))) {
        continue;
      }
      const auto base = ln_.get_first_child(node);
      const auto port = base.is_invalid() ? base : ln_.get_sibling_next(base);
      const auto value = ln_.get_last_child(node);
      if (port.is_invalid() || port == value) {
        continue;
      }
      const auto found = instances_.find(ln_.get_name(base));
      const auto path = field_path(port, value);
      if (found == instances_.end() || !clock_port(found->second, path)) {
        continue;
      }
      if (N::is_ref(ln_.get_type(value)) && cycle_names.contains(ln_.get_name(value))) {
        continue;
      }
      auto& instance = found->second;
      if (instance.dut.clocks.size() > 1) {
        std::string names;
        for (const auto& clock : instance.dut.clocks) {
          names += std::format("{}{}.{}", names.empty() ? "" : ", ", found->first, clock);
        }
        fail(node, std::format("independent clock waveforms are unsupported for {} (explicit drive of {}.{})", names, found->first, path));
      }
      const auto spelling = N::is_const(ln_.get_type(value)) ? ln_.get_name(value) : std::string_view{};
      const auto next = spelling == "true" || spelling == "1"    ? Instance::Clock::tied_high
                        : spelling == "false" || spelling == "0" ? Instance::Clock::tied_low
                                                                 : Instance::Clock::waveform;
      instance.clock = instance.clock == Instance::Clock::automatic || instance.clock == next ? next : Instance::Clock::waveform;
    }

    const auto point = b_.saveIP();
    for (const auto& name : instance_order_) {
      auto& instance = instances_.at(name);
      module_.emit_dut(instance.dut, instance.clock != Instance::Clock::automatic);
      if (instance.clock == Instance::Clock::waveform) {
        const auto level_name = "%clock_level." + name;
        const auto previous_name = "%clock_previous." + name;
        declare(level_name, {1, false});
        declare(previous_name, {1, false});
        instance.level = locals_.at(level_name).slot;
        instance.previous = locals_.at(previous_name).slot;
      }
    }
    b_.restoreIP(point);
  }

  const Dut_field& port(Lnast_nid stmt, const Instance& dut, std::string_view field) {
    if (const auto* resolved = dut.dut.find(field); resolved && resolved->kind != Dut_field::memory) {
      return *resolved;
    }
    fail(stmt, std::format("unknown scalar field '{}' on DUT '{}'", field, dut.dut.module));
  }

  void write_tuple(Lnast_nid stmt, const Instance& instance, const std::string& prefix, std::span<const Tuple_entry> entries) {
    std::vector<std::string_view> children;
    for (const auto& field : instance.dut.fields) {
      if (field.kind != Dut_field::input || !field.name.starts_with(prefix + '.')) {
        continue;
      }
      auto name = std::string_view(field.name).substr(prefix.size() + 1);
      name = name.substr(0, name.find('.'));
      if (std::ranges::find(children, name) == children.end()) {
        children.push_back(name);
      }
    }
    if (children.size() != entries.size()) {
      fail(stmt, std::format("tuple poke of '{}' needs {} entries, got {}", prefix, children.size(), entries.size()));
    }
    std::set<std::string_view> written;
    for (size_t index = 0; index < entries.size(); ++index) {
      const auto& entry = entries[index];
      const std::string_view key = entry.name.empty() ? children[index] : std::string_view(entry.name);
      if (std::ranges::find(children, key) == children.end() || !written.insert(key).second) {
        fail(stmt, std::format("invalid tuple poke member '{}.{}'", prefix, key));
      }
      const auto path = std::format("{}.{}", prefix, key);
      if (!entry.members.empty()) {
        write_tuple(stmt, instance, path, entry.members);
      } else {
        write_field(instance, port(stmt, instance, path), entry.value);
      }
    }
  }

  std::optional<Cell_ref> cell_reference(std::string_view unit, std::string_view field) const {
    if (const auto instance = instances_.find(unit); instance != instances_.end()) {
      if (const auto* cell = instance->second.dut.find(field); cell && cell->kind != Dut_field::memory) {
        return Cell_ref{&instance->second, cell};
      }
      return std::nullopt;
    }
    std::vector<std::string> modules;
    for (const auto& [name, instance] : instances_) {
      if (std::ranges::find(modules, instance.dut.module) == modules.end()) {
        modules.push_back(instance.dut.module);
      }
    }
    const auto module = resolve_dut_module(modules, unit);
    for (const auto& name : instance_order_) {
      const auto& instance = instances_.at(name);
      if (instance.dut.module == module) {
        if (const auto* cell = instance.dut.find(field); cell && cell->kind != Dut_field::memory) {
          return Cell_ref{&instance, cell};
        }
      }
    }
    return std::nullopt;
  }

  // A fixed scalar array may be packed into one integer output port.
  // Its lane boundaries live in the original IO declaration. Keep them
  // across the two tuple_get operations in a read such as d.data[i].
  const Lnast_io_entry* packed_shape(const Dut& dut, const Dut_field& field) const {
    for (const auto& unit : design_) {
      if (unit && !unit->is_test() && unit->get_top_module_name() == dut.module) {
        const auto* entry = unit->io_meta().find(field.name);
        if (entry && entry->array_size > 0 && entry->elem_bits > 0 && field.bits == entry->array_size * entry->elem_bits) {
          return entry;
        }
      }
    }
    return nullptr;
  }

  bool packed_lane(std::string_view name, Lnast_nid base, Lnast_nid index) {
    const auto local = locals_.find(ln_.get_name(base));
    if (local == locals_.end() || !local->second.type.packed || !index.is_valid()) {
      return false;
    }
    auto bits = read(base);
    const auto& entry = *bits.type.packed;
    auto depth = bits.type.depth;
    for (; index.is_valid(); index = ln_.get_sibling_next(index)) {
      if (depth > entry.inner_dims.size()) {
        return false;
      }
      const auto lanes = depth == 0 ? entry.array_size : entry.inner_dims[depth - 1];
      if (lanes <= 0 || bits.type.bits % lanes != 0) {
        return false;
      }
      const auto lane_bits = static_cast<unsigned>(bits.type.bits / lanes);
      const auto lane = read(index);
      const auto width = std::max<unsigned>(64, lane.type.bits);
      auto* valid = b_.CreateICmpULT(resize(lane, width), llvm::ConstantInt::get(module_.ity(width), lanes));
      auto* amount = b_.CreateMul(resize(lane, bits.type.bits), llvm::ConstantInt::get(module_.ity(bits.type.bits), lane_bits));
      auto* shifted = bits.type.bits > kMaxBarrelShift && !llvm::isa<llvm::ConstantInt>(amount)
                          ? shift_words(bits.ir, false, false, amount, b_.CreateNot(valid), bits.type.bits)
                          : b_.CreateLShr(bits.ir, amount);
      auto* item = b_.CreateTruncOrBitCast(shifted, module_.ity(lane_bits));
      ++depth;
      const bool scalar = depth > entry.inner_dims.size();
      bits = {
          b_.CreateSelect(valid, item, llvm::ConstantInt::get(module_.ity(lane_bits), 0)),
          {lane_bits, scalar && entry.elem_signed, false, scalar ? nullptr : &entry, depth}
      };
    }
    assign(name, bits);
    return true;
  }

  // A record array lowers to one memory per field. The test LNAST
  // splits d.q[i].data across tuple_get nodes. Accumulate the member
  // path until a memory leaf can be read with the kernel's lane layout.
  struct Memory_path {
    const Instance* instance;
    std::string path;
    std::optional<uint64_t> lane;
    std::string flat{};
  };
  std::map<std::string, Memory_path, std::less<>> memory_paths_;

  bool read_memory_path(Lnast_nid stmt, std::string_view name, Memory_path path, Lnast_nid member) {
    for (; member.is_valid(); member = ln_.get_sibling_next(member)) {
      if (!N::is_const(ln_.get_type(member))) {
        return false;
      }
      const auto key = ln_.get_name(member);
      if (!path.flat.empty()) {
        path.flat += '.';
      }
      path.flat += key;
      uint64_t lane = 0;
      const auto [end, error] = std::from_chars(key.data(), key.data() + key.size(), lane);
      if (error == std::errc{} && end == key.data() + key.size()) {
        if (path.lane) {
          return false;
        }
        path.lane = lane;
      } else {
        if (!path.path.empty()) {
          path.path += '.';
        }
        path.path += key;
      }
    }
    const auto& dut = path.instance->dut;
    // Generic arrays can also elaborate to one scalar port per lane.
    if (const auto* field = dut.find(path.flat); field && field->kind != Dut_field::memory) {
      assign(name, read_field(*path.instance, *field));
      return true;
    }
    if (const auto* field = dut.find(path.path); field && field->kind == Dut_field::memory && path.lane) {
      if (*path.lane >= field->entries) {
        fail(stmt, std::format("index {} outside memory '{}' with {} entries", *path.lane, path.path, field->entries));
      }
      const Native_array_layout layout(field->bits, field->entries);
      const auto offset = layout.bit_offset(*path.lane);
      const auto shift = offset % 64;
      const auto source = word(state_, path.instance->base + field->word + offset / 64);
      auto* bits = b_.CreateAlignedLoad(module_.ity(field->bits + shift), source, llvm::Align(8));
      auto* value = b_.CreateTruncOrBitCast(b_.CreateLShr(bits, shift), module_.ity(field->bits));
      assign(name, {
                       value, {field->bits, field->sign}
      });
      return true;
    }
    const auto prefix = path.path + '.';
    const auto flat_prefix = path.flat + '.';
    if (!path.path.empty() && std::ranges::any_of(dut.fields, [&](const auto& f) {
          return f.kind == Dut_field::memory ? (f.name == path.path || f.name.starts_with(prefix)) : f.name.starts_with(flat_prefix);
        })) {
      memory_paths_.insert_or_assign(std::string(name), std::move(path));
      return true;
    }
    return false;
  }

  Scalar read_field(const Instance& instance, const Dut_field& field) {
    const auto value = b_.CreateAlignedLoad(module_.ity(field.bits), word(state_, instance.base + field.word), llvm::Align(8));
    return {
        value, {field.bits, field.sign, false, packed_shape(instance.dut, field)}
    };
  }

  void write_field(const Instance& instance, const Dut_field& field, Scalar incoming) {
    const auto target = word(state_, instance.base + field.word);
    const auto field_value = resize(incoming, field.bits);
    const auto storage_bits = ((field.bits + 63) / 64) * 64;
    const auto value = resize(
        {
            field_value, {field.bits, field.sign}
    },
        storage_bits);
    if (field.kind != Dut_field::input) {
      b_.CreateAlignedStore(value, target, llvm::Align(8));
      const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_}, false);
      const auto dirty = module_.mod().getOrInsertFunction("sim_dirty_" + dut_symbol(instance.dut.stem), type);
      b_.CreateCall(dirty, {word(state_, instance.base)});
      return;
    }
    const auto changed = field.marks.empty() ? nullptr : b_.CreateICmpNE(b_.CreateAlignedLoad(module_.ity(storage_bits), target, llvm::Align(8)), value);
    b_.CreateAlignedStore(value, target, llvm::Align(8));
    for (const auto mark : field.marks) {
      const auto slot = word(state_, instance.base + instance.dut.gate_word + mark / 64);
      const auto mask = b_.CreateSelect(changed, i64(uint64_t{1} << (mark % 64)), i64(0));
      b_.CreateStore(b_.CreateOr(b_.CreateLoad(module_.i64_, slot), mask), slot);
    }
  }

  void advance() {
    return_if_failed();
    if (!in_tick_) {
      advance_cycle();
    }
    if (trace_) {
      trace_step(true);
    }
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_}, false);
    for (size_t index = 0; index < instance_order_.size(); ++index) {
      const auto& d = instances_.at(instance_order_[index]);
      auto* instance_state = word(state_, d.base);
      if (d.clock == Instance::Clock::waveform) {
        const auto level = b_.CreateLoad(module_.i1_, d.level);
        const auto previous = b_.CreateLoad(module_.i1_, d.previous);
        module_.emit_waveform_step(d.dut, instance_state, level, previous);
        b_.CreateStore(level, d.previous);
      } else {
        const auto phase = d.clock == Instance::Clock::automatic ? "sim_step_" : "sim_settle_";
        auto step_fn = module_.mod().getOrInsertFunction(phase + dut_symbol(d.dut.stem), type);
        b_.CreateCall(step_fn, {instance_state});
      }
      if (!d.dut.undefined.empty()) {
        report_undefined(d, instance_state, index);
      }
    }
    if (trace_) {
      trace_step(false);
    }
    const auto period = word(rt_, prp_tb::kRtPeriod);
    b_.CreateStore(b_.CreateAdd(b_.CreateLoad(module_.i64_, period), i64(1)), period);
    if (!trace_) {
      step_done();
    }
  }

  void spend_loop_budget() {
    if (trace_) {
      return;
    }
    const auto budget = word(rt_, prp_tb::kRtLoopBudget);
    b_.CreateStore(b_.CreateSub(b_.CreateLoad(module_.i64_, budget), i64(1)), budget);
    return_if_spent();
  }

  void return_if_spent() {
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* spent = BasicBlock::Create(module_.ctx(), "budget.spent", fn);
    auto* next = BasicBlock::Create(module_.ctx(), "budget.next", fn);
    b_.CreateCondBr(b_.CreateICmpSLT(b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtLoopBudget)), i64(0)), spent, next);
    b_.SetInsertPoint(spent);
    b_.CreateRet(b_.CreateLoad(module_.i64_, failures_));
    b_.SetInsertPoint(next);
  }

  // A failed check ends the test a few steps later (Rt::stop_period).
  void return_if_failed() {
    auto* fn = b_.GetInsertBlock()->getParent();
    if (failed_stop_ == nullptr) {  // one exit for every step: an unrolled test has thousands
      failed_stop_ = BasicBlock::Create(module_.ctx(), "failed.stop", fn);
      llvm::IRBuilder<>::InsertPointGuard guard(b_);
      b_.SetInsertPoint(failed_stop_);
      b_.CreateStore(i64(prp_tb::kStopped), word(rt_, prp_tb::kRtStopPeriod));
      // A tick iteration that took no step yet was not simulated: its cycle does not count.
      const auto cycle = word(rt_, prp_tb::kRtCycle);
      const auto idle = b_.CreateICmpEQ(b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtPeriod)), b_.CreateLoad(module_.i64_, tick_period_));
      b_.CreateStore(b_.CreateSub(b_.CreateLoad(module_.i64_, cycle), b_.CreateZExt(idle, module_.i64_)), cycle);
      b_.CreateRet(b_.CreateLoad(module_.i64_, failures_));
    }
    auto* next = BasicBlock::Create(module_.ctx(), "failed.next", fn);
    const auto period = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtPeriod));
    b_.CreateCondBr(b_.CreateICmpSGE(period, b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtStopPeriod))), failed_stop_, next);
    b_.SetInsertPoint(next);
  }

  void step_done() {
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* due = BasicBlock::Create(module_.ctx(), "step.due", fn);
    auto* call = BasicBlock::Create(module_.ctx(), "step.done", fn);
    auto* next = BasicBlock::Create(module_.ctx(), "step.next", fn);
    b_.CreateCondBr(b_.CreateICmpSLE(b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtCkptLeft)), i64(0)), due, next);
    b_.SetInsertPoint(due);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtStepDone));
    b_.CreateCondBr(b_.CreateIsNotNull(callback), call, next);
    b_.SetInsertPoint(call);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, module_.ptr_}, false);
    b_.CreateCall(type, callback, {rt_, state_});
    b_.CreateBr(next);
    b_.SetInsertPoint(next);
  }

  void report_undefined(const Instance& instance, Value* instance_state, size_t index) {
    const auto read_flag = [&](size_t offset) { return b_.CreateLoad(module_.i64_, word(instance_state, offset)); };
    const auto& dut = instance.dut;
    Value* flags = i64(0);
    if (dut.undefined_any_word >= 0) {
      flags = read_flag(dut.undefined_any_word);
    } else {
      for (const auto& entry : dut.undefined) {
        flags = b_.CreateOr(flags, read_flag(entry.word));
      }
    }
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* report = BasicBlock::Create(module_.ctx(), "undefined.report", fn);
    auto* next = BasicBlock::Create(module_.ctx(), "undefined.next", fn);
    b_.CreateCondBr(b_.CreateIsNotNull(flags), report, next);
    b_.SetInsertPoint(report);
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, module_.ptr_, i32}, false);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtUndefined));
    b_.CreateCall(type, callback, {rt_, state_, llvm::ConstantInt::get(i32, index)});
    b_.CreateBr(next);
    b_.SetInsertPoint(next);
  }

  void advance_cycle() {
    const auto cycle = word(rt_, prp_tb::kRtCycle);
    b_.CreateStore(b_.CreateAdd(b_.CreateLoad(module_.i64_, cycle), i64(1)), cycle);
  }

  void trace_step(bool before) {
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, module_.ptr_, i32}, false);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtTrace));
    b_.CreateCall(type, callback, {rt_, state_, llvm::ConstantInt::get(i32, before)});
    if (before) {
      auto* fn = b_.GetInsertBlock()->getParent();
      auto* stop = BasicBlock::Create(module_.ctx(), "trace.stop", fn);
      auto* run = BasicBlock::Create(module_.ctx(), "trace.run", fn);
      b_.CreateCondBr(b_.CreateIsNotNull(b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtStop))), stop, run);
      b_.SetInsertPoint(stop);
      b_.CreateRet(b_.CreateLoad(module_.i64_, failures_));
      b_.SetInsertPoint(run);
    }
  }

  void transfer_frame(const std::vector<Local>& locals, bool restore) {
    const auto frame = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtFrame));
    size_t offset = 0;
    for (const auto& local : locals) {
      const auto words = (local.type.bits + 63) / 64;
      for (size_t lane = 0; lane < local.array_size.value_or(1); ++lane) {
        const auto slot = local.array_size ? array_lane({local.slot, local.type, *local.array_size}, i64(lane)) : local.slot;
        const auto buffer = word(frame, offset);
        if (restore) {
          const auto saved = b_.CreateAlignedLoad(module_.ity(words * 64), buffer, llvm::Align(8));
          b_.CreateStore(b_.CreateIntCast(saved, module_.ity(local.type.bits), false), slot);
        } else {
          const auto value = b_.CreateLoad(module_.ity(local.type.bits), slot);
          b_.CreateAlignedStore(resize({value, local.type}, words * 64), buffer, llvm::Align(8));
        }
        offset += words;
      }
    }
    if (!restore && offset < frame_words_) {
      b_.CreateMemSet(word(frame, offset), b_.getInt8(0), 8 * (frame_words_ - offset), llvm::Align(8));
    }
    frame_words_ = std::max(frame_words_, offset);
  }

  void checkpoint(Value* callback, const std::vector<Local>& locals, size_t statement, Scalar index) {
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* armed = BasicBlock::Create(module_.ctx(), "checkpoint.armed", fn);
    auto* decrement = BasicBlock::Create(module_.ctx(), "checkpoint.decrement", fn);
    auto* poll = BasicBlock::Create(module_.ctx(), "checkpoint.poll", fn);
    auto* next = BasicBlock::Create(module_.ctx(), "checkpoint.next", fn);
    b_.CreateCondBr(b_.CreateIsNotNull(callback), armed, next);
    b_.SetInsertPoint(armed);
    const auto until = word(rt_, prp_tb::kRtCkptLeft);
    b_.CreateCondBr(b_.CreateICmpSLE(b_.CreateLoad(module_.i64_, until), i64(0)), poll, decrement);
    b_.SetInsertPoint(poll);
    transfer_frame(locals, false);
    b_.CreateStore(resize(index, 64), word(rt_, prp_tb::kRtTickIndex));
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, module_.ptr_, module_.i64_, module_.i64_}, false);
    const auto cycle = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtCycle));
    b_.CreateCall(type, callback, {rt_, state_, cycle, i64(statement)});
    return_if_spent();
    b_.CreateBr(decrement);
    b_.SetInsertPoint(decrement);
    b_.CreateStore(b_.CreateSub(b_.CreateLoad(module_.i64_, until), i64(1)), until);
    b_.CreateBr(next);
    b_.SetInsertPoint(next);
  }

  void tick(Lnast_nid stmt, Lnast_nid count_node, Lnast_nid body, std::optional<size_t> top_index) {
    if (body.is_invalid() || !N::is_stmts(ln_.get_type(body))) {
      fail(stmt, "elaborated tick is missing its body");
    }
    bool has_step = false;
    for (auto node : ln_.depth_preorder(body)) {
      if (N::is_step(ln_.get_type(node))) {
        has_step = true;
        break;
      }
    }
    if (!has_step) {
      fail(stmt, "a `tick` body must advance the clock with `step` (otherwise it never changes the design's state)");
    }
    const auto start = ln_.get_first_child(body);
    if (start.is_invalid() || !N::is_sim_cycle(ln_.get_type(start))) {
      fail(stmt, "elaborated tick is missing its typed cycle index");
    }
    const auto index_name = ln_.get_first_child(start);
    const auto clock = ln_.get_name(index_name);
    if (locals_.contains(clock) || instances_.contains(clock)) {
      fail(start, std::format("tick clock variable '{}' collides with a test parameter/local/instance of the same name -- rename one", clock));
    }
    const auto max = upass::integer_bound(ln_, ln_.get_sibling_next(index_name));
    if (max.kind != upass::Integer_bound::Kind::constant || max.value.is_negative()) {
      fail(start, "invalid range for the elaborated cycle index");
    }
    std::vector<Local> frame;
    const auto keep = [&](std::string_view name, const Local& local) {
      const auto& type = local.type;
      frames_ = hash_util::fnv1a64(std::format("{}:{}:{}:{}:{};", name, type.bits, type.sign, type.string, local.array_size.value_or(0)), frames_);
      frame.push_back(local);
    };
    if (top_index) {
      std::set<std::string, std::less<>> used;
      for (const auto& name : instance_order_) {
        used.insert({"%clock_level." + name, "%clock_previous." + name});
      }
      for (auto later = stmt; later.is_valid(); later = ln_.get_sibling_next(later)) {
        for (auto node : ln_.depth_preorder(later)) {
          used.emplace(ln_.get_name(node));
        }
      }
      const auto unused = [&](const auto& entry) { return !used.contains(entry.first); };
      std::erase_if(locals_, unused);
      std::erase_if(arrays_, unused);
      const Type count_type{64, false};
      keep("", {failures_, count_type});
      for (const auto& [name, local] : locals_) {
        keep(name, local);
      }
      for (const auto& [name, array] : arrays_) {
        keep(name, {array.slot, array.element, array.size});
      }
    }
    auto count = read(count_node);
    Value* start_index = nullptr;
    if (top_index) {
      auto* fn = b_.GetInsertBlock()->getParent();
      auto* fresh = b_.GetInsertBlock();
      auto* resume = BasicBlock::Create(module_.ctx(), "tick.resume", fn);
      auto* ready = BasicBlock::Create(module_.ctx(), "tick.ready", fn);
      llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
      auto* count_slot = entry_builder.CreateAlloca(module_.ity(count.type.bits));
      keep("", {count_slot, count.type});
      b_.CreateStore(count.ir, count_slot);
      const auto cycle = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtResume));
      const auto saved = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtResumeStmt));
      const auto reload = b_.CreateAnd(b_.CreateICmpSGE(cycle, i64(0)), b_.CreateICmpEQ(saved, i64(*top_index)));
      b_.CreateCondBr(reload, resume, ready);
      b_.SetInsertPoint(resume);
      transfer_frame(frame, true);
      const auto previous = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtTickIndex));
      const auto from = b_.CreateIntCast(previous, module_.ity(count.type.bits), false);
      b_.CreateStore(b_.CreateSub(cycle, i64(1)), word(rt_, prp_tb::kRtCycle));
      b_.CreateStore(i64(-1), word(rt_, prp_tb::kRtResume));
      b_.CreateBr(ready);
      b_.SetInsertPoint(ready);
      auto* index = b_.CreatePHI(module_.ity(count.type.bits), 2);
      index->addIncoming(llvm::ConstantInt::get(module_.ity(count.type.bits), 0), fresh);
      index->addIncoming(from, resume);
      start_index = index;
      count.ir = b_.CreateLoad(module_.ity(count.type.bits), count_slot);
    }
    auto saved = locals_.extract(std::string(clock));
    const auto bits = static_cast<unsigned>(upass::value_bits(max.value));
    declare(clock, {bits, false});
    in_tick_ = true;
    const auto callback = top_index && !trace_ ? b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtCheckpoint)) : nullptr;
    counted_loop(
        count, "tick",
        [&](Scalar index, BasicBlock* next, BasicBlock* exit) {
          continue_target_ = next;
          break_target_ = exit;
          if (!top_index) {
            spend_loop_budget();
          }
          assign(clock, index);
          advance_cycle();
          if (callback) {
            checkpoint(callback, frame, *top_index, index);
          }
          b_.CreateStore(b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtPeriod)), tick_period_);
          for (auto n = ln_.get_sibling_next(start); n.is_valid(); n = ln_.get_sibling_next(n)) {
            statement(n);
            if (terminated()) {
              break;
            }
          }
        },
        start_index);
    continue_target_ = nullptr;
    break_target_ = nullptr;
    in_tick_ = false;
    b_.CreateStore(i64(-1), tick_period_);
    locals_.erase(std::string(clock));
    if (!saved.empty()) {
      locals_.insert(std::move(saved));
    }
  }

  void branch(Lnast_nid arm) {
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* exit = BasicBlock::Create(module_.ctx(), "if.exit", fn);
    while (arm.is_valid() && !N::is_stmts(ln_.get_type(arm))) {
      const auto stmts = ln_.get_sibling_next(arm);
      if (stmts.is_invalid() || !N::is_stmts(ln_.get_type(stmts))) {
        fail(arm, "elaborated if arm has no statement block");
      }
      const auto condition = read(arm).ir;
      if (const auto* known = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
        if (!known->isZero()) {
          block(stmts);
          arm = {};
          break;
        }
        arm = ln_.get_sibling_next(stmts);
        continue;
      }
      auto* taken = BasicBlock::Create(module_.ctx(), "if.then", fn);
      auto* next = BasicBlock::Create(module_.ctx(), "if.next", fn);
      b_.CreateCondBr(b_.CreateIsNotNull(condition), taken, next);
      b_.SetInsertPoint(taken);
      block(stmts);
      if (!terminated()) {
        b_.CreateBr(exit);
      }
      b_.SetInsertPoint(next);
      arm = ln_.get_sibling_next(stmts);
    }
    if (arm.is_valid()) {
      block(arm);
    }
    if (!terminated()) {
      b_.CreateBr(exit);
    }
    b_.SetInsertPoint(exit);
  }

  void assertion(Lnast_nid stmt, Lnast_nid condition) {
    const auto msg = ln_.get_sibling_next(condition);
    const auto source = msg.is_invalid() ? msg : ln_.get_sibling_next(msg);
    Assert_site site{ln_.span_of_nearest(stmt), read_string(source), read_string(msg)};
    const auto ok = b_.CreateIsNotNull(read(condition).ir);
    const auto left = ln_.get_sibling_next(source);
    if (left.is_invalid()) {
      check_assertion(std::move(site), ok);
      return;
    }
    const auto right = ln_.get_sibling_next(left);
    const auto left_text = ln_.get_sibling_next(right);
    const auto op_text = ln_.get_sibling_next(left_text);
    const auto right_text = ln_.get_sibling_next(op_text);
    auto a = read(left);
    auto b = read(right);
    const auto operand = [&](Lnast_nid spelling, Scalar& value) {
      auto label = read_string(spelling);
      const bool literal = !label.empty() && (std::isdigit(static_cast<unsigned char>(label.front())) || label == "true" || label == "false");
      if (!literal && !value.type.sign) {
        value.ir = resize(value, value.type.bits + 1);
        ++value.type.bits;
      }
      return Assert_site::Operand{std::move(label), value.type.bits, literal};
    };
    site.left = operand(left_text, a);
    site.right = operand(right_text, b);
    site.comparison = read_string(op_text);
    check_assertion(std::move(site), ok, std::array{a, b});
  }

  // An assertion of a comb the test calls: the condition, a kind unless it is an `assert`, a message.
  void inlined_assertion(Lnast_nid stmt, Lnast_nid condition) {
    std::string kind = "assert";
    auto msg = ln_.get_sibling_next(condition);
    constexpr std::string_view sentinel = "__fkind__";
    if (!msg.is_invalid() && ln_.get_name(msg).starts_with(sentinel)) {
      kind = ln_.get_name(msg).substr(sentinel.size());
      msg = ln_.get_sibling_next(msg);
    }
    if (kind == "cassert" || kind == "assume_nocheck" || kind == "commit") {
      return;  // checked by uPass; never checked
    }
    auto message = msg.is_invalid() ? std::nullopt : string_literal(ln_, msg);
    check_assertion({ln_.span_of_nearest(stmt), std::move(kind), message ? std::move(*message) : std::string{}}, b_.CreateIsNotNull(read(condition).ir));
  }

  void check_assertion(Assert_site site, Value* condition, std::optional<std::array<Scalar, 2>> operands = std::nullopt) {
    const auto id = asserts_.size();
    asserts_.push_back(std::move(site));
    auto* fn = b_.GetInsertBlock()->getParent();
    auto* rejected = BasicBlock::Create(module_.ctx(), "assert.fail", fn);
    auto* next = BasicBlock::Create(module_.ctx(), "assert.next", fn);
    b_.CreateCondBr(condition, next, rejected);
    b_.SetInsertPoint(rejected);
    b_.CreateStore(b_.CreateAdd(b_.CreateLoad(module_.i64_, failures_), i64(1)), failures_);
    auto* callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtAssert));
    auto* i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, i32, module_.i64_, module_.ptr_, module_.ptr_}, false);
    const auto cycle = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtCycle));
    Value* left = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(module_.ptr_));
    Value* right = left;
    if (operands) {
      left = format_values({(*operands)[0]});
      right = format_values({(*operands)[1]});
    }
    b_.CreateCall(type, callback, {rt_, llvm::ConstantInt::get(i32, id), cycle, left, right});
    b_.CreateBr(next);
    b_.SetInsertPoint(next);
  }

  Value* format_values(const std::vector<Scalar>& values) {
    size_t words = 0;
    for (const auto& value : values) {
      words += (value.type.bits + 63) / 64;
    }
    llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
    auto* buffer = entry_builder.CreateAlloca(llvm::ArrayType::get(module_.i64_, std::max<size_t>(1, words)));
    size_t offset = 0;
    for (const auto& value : values) {
      const unsigned count = (value.type.bits + 63) / 64;
      b_.CreateAlignedStore(resize(value, count * 64), word(buffer, offset), llvm::Align(8));
      offset += count;
    }
    return buffer;
  }

  void format_segment(Format_site& site, std::vector<Scalar>& values, Lnast_nid value_node, std::string_view spec = {}) {
    if (spec.empty() && N::is_ref(ln_.get_type(value_node))) {
      if (const auto piece = in_place_.find(ln_.get_name(value_node)); piece != in_place_.end()) {
        auto& [piece_site, piece_values] = piece->second;
        std::ranges::move(piece_site.segments, std::back_inserter(site.segments));
        std::ranges::move(piece_values, std::back_inserter(values));
        in_place_.erase(piece);
        return;
      }
    }
    if (spec.empty()) {
      if (auto literal = string_literal(ln_, value_node)) {
        site.segments.push_back({.literal = std::move(*literal)});
        return;
      }
    }
    auto value = read(value_node);
    Format_segment segment;
    if (value.type.string) {
      segment.base = 's';
    } else {
      if (!spec.empty() && spec.front() >= '0' && spec.front() <= '9') {
        const auto [end, error] = std::from_chars(spec.data(), spec.data() + spec.size(), segment.digits);
        if (error != std::errc{} || segment.digits > livehd::kMaxIntTypeWidth) {
          fail(value_node, "invalid simulation format width");
        }
        spec.remove_prefix(static_cast<size_t>(end - spec.data()));
      }
      if (!spec.empty() && spec.front() != 's') {
        segment.base = spec.front();
        spec.remove_prefix(1);
      }
      segment.separators = spec == "s";
      if (segment.base == 'h') {
        segment.base = 'x';
      }
      if ((!spec.empty() && !segment.separators) || std::string_view("dboxX").find(segment.base) == std::string_view::npos) {
        fail(value_node, "unsupported simulation format");
      }
      // The formatting ABI interprets the words as signed. Carry an explicit
      // zero sign bit for unsigned decimal values.
      if (segment.base == 'd' && !value.type.sign) {
        value.ir = resize(value, value.type.bits + 1);
        ++value.type.bits;
      }
    }
    segment.bits = value.type.bits;
    site.segments.push_back(std::move(segment));
    values.push_back(value);
  }

  Scalar format_string(Format_site site, const std::vector<Scalar>& values) {
    const auto id = strings_.size();
    strings_.push_back(std::move(site));
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.i64_, {module_.ptr_, i32, module_.ptr_}, false);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtStr));
    const auto value = b_.CreateCall(type, callback, {rt_, llvm::ConstantInt::get(i32, id), format_values(values)});
    return {
        value, {64, false, true}
    };
  }

  size_t reads_of(Lnast_nid node, std::string_view name) const {
    size_t count = N::is_ref(ln_.get_type(node)) && ln_.get_name(node) == name ? 1 : 0;
    for (auto child = ln_.get_first_child(node); child.is_valid(); child = ln_.get_sibling_next(child)) {
      count += reads_of(child, name);
    }
    return count;
  }

  bool formatted_in_place(Lnast_nid stmt, std::string_view name) const {
    if (!Lnast::is_tmp(name) || stmt == guarded_stmt_) {
      return false;
    }
    size_t by_pieces = 0;
    auto next = ln_.get_sibling_next(stmt);
    for (; next.is_valid(); next = ln_.get_sibling_next(next)) {
      const auto type = ln_.get_type(next);
      if (type == N::Lnast_ntype_type_spec) {
        continue;
      }
      if (type != N::Lnast_ntype_func_call) {
        break;
      }
      const auto callee = ln_.get_sibling_next(ln_.get_first_child(next));
      const auto function = callee.is_valid() ? ln_.get_name(callee) : std::string_view{};
      if (function != "String" && function != "__fmt") {
        break;
      }
      by_pieces += reads_of(next, name);
    }
    if (by_pieces == 0) {
      if (next.is_invalid() || ln_.get_type(next) != N::Lnast_ntype_sim_print || reads_of(next, name) != 1) {
        return false;
      }
      next = ln_.get_sibling_next(next);
    }
    size_t after = 0;
    for (; next.is_valid(); next = ln_.get_sibling_next(next)) {
      after += reads_of(next, name);
    }
    return by_pieces <= 1 && after == 0;
  }

  void print(Lnast_nid stmt, std::string_view kind, Lnast_nid first) {
    const auto span = ln_.span_of_nearest(stmt);
    Format_site site;
    site.prefix = std::format("{}:{}:{}:", std::filesystem::path(span.file).filename().string(), span.start_line.value_or(0), kind);
    site.newline = kind == "puts";
    std::vector<Scalar> values;
    for (auto node = first; node.is_valid(); node = ln_.get_sibling_next(node)) {
      format_segment(site, values, node);
    }
    const auto id = prints_.size();
    prints_.push_back(std::move(site));
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, i32, module_.ptr_}, false);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtPrint));
    b_.CreateCall(type, callback, {rt_, llvm::ConstantInt::get(i32, id), format_values(values)});
  }

  void function_call(Lnast_nid stmt, std::string_view destination, Lnast_nid callee, Lnast_nid first) {
    const auto function = callee.is_valid() ? ln_.get_name(callee) : std::string_view{};
    // A captured namespace import may remain in a test after upass
    // folds its constants and binds the DUTs. It has no runtime value.
    // Any residual use must still pass the normal lookup checks.
    if (function == "import") {
      return;
    }
    if (function == "std.testplusarg" || function == "std.valueplusarg") {
      assign(destination, plusarg(stmt, destination, first, function == "std.testplusarg"));
      return;
    }
    if (function == "__sim_regref") {
      const auto unit = read_string(first);
      const auto path = read_string(ln_.get_sibling_next(first));
      const auto ref = cell_reference(unit, path);
      if (!ref) {
        fail(stmt, std::format("regref names no scalar cell '{}/{}'", unit, path));
      }
      references_.insert_or_assign(std::string(destination), *ref);
      reference_declarations_.emplace(destination);
      return;
    }
    if (function == "wrap" && first.is_valid() && N::is_store(ln_.get_type(first))) {
      const auto value = read(ln_.get_sibling_next(ln_.get_first_child(first)));
      const auto binding = ln_.get_sibling_next(first);
      const auto target = binding.is_invalid() ? binding : ln_.get_sibling_next(ln_.get_first_child(binding));
      const auto name = target.is_invalid() ? std::string_view{} : ln_.get_name(target);
      auto type = value.type;
      if (const auto local = locals_.find(name); local != locals_.end()) {
        type = local->second.type;
      } else if (const auto dot = name.find('.'); dot != name.npos) {
        if (const auto instance = instances_.find(name.substr(0, dot)); instance != instances_.end()) {
          const auto& field = port(stmt, instance->second, name.substr(dot + 1));
          type = {field.bits, field.sign};
        }
      }
      assign(destination, {resize(value, type.bits), type});
      return;
    }
    if (const auto cast = upass::classify_typecast(function); cast && cast->kind != upass::Typecast_kind::to_string) {
      const auto input = read(first);
      if (cast->kind == upass::Typecast_kind::to_bool) {
        assign(destination, {
                                b_.CreateIsNotNull(input.ir), {1, false}
        });
      } else if (cast->kind == upass::Typecast_kind::to_sized) {
        const auto bits = static_cast<unsigned>(cast->sized_bits);
        if (bits == 0 || bits > livehd::kMaxIntTypeWidth) {
          fail(stmt, "elaborated integer cast has an invalid width");
        }
        assign(destination, {
                                resize(input, bits), {bits, cast->sized_signed}
        });
      } else {
        assign(destination, {
                                input.ir, {input.type.bits, cast->kind == upass::Typecast_kind::to_signed}
        });
      }
      return;
    }
    Format_site site;
    std::vector<Scalar> values;
    if (function == "String") {
      for (auto node = first; node.is_valid(); node = ln_.get_sibling_next(node)) {
        format_segment(site, values, node);
      }
    } else if (function == "__fmt" && first.is_valid()) {
      const auto spec = read_string(ln_.get_sibling_next(first));
      format_segment(site, values, first, spec);
    } else {
      fail(stmt, std::format("unsupported elaborated test call '{}'", function));
    }
    if (formatted_in_place(stmt, destination)) {
      in_place_.insert_or_assign(std::string(destination), std::pair{std::move(site), std::move(values)});
      return;
    }
    assign(destination, format_string(std::move(site), values));
  }

  Scalar plusarg(Lnast_nid stmt, std::string_view name, Lnast_nid first, bool presence) {
    const auto key = read(first);
    if (!key.type.string) {
      fail(stmt, "test plusarg key must be a string");
    }
    auto fallback = ln_.get_sibling_next(first);
    if (fallback.is_valid() && N::is_store(ln_.get_type(fallback))) {
      fallback = ln_.get_sibling_next(ln_.get_first_child(fallback));
    }
    const bool has_default = fallback.is_valid();
    const auto initial = has_default ? read(fallback)
                                     : Scalar{
                                           i64(0), {64, false}
    };
    auto expected = range_type(name);
    if (!expected && expected_default_) {
      expected = expected_default_;
    }
    if (!expected) {
      // A declared local receives the result of this call through a compiler
      // temporary. Use the declaration when it is the direct consumer.
      const auto decl = ln_.get_sibling_next(stmt);
      const auto store = decl.is_valid() ? ln_.get_sibling_next(decl) : decl;
      if (store.is_valid() && N::is_declare(ln_.get_type(decl)) && N::is_store(ln_.get_type(store))) {
        const auto variable = ln_.get_first_child(decl);
        const auto destination = ln_.get_first_child(store);
        const auto value = destination.is_valid() ? ln_.get_sibling_next(destination) : destination;
        if (variable.is_valid() && value.is_valid() && ln_.get_name(variable) == ln_.get_name(destination) && N::is_ref(ln_.get_type(value))
            && ln_.get_name(value) == name) {
          expected = scalar_type(ln_, ln_.get_sibling_next(variable));
        }
      }
    }
    if (presence || initial.type.string || (expected && expected->string)) {
      const auto type = llvm::FunctionType::get(module_.i64_, {module_.ptr_, module_.i64_, module_.i64_, module_.i64_, module_.i64_}, false);
      const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtPlusarg));
      const auto value = b_.CreateCall(type, callback, {rt_, i64(presence ? 0 : 2), key.ir, initial.ir, i64(has_default)});
      return presence ? Scalar{b_.CreateIsNotNull(value), {1, false}} : Scalar{value, {64, false, true}};
    }
    if (!expected) {
      fail(stmt, "cannot bound the integer simulation argument; give its value a type");
    }
    const auto buffer = format_values({
        {resize(initial, expected->bits), *expected}
    });
    const auto i32 = module_.ity(32);
    const auto type = llvm::FunctionType::get(module_.void_, {module_.ptr_, module_.i64_, i32, i32, module_.ptr_}, false);
    const auto callback = b_.CreateLoad(module_.ptr_, word(rt_, prp_tb::kRtIntegerPlusarg));
    const auto flags = (has_default ? prp_tb::kPlusargDefault : 0) | (expected->sign ? prp_tb::kPlusargSigned : 0);
    b_.CreateCall(type, callback, {rt_, key.ir, llvm::ConstantInt::get(i32, expected->bits), llvm::ConstantInt::get(i32, flags), buffer});
    const auto value = b_.CreateAlignedLoad(module_.ity(expected->bits), buffer, llvm::Align(8));
    return {value, *expected};
  }

  void statement(Lnast_nid stmt, std::optional<size_t> top_index = std::nullopt) {
    const auto op = ln_.get_type(stmt);
    if (N::is_stmts(op)) {
      block(stmt);
      return;
    }
    const auto first = ln_.get_child(stmt);
    if (first.is_invalid()) {
      fail(stmt, std::format("empty elaborated test node '{}'", N::debug_name(op)));
    }
    const auto second = ln_.get_sibling_next(first);
    const auto third = second.is_invalid() ? second : ln_.get_sibling_next(second);
    const auto name = ln_.get_name(first);
    switch (op) {
      case N::Lnast_ntype_declare:
        if (const auto type = scalar_type(ln_, second)) {
          declare(name, *type);
        } else if (second.is_valid() && N::is_comp_type_array(ln_.get_type(second))) {
          const auto dim = upass::array_level_dim(ln_, second);
          const auto element = scalar_type(ln_, ln_.get_first_child(second));
          if (const auto size = dim.is_valid() ? upass::array_dim_lanes(ln_.get_name(dim)) : std::nullopt; size && element) {
            declare_array(name, *element, static_cast<size_t>(*size));
          }
        }
        return;
      case N::Lnast_ntype_store: {
        if (!Lnast_io_entry::default_value_param(name).empty()) {
          return;
        }
        if (third.is_invalid()) {
          const auto source_name = ln_.get_name(second);
          if (N::is_ref(ln_.get_type(second)) && reference_declarations_.contains(source_name)) {
            const auto ref = references_.find(source_name)->second;
            references_.insert_or_assign(std::string(name), ref);
          } else if (const auto ref = references_.find(name); ref != references_.end()) {
            write_field(*ref->second.instance, *ref->second.field, read(second));
          } else if (const auto source = arrays_.find(source_name); source != arrays_.end() && N::is_ref(ln_.get_type(second))) {
            copy_array(stmt, name, source->second);
          } else if (const auto tuple = tuples_.find(source_name); tuple != tuples_.end() && N::is_ref(ln_.get_type(second))) {
            const auto entries = tuple->second;
            tuples_.insert_or_assign(std::string(name), entries);
          } else {
            const auto value = read(second);
            const auto* shape = value.type.packed;
            if (shape && value.type.depth == shape->inner_dims.size() && !Lnast::is_tmp(name)) {
              // A named copy is a snapshot. Use the normal local array
              // storage so later indexed stores and reads share the same slots.
              const auto lanes = static_cast<size_t>(value.type.depth ? shape->inner_dims.back() : shape->array_size);
              const auto width = static_cast<unsigned>(value.type.bits / lanes);
              const auto& target = declare_array(name, {width, shape->elem_signed}, lanes);
              if (target.size != lanes) {
                fail(stmt, "test array assignment changes its length");
              }
              arrays_.find(name)->second.lane_bits = width;
              for (size_t i = 0; i < lanes; ++i) {
                auto* lane = b_.CreateTruncOrBitCast(b_.CreateLShr(value.ir, i * width), module_.ity(width));
                b_.CreateStore(resize(
                                   {
                                       lane, {width, shape->elem_signed}
                },
                                   target.element.bits),
                               array_lane(target, i64(i)));
              }
            } else {
              assign(name, value);
            }
          }
          return;
        }
        const auto rhs = ln_.get_last_child(stmt);
        if (const auto in = instances_.find(name); in != instances_.end()) {
          const auto& d = in->second;
          const auto path = field_path(second, rhs);
          if (clock_port(d, path)) {
            if (d.level != nullptr) {
              b_.CreateStore(resize(read(rhs), 1), d.level);
            }
            return;
          }
          const auto* field = d.dut.find(path);
          if (!field && N::is_ref(ln_.get_type(rhs))) {
            const auto source = ln_.get_name(rhs);
            if (const auto tuple = tuples_.find(source); tuple != tuples_.end()) {
              write_tuple(stmt, d, path, tuple->second);
              return;
            }
            if (const auto array = arrays_.find(source); array != arrays_.end()) {
              const auto& shape = array->second;
              std::vector<Tuple_entry> entries;
              for (size_t i = 0; i < shape.size; ++i) {
                const auto slot = array_lane(shape, i64(i));
                entries.push_back({
                    {},
                    {b_.CreateLoad(module_.ity(shape.element.bits), slot), shape.element},
                    {}
                });
              }
              write_tuple(stmt, d, path, entries);
              return;
            }
          }
          if (!field || field->kind != Dut_field::input) {
            fail(stmt, std::format("cannot drive '{}.{}': not an input port", name, path));
          }
          write_field(d, *field, read(rhs));
          return;
        }
        if (const auto hit = arrays_.find(name); hit != arrays_.end() && third == rhs) {
          const auto& array = hit->second;
          const auto [valid, slot] = array_index(array, read(second));
          const auto previous = b_.CreateLoad(module_.ity(array.element.bits), slot);
          b_.CreateStore(b_.CreateSelect(valid, resize(read(rhs), array.element.bits), previous), slot);
          return;
        }
        fail(stmt, "unbound testbench instance");
      }
      case N::Lnast_ntype_sim_instance  : return;
      case N::Lnast_ntype_sim_cell_write: {
        const auto ref = references_.find(name);
        if (ref == references_.end()) {
          fail(stmt, std::format("unbound register reference '{}'", name));
        }
        write_field(*ref->second.instance, *ref->second.field, read(second));
        return;
      }
      case N::Lnast_ntype_tuple_add: make_array(stmt, name, second); return;
      case N::Lnast_ntype_tuple_get: {
        if (second.is_valid()) {
          if (const auto in = instances_.find(ln_.get_name(second)); in != instances_.end()) {
            const auto& d = in->second;
            const auto path = field_path(third, {});
            if (clock_port(d, path)) {
              const auto cycle = b_.CreateLoad(module_.i64_, word(rt_, prp_tb::kRtCycle));
              assign(name, {
                               b_.CreateSelect(b_.CreateICmpSLT(cycle, i64(0)), i64(0), cycle), {64, false}
              });
              return;
            }
            if (const auto* field = d.dut.find(path); !field || field->kind == Dut_field::memory) {
              if (read_memory_path(stmt, name, {&d, {}, std::nullopt}, third)) {
                return;
              }
            }
            const auto& f = port(stmt, d, path);
            assign(name, read_field(d, f));
            return;
          }
          if (packed_lane(name, second, third)) {
            return;
          }
          if (const auto prefix = memory_paths_.find(ln_.get_name(second)); prefix != memory_paths_.end()
              && read_memory_path(stmt, name, prefix->second, third)) {
            return;
          }
          if (const auto hit = arrays_.find(ln_.get_name(second)); hit != arrays_.end() && third.is_valid() && ln_.get_sibling_next(third).is_invalid()) {
            const auto& array = hit->second;
            const auto [valid, slot] = array_index(array, read(third));
            const auto type = module_.ity(array.element.bits);
            const auto value = b_.CreateLoad(type, slot);
            assign(name, {b_.CreateSelect(valid, value, llvm::ConstantInt::get(type, 0)), array.element});
            return;
          }
        }
        fail(stmt, std::format("unbound test field read from '{}'", ln_.get_name(second)));
      }
      case N::Lnast_ntype_type_spec:
        // The type facts were already collected by uPass.
        return;
      case N::Lnast_ntype_tick         : tick(stmt, first, second, top_index); return;
      case N::Lnast_ntype_func_break   :
      case N::Lnast_ntype_func_continue: {
        auto* target = N::is_func_break(op) ? break_target_ : continue_target_;
        if (!target) {
          fail(stmt, std::format("'{}' needs an enclosing tick", N::debug_name(op)));
        }
        b_.CreateBr(target);
        return;
      }
      case N::Lnast_ntype_step:
        if (N::is_const(ln_.get_type(first)) && ln_.get_name(first) == "1") {
          advance();
        } else {
          counted_loop(read(first), "step", [&](Scalar, BasicBlock*, BasicBlock*) {
            spend_loop_budget();
            advance();
          });
        }
        return;
      case N::Lnast_ntype_if        :
      case N::Lnast_ntype_unique_if : branch(first); return;
      case N::Lnast_ntype_sim_assert: assertion(stmt, first); return;
      case N::Lnast_ntype_cassert   : inlined_assertion(stmt, first); return;
      case N::Lnast_ntype_sim_print : print(stmt, name, second); return;
      case N::Lnast_ntype_func_call : function_call(stmt, name, second, third); return;
      case N::Lnast_ntype_func_has  : {
        const auto found = instances_.find(ln_.get_name(second));
        if (found == instances_.end()) {
          fail(stmt, "'has' needs an elaborated DUT instance");
        }
        const auto key = read_string(third);
        const auto& instance = found->second;
        const auto field = instance.dut.find(key);
        static_booleans_.insert_or_assign(std::string(name), (field && field->kind != Dut_field::memory) || clock_port(instance, key));
        return;
      }
      case N::Lnast_ntype_log_not: {
        const auto value = b_.CreateIsNull(read(second).ir);
        if (const auto* known = llvm::dyn_cast<llvm::ConstantInt>(value); known && Lnast::is_tmp(name)) {
          static_booleans_.insert_or_assign(std::string(name), !known->isZero());
        } else {
          assign(name, {
                           value, {1, false}
          });
        }
        return;
      }
      case N::Lnast_ntype_bit_not:
      case N::Lnast_ntype_sext   : {
        const auto value = read(second);
        unsigned bits = value.type.bits + !value.type.sign;
        if (third.is_valid()) {
          const auto bound = upass::integer_bound(ln_, third);
          if (bound.kind != upass::Integer_bound::Kind::constant || !bound.value.is_just_i64() || bound.value.is_negative()
              || bound.value.to_just_i64() >= livehd::kMaxIntTypeWidth + !N::is_sext(op)) {
            fail(stmt, "invalid bit width in elaborated test expression");
          }
          bits = static_cast<unsigned>(bound.value.to_just_i64()) + N::is_sext(op);
        }
        if (bits == 0) {
          fail(stmt, "elaborated complement has zero width");
        }
        const auto resized = resize(value, bits);
        assign(name, {
                         N::is_sext(op) ? resized : b_.CreateNot(resized), {bits, !third.is_valid() || N::is_sext(op)}
        });
        return;
      }
      case N::Lnast_ntype_range:
        // Iterator bounds have already been consumed by uPass. A range
        // cannot be read as a scalar by the emitted program.
        return;
      case N::Lnast_ntype_concat: {
        // uPass has resolved the layout. As in lnast_llvm, the first lane is
        // the most significant and the signedness belongs to each lane.
        Value* packed = nullptr;
        unsigned bits = 0;
        for (auto lane = second; lane.is_valid();) {
          const auto size = ln_.get_sibling_next(lane);
          if (size.is_invalid() || !N::is_const(ln_.get_type(size))) {
            fail(stmt, "missing concatenation lane width");
          }
          const auto text = ln_.get_name(size);
          unsigned width = 0;
          const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), width);
          if (err != std::errc{} || end != text.data() + text.size() || !width || width > livehd::kMaxIntTypeWidth - bits) {
            fail(size, "invalid concatenation lane width");
          }
          bits += width;
          auto* part = resize(read(lane), width);
          if (packed) {
            auto* type = module_.ity(bits);
            packed = b_.CreateOr(b_.CreateShl(b_.CreateZExt(packed, type), width), b_.CreateZExt(part, type));
          } else {
            packed = part;
          }
          lane = ln_.get_sibling_next(size);
        }
        if (!packed) {
          fail(stmt, "empty test concatenation");
        }
        assign(name, {
                         packed, {bits, false}
        });
        return;
      }
      case N::Lnast_ntype_get_mask: {
        const auto hi = third.is_invalid() ? third : ln_.get_sibling_next(third);
        const auto window = upass::selection_window(ln_, third, hi, true);
        if (!window) {
          if (const auto bits = upass::indexed_test_width(ln_, stmt, third, hi)) {
            assign(name, {shift(read(second), read(third), *bits, false), {*bits, false}});
            return;
          }
          fail(stmt, "test bit selection needs a bounded constant width");
        }
        if (window->hi > livehd::kMaxIntTypeWidth) {
          fail(stmt, "test bit selection exceeds the maximum width");
        }
        const auto source = read(second);
        const auto width = std::max(window->hi, source.type.bits);
        const auto selected = b_.CreateLShr(resize(source, width), window->lo);
        const Type type{window->hi - window->lo, false};
        assign(name, {b_.CreateIntCast(selected, module_.ity(type.bits), false), type});
        return;
      }
      case N::Lnast_ntype_set_mask: {
        const auto lo = third.is_invalid() ? third : ln_.get_sibling_next(third);
        const auto hi = lo.is_invalid() ? lo : ln_.get_sibling_next(lo);
        const auto window = upass::selection_window(ln_, lo, hi);
        if (!window) {
          const auto width = upass::indexed_test_width(ln_, stmt, lo, hi);
          if (!width) {
            fail(stmt, "test bit assignment needs a bounded constant width");
          }
          // A variable index changes the position, not the declared
          // width. Use the same saturating shift as indexed reads to
          // avoid LLVM poison at or beyond the end of the destination.
          const auto base = read(second);
          const auto index = read(lo);
          // Constant propagation can narrow the old value to one
          // bit even when the updated variable is a wide register.
          // A masked write normally lowers to a temporary followed
          // by a store. Take the width from that exact scalar store.
          auto target = locals_.find(name);
          const auto next = ln_.get_sibling_next(stmt);
          if (Lnast::is_tmp(name) && next.is_valid() && N::is_store(ln_.get_type(next))) {
            const auto dst = ln_.get_first_child(next);
            const auto src = dst.is_invalid() ? dst : ln_.get_sibling_next(dst);
            if (src.is_valid() && N::is_ref(ln_.get_type(src)) && ln_.get_name(src) == name && ln_.get_sibling_next(src).is_invalid()) {
              target = locals_.find(ln_.get_name(dst));
            }
          }
          const auto type = target == locals_.end() ? base.type : target->second.type;
          const auto bits = type.bits;
          const auto ones = llvm::APInt::getLowBitsSet(bits, std::min(bits, *width));
          const auto mask = shift({llvm::ConstantInt::get(module_.ctx(), ones), {bits, false}}, index, bits, true);
          const auto part = shift(read(third), index, bits, true);
          assign(name, {b_.CreateOr(b_.CreateAnd(resize(base, bits), b_.CreateNot(mask)), b_.CreateAnd(part, mask)), type});
          return;
        }
        if (window->hi > livehd::kMaxIntTypeWidth) {
          fail(stmt, "test bit assignment exceeds the maximum width");
        }
        const auto base = read(second);
        const auto incoming = read(third);
        const Type type{std::max(window->hi, base.type.bits), base.type.sign};
        const auto mask = llvm::APInt::getBitsSet(type.bits, window->lo, window->hi);
        const auto part = b_.CreateShl(resize(incoming, type.bits), window->lo);
        const auto keep = b_.CreateAnd(resize(base, type.bits), llvm::ConstantInt::get(module_.ctx(), ~mask));
        const auto insert = b_.CreateAnd(part, llvm::ConstantInt::get(module_.ctx(), mask));
        assign(name, {b_.CreateOr(keep, insert), type});
        return;
      }
      case N::Lnast_ntype_plus   :
      case N::Lnast_ntype_minus  :
      case N::Lnast_ntype_mult   :
      case N::Lnast_ntype_div    :
      case N::Lnast_ntype_mod    :
      case N::Lnast_ntype_shl    :
      case N::Lnast_ntype_sra    :
      case N::Lnast_ntype_log_and:
      case N::Lnast_ntype_log_or :
      case N::Lnast_ntype_bit_and:
      case N::Lnast_ntype_bit_or :
      case N::Lnast_ntype_bit_xor:
      case N::Lnast_ntype_eq     :
      case N::Lnast_ntype_ne     :
      case N::Lnast_ntype_lt     :
      case N::Lnast_ntype_le     :
      case N::Lnast_ntype_gt     :
      case N::Lnast_ntype_ge     : binary(stmt, op, name, second, third); return;
      default                    : fail(stmt, std::format("unsupported elaborated test node '{}'", N::debug_name(op)));
    }
  }

  void binary(Lnast_nid stmt, N::Lnast_ntype_int op, std::string_view name, Lnast_nid lhs, Lnast_nid rhs) {
    const bool variadic
        = N::is_plus(op) || N::is_mult(op) || N::is_bit_and(op) || N::is_bit_or(op) || N::is_bit_xor(op) || N::is_log_and(op) || N::is_log_or(op);
    if (rhs.is_invalid() || (!variadic && ln_.get_sibling_next(rhs).is_valid())) {
      fail(stmt, "expected exactly two test operands");
    }
    const auto left = read(lhs);
    const auto right = read(rhs);
    const unsigned common = std::max(left.type.bits, right.type.bits) + (left.type.sign != right.type.sign);
    const bool signed_operands = left.type.sign || right.type.sign;
    auto predicate = llvm::CmpInst::BAD_ICMP_PREDICATE;
    switch (op) {
      case N::Lnast_ntype_eq: predicate = llvm::CmpInst::ICMP_EQ; break;
      case N::Lnast_ntype_ne: predicate = llvm::CmpInst::ICMP_NE; break;
      case N::Lnast_ntype_lt: predicate = signed_operands ? llvm::CmpInst::ICMP_SLT : llvm::CmpInst::ICMP_ULT; break;
      case N::Lnast_ntype_le: predicate = signed_operands ? llvm::CmpInst::ICMP_SLE : llvm::CmpInst::ICMP_ULE; break;
      case N::Lnast_ntype_gt: predicate = signed_operands ? llvm::CmpInst::ICMP_SGT : llvm::CmpInst::ICMP_UGT; break;
      case N::Lnast_ntype_ge: predicate = signed_operands ? llvm::CmpInst::ICMP_SGE : llvm::CmpInst::ICMP_UGE; break;
      default               : break;
    }
    if (predicate != llvm::CmpInst::BAD_ICMP_PREDICATE) {
      assign(name, {
                       b_.CreateICmp(predicate, resize(left, common), resize(right, common)), {1, false}
      });
      return;
    }
    if (N::is_log_and(op) || N::is_log_or(op)) {
      auto* result = b_.CreateIsNotNull(left.ir);
      for (auto node = rhs; node.is_valid(); node = ln_.get_sibling_next(node)) {
        const auto truth = b_.CreateIsNotNull((node == rhs ? right : read(node)).ir);
        result = N::is_log_and(op) ? b_.CreateAnd(result, truth) : b_.CreateOr(result, truth);
      }
      if (const auto* known = llvm::dyn_cast<llvm::ConstantInt>(result); known && Lnast::is_tmp(name)) {
        static_booleans_.insert_or_assign(std::string(name), !known->isZero());
      } else {
        assign(name, {
                         result, {1, false}
        });
      }
      return;
    }
    std::vector<Scalar> more;
    auto interval = upass::integer_transfer(op, operand_range(lhs, left), operand_range(rhs, right));
    for (auto node = ln_.get_sibling_next(rhs); node.is_valid(); node = ln_.get_sibling_next(node)) {
      const auto value = read(node);
      more.push_back(value);
      if (interval) {
        interval = upass::integer_transfer(op, *interval, operand_range(node, value));
      }
    }
    const auto type = interval ? std::optional{Type{interval->bits, interval->is_signed}} : range_type(name);
    if (!type) {
      fail(stmt, std::format("test value '{}' has no bounded range; add a type", name));
    }
    const auto a = resize(left, type->bits);
    const auto b = resize(right, type->bits);
    Value* result = nullptr;
    const auto combine = [&](Value* x, Value* y) -> Value* {
      switch (op) {
        case N::Lnast_ntype_plus   : return b_.CreateAdd(x, y);
        case N::Lnast_ntype_mult   : return b_.CreateMul(x, y);
        case N::Lnast_ntype_bit_and: return b_.CreateAnd(x, y);
        case N::Lnast_ntype_bit_or : return b_.CreateOr(x, y);
        case N::Lnast_ntype_bit_xor: return b_.CreateXor(x, y);
        default                    : fail(stmt, "unsupported variadic test operator");
      }
    };
    switch (op) {
      case N::Lnast_ntype_plus   :
      case N::Lnast_ntype_mult   :
      case N::Lnast_ntype_bit_and:
      case N::Lnast_ntype_bit_or :
      case N::Lnast_ntype_bit_xor:
        result = combine(a, b);
        for (const auto& operand : more) {
          result = combine(result, resize(operand, type->bits));
        }
        break;
      case N::Lnast_ntype_minus: result = b_.CreateSub(a, b); break;
      case N::Lnast_ntype_div  :
      case N::Lnast_ntype_mod  : {
        const auto width = std::max(type->bits, common + signed_operands);
        const auto x = resize(left, width);
        const auto y = resize(right, width);
        const auto zero = llvm::ConstantInt::get(module_.ity(width), 0);
        const auto one = llvm::ConstantInt::get(module_.ity(width), 1);
        const auto empty = b_.CreateICmpEQ(y, zero);
        const auto denominator = b_.CreateSelect(empty, one, y);
        Value* quotient;
        if (N::is_div(op)) {
          quotient = signed_operands ? b_.CreateSDiv(x, denominator) : b_.CreateUDiv(x, denominator);
        } else {
          quotient = signed_operands ? b_.CreateSRem(x, denominator) : b_.CreateURem(x, denominator);
        }
        result = b_.CreateIntCast(b_.CreateSelect(empty, zero, quotient), module_.ity(type->bits), signed_operands);
        break;
      }
      case N::Lnast_ntype_shl:
      case N::Lnast_ntype_sra: {
        result = shift(left, right, type->bits, N::is_shl(op));
        break;
      }
      default: fail(stmt, "unsupported elaborated binary operator");
    }
    assign(name, {result, *type});
  }

  Value* shift(Scalar left, Scalar right, unsigned bits, bool shl) {
    const auto width = shl ? bits : std::max(bits, left.type.bits);
    const auto x = resize(left, width);
    const auto amount_bits = std::max<unsigned>(right.type.bits, std::bit_width(width));
    const auto amount = resize(right, amount_bits);
    const auto overflow = b_.CreateICmpUGE(amount, llvm::ConstantInt::get(module_.ity(amount_bits), width));
    if (width > kMaxBarrelShift && !llvm::isa<llvm::ConstantInt>(amount) && module_.mod().getDataLayout().isLittleEndian()) {
      const auto shifted = shift_words(x, shl, !shl && left.type.sign, amount, overflow, width);
      return shl ? shifted : b_.CreateIntCast(shifted, module_.ity(bits), left.type.sign);
    }
    const auto bound = llvm::ConstantInt::get(module_.ity(width), width - 1);
    const auto safe = b_.CreateSelect(overflow, bound, b_.CreateIntCast(amount, module_.ity(width), false));
    if (shl) {
      const auto zero = llvm::ConstantInt::get(module_.ity(width), 0);
      return b_.CreateSelect(overflow, zero, b_.CreateShl(x, safe));
    } else {
      const auto shifted = left.type.sign ? b_.CreateAShr(x, safe) : b_.CreateLShr(x, safe);
      const auto zero = llvm::ConstantInt::get(module_.ity(width), 0);
      const auto extension = left.type.sign ? b_.CreateAShr(x, bound) : zero;
      return b_.CreateIntCast(b_.CreateSelect(overflow, extension, shifted), module_.ity(bits), left.type.sign);
    }
  }

  // Legalizing a variable shift of iN creates a barrel of dependent half-width shifts that grows faster than N.
  // Use a loop over packed 64-bit words for wide operands, as in pass/lnast_llvm. Constant amounts keep the direct shift.
  static constexpr unsigned kMaxBarrelShift = 4096;
  // `x` (width bits) shifted by `amount`; `oversized` (amount >= width) gives the fill: zero, or the sign of an
  // arithmetic right shift.
  Value* shift_words(Value* x, bool left_shift, bool arithmetic, Value* amount, Value* oversized, unsigned width) {
    auto* i64 = module_.i64_;
    const size_t words = (size_t(width) + 63) / 64;
    auto* packed = module_.ity(unsigned(words * 64));
    auto* array = llvm::ArrayType::get(i64, words);
    llvm::IRBuilder<> entry_builder(entry_, entry_->begin());
    auto* source = entry_builder.CreateAlloca(array, nullptr, "shift.source");
    auto* output = entry_builder.CreateAlloca(array, nullptr, "shift.output");
    b_.CreateStore(b_.CreateIntCast(x, packed, arithmetic), source);
    auto* count = b_.CreateIntCast(amount, i64, false);  // only read when it is not oversized
    auto* skip = b_.CreateLShr(count, llvm::ConstantInt::get(i64, 6));
    auto* bits = b_.CreateAnd(count, llvm::ConstantInt::get(i64, 63));
    Value* fill = llvm::ConstantInt::get(i64, 0);
    if (arithmetic) {
      fill = b_.CreateSExt(b_.CreateTrunc(b_.CreateLShr(x, llvm::ConstantInt::get(x->getType(), width - 1)), llvm::Type::getInt1Ty(module_.ctx())), i64);
    }
    auto* in_range = b_.CreateNot(oversized);
    auto* function = b_.GetInsertBlock()->getParent();
    auto* before = b_.GetInsertBlock();
    auto* loop = BasicBlock::Create(module_.ctx(), "shift.loop", function);
    auto* done = BasicBlock::Create(module_.ctx(), "shift.done", function);
    b_.CreateBr(loop);
    b_.SetInsertPoint(loop);
    auto* index = b_.CreatePHI(i64, 2, "shift.word");
    index->addIncoming(llvm::ConstantInt::get(i64, 0), before);
    const auto word = [&](Value* position, Value* valid) {
      valid = b_.CreateAnd(valid, in_range);
      auto* at = b_.CreateInBoundsGEP(i64, source, b_.CreateSelect(valid, position, llvm::ConstantInt::get(i64, 0)));
      return b_.CreateSelect(valid, b_.CreateLoad(i64, at), fill);
    };
    Value* shifted;
    if (left_shift) {
      auto* position = b_.CreateSub(index, skip);
      auto* low = word(position, b_.CreateICmpUGE(index, skip));
      auto* high = word(b_.CreateSub(position, llvm::ConstantInt::get(i64, 1)), b_.CreateICmpUGT(index, skip));
      shifted = b_.CreateIntrinsic(llvm::Intrinsic::fshl, {i64}, {low, high, bits});
    } else {
      auto* position = b_.CreateAdd(index, skip);
      auto* next = b_.CreateAdd(position, llvm::ConstantInt::get(i64, 1));
      auto* low = word(position, b_.CreateICmpULT(position, llvm::ConstantInt::get(i64, words)));
      auto* high = word(next, b_.CreateICmpULT(next, llvm::ConstantInt::get(i64, words)));
      shifted = b_.CreateIntrinsic(llvm::Intrinsic::fshr, {i64}, {high, low, bits});
    }
    b_.CreateStore(shifted, b_.CreateInBoundsGEP(i64, output, index));
    auto* next = b_.CreateAdd(index, llvm::ConstantInt::get(i64, 1));
    auto* backedge = b_.CreateCondBr(b_.CreateICmpULT(next, llvm::ConstantInt::get(i64, words)), loop, done);
    index->addIncoming(next, loop);
    // Unrolled, the loop is the barrel again.
    auto* no_unroll = llvm::MDNode::get(module_.ctx(), {llvm::MDString::get(module_.ctx(), "llvm.loop.unroll.disable")});
    auto* loop_id = llvm::MDNode::getDistinct(module_.ctx(), {nullptr, no_unroll});
    loop_id->replaceOperandWith(0, loop_id);
    backedge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
    b_.SetInsertPoint(done);
    return b_.CreateTrunc(b_.CreateLoad(packed, output), module_.ity(width));
  }

  Module_gen& module_;
  llvm::IRBuilder<>& b_;
  const Lnast& ln_;
  std::span<const Dut> duts_;
  std::span<const std::shared_ptr<Lnast>> design_;
  std::set<std::string>& used_duts_;
  const bool trace_;
  bool in_tick_ = false;
  BasicBlock* continue_target_ = nullptr;
  BasicBlock* break_target_ = nullptr;
  BasicBlock* entry_ = nullptr;
  Value* rt_ = nullptr;
  Value* state_ = nullptr;
  Value* args_ = nullptr;
  llvm::AllocaInst* failures_ = nullptr;
  llvm::AllocaInst* tick_period_ = nullptr;  // Rt::period at the start of the tick iteration; -1 outside a tick
  BasicBlock* failed_stop_ = nullptr;
  size_t state_words_ = 0;
  size_t frame_words_ = 0;
  uint64_t frames_ = hash_util::kFnv1a64_offset;
  std::map<std::string, Local, std::less<>> locals_;
  std::map<std::string, Array, std::less<>> arrays_;
  std::map<std::string, std::vector<Tuple_entry>, std::less<>> tuples_;
  std::map<std::string, bool, std::less<>> static_booleans_;
  std::map<std::string, std::pair<Format_site, std::vector<Scalar>>, std::less<>> in_place_;
  Lnast_nid guarded_stmt_{};
  std::map<std::string, Cell_ref, std::less<>> references_;
  std::set<std::string_view, std::less<>> reference_declarations_;
  upass::Test_ranges ranges_;
  std::map<std::string, Instance, std::less<>> instances_;
  std::vector<std::string> instance_order_;
  std::vector<Assert_site> asserts_;
  std::vector<Format_site> prints_, strings_;
  std::vector<Unknown_site> unknowns_;
  std::optional<Type> expected_default_;
};

}  // namespace

std::expected<std::vector<Test_dut_binding>, Elaboration_error> test_dut_bindings(const Lnast& ln) {
  const auto root = ln.get_root();
  if (root.is_invalid()) {
    return std::unexpected(Elaboration_error{{}, "expected an elaborated test root"});
  }
  if (!ln.is_test()) {
    return std::unexpected(Elaboration_error{ln.span_of_nearest(root), "expected an elaborated test root"});
  }
  std::map<std::string_view, size_t> instances;
  std::vector<Test_dut_binding> bindings;
  for (auto stmt : ln.depth_preorder(root)) {
    if (!N::is_sim_instance(ln.get_type(stmt))) {
      continue;
    }
    const auto name = ln.get_first_child(stmt);
    const auto artifact = name.is_invalid() ? name : ln.get_sibling_next(name);
    const auto target = string_literal(ln, artifact);
    if (name.is_invalid() || !N::is_ref(ln.get_type(name)) || !target || target->empty()) {
      return std::unexpected(Elaboration_error{ln.span_of_nearest(stmt), "invalid elaborated DUT binding"});
    }
    const auto local = ln.get_name(name);
    if (!instances.try_emplace(local, bindings.size()).second) {
      return std::unexpected(Elaboration_error{ln.span_of_nearest(stmt), std::format("DUT instance '{}' is already bound", local)});
    }
    bindings.push_back({std::string(local), *target, Lnast_nid(stmt), {}});
  }

  for (auto stmt : ln.depth_preorder(root)) {
    const auto op = ln.get_type(stmt);
    if (N::is_func_call(op)) {
      const auto callee = ln.get_sibling_next(ln.get_first_child(stmt));
      if (callee.is_valid() && ln.get_name(callee) == "__sim_unsupported_statement") {
        const auto kind = ln.get_name(ln.get_sibling_next(callee));
        return std::unexpected(Elaboration_error{ln.span_of_nearest(stmt),
                                                 std::format("unsupported statement in test {}: `{}`; use `tick` for a cycle loop", ln.test_name(), kind),
                                                 "test-unsupported-statement", "unsupported"});
      }
      if (callee.is_valid() && ln.get_name(callee) == "__sim_regref") {
        const auto target = ln.get_sibling_next(callee);
        const auto unit = string_literal(ln, target);
        const auto path = string_literal(ln, ln.get_sibling_next(target));
        if (unit && path) {
          if (const auto instance = instances.find(*unit); instance != instances.end()) {
            bindings[instance->second].observed_fields.push_back(*path);
          } else {
            for (auto& binding : bindings) {
              binding.observed_fields.push_back(*path);
            }
          }
        }
      }
    }
    if (!N::is_tuple_get(op) && !N::is_store(op)) {
      continue;
    }
    auto node = ln.get_first_child(stmt);
    if (N::is_tuple_get(op) && node.is_valid()) {
      node = ln.get_sibling_next(node);
    }
    if (node.is_invalid() || !N::is_ref(ln.get_type(node))) {
      continue;
    }
    const auto instance = instances.find(ln.get_name(node));
    if (instance == instances.end()) {
      continue;
    }
    std::string field;
    for (node = ln.get_sibling_next(node); node.is_valid(); node = ln.get_sibling_next(node)) {
      if (!N::is_const(ln.get_type(node)) || (N::is_store(op) && ln.get_sibling_next(node).is_invalid())) {
        break;
      }
      if (!field.empty()) {
        field += '.';
      }
      field += ln.get_name(node);
    }
    if (!field.empty()) {
      bindings[instance->second].observed_fields.push_back(std::move(field));
    }
  }
  for (auto& binding : bindings) {
    auto& paths = binding.observed_fields;
    std::ranges::sort(paths);
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  }
  return bindings;
}

std::expected<void, Elaboration_error> emit_elaborated(const Elaborated_request& request) {
  if (request.roots.empty() || !request.roots.front()) {
    return std::unexpected(Elaboration_error{{}, "no elaborated test roots"});
  }
  rapidjson::StringBuffer serialized;
  try {
    const auto profile = !request.eval_counts && request.use_profile ? read_kernel_profile(request.directory) : Kernel_profile{};
    const auto build = [&](bool trace, rapidjson::StringBuffer& payload) {
      Module_gen module(request.eval_counts, profile.calls.empty() ? nullptr : &profile.calls, profile.max_calls);
      Writer out(payload);
      out.StartObject();
      out.Key("schema_version");
      out.Uint(prp_tb::kRestartSchema);
      text(out, "kind", "sim_tb");
      const auto& first = *request.roots.front();
      const auto source = request.source_file.empty() ? first.span_of_nearest(first.get_root()).file : std::string(request.source_file);
      text(out, "file", source);
      out.Key("tests");
      out.StartArray();
      std::set<std::string> used_duts;
      size_t index = 0;
      for (const auto& ln : request.roots) {
        if (!ln) {
          throw Elaboration_error{{}, "missing test root"};
        }
        Test test(module, *ln, request, used_duts, trace);
        test.emit(std::format("tb_{}", index++), out);
      }
      out.EndArray();
      out.Key("duts");
      out.StartArray();
      for (const auto& stem : used_duts) {
        text(out, stem);
      }
      out.EndArray();
      out.EndObject();

      std::string error;
      const auto object = request.directory / (trace ? prp_tb::kTraceObject : prp_tb::kObject);
      if (!emit_object(module.mod(), object.string(), error, request.dump_bitcode, request.cache_salt)) {
        throw Elaboration_error{{}, std::move(error)};
      }
    };
    build(false, serialized);
    if (request.emit_trace) {
      rapidjson::StringBuffer trace_metadata;
      build(true, trace_metadata);
    }
  } catch (Elaboration_error& e) {
    return std::unexpected(std::move(e));
  }
  std::error_code cleanup_error;
  if (!request.emit_trace) {
    std::filesystem::remove(request.directory / prp_tb::kTraceObject, cleanup_error);
  }
  if (!request.dump_bitcode) {
    std::filesystem::remove(request.directory / "drv.tb.bc", cleanup_error);
  }
  if (!request.dump_bitcode || !request.emit_trace) {
    std::filesystem::remove(request.directory / "drv.tb.trace.bc", cleanup_error);
  }
  const auto path = request.directory / prp_tb::kManifest;
  const std::string_view manifest{serialized.GetString(), serialized.GetSize()};
  if (request.cache_salt && file_utils::read_file(path) == manifest) {
    return {};
  }
  if (const auto ec = file_utils::write_file_atomic(path, manifest)) {
    return std::unexpected(Elaboration_error{{}, std::format("{}: {}", path.string(), ec.message())});
  }
  return {};
}

}  // namespace livehd::sim::tb_llvm
