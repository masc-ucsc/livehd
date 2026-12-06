// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_slim.hpp"

#include <algorithm>
#include <array>
#include <cctype>

#include "liberty_expression.hpp"
#include "liberty_stream.hpp"
#include "text_scan.hpp"

namespace livehd::liberty {

namespace {
constexpr auto npos = std::string_view::npos;

// Groups of the models LiveHD does not read: CCS timing (output_current_*,
// receiver_capacitance*), compact CCS, CCS noise (ccsn_*, *_ccb), CCS power
// (dynamic_current, leakage_current, intrinsic_parasitic), ECSM, and the noise
// immunity and propagation curves. Each is a table model beside the NLDM one
// (which stays): no attribute outside them refers into them.
constexpr std::array<std::string_view, 44> kDropped{
    "ccsn_first_stage",
    "ccsn_last_stage",
    "compact_ccs_fall",
    "compact_ccs_power",
    "compact_ccs_rise",
    "dynamic_current",
    "ecsm_capacitance",
    "ecsm_capacitance_set",
    "ecsm_waveform",
    "ecsm_waveform_set",
    "hyperbolic_noise_above_high",
    "hyperbolic_noise_below_low",
    "hyperbolic_noise_high",
    "hyperbolic_noise_low",
    "input_ccb",
    "intrinsic_parasitic",
    "leakage_current",
    "noise_immunity_above_high",
    "noise_immunity_below_low",
    "noise_immunity_high",
    "noise_immunity_low",
    "output_ccb",
    "output_current_fall",
    "output_current_rise",
    "propagated_noise_height_above_high",
    "propagated_noise_height_below_low",
    "propagated_noise_height_high",
    "propagated_noise_height_low",
    "propagated_noise_high",
    "propagated_noise_low",
    "propagated_noise_width_above_high",
    "propagated_noise_width_below_low",
    "propagated_noise_width_high",
    "propagated_noise_width_low",
    "receiver_capacitance",
    "receiver_capacitance1_fall",
    "receiver_capacitance1_rise",
    "receiver_capacitance2_fall",
    "receiver_capacitance2_rise",
    "receiver_capacitance_fall",
    "receiver_capacitance_rise",
    "steady_state_current_high",
    "steady_state_current_low",
    "steady_state_current_tristate",
};
static_assert(std::ranges::is_sorted(kDropped));
// LVF: one group per NLDM table and statistic (ocv_sigma_cell_rise, ocv_mean_shift_rise_transition, ...). The
// library's own ocv_table_template and ocv_derate groups are not tables of a cell and stay.
constexpr std::array<std::string_view, 4> kDroppedPrefix{"ocv_mean_shift_", "ocv_sigma_", "ocv_skewness_", "ocv_std_dev_"};

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// The text goes by once. Comments are dropped where they are met (a block
// comment reads as a space), a quoted string never opens or closes a group,
// and what is kept waits in `out_` only as long as it can still turn out to
// be the head of a dropped group: back to the last ';', '{' or '}'.
class Slimmer {
public:
  Slimmer(std::FILE* file, std::string* text) : file_(file), text_(text) {}

  void feed(std::string_view text) {
    stats_.bytes_in += text.size();
    size_t i         = 0;
    while (i < text.size()) {
      switch (lex_) {
        case Lex::code: {
          const auto j = depth_ == 0 ? find_any<'"', '/', '{', '}', ';'>(text, i) : find_any<'"', '/', '{', '}'>(text, i);
          if (depth_ == 0) {
            out_.append(text, i, (j == npos ? text.size() : j) - i);
          }
          if (j == npos) {
            i = text.size();
            break;
          }
          i = j + 1;
          switch (text[j]) {
            case '"':
              if (depth_ == 0) {
                out_.push_back('"');
              }
              lex_ = Lex::quote;
              break;
            case '/': lex_ = Lex::slash; break;
            case ';':  // only looked for while keeping
              out_.push_back(';');
              statement_ = out_.size();
              break;
            case '{':
              if (depth_ > 0) {
                ++depth_;
              } else {
                open();
              }
              break;
            default:  // '}'
              if (depth_ > 0) {
                --depth_;
              } else {
                out_.push_back('}');
                statement_ = out_.size();
                flush(kHold);
              }
              break;
          }
          break;
        }
        case Lex::slash:
          if (text[i] == '*') {
            lex_ = Lex::block;
            ++i;
          } else if (text[i] == '/') {
            lex_ = Lex::line;
            ++i;
          } else {
            if (depth_ == 0) {
              out_.push_back('/');
            }
            lex_ = Lex::code;  // text[i] is read again as code
          }
          break;
        case Lex::quote: {
          const auto j    = find_any<'"', '\\'>(text, i);
          const auto stop = j == npos ? text.size() : j + 1;
          if (depth_ == 0) {
            out_.append(text, i, stop - i);
          }
          i = stop;
          if (j != npos) {
            lex_ = text[j] == '"' ? Lex::code : Lex::quote_escape;
          }
          break;
        }
        case Lex::quote_escape:
          if (depth_ == 0) {
            out_.push_back(text[i]);
          }
          ++i;
          lex_ = Lex::quote;
          break;
        case Lex::block: {
          const auto j = text.find('*', i);
          if (j == npos) {
            i = text.size();
          } else {
            i    = j + 1;
            lex_ = Lex::block_star;
          }
          break;
        }
        case Lex::block_star: {
          const char c = text[i++];
          if (c == '/') {
            lex_ = Lex::code;
            if (depth_ == 0) {
              out_.push_back(' ');
            }
          } else if (c != '*') {
            lex_ = Lex::block;
          }
          break;
        }
        case Lex::line: {
          const auto j = text.find('\n', i);
          if (j == npos) {
            i = text.size();
          } else {
            i    = j;  // the newline stays
            lex_ = Lex::code;
          }
          break;
        }
      }
    }
    flush(kHold);
  }

