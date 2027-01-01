// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_text.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

#include "liberty_memo.hpp"
#include "liberty_stream.hpp"

namespace livehd::liberty {

namespace {
// How long the text is, when the file says so: a plain file's size, a .gz
// file's ISIZE trailer (the uncompressed size modulo 4 GiB of its last
// member). Only a reservation hint: a wrong one costs a regrow, never a byte.
std::size_t text_size_hint(const std::string& path, bool gz) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) {
    return 0;
  }
  if (!gz) {
    return static_cast<std::size_t>(size);
  }
  std::ifstream in(path, std::ios::binary);
  if (!in || size < 18) {
    return 0;
  }
  std::array<unsigned char, 4> tail{};
  in.seekg(-4, std::ios::end);
  in.read(reinterpret_cast<char*>(tail.data()), 4);
  if (!in) {
    return 0;
  }
  const std::uint64_t isize = tail[0] | (std::uint64_t{tail[1]} << 8U) | (std::uint64_t{tail[2]} << 16U) | (std::uint64_t{tail[3]} << 24U);
  // Deflate cannot expand more than about 1032:1: a larger claim is not a size.
  return isize / 1032 <= size ? static_cast<std::size_t>(isize) : 0;
}

std::optional<std::string> read_file(const std::string& path, std::size_t max_bytes) {
  std::string text;
  std::array<char, 1 << 16> block;
  const bool gz = path.ends_with(".gz");
  // One allocation for a library of gigabytes (growing a string by doubling
  // holds two copies at every regrow), with room for the separator a caller
  // appends after a file.
  if (const auto hint = std::min(text_size_hint(path, gz), max_bytes); hint > 0 && hint < text.max_size()) {
    text.reserve(hint + 1);
  }
  if (!gz) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return std::nullopt;
    }
    while (text.size() < max_bytes) {
      const auto want = std::min<std::size_t>(block.size(), max_bytes - text.size());
      in.read(block.data(), static_cast<std::streamsize>(want));
      if (in.gcount() <= 0) {
        break;
      }
      text.append(block.data(), static_cast<std::size_t>(in.gcount()));
    }
    return text;
  }
  gzFile in = gzopen(path.c_str(), "rb");
  if (in == nullptr) {
    return std::nullopt;
  }
  int got = 0;
  while (text.size() < max_bytes) {
    const auto want = std::min<std::size_t>(block.size(), max_bytes - text.size());
    got = gzread(in, block.data(), static_cast<unsigned>(want));
    if (got <= 0) {
      break;
    }
    text.append(block.data(), static_cast<std::size_t>(got));
  }
  const bool failed = got < 0;
  if (gzclose(in) != Z_OK || failed) {
    return std::nullopt;
  }
  return text;
}

// BSYN needs the text for timing anyway. Save the cell boundaries once,
// so even declarations after the first cell need no second pass. A cursor
// contains views into growing strings. Keep offsets until the scan finishes.
class Index final : public Liberty_visitor {
  enum class Kind { open, cell, close, end };
  struct Event {
    Kind kind;
    size_t library, file_end, header_end;
    bool inside;
    std::string args, body;
  };
  std::vector<Event> events_;
  std::string file_;
  stream_detail::Outcome outcome_;

