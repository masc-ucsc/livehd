// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The Liberty stream (liberty_stream.hpp): a visitor sees one cell at a time
// and the library text that is not a cell, whatever way the blocks cut the
// input, and an input contributes all of its cells or none.

#include "liberty_stream.hpp"

#include <zlib.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "liberty_text.hpp"

namespace {

using livehd::liberty::Liberty_cursor;
using livehd::liberty::Liberty_input;
using livehd::liberty::Liberty_visitor;

std::string tmp_path(const std::string& name) {
  const char* tmp = std::getenv("TEST_TMPDIR");
  return (std::filesystem::path(tmp != nullptr ? tmp : std::filesystem::temp_directory_path().string()) / name).string();
}

std::string write_text(const std::string& name, const std::string& text) {
  const auto path = tmp_path(name);
  std::ofstream(path, std::ios::binary) << text;
  return path;
}

std::string write_gz(const std::string& name, const std::string& text) {
  const auto path = tmp_path(name);
  gzFile out = gzopen(path.c_str(), "wb");
  gzwrite(out, text.data(), static_cast<unsigned>(text.size()));
  gzclose(out);
  return path;
}

// Everything a visitor is told, as one line per event.
class Recorder : public Liberty_visitor {
public:
  std::vector<std::string> events;
  std::string skip;        // a cell of this name is not wanted
  std::string stop_after;  // done() once this cell was seen
  bool stop = false;

  bool wants(std::string_view args) override { return skip.empty() || args != skip; }
  void cell(const Liberty_cursor& at, std::string_view args, const std::string& body) override {
    events.push_back("cell " + std::string(args) + " {" + body + "} lib#" + std::to_string(at.libraries) + (at.in_library ? " in" : " out") + " text=["
                     + std::string(at.library_text) + "] sofar=[" + std::string(at.library_so_far) + "]");
    stop |= args == stop_after;
  }
  void library_open(const Liberty_cursor& at, std::string_view args) override {
    events.push_back("open " + std::string(args) + " lib#" + std::to_string(at.libraries) + " file=[" + std::string(at.file_so_far) + "]");
  }
  void library_close(const Liberty_cursor& at) override { events.push_back("close text=[" + std::string(at.library_text) + "]"); }
  void input_end(const Liberty_cursor& at, bool unclosed_library) override {
    events.push_back(std::string("end") + (unclosed_library ? " unclosed" : "") + " file=[" + std::string(at.file_so_far) + "]");
  }
  [[nodiscard]] bool done() const override { return stop; }
};

std::vector<std::string> scan(const std::string& text, size_t block = size_t{1} << 20, Recorder recorder = {}) {
  Liberty_input input(text, block);
  size_t libraries = 0;
  livehd::liberty::scan_liberty(input, recorder, libraries);
  return recorder.events;
}

}  // namespace

TEST(LibertyStream, CellsAndTheLibraryTextAroundThem) {
  const auto events = scan("library (L) { time_unit : \"1ps\"; cell (A) { area : 1; pin (Y) { x : \"}\"; } } cell(\"B\"){} }\n");
  ASSERT_EQ(events.size(), 5U);
  EXPECT_EQ(events[0], "open L lib#1 file=[]");
  EXPECT_EQ(events[1], "cell A { area : 1; pin (Y) { x : \"}\"; } } lib#1 in text=[ time_unit : \"1ps\"; ] sofar=[ time_unit : \"1ps\"; ]");
  EXPECT_EQ(events[2], "cell \"B\" {} lib#1 in text=[ time_unit : \"1ps\";  ] sofar=[ time_unit : \"1ps\";  ]");
  EXPECT_EQ(events[3], "close text=[ time_unit : \"1ps\";   ]");
  EXPECT_EQ(events[4], "end file=[\n]");
}

