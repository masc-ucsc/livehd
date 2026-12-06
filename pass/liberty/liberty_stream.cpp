// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_stream.hpp"

#include <zlib.h>

#include <algorithm>
#include <cctype>

#include "bench.hpp"
#include "liberty_expression.hpp"
#include "text_scan.hpp"

namespace livehd::liberty {

namespace {
constexpr size_t kBlock = size_t{1} << 20;
constexpr auto   npos   = std::string_view::npos;

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool blank(std::string_view text) { return std::ranges::all_of(text, is_space); }
}  // namespace

std::optional<Liberty_input> Liberty_input::open(const std::string& path) {
  Liberty_input input;
  if (path.ends_with(".gz")) {
    input.gz_ = gzopen(path.c_str(), "rb");
    if (input.gz_ == nullptr) {
      return std::nullopt;
    }
    gzbuffer(static_cast<gzFile>(input.gz_), 1U << 18);
  } else {
    input.plain_ = std::fopen(path.c_str(), "rb");
    if (input.plain_ == nullptr) {
      return std::nullopt;
    }
  }
  input.block_.resize(kBlock);
  return input;
}

Liberty_input::Liberty_input(Liberty_input&& other) noexcept
    : memory_(other.memory_)
    , offset_(other.offset_)
    , from_memory_(other.from_memory_)
    , memory_block_(other.memory_block_)
    , ok_(other.ok_)
    , plain_(std::exchange(other.plain_, nullptr))
    , gz_(std::exchange(other.gz_, nullptr))
    , block_(std::move(other.block_)) {}

Liberty_input::~Liberty_input() {
  if (plain_ != nullptr) {
    std::fclose(plain_);
  }
  if (gz_ != nullptr) {
    gzclose(static_cast<gzFile>(gz_));
  }
}

std::string_view Liberty_input::read() {
  if (from_memory_) {
    const auto block  = memory_.substr(std::min(offset_, memory_.size()), memory_block_);
    offset_          += block.size();
    return block;
  }
  if (!ok_) {
    return {};
  }
  if (plain_ != nullptr) {
    return {block_.data(), std::fread(block_.data(), 1, block_.size(), plain_)};
  }
  const auto file = static_cast<gzFile>(gz_);
  const int  got  = gzread(file, block_.data(), static_cast<unsigned>(block_.size()));
  if (got > 0) {
    return {block_.data(), static_cast<size_t>(got)};
  }
  // The end, or an error. A file that stops in the middle of its gzip stream
  // reads as far as it goes and only then says so: it is an error too.
  int status = Z_OK;
  gzerror(file, &status);
  ok_ = got == 0 && (status == Z_OK || status == Z_STREAM_END) && gzeof(file) != 0;
  return {};
}

bool Liberty_input::rewind() {
  ok_ = true;
  if (from_memory_) {
    offset_ = 0;
    return true;
  }
  if (plain_ != nullptr) {
    return std::fseek(plain_, 0, SEEK_SET) == 0;
  }
  return gzrewind(static_cast<gzFile>(gz_)) == 0;
}

namespace {

// Comment-free text, whatever way the blocks cut the input. A quoted string
// keeps its slashes; a line comment keeps its newline; an unfinished comment
// takes the rest of the input.
class Comment_filter {
  enum class State { code, slash, quote, quote_escape, block, block_star, line };
  State state_    = State::code;
  bool  separate_ = false, previous_word_ = false;

public:
  template <class Out>
  void strip(std::string_view text, Out&& out) {
    size_t i = 0;
    while (i < text.size()) {
      switch (state_) {
        case State::code: {
          const auto j = find_any<'"', '/'>(text, i);
          if (j == npos) {
            out(text.substr(i));
            previous_word_ = ident_char(text.back()) || text.back() == '.';
            return;
          }
          if (text[j] == '"') {
            out(text.substr(i, j + 1 - i));
            previous_word_ = false;
            state_         = State::quote;
          } else {
            out(text.substr(i, j - i));
            separate_      = j == 0 ? previous_word_ : ident_char(text[j - 1]) || text[j - 1] == '.';
            previous_word_ = false;
            state_         = State::slash;
          }
          i = j + 1;
          break;
        }
        case State::slash:
          if (text[i] == '*') {
            state_ = State::block;
            ++i;
          } else if (text[i] == '/') {
            state_ = State::line;
            ++i;
          } else {
            out(std::string_view{"/"});
            state_ = State::code;  // text[i] is read again as code
          }
          break;
        case State::quote: {
          const auto j = find_any<'"', '\\'>(text, i);
          if (j == npos) {
            out(text.substr(i));
            return;
          }
          out(text.substr(i, j + 1 - i));
          state_ = text[j] == '"' ? State::code : State::quote_escape;
          i      = j + 1;
          break;
        }
        case State::quote_escape:
          out(text.substr(i, 1));
          state_ = State::quote;
          ++i;
          break;
        case State::block: {
          const auto j = text.find('*', i);
          if (j == npos) {
            return;
          }
          state_ = State::block_star;
          i      = j + 1;
          break;
        }
        case State::block_star:
          // A removed comment cannot join two number/identifier tokens.
          if (text[i] == '/' && separate_) {
            out(std::string_view{" "});
          }
          state_ = text[i] == '/' ? State::code : text[i] == '*' ? State::block_star : State::block;
          ++i;
          break;
        case State::line: {
          const auto j = text.find('\n', i);
          if (j == npos) {
            return;
          }
          state_ = State::code;
          i      = j;  // the newline stays
          break;
        }
      }
    }
  }
  template <class Out>
  void end(Out&& out) {
    if (state_ == State::slash) {
      out(std::string_view{"/"});
      state_ = State::code;
    }
  }
};

// `text` ends just before a '{'. When it ends with `keyword (args)` -- the
// keyword a whole word, `args` up to the first ')' -- cut that head off the
// text and return true.
bool take_head(std::string& text, std::string_view keyword, std::string& args) {
  size_t end = text.size();
  while (end > 0 && is_space(text[end - 1])) {
    --end;
  }
  if (end == 0 || text[end - 1] != ')') {
    return false;
  }
  const size_t close = end - 1;
  const size_t prev  = close == 0 ? npos : text.rfind(')', close - 1);
  for (size_t open = text.find('(', prev == npos ? 0 : prev + 1); open != npos && open < close; open = text.find('(', open + 1)) {
    size_t word = open;
    while (word > 0 && is_space(text[word - 1])) {
      --word;
    }
    if (word < keyword.size() || text.compare(word - keyword.size(), keyword.size(), keyword) != 0) {
      continue;
    }
    const size_t start = word - keyword.size();
    if (start > 0 && ident_char(text[start - 1])) {
      continue;  // part of a longer identifier
    }
    args.assign(text, open + 1, close - open - 1);
    text.resize(start);
    return true;
  }
  return false;
}

class Scanner {
public:
  Scanner(Liberty_visitor& visitor, size_t libraries_before, const std::vector<std::string>* known)
      : visitor_(visitor), before_(libraries_before), known_(known) {}