  void record(Kind kind, const Liberty_cursor& at, std::string_view args = {}, const std::string& body = {}) {
    events_.push_back({kind, at.libraries, at.file_so_far.size(), at.library_so_far.size(), at.in_library, std::string(args), body});
  }
  void library_open(const Liberty_cursor& at, std::string_view args) override { record(Kind::open, at, args); }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override { record(Kind::cell, at, args, body); }
  void library_close(const Liberty_cursor& at) override { record(Kind::close, at); }
  void input_end(const Liberty_cursor& at, bool) override {
    file_ = at.file_so_far;
    record(Kind::end, at);
  }

public:
  explicit Index(std::string_view text) {
    Liberty_input input(text);
    outcome_ = stream_detail::scan(input, *this, 0, nullptr);
  }
  void visit(Liberty_visitor& visitor, size_t& libraries) const {
    const size_t before = libraries;
    for (const auto& event : events_) {
      Liberty_cursor at;
      at.in_library = event.inside;
      libraries = at.libraries = before + event.library;
      at.file_so_far = std::string_view(file_).substr(0, event.file_end);
      if (event.inside) {
        const std::string_view header = outcome_.library_texts[event.library - 1];
        at.library_so_far = header.substr(0, event.header_end);
        at.library_text = outcome_.late ? header : at.library_so_far;
      }
      switch (event.kind) {
        case Kind::open : visitor.library_open(at, event.args); break;
        case Kind::close: visitor.library_close(at); break;
        case Kind::cell:
          if (visitor.wants(event.args)) {
            visitor.cell(at, event.args, event.body);
          }
          break;
        case Kind::end: visitor.input_end(at, event.inside); break;
      }
      if (visitor.done()) {
        break;
      }
    }
  }
};

struct Snapshot {
  std::once_flag read, scan;
  std::optional<std::string> text;
  std::string_view view;  // published under files_mutex
  std::unique_ptr<const Index> index;

  void visit(Liberty_visitor& visitor, size_t& libraries) {
    std::call_once(scan, [&] { index = std::make_unique<const Index>(*text); });
    index->visit(visitor, libraries);
  }
};

// A weak registration lets existing file-based passes join the current run.
// File I/O, indexing and all visitor callbacks happen outside the lock.
std::mutex files_mutex;
std::map<std::string, std::weak_ptr<Snapshot>> files;

std::shared_ptr<Snapshot> snapshot(const std::string& path, bool create = false) {
  const auto key = memo_detail::file_key(path);
  if (key.empty()) {
    return {};
  }
  // The name given decides decompression: a symlink and its target can differ.
  const auto entry_key = key + (path.ends_with(".gz") ? 'z' : 'p');
  std::shared_ptr<Snapshot> entry;
  {
    const std::lock_guard lock(files_mutex);
    if (const auto it = files.find(entry_key); it != files.end()) {
      entry = it->second.lock();
    }
    if (!entry && create) {
      std::erase_if(files, [](const auto& pair) { return pair.second.expired(); });
      entry = std::make_shared<Snapshot>();
      files[entry_key] = entry;
    }
  }
  if (entry) {
    std::call_once(entry->read, [&] {
      entry->text = read_file(path, std::string::npos);
      if (entry->text) {
        const std::lock_guard lock(files_mutex);
        entry->view = *entry->text;
      }
    });
    if (!entry->text) {
      return {};
    }
  }
  return entry;
}

std::shared_ptr<const std::string> text_of(const std::shared_ptr<Snapshot>& entry) {
  return entry ? std::shared_ptr<const std::string>(entry, &*entry->text) : nullptr;
}
}  // namespace

std::shared_ptr<const std::string> share_liberty_file(const std::string& path) { return text_of(snapshot(path, true)); }
std::shared_ptr<const std::string> shared_liberty_text(const std::string& path) { return text_of(snapshot(path)); }

std::optional<std::string> read_liberty_file(const std::string& path, std::size_t max_bytes) {
  if (auto text = shared_liberty_text(path)) {
    return text->substr(0, max_bytes);
  }
  return read_file(path, max_bytes);
}

bool stream_detail::visit_shared_file(const std::string& path, Liberty_visitor& visitor, size_t& libraries) {
  if (auto entry = snapshot(path)) {
    entry->visit(visitor, libraries);
    return true;
  }
  return false;
}

bool stream_detail::visit_shared_text(std::string_view text, Liberty_visitor& visitor) {
  std::shared_ptr<Snapshot> entry;
  {
    const std::lock_guard lock(files_mutex);
    for (const auto& [key, weak] : files) {
      if (auto file = weak.lock(); file && file->view.data() && file->view.data() == text.data() && file->view.size() == text.size()) {
        entry = std::move(file);
        break;
      }
    }
  }
  if (!entry) {
    return false;
  }
  size_t libraries = 0;
  entry->visit(visitor, libraries);
  return true;
}

}  // namespace livehd::liberty
