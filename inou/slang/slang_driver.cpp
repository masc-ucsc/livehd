//------------------------------------------------------------------------------
// slang_driver.cpp
//
// Minimal embedded slang driver for the direct --reader slang front-end
// (todo/ 1s subtask B). Ported to slang v11: drives only the options
// inou_slang.cpp feeds (-I/-D/-U, --quiet, --ignore-unknown-modules) and routes
// every slang diagnostic into LiveHD's diag::Sink (subtask C) instead of the
// stderr TextDiagnosticClient. The -E/--macros-only/--ast-json/--time-trace
// passthroughs of the upstream tools/driver/driver.cpp copy are gone.
//
// SPDX-FileCopyrightText: Michael Popoloski (upstream driver this derives from)
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "slang/analysis/AnalysisManager.h"  // complete type for runAnalysis's unique_ptr
#include "slang/ast/Compilation.h"
#include "slang/diagnostics/ExpressionsDiags.h"  // CannotIndexScalar
#include "slang/driver/Driver.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "liberty_dff.hpp"
#include "slang_context.hpp"
#include "slang_diag.hpp"

using namespace slang;
using namespace slang::driver;

namespace {
// Module names the parsed sources instantiate and declare (post-preprocessing).
struct Module_names : slang::syntax::SyntaxVisitor<Module_names> {
  std::set<std::string> instantiated, declared;
  void                  handle(const slang::syntax::HierarchyInstantiationSyntax& node) {
    instantiated.emplace(node.type.valueText());
    visitDefault(node);
  }
  void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
    declared.emplace(node.header->name.valueText());
    visitDefault(node);
  }
};
}  // namespace