  [[nodiscard]] bool stopped() const { return stop_; }

  // The next piece of comment-free text.
  void feed(std::string_view text) {
    size_t i = 0;
    while (i < text.size() && !stop_) {
      if (quote_ == Quote::escape) {
        emit(text.substr(i, 1));
        quote_ = Quote::open;
        ++i;
        continue;
      }
      if (quote_ == Quote::open) {
        const auto j = find_any<'"', '\\'>(text, i);
        if (j == npos) {
          emit(text.substr(i));
          return;
        }
        emit(text.substr(i, j + 1 - i));
        quote_ = text[j] == '"' ? Quote::none : Quote::escape;
        i      = j + 1;
        continue;
      }
      const auto j = find_any<'"', '{', '}'>(text, i);
      if (j == npos) {
        emit(text.substr(i));
        return;
      }
      emit(text.substr(i, j - i));
      const char c = text[j];
      i            = j + 1;
      if (c == '"') {
        emit(std::string_view{"\""});
        quote_ = Quote::open;
      } else if (in_cell_) {
        cell_brace(c);
      } else {
        scope_brace(c);
      }
    }
  }

  // The end of the input: a cell still open is dropped, as an unclosed one always was.
  stream_detail::Outcome finish() {
    const bool unclosed = in_library_;
    in_cell_            = false;
    if (unclosed) {
      resolve_header();
    }
    visitor_.input_end(cursor(), unclosed);
    if (in_library_) {
      outcome_.library_texts.push_back(std::move(library_));
    }
    return std::move(outcome_);
  }
  stream_detail::Outcome take() { return std::move(outcome_); }

private:
  enum class Quote { none, open, escape };

