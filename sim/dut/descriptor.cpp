// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "descriptor.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <limits>
#include <stdexcept>

#include "file_name.hpp"
#include "file_utils.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "sim_native_abi.hpp"

namespace livehd::sim {
namespace {

using Json = rapidjson::Value;
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;

bool file_name(std::string_view name) {
  return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\") == name.npos && name.find('\0') == name.npos;
}

[[noreturn]] void invalid(std::string_view key) { throw std::invalid_argument(std::format("invalid or missing '{}' field", key)); }

const Json& member(const Json& obj, const char* key, bool required = true) {
  static const Json absent;
  const auto it = obj.FindMember(key);
  if (it != obj.MemberEnd()) {
    return it->value;
  }
  if (required) {
    invalid(key);
  }
  return absent;
}

std::string str(const Json& value, const char* key) {
  if (!value.IsString()) {
    invalid(key);
  }
  return {value.GetString(), value.GetStringLength()};
}

std::string text(const Json& obj, const char* key, bool required = false) {
  const auto& v = member(obj, key, required);
  return v.IsNull() && !required ? std::string{} : str(v, key);
}

uint64_t number(const Json& obj, const char* key, bool required = false) {
  const auto& v = member(obj, key, required);
  if (v.IsNull() && !required) {
    return 0;
  }
  if (!v.IsUint64()) {
    invalid(key);
  }
  return v.GetUint64();
}

bool flag(const Json& obj, const char* key) {
  const auto& v = member(obj, key, false);
  if (!v.IsNull() && !v.IsBool()) {
    invalid(key);
  }
  return !v.IsNull() && v.GetBool();
}

template <typename Visit>
void each(const Json& obj, const char* key, Visit visit, bool required = false) {
  const auto& v = member(obj, key, required);
  if (v.IsNull() && !required) {
    return;
  }
  if (!v.IsArray()) {
    invalid(key);
  }
  for (const auto& item : v.GetArray()) {
    visit(item);
  }
}

std::vector<std::string> strings(const Json& obj, const char* key, bool paths = false) {
  std::vector<std::string> out;
  each(
      obj, key,
      [&](const auto& item) {
        auto name = str(item, key);
        if (name.empty() || (paths && !file_name(name))) {
          invalid(key);
        }
        out.push_back(std::move(name));
      },
      paths);
  return out;
}

Dut_field read_field(const Json& j, size_t words, size_t gate_bits) {
  if (!j.IsObject()) {
    invalid("fields");
  }
  Dut_field f;
  f.name = text(j, "name", true);
  const auto bits = number(j, "bits", true);
  if (bits == 0 || bits > std::numeric_limits<uint32_t>::max() - 63) {
    invalid("fields.bits");
  }
  f.bits = static_cast<uint32_t>(bits);
  f.word = number(j, "word", true);
  const auto kind = number(j, "kind", true);
  if (kind > Dut_field::memory) {
    invalid("fields.kind");
  }
  f.kind = static_cast<Dut_field::Kind>(kind);
  f.sign = flag(j, "sign");
  f.entries = number(j, "entries");
  const auto fill = number(j, "fill");
  if (fill > 2 || ((f.kind == Dut_field::memory) != (f.entries > 0)) || f.word >= words) {
    invalid("fields layout");
  }
  f.fill = static_cast<int>(fill);

  const auto value_words = (bits + 63) / 64;
  const auto available = words - f.word;
  if (f.kind == Dut_field::memory) {
    const Native_array_layout layout(f.bits, f.entries);
    if (f.entries > (available * 64) / layout.stride_bits()) {
      invalid("fields memory footprint");
    }
    // The layout the file records (decode checked its layout_version) must be the one this reader
    // places entries by: a file that disagrees is refused, never read by the rule alone.
    const auto recorded = [&](const char* key, uint64_t want, bool is_flag = false) {
      const auto& v = member(j, key, true);
      if (is_flag ? !v.IsBool() : !v.IsUint64()) {
        invalid(key);
      }
      const uint64_t got = is_flag ? uint64_t{v.GetBool()} : v.GetUint64();
      if (got != want) {
        const auto show = [&](uint64_t x) { return is_flag ? std::string(x != 0 ? "true" : "false") : std::to_string(x); };
        throw std::invalid_argument(
            std::format("memory '{}': '{}' is {}, but layout_version {} gives {}", f.name, key, show(got), native_layout_version, show(want)));
      }
    };
    recorded("storage_bits", layout.storage_bits);
    recorded("packed", layout.packed, true);
    recorded("stride_bits", layout.stride_bits());
    recorded("state_words", layout.words());
  } else if (value_words > available) {
    invalid("fields scalar footprint");
  }

  const auto& image = member(j, "image", false);
  if (!image.IsNull()) {
    if (!image.IsObject() || f.kind != Dut_field::memory) {
      invalid("fields.image");
    }
    f.image.path = text(image, "path", true);
    const auto radix = number(image, "radix", true);
    if (f.image.path.empty() || (radix != 2 && radix != 16)) {
      invalid("fields.image");
    }
    f.image.radix = static_cast<int>(radix);
  }
  f.has_init = !member(j, "init", false).IsNull();
  each(j, "init", [&](const auto& item) {
    const std::string hex = str(item, "fields.init");
    if (!hex.starts_with("0x")) {
      invalid("fields.init");
    }
    const char* end = hex.data() + hex.size();
    uint64_t word;
    const auto parsed = std::from_chars(hex.data() + 2, end, word, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
      invalid("fields.init");
    }
    f.init.push_back(word);
  });
  if (f.has_init && f.kind == Dut_field::memory && (f.init.size() / value_words != f.entries || f.init.size() % value_words != 0)) {
    invalid("fields.init length");
  }
  each(j, "marks", [&](const auto& item) {
    if (!item.IsUint() || item.GetUint() >= gate_bits) {
      invalid("fields.marks");
    }
    f.marks.push_back(item.GetUint());
  });
  const auto& pruned = member(j, "pruned", false);
  if (!pruned.IsNull() && (!pruned.IsBool() || (pruned.GetBool() && f.kind != Dut_field::reg && f.kind != Dut_field::memory))) {
    invalid("fields.pruned");
  }
  f.pruned = pruned.IsBool() && pruned.GetBool();
  return f;
}

Dut decode(const Json& j, std::string_view stem) {
  Dut u;
  u.stem = text(j, "stem", true);
  if (u.stem != stem || text(j, "kind", true) != "sim_dut") {
    invalid("descriptor identity");
  }
  const auto schema = number(j, "schema_version", true);
  if (schema == 1) {
    // Schema 1 records no state layout. Every schema 1 file was laid out by layout_version 1, but
    // a reader takes a memory's layout from the file and does not re-derive it: refused.
    throw std::invalid_argument(
        "schema_version 1 records no state layout (no 'layout_version'; no 'storage_bits', 'packed', 'stride_bits' or "
        "'state_words' on a memory): prepare the simulation again with this lhd");
  }
  if (schema != dut_schema_version) {
    throw std::invalid_argument(std::format("schema_version {} is not one this reader knows ({})", schema, dut_schema_version));
  }
  const auto layout = number(j, "layout_version", true);
  if (layout != native_layout_version) {
    throw std::invalid_argument(
        std::format("layout_version {} is not a state layout this reader knows (it reads {})", layout, native_layout_version));
  }
  u.module = text(j, "module", true);
  u.words = number(j, "words", true);
  if (u.words > (std::numeric_limits<size_t>::max() - 63) / 64) {
    invalid("words");
  }
  u.gate_word = number(j, "gate_word");
  u.gate_bits = number(j, "gate_bits");
  if (u.gate_bits != 0 && (u.gate_word >= u.words || (u.gate_bits - 1) / 64 >= u.words - u.gate_word)) {
    invalid("gate layout");
  }
  u.edge = strings(j, "edge");
  u.fall = strings(j, "fall");
  u.settle = strings(j, "settle");
  u.clocks = strings(j, "clocks");
  u.objects = strings(j, "objects", true);
  u.commit = text(j, "commit");
  u.fall_commit = text(j, "fall_commit");
  u.sim_init = text(j, "sim_init");

  const auto& guards = member(j, "edge_guards", false);
  if (!guards.IsNull()) {
    if (!guards.IsArray() || guards.Size() % 4 != 0 || guards.Size() / 4 != u.edge.size()) {
      invalid("edge_guards");
    }
    for (rapidjson::SizeType i = 0; i < guards.Size(); i += 4) {
      if (!guards[i].IsInt64() || !guards[i + 1].IsUint() || !guards[i + 2].IsUint() || !guards[i + 3].IsUint()) {
        invalid("edge_guards");
      }
      const Dut::Guard g{guards[i].GetInt64(), guards[i + 1].GetUint(), guards[i + 2].GetUint(), guards[i + 3].GetUint() != 0};
      if (g.word < -1 || (g.word >= 0 && (static_cast<uint64_t>(g.word) >= u.words || g.shift >= 64 || g.width > 64 - g.shift))) {
        invalid("edge_guards layout");
      }
      u.edge_guards.push_back(g);
    }
  }

  const auto state_word = [&](const char* key) -> int64_t {
    const auto& word = member(j, key, false);
    if (word.IsNull()) {
      return -1;
    }
    if (!word.IsInt64() || word.GetInt64() < -1 || (word.GetInt64() >= 0 && word.GetUint64() >= u.words)) {
      invalid(key);
    }
    return word.GetInt64();
  };
  u.undefined_any_word = state_word("undefined_any_word");
  u.checks_on_word = state_word("checks_on_word");
  each(j, "undefined", [&](const auto& x) {
    if (!x.IsObject() || number(x, "word", true) >= u.words) {
      invalid("undefined");
    }
    u.undefined.push_back({text(x, "what", true), text(x, "where", true), static_cast<size_t>(number(x, "word", true)), flag(x, "fatal")});
  });
  each(j, "fields", [&](const auto& f) { u.fields.push_back(read_field(f, u.words, u.gate_bits)); }, true);
  return u;
}

void emit_text(Writer& w, std::string_view value) { w.String(value.data(), static_cast<rapidjson::SizeType>(value.size())); }

void emit_text(Writer& w, const char* key, std::string_view value) {
  w.Key(key);
  emit_text(w, value);
}

void emit_list(Writer& w, const char* key, const std::vector<std::string>& values) {
  w.Key(key);
  w.StartArray();
  for (const auto& value : values) {
    emit_text(w, value);
  }
  w.EndArray();
}

void emit_field(Writer& w, const Dut_field& f) {
  w.StartObject();
  emit_text(w, "name", f.name);
  w.Key("bits");
  w.Uint(f.bits);
  w.Key("word");
  w.Uint64(f.word);
  w.Key("kind");
  w.Uint(f.kind);
  w.Key("sign");
  w.Bool(f.sign);
  w.Key("entries");
  w.Uint64(f.entries);
  if (f.kind == Dut_field::memory) {  // where each entry lies, by the rule the kernels use
    const Native_array_layout layout(f.bits, f.entries);
    w.Key("storage_bits");
    w.Uint(layout.storage_bits);
    w.Key("packed");
    w.Bool(layout.packed);
    w.Key("stride_bits");
    w.Uint(layout.stride_bits());
    w.Key("state_words");
    w.Uint64(layout.words());
  }
  w.Key("fill");
  w.Int(f.fill);
  w.Key("init");
  if (f.has_init) {
    w.StartArray();
    for (const auto word : f.init) {
      emit_text(w, std::format("0x{:x}", word));
    }
    w.EndArray();
  } else {
    w.Null();
  }
  w.Key("image");
  if (f.image.path.empty()) {
    w.Null();
  } else {
    w.StartObject();
    emit_text(w, "path", f.image.path);
    w.Key("radix");
    w.Int(f.image.radix);
    w.EndObject();
  }
  w.Key("marks");
  w.StartArray();
  for (const auto mark : f.marks) {
    w.Uint(mark);
  }
  w.EndArray();
  if (f.pruned) {
    w.Key("pruned");
    w.Bool(true);
  }
  w.EndObject();
}

}  // namespace

const Dut_field* Dut::find(std::string_view name) const {
  const auto found = std::ranges::find(fields, name, &Dut_field::name);
  return found == fields.end() ? nullptr : &*found;
}

std::vector<std::string> Dut::kernel_names() const {
  auto names = edge;
  names.insert(names.end(), fall.begin(), fall.end());
  names.insert(names.end(), settle.begin(), settle.end());
  names.push_back(commit.empty() ? "<commit>" : commit);
  names.push_back(fall_commit.empty() ? "<fall_commit>" : fall_commit);
  return names;
}

std::string_view resolve_dut_module(std::span<const std::string> modules, std::string_view reference) {
  if (reference.starts_with("lg:") || reference.starts_with("ln:")) {
    reference.remove_prefix(3);
  }
  if (const auto module = std::ranges::find(modules, reference); module != modules.end()) {
    return *module;
  }
  std::string_view match;
  for (const auto& module : modules) {
    if (unit_file_stem(module) == reference) {
      if (!match.empty()) {
        return {};
      }
      match = module;
    }
  }
  if (!match.empty()) {
    return match;
  }
  for (const auto& module : modules) {
    bool quoted = false;
    size_t tail = 0;
    for (size_t i = 0; i < module.size(); ++i) {
      if (module[i] == '`') {
        quoted = !quoted;
      } else if (module[i] == '.' && !quoted) {
        tail = i + 1;
      }
    }
    if (std::string_view(module).substr(tail) == reference) {
      if (!match.empty()) {
        return {};
      }
      match = module;
    }
  }
  return match;
}

std::expected<Dut, std::string> read_dut(const std::filesystem::path& dir, std::string_view stem) {
  if (!file_name(stem)) {
    return std::unexpected(std::format("{}: invalid DUT descriptor stem '{}'", dir.string(), stem));
  }
  const auto path = (dir / (std::string(stem) + ".dut.json")).string();
  const auto data = file_utils::read_file(path);
  if (!data) {
    return std::unexpected(path + ": could not read DUT descriptor");
  }
  rapidjson::Document doc;
  doc.Parse(data->data(), data->size());
  if (doc.HasParseError() || !doc.IsObject()) {
    return std::unexpected(std::format("{}: invalid DUT descriptor JSON at byte {}", path, doc.GetErrorOffset()));
  }
  try {
    return decode(doc, stem);
  } catch (const std::invalid_argument& e) {
    return std::unexpected(std::format("{}: {}", path, e.what()));
  }
}

bool write_dut(const std::filesystem::path& dir, const Dut& u) {
  if (!file_name(u.stem)) {
    return false;
  }
  rapidjson::StringBuffer buffer;
  Writer w(buffer);
  w.StartObject();
  w.Key("schema_version");
  w.Uint64(dut_schema_version);
  emit_text(w, "kind", "sim_dut");
  w.Key("layout_version");
  w.Uint64(native_layout_version);
  emit_text(w, "stem", u.stem);
  emit_text(w, "module", u.module);
  w.Key("words");
  w.Uint64(u.words);
  w.Key("gate_word");
  w.Uint64(u.gate_word);
  w.Key("gate_bits");
  w.Uint64(u.gate_bits);
  emit_list(w, "edge", u.edge);
  emit_list(w, "fall", u.fall);
  emit_list(w, "settle", u.settle);
  if (!u.edge_guards.empty()) {
    w.Key("edge_guards");
    w.StartArray();
    for (const auto& g : u.edge_guards) {
      w.Int64(g.word);
      w.Uint(g.shift);
      w.Uint(g.width);
      w.Uint(g.neg ? 1 : 0);
    }
    w.EndArray();
  }
  emit_text(w, "commit", u.commit);
  emit_text(w, "fall_commit", u.fall_commit);
  emit_list(w, "clocks", u.clocks);
  if (!u.sim_init.empty()) {
    emit_text(w, "sim_init", u.sim_init);
  }
  emit_list(w, "objects", u.objects);
  w.Key("fields");
  w.StartArray();
  for (const auto& f : u.fields) {
    emit_field(w, f);
  }
  w.EndArray();
  if (u.undefined_any_word >= 0) {
    w.Key("undefined_any_word");
    w.Int64(u.undefined_any_word);
  }
  if (u.checks_on_word >= 0) {
    w.Key("checks_on_word");
    w.Int64(u.checks_on_word);
  }
  w.Key("undefined");
  w.StartArray();
  for (const auto& x : u.undefined) {
    w.StartObject();
    emit_text(w, "what", x.what);
    emit_text(w, "where", x.where);
    w.Key("word");
    w.Uint64(x.word);
    if (x.fatal) {
      w.Key("fatal");
      w.Bool(true);
    }
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();

  const auto path = (dir / (u.stem + ".dut.json")).string();
  std::string encoded(buffer.GetString(), buffer.GetSize());
  encoded.push_back('\n');
  return file_utils::read_file(path) == encoded || !file_utils::write_file_atomic(path, encoded);
}

}  // namespace livehd::sim