  // The end of the input. False when it ended inside a group that was being
  // dropped, a string or a block comment, or when the output failed.
  bool finish(std::string* why) {
    if (lex_ == Lex::slash) {
      if (depth_ == 0) {
        out_.push_back('/');
      }
      lex_ = Lex::code;
    }
    statement_ = out_.size();
    flush(0);
    const auto say = [&](std::string_view reason) {
      if (why != nullptr) {
        *why = reason;
      }
      return false;
    };
    if (failed_) {
      return say("the slim copy could not be written");
    }
    if (depth_ > 0) {
      return say("the library ends inside a group");
    }
    if (lex_ == Lex::quote || lex_ == Lex::quote_escape) {
      return say("the library ends inside a quoted string");
    }
    if (lex_ == Lex::block || lex_ == Lex::block_star) {
      return say("the library ends inside a comment");
    }
    return true;
  }

  [[nodiscard]] const Slim_stats& stats() const { return stats_; }

private:
  enum class Lex { code, slash, quote, quote_escape, block, block_star, line };
  static constexpr size_t kHold = size_t{1} << 20;

  // A '{' met while keeping. Its group is `keyword (args)`, the keyword being
  // the word before the '(' that the ')' in front of the brace closes.
  void open() {
    size_t end = out_.size();
    while (end > statement_ && is_space(out_[end - 1])) {
      --end;
    }
    if (end > statement_ && out_[end - 1] == ')') {
      size_t at    = end - 1;
      size_t nest  = 0;
      bool   found = false;
      while (at > statement_ && !found) {
        const char c = out_[--at];
        if (c == '"') {  // back over the string to the quote that opens it
          bool opened = false;
          while (at > statement_ && !opened) {
            --at;
            opened = out_[at] == '"' && (at == statement_ || out_[at - 1] != '\\');
          }
          if (!opened) {
            break;
          }
        } else if (c == ')') {
          ++nest;
        } else if (c == '(') {
          if (nest == 0) {
            found = true;
          } else {
            --nest;
          }
        }
      }
      if (found) {
        size_t word_end = at;
        while (word_end > statement_ && is_space(out_[word_end - 1])) {
          --word_end;
        }
        size_t word = word_end;
        while (word > statement_ && ident_char(out_[word - 1])) {
          --word;
        }
        if (word < word_end && slim_drops(std::string_view{out_}.substr(word, word_end - word))) {
          while (word > statement_ && (out_[word - 1] == ' ' || out_[word - 1] == '\t')) {
            --word;
          }
          out_.resize(word);
          depth_ = 1;
          ++stats_.groups_dropped;
          return;
        }
      }
    }
    out_.push_back('{');
    statement_ = out_.size();
  }

  // Write what can no longer be the head of a group, once there is `least` of it.
  void flush(size_t least) {
    if (statement_ == 0 || statement_ < least) {
      return;
    }
    std::string_view chunk(out_.data(), statement_);
    const auto       resolved = expressions_.rewrite(chunk);
    if (resolved) {
      chunk                       = *resolved;
      stats_.expressions_resolved = true;
    }
    stats_.bytes_out += chunk.size();
    if (file_ != nullptr) {
      failed_ |= std::fwrite(chunk.data(), 1, chunk.size(), file_) != chunk.size();
    } else if (text_ != nullptr) {
      text_->append(chunk);
    }
    out_.erase(0, statement_);
    statement_ = 0;
  }

  std::FILE*          file_;
  std::string*        text_;
  std::string         out_;            // kept text not written yet
  size_t              statement_ = 0;  // in out_: just after the last ';', '{' or '}' kept
  size_t              depth_     = 0;  // open braces of the group being dropped, 0 while keeping
  Lex                 lex_       = Lex::code;
  bool                failed_    = false;
  Slim_stats          stats_;
  Liberty_expressions expressions_;
};

bool run(Liberty_input& input, Slimmer& slimmer, Slim_stats* stats, std::string* why) {
  for (auto block = input.read(); !block.empty(); block = input.read()) {
    slimmer.feed(block);
  }
  const bool complete = slimmer.finish(why);
  if (stats != nullptr) {
    *stats = slimmer.stats();
  }
  if (!input.ok()) {
    if (why != nullptr) {
      *why = "the file could not be read to its end";
    }
    return false;
  }
  return complete;
}
}  // namespace

bool slim_drops(std::string_view keyword) {
  return std::ranges::binary_search(kDropped, keyword)
         || std::ranges::any_of(kDroppedPrefix, [&](std::string_view prefix) { return keyword.starts_with(prefix); });
}

bool write_slim(const std::string& path, std::FILE* out, Slim_stats* stats, std::string* why) {
  auto input = Liberty_input::open(path);
  if (!input) {
    if (why != nullptr) {
      *why = "the file cannot be opened";
    }
    return false;
  }
  Slimmer slimmer(out, nullptr);
  return run(*input, slimmer, stats, why);
}

std::optional<std::string> slim_text(std::string_view liberty, size_t block) {
  std::string   text;
  Liberty_input input(liberty, block);
  Slimmer       slimmer(nullptr, &text);
  if (!run(input, slimmer, nullptr, nullptr)) {
    return std::nullopt;
  }
  return text;
}

}  // namespace livehd::liberty