TEST(LibertyStream, BlockCutsDoNotChangeWhatIsSeen) {
  const std::string text
      = "/* head cell (NO) {} */ library(L) { // cell (NO2) {}\n"
        "  lu_table_template (t) { variable_1 : a; index_1 (\"1, 2\"); }\n"
        "  a : \"x // y /* z */ \\\" {\"; b : 1/2;\n"
        "  cell (A) { f : \"a\\\\\"; /* } */ pin(Y) { timing() { values(\"1,2\", \\\n \"3,4\"); } } }\n"
        "  test_cell (T) { }  cell\n (B)\n { }\n"
        "}\ncell (OUT) { z : 1; } /";
  const auto whole = scan(text);
  ASSERT_FALSE(whole.empty());
  for (const size_t block : {1U, 2U, 3U, 5U, 7U, 64U}) {
    EXPECT_EQ(scan(text, block), whole) << "block " << block;
  }
  // Comments are gone, a quoted string keeps its slashes, test_cell is not a cell.
  const auto joined = [&] {
    std::string all;
    for (const auto& e : whole) {
      all += e + "\n";
    }
    return all;
  }();
  EXPECT_EQ(joined.find("NO"), std::string::npos);
  EXPECT_NE(joined.find("a : \"x // y /* z */ \\\" {\"; b : 1/2;"), std::string::npos);
  EXPECT_NE(joined.find("cell A { f : \"a\\\\\";  pin(Y) { timing() { values(\"1,2\", \\\n \"3,4\"); } } }"), std::string::npos);
  EXPECT_NE(joined.find("test_cell (T) { }"), std::string::npos);
  EXPECT_NE(joined.find("cell B { } lib#1 in"), std::string::npos);
  EXPECT_NE(joined.find("cell OUT { z : 1; } lib#1 out text=[]"), std::string::npos);
  EXPECT_EQ(whole.back(), "end file=[ \n /]");
}

TEST(LibertyStream, ALibraryThatStatesSomethingAfterACellIsReadWhole) {
  // The first cell is visited with the library's whole text, the late template included, and only once.
  const auto events = scan("library (L) { a : 1; cell (A) {} lu_table_template (late) { } cell (B) {} b : 2; }");
  ASSERT_EQ(events.size(), 5U);
  EXPECT_EQ(events[1], "cell A {} lib#1 in text=[ a : 1;  lu_table_template (late) { }  b : 2; ] sofar=[ a : 1; ]");
  EXPECT_EQ(events[2], "cell B {} lib#1 in text=[ a : 1;  lu_table_template (late) { }  b : 2; ] sofar=[ a : 1;  lu_table_template (late) { } ]");
  // Blank text after the cells is not a statement: one pass, the text as read.
  const auto plain = scan("library (L) { a : 1; cell (A) {}  \n }");
  EXPECT_EQ(plain[1], "cell A {} lib#1 in text=[ a : 1; ] sofar=[ a : 1; ]");
}

TEST(LibertyStream, SharedReadersSeeTheSameLateHeadersAndIndependentSelections) {
  using namespace livehd::liberty;
  const std::string text = R"(library(A) { k : 1; cell(x) { a : "/* }"; } k : 2; cell(y) {} }
    /* separator */ library(B) { cell(z) { area : 3; } })";
  const auto path = write_gz("shared.lib.gz", text);
  const auto expected = scan(text, 3);
  auto held = share_liberty_file(path);
  ASSERT_TRUE(held);
  EXPECT_EQ(*held, text);
  EXPECT_EQ(read_liberty_file(path, 5), text.substr(0, 5));
  auto other = std::async(std::launch::async, [&] {
    Recorder r;
    r.skip = "y";
    scan_liberty_text(*held, r);
    return r.events;
  });
  Recorder all;
  EXPECT_EQ(scan_liberty_files(path, all), 1u);
  EXPECT_EQ(all.events, expected);
  Recorder skip;
  skip.skip = "y";
  EXPECT_EQ(other.get(), scan(text, 7, skip));
  Recorder stop;
  stop.stop_after = "x";
  EXPECT_EQ(scan_liberty_files(path, stop), 1u);
  EXPECT_EQ(stop.events.size(), 2u);
  EXPECT_EQ(share_liberty_file(path).get(), held.get());

  // Replacing a file must not affect readers of the previous revision.
  const std::string replacement = "library(C) { cell(w) {} }";
  write_gz("shared.lib.gz", replacement);
  EXPECT_FALSE(shared_liberty_text(path));
  auto changed = share_liberty_file(path);
  ASSERT_TRUE(changed);
  EXPECT_EQ(*changed, replacement);
  Recorder old;
  scan_liberty_text(*held, old);
  EXPECT_EQ(old.events, expected);
  changed.reset();
  EXPECT_FALSE(shared_liberty_text(path));
}