  void emit(std::string_view text) {
    if (in_cell_) {
      if (store_) {
        body_.append(text);
      }
    } else {
      (in_library_ ? library_ : file_).append(text);
    }
  }

  [[nodiscard]] Liberty_cursor cursor() const {
    Liberty_cursor at;
    at.in_library  = in_library_;
    at.libraries   = before_ + opened_;
    at.file_so_far = file_;
    if (in_library_) {
      at.library_so_far = library_;
      at.library_text
          = known_ != nullptr && opened_ - 1 < known_->size() ? std::string_view{(*known_)[opened_ - 1]} : at.library_so_far;
    }
    return at;
  }

  void resolve_header() {
    if (auto resolved = expressions_.rewrite(std::string_view{library_}.substr(header_seen_))) {
      library_.replace(header_seen_, library_.size() - header_seen_, *resolved);
    }
    header_seen_ = library_.size();
  }

  void scope_brace(char c) {
    auto& text = in_library_ ? library_ : file_;
    if (c == '{') {
      if (nest_ == 0 && take_head(text, "cell", args_)) {
        if (in_library_) {
          resolve_header();
        }
        in_cell_    = true;
        cell_depth_ = 0;
        body_.clear();
        store_ = visitor_.wants(args_);
        if (store_ && in_library_ && !visited_) {
          visited_ = true;
          mark_    = library_.size();
        }
        return;
      }
      if (nest_ == 0 && !in_library_ && take_head(text, "library", args_)) {
        in_library_ = true;
        visited_    = false;
        library_.clear();
        expressions_.enter("library");
        header_seen_ = 0;
        ++opened_;
        outcome_.libraries = opened_;
        visitor_.library_open(cursor(), args_);
        stop_ = visitor_.done();
        return;
      }
      ++nest_;
      text.push_back('{');
    } else if (nest_ > 0) {
      --nest_;
      text.push_back('}');
    } else if (in_library_) {
      // What the library states after a cell that was already visited was not known to that visit.
      outcome_.late |= known_ == nullptr && visited_ && !blank(std::string_view{library_}.substr(mark_));
      resolve_header();
      expressions_.leave();
      visitor_.library_close(cursor());
      outcome_.library_texts.push_back(std::move(library_));
      library_.clear();
      in_library_ = false;
      stop_       = visitor_.done();
    } else {
      text.push_back('}');
    }
  }

  void cell_brace(char c) {
    if (c == '{') {
      ++cell_depth_;
    } else if (cell_depth_ == 0) {
      in_cell_ = false;
      if (store_) {
        expressions_.enter("cell");
        if (auto resolved = expressions_.rewrite(body_)) {
          body_ = std::move(*resolved);
        }
        expressions_.leave();
        visitor_.cell(cursor(), args_, body_);
        stop_ = visitor_.done();
      }
      return;
    } else {
      --cell_depth_;
    }
    if (store_) {
      body_.push_back(c);
    }
  }

  Liberty_expressions             expressions_;
  size_t                          header_seen_ = 0;
  Liberty_visitor&                visitor_;
  size_t                          before_;
  const std::vector<std::string>* known_;
  stream_detail::Outcome          outcome_;
  std::string                     file_, library_, body_, args_;
  Quote                           quote_      = Quote::none;
  bool                            in_library_ = false, in_cell_ = false, store_ = false, visited_ = false, stop_ = false;
  size_t                          nest_ = 0, cell_depth_ = 0, opened_ = 0, mark_ = 0;
};

}  // namespace

namespace stream_detail {
Outcome scan(Liberty_input& input, Liberty_visitor& visitor, size_t libraries_before, const std::vector<std::string>* known) {
  LHD_BENCH("liberty", "liberty.scan");  // one pass over a library: `lhd --bench` shows how many a run makes
  Scanner        scanner(visitor, libraries_before, known);
  Comment_filter filter;
  const auto     feed = [&](std::string_view text) { scanner.feed(text); };
  while (!scanner.stopped()) {
    const auto block = input.read();
    if (block.empty()) {
      break;
    }
    filter.strip(block, feed);
  }
  if (!input.ok()) {
    auto outcome    = scanner.take();
    outcome.read_ok = false;
    return outcome;
  }
  if (scanner.stopped()) {
    return scanner.take();
  }
  filter.end(feed);
  return scanner.finish();
}
}  // namespace stream_detail

}  // namespace livehd::liberty