template <typename TArgs>
static int driverMain(int argc, TArgs argv, Slang_context& slang_tree) {
  SLANG_TRY {
    // Declared before the driver so it outlives every tree and definition that points at it.
    SourceLibrary macro_library("lhd-liberty-memories", std::numeric_limits<int>::min());
    Driver        driver;
    driver.addStandardArgs();
    // Vendor filelists (VCS/Xcelium `-f` files) carry flags slang has no option for. Ignore the ones with
    // no meaning for this reader, on the raw args and inside every command file (none takes a following
    // argument): `-sverilog` selects SystemVerilog, which slang always reads; `-warn=..`/`+warn=..`/`+warn+..`
    // and the same `error` spellings tune the vendor tool's own message ids. inou_yosys_read.ys has the same list.
    for (const char* vendor_flag : {"-sverilog,0", "-warn,0", "+warn,0", "-error,0", "+error,0"}) {
      driver.cmdLine.addIgnoreCommand(vendor_flag);
    }

    // --quiet is a driver-frontend flag (not part of addStandardArgs); keep it
    // because inou_slang.cpp passes it. Everything else inou_slang feeds
    // (-I/-D/-U, --ignore-unknown-modules) is a standard arg.
    std::optional<bool> quiet;
    driver.cmdLine.add("-q,--quiet", quiet, "Suppress non-essential output");
    // Slang has this compilation policy but does not expose a driver argument.
    // Keep it opt-in: a synthesis top may coexist with unfinished, unreferenced
    // modules in a vendor source bundle without weakening the selected hierarchy.
    auto& reachableOnly = driver.options.compilationFlags[slang::ast::CompilationFlags::IgnoreUninstantiatedModules];
    driver.cmdLine.add("--ignore-uninstantiated-modules",
                       reachableOnly,
                       "Skip semantic elaboration of modules outside the selected hierarchy");
    std::optional<std::string> literalTop;
    driver.cmdLine.add("--lhd-top", literalTop, "Select a literal LiveHD module name");

    if (!driver.parseCommandLine(argc, argv)) {
      return 1;
    }
    if (!driver.processOptions()) {
      return 2;
    }
    if (literalTop) {
      // Slang interprets the first dot as a library qualifier. LiveHD's top
      // names are literal module names, including escaped SV identifiers.
      // Qualify those names explicitly while preserving raw --top semantics.
      auto name = *literalTop;
      if (name.find('.') != std::string::npos) {
        const auto& library = driver.options.defaultLibName;
        name                = (library && !library->empty() ? *library : "work") + "." + name;
      }
      driver.options.topModules.push_back(std::move(name));
    }

    // Route slang's diagnostics through LiveHD's sink instead of stderr text.
    driver.diagEngine.clearClients();
    driver.diagEngine.addClient(std::make_shared<livehd::slang_diag::Sink_client>());

    // `a[0]` on a scalar (1-bit, unranged) net: yosys read_verilog, Icarus and
    // Verilator all accept it as the bit itself, and LiveHD accepts what yosys
    // reads (user ruling 2026-10-09). Keep it a warning, never an error.
    driver.diagEngine.setSeverity(slang::diag::CannotIndexScalar, slang::DiagnosticSeverity::Warning);
    // A CONSTANT out-of-range array index (`mem[5]` on `mem[0:3]`): yosys reads
    // it, and Verilog defines the write as ignored and the read as X.
    driver.diagEngine.setSeverity(slang::diag::IndexOOB, slang::DiagnosticSeverity::Warning);
    // The same for a constant part-select past the vector (`fb[18666 +: 1]` on a
    // 4-bit reg): yosys reads it, the read is X and the write is ignored.
    driver.diagEngine.setSeverity(slang::diag::RangeOOB, slang::DiagnosticSeverity::Warning);
    driver.diagEngine.setSeverity(slang::diag::RangeWidthOOB, slang::DiagnosticSeverity::Warning);

    // NB: procedural writes to nets (`output d` + `d <= ...`, accepted by the
    // lax yosys readers) cannot be relaxed: slang invalidates the assignment
    // expression regardless of the AssignToNet severity, so the clean
    // strict-LRM error is the best report ("declare the port as `output reg`").

    const bool quietMode = quiet == true;

    bool ok = driver.parseAllSources();

    std::string liberty_declarations = slang_tree.get_options().liberty_declarations;
    if (slang_tree.get_options().liberty_cells && !slang_tree.get_options().liberty_files.empty()) {
      // Standard cells a source instantiates by name but defines nowhere: declare exactly those the
      // selected Liberty has, with its pin directions. A source definition of the name always wins
      // (the design is then self-contained), so this only fills in modules that would be unknown.
      Module_names names;
      for (const auto& tree : driver.syntaxTrees) {
        tree->root().visit(names);
      }
      auto options = slang_tree.get_options();
      std::set<std::string> wanted;
      for (const auto& name : names.instantiated) {
        if (!names.declared.contains(name) && !options.liberty_memories.contains(name)) {
          wanted.insert(name);
        }
      }
      const auto cells = livehd::liberty::scan_logic_cells(options.liberty_files, wanted);
      if (!cells.empty()) {
        liberty_declarations += livehd::liberty::memory_cell_declarations(cells);
        for (const auto& cell : cells) {
          options.liberty_memories.insert(cell.name);
        }
        slang_tree.set_options(options);
      }
    }
    if (!liberty_declarations.empty()) {
      // Normally the declarations share the design's default library, so a same-named
      // source module collides with the macro and is refused by the reader. With
      // liberty_macro_precedence they sit in their own library of the highest priority:
      // slang then resolves every instantiation of that name to the macro and the source
      // module is never elaborated (Yosys `read_liberty -overwrite` semantics).
      const bool macro_first = slang_tree.get_options().liberty_macro_precedence;
      auto       interfaces  = slang::syntax::SyntaxTree::fromText(liberty_declarations,
                                                                   driver.sourceManager,
                                                                   "<liberty-memory-interfaces>",
                                                                   "",
                                                                   {},
                                                                   macro_first ? &macro_library : nullptr);
      interfaces->isLibraryUnit = true;
      driver.syntaxTrees.push_back(std::move(interfaces));
    }

    auto compilation = driver.createCompilation();
    driver.reportCompilation(*compilation, quietMode);
    // NOTE: driver.runAnalysis() is intentionally NOT called. It runs slang's
    // data-flow/lint analysis (unused/undriven-signal etc.) whose warnings LiveHD
    // discards — it never feeds process_root's lowering, and parse/elaboration
    // errors are already reported by reportDiagnostics below. On large designs
    // (XiangShan XSCore) its IntervalMap DataFlowAnalysis state-copy is quadratic
    // and dominated ~85% of the whole-design V->LG compile (a profiled regression
    // after a slang pin bump), blowing a ~2-minute compile up to >10 minutes.
    ok &= driver.reportDiagnostics(quietMode);

    if (ok) {
      slang_tree.set_source_manager(&driver.sourceManager);
      slang_tree.process_root(compilation->getRoot());
    }

    return ok ? 0 : 5;
  }
  SLANG_CATCH(const std::exception& e) {
#if __cpp_exceptions
    livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                       .code     = "slang-internal-error",
                                                       .category = "internal",
                                                       .pass     = "inou.slang",
                                                       .message  = std::string(e.what())});
#endif
    return 6;
  }
}

#ifndef FUZZ_TARGET
int slang_main(int argc, char** argv, Slang_context& tree) { return driverMain(argc, argv, tree); }
#endif