TEST(LibertyStream, UnwantedBodiesAreSkippedAndDoneStopsTheRead) {
  Recorder skipper;
  skipper.skip = "A";
  const auto skipped = scan("library (L) { cell (A) { cell (INNER) { } } cell (B) { } }", 4, skipper);
  ASSERT_EQ(skipped.size(), 4U);
  EXPECT_EQ(skipped[1], "cell B { } lib#1 in text=[  ] sofar=[  ]");

  Recorder stopper;
  stopper.stop_after = "A";
  const auto stopped = scan("library (L) { cell (A) { } cell (B) { } } garbage {{{", 4, stopper);
  ASSERT_EQ(stopped.size(), 2U);  // no B, no close, no end
  EXPECT_EQ(stopped[1].substr(0, 6), "cell A");
}

TEST(LibertyStream, AnUnclosedCellIsDroppedAndAnUnclosedLibraryIsReported) {
  const auto events = scan("library (L) { cell (A) { } cell (B) { pin (Y) { ");
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[1].substr(0, 6), "cell A");
  EXPECT_EQ(events[2], "end unclosed file=[]");
  // A quote that never closes hides the brace, as it always did.
  EXPECT_EQ(scan("library (L) { cell (A) { x : \"} } ").size(), 2U);
}

TEST(LibertyStream, FilesAreReadInOrderAndAnInputIsAllOrNothing) {
  std::string big = "library (G) {\n";
  for (int i = 0; i < 20000; ++i) {
    big += "  cell (C" + std::to_string(i) + ") { area : " + std::to_string(i) + "; }\n";
  }
  big += "}\n";
  const auto plain = write_text("stream-plain.lib", "library (P) { cell (X) { } }");
  const auto gz = write_gz("stream-ok.lib.gz", big);
  // The same .gz cut short: it reads as far as it goes and only then fails.
  const auto bytes = [&] {
    std::ifstream in(gz, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }();
  const auto truncated = write_text("stream-cut.lib.gz", bytes.substr(0, bytes.size() / 2));

  Recorder all;
  EXPECT_EQ(livehd::liberty::scan_liberty_files(plain + " " + tmp_path("stream-missing.lib") + "\n" + truncated + "\t" + gz, all), 2U);
  // open P, cell X, close, end; then open G, 20000 cells, close, end. Nothing of the cut file.
  ASSERT_EQ(all.events.size(), 4U + 20003U);
  EXPECT_EQ(all.events[1], "cell X { } lib#1 in text=[ ] sofar=[ ]");
  EXPECT_EQ(all.events[4], "open G lib#2 file=[]");
  EXPECT_EQ(all.events[5].substr(0, 31), "cell C0 { area : 0; } lib#2 in ");
  EXPECT_EQ(all.events[20004].substr(0, 12), "cell C19999 ");

  Recorder none;
  EXPECT_EQ(livehd::liberty::scan_liberty_files(truncated, none), 0U);
  EXPECT_TRUE(none.events.empty());
}

TEST(LibertyStream, NumericExpressionsAcrossBlockCuts) {
  const std::string source = R"(library(L){
    VDD /* declaration */ = 0.07;
    nom_voltage : 0.63 /* offset */ +
       VDD;
    cell(A){ local = 4; area : -(1e-2) + local / 2; }
    cell(B){ area : VDD; }
  })";
  for (auto block : {1U, 3U, 64U}) {
    const auto events = scan(source, block);
    ASSERT_EQ(events.size(), 5);
    EXPECT_NE(events[1].find("area : 1.99"), std::string::npos);
    EXPECT_NE(events[2].find("area : 0.07"), std::string::npos);
    EXPECT_NE(events[3].find("nom_voltage : 0.7;"), std::string::npos);
    EXPECT_THROW(scan("library(L){ nom_voltage : 1/* gap */2; }", block), std::invalid_argument);
  }
}
