// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"
#include "pass/liberty/clock_function.hpp"

// Liberty DFF-cell support shared by pass.abc (which maps flops to DFF-cell Subs
// when register=true) and pass.liberty gensim (which emits a behavioral model for
// that cell). ABC's read_lib DROPS sequential cells before they reach the Mio
// library, so the only way to learn a flop cell's D/CLK/Q pins is to scan the
// Liberty text directly — that is what find_dff_cell does.
namespace livehd::liberty {

// An explicitly instantiated Liberty RAM is an opaque cell, not an inferred
// array. Liberty interface/timing data does not establish collision, reset or
// forwarding semantics, so this inventory never substitutes a native Memory.
struct Memory_pin {
  std::string name, direction;
  int         msb = 0, lsb = 0;
  bool        bus                                 = false;
  bool        clocked                             = false;  // output arcs are exclusively clock-edge triggered
  bool        clock_input                         = false;
  bool        address_data_input                  = false;  // memory_{read,write} interface metadata
  bool        operator==(const Memory_pin&) const = default;
};
struct Memory_cell {
  std::string             name;
  std::vector<Memory_pin> pins;
  int                     address_bits = 0, word_bits = 0;
  double                  area = 0;
};
// A memory cell the inventory cannot represent (non-RAM `memory()` type, an
// inout pin, an unresolved bus type, ...) is left out, with its reason in
// `skipped` when given; a design that never instantiates it is unaffected.
// Malformed braces, duplicate pins, a contradictory bus type on an accepted
// RAM, and conflicting duplicate RAM interfaces still throw.
struct Memory_skip {
  std::string name, reason;
};
std::vector<Memory_cell> scan_memory_cells(const std::string& lib_files, std::vector<Memory_skip>* skipped = nullptr);
std::vector<Memory_cell> scan_memory_cells_text(const std::string& contents, std::vector<Memory_skip>* skipped = nullptr);
std::string              memory_cell_declarations(const std::vector<Memory_cell>& cells);
// The pin/bus/bundle interface of exactly the NAMED non-RAM cells (standard
// cells a design instantiates by name), in the same typed form so they reuse
// memory_cell_declarations/declare_memory_cells. A `bundle` is one scalar pin
// per member, in `members` order, with the bundle's direction unless the
// member states its own (ASAP7 DFFHQNV2Xx1: CLK, D0, D1, QN0, QN1); the bundle
// name is not a port, and neither is a pin nested in a `test_cell`. Names that are absent, are RAMs
// (the memory inventory owns those) or cannot be represented are left out, the
// latter two reported in `skipped`. Nothing about the cell's behavior is read.
std::vector<Memory_cell> scan_logic_cells(const std::string& lib_files, const std::set<std::string>& names,
                                          std::vector<Memory_skip>* skipped = nullptr);
// Declare each RAM as a body-less GraphIO. A body-less declaration already in
// `library` (a reused lg: dir) is kept when it matches and replaced when the
// Liberty changed; a same-named module WITH a body is refused.
void                     declare_memory_cells(hhds::GraphLibrary& library, const std::vector<Memory_cell>& cells);

// ABC-free scalar combinational inventory for native cost estimates. Keep the
// pin order explicit; function syntax is validated by the consumer. Excludes
// dont_use, state, tri-state, bus and multi-output cells, matching the mapper's
// supported-cell policy. The members of an input bundle are inputs like any pin. Areas are from the same cell as the function; no delay
// or timing guarantee is inferred from this inventory.
struct Comb_cell {
  std::string              name;
  std::vector<std::string> inputs;
  std::string              output;
  std::string              function;
  double                   area = 0;
  std::string              footprint;
  bool                     physical_barrier = false;
  // Electrical repair estimates; absent limits are not invented. Timing
  // entries are conservative first-slew NLDM samples, not a replacement for STA.
  std::vector<double>      input_capacitance_ff;
  std::optional<double>    max_capacitance_ff, max_transition_ps, max_fanout;
  double                   intrinsic_ps = 0, resistance_ohm = 0;
};
// Read-only drive estimates for instantiated outputs, including RAM bus bits, FFs,
// multi-output cells and the members of an output bundle (its own limits and tables
// first, then the bundle's). This does not make state cells combinational or
// eligible for gate resizing. Limits remain absent when not characterized.
struct Output_drive {
  bool                  sequential = false;
  std::string           name, output;
  std::optional<double> max_capacitance_ff, max_transition_ps, max_fanout;
  double                intrinsic_ps = 0, resistance_ohm = 0;
};
std::vector<Output_drive> scan_output_drives_text(const std::string& contents);
std::vector<Output_drive> scan_output_drives(const std::string& lib_files);

// Exact scalar truth table in the declared input order, repeated to 64 bits.
// Reject unsupported syntax, absent pins and cells with more than six inputs.
std::optional<uint64_t> cell_truth(const Comb_cell& cell);
std::optional<Clock_gate_form> clock_gate_form(const Comb_cell& cell);
std::vector<Comb_cell>  scan_comb_cells(const std::string& lib_files);
// Parse an owned content snapshot so a cost table and its cache digest cannot
// observe different bytes if a library file is replaced during an invocation.
std::vector<Comb_cell>  scan_comb_cells_text(const std::string& contents);

// Every combinational cell a behavioral model can be written for: any number of scalar inputs and one or more
// scalar outputs, each with a function (a full or half adder has two). Excludes dont_use, state, clock-gate,
// tri-state and bus cells, and input-free cells (scan_constant_cells). Function syntax is validated by the consumer.
struct Function_cell {
  std::string                                      name;
  std::vector<std::string>                         inputs;
  std::vector<std::pair<std::string, std::string>> outputs;  // pin, function
};
std::vector<Function_cell> scan_function_cells_text(const std::string& contents);
// One file. An unreadable file or incomplete library group yields nullopt.
std::optional<std::vector<Function_cell>> scan_function_cells(const std::string& path);

// Input-free, non-dont_use combinational cells whose scalar outputs all have
// literal 0/1 functions. Reject sequential, bus and three-state cells; pg_pin
// supplies are not signal inputs. Ties can have multiple outputs (e.g. conb).
// ABC's single-output Mio inventory does not describe those cells faithfully.
struct Constant_cell {
  std::string                               name;
  std::vector<std::pair<std::string, bool>> outputs;
};
std::vector<Constant_cell> scan_constant_cells(const std::string& lib_files);

struct Dff_cell {
  std::string                      name;     // Liberty cell name (e.g. sky130_fd_sc_hd__dfxtp_1)
  std::string                      d_pin;    // data input pin  (Liberty ff `next_state`, sign stripped)
  std::string                      clk_pin;  // clock input pin (Liberty ff `clocked_on`, posedge)
  std::string                      q_pin;    // output pin used as Q (see q_inverted)
  // Cell semantics: q_pin(t+1) = q_inverted ? !d_pin(t) : d_pin(t). ASAP7's only
  // plain posedge flops below the x4 drive are the QN family (`ff (IQN,IQNN)
  // {next_state : "!D"}` + `pin (QN) {function : "IQN"}`): DFFHQNx1 is 0.2916
  // um^2 against DFFHQx4's 0.3645, -20% per flop suite-wide, so the inverted
  // output has to be a first-class pick and the read-back owns the inversion.
  bool                             q_inverted  = false;
  double                           area        = 0;  // Liberty `area` (0 when the cell body has none)
  int                              n_out       = 0;  // output-pin count (1 for a Q-only dfxtp, 2 for a Q/Q_N dfxbp)
  // The register overhead a mapped region's combinational delay has to leave
  // room for, in PICOSECONDS (scaled from the library's `time_unit`), read off
  // the cell's own `timing()` groups: `clk_to_q_ps` = the larger of the Q pin's
  // CLK `rising_edge` `cell_rise`/`cell_fall` tables at (zero clock slew, the
  // middle load), `setup_ps` = the larger of the D pin's CLK `setup_rising`
  // `rise_constraint`/`fall_constraint` tables at the table center. Those
  // entries are calibrated against OpenSTA's full-path numbers on the lhdtrack
  // netlists (see liberty_dff.cpp Table_pick): ASAP7 DFFHQNx1 73.0 + 10.9 =
  // 83.9 ps against 75-87 measured, sky130 dfxtp_1 328 + 200 = 528 ps against
  // 250-440. Zero when the cell has no such tables (the hermetic test
  // Liberties): no margin is then subtracted. pass.abc's `reg_margin=auto` =
  // clk_to_q_ps + setup_ps.
  double                           clk_to_q_ps = 0;
  double                           setup_ps    = 0;
  // Asynchronous clear/preset, stated in terms of the OUTPUT pin the netlist
  // uses as Q (q_pin), never in the Liberty's clear/preset vocabulary: when
  // asserted, `reset0_pin` forces q_pin to 0 and `reset1_pin` forces it to 1.
  // The two differ exactly when q_pin shows the complement state var. ASAP7's
  // DFFASRHQNx1 (`ff(IQN,IQNN) {clear:"!SETN"; preset:"!RESETN"}`, QN=IQN) is
  // therefore reset0=SETN, reset1=RESETN, both active low; sky130 dfrtp_1
  // (`clear:"!RESET_B"`, Q=IQ) is reset0=RESET_B. `*_low` = asserted at 0.
  // Empty on a plain flop (scan_dff_cells / resolve_dff_cells base+ladder).
  std::string                      reset0_pin;
  bool                             reset0_low = false;
  std::string                      reset1_pin;
  bool                             reset1_low = false;
  // q_pin while BOTH pins are asserted (clear_preset_var1/2 of the var q_pin
  // shows: L=0, H=1), -1 when the library leaves it unstated or N/T/X.
  // pass.abc never asserts both; the model (emit_dff_model) needs a value.
  int                              both_value = -1;
  // A transparent LATCH cell (a Liberty `latch(IQ,IQN) {data_in; enable}`
  // group) rather than a flop: `clk_pin` is then its ENABLE pin, `d_pin` its
  // data_in, and the cell is transparent while clk_pin is 1 (`en_low` false:
  // ASAP7 DHLx1, sky130 dlxtp GATE) or 0 (`en_low` true: `enable : "!CLK"`,
  // ASAP7 DLLx1, sky130 dlxtn GATE_N). q_inverted / reset0 / reset1 keep their
  // flop meaning (q_pin shows !D while transparent; a reset pin forces q_pin
  // to 0 / 1 with priority over the enable). The same IO port convention
  // (create_dff_io: d=1, enable=2, q=3, reset0=4, reset1=5) applies.
  bool                             latch      = false;
  bool                             en_low     = false;
  [[nodiscard]] bool               is_async() const { return !reset0_pin.empty() || !reset1_pin.empty(); }
  [[nodiscard]] const std::string& reset_pin(bool value) const { return value ? reset1_pin : reset0_pin; }
  [[nodiscard]] bool               reset_low(bool value) const { return value ? reset1_low : reset0_low; }
};

// An INTEGRATED CLOCK GATE cell: `clock_gating_integrated_cell :
// latch_posedge[_precontrol|_postcontrol]` -- the enable (OR the test pin) is
// held by a latch transparent while CLK is LOW, and the gated clock is
// `CLK & latch`. So its output rises only on a CLK rise whose enable was
// sampled high, which is exactly the latch-based gate RTL spells as
// `always_latch if (!clk) en_l = en; assign gclk = clk & en_l;`. ASAP7:
// ICGx1_ASAP7_75t_R (CLK, ENA, SE -> GCLK); sky130: dlclkp_1 (CLK, GATE ->
// GCLK) and sdlclkp_1 (+ SCE). Pins are identified by the Liberty's own
// clock_gate_{clock,enable,test,out}_pin attributes, never by spelling.
struct Icg_cell {
  std::string name;
  std::string clk_pin;   // clock_gate_clock_pin
  std::string en_pin;    // clock_gate_enable_pin
  std::string test_pin;  // clock_gate_test_pin (active high; tied 0), empty when the cell has none
  std::string out_pin;   // clock_gate_out_pin
  double      area = 0;
  // Complete state group and output functions used to qualify a different physical gate master.
  std::vector<std::string> state_model{};
};

// Every non-dont_use `latch_posedge*` ICG cell whose pins are exactly one
// clock, one enable, at most one test input and one gated-clock output whose
// (state_)function is `CLK & <state>`. File order; unranked.
std::vector<Icg_cell> scan_icg_cells(const std::string& lib_files);
std::vector<Icg_cell> scan_icg_cells_text(const std::string& contents);

// Smallest usable single-bit ff area, including scan/enable and either edge.
// Geometry estimates do not require the register mapper's narrower semantics.
std::optional<double> smallest_flop_area(const std::string& lib_files);

// Every cell with an `ff`, `latch`, `ff_bank` or `latch_bank` group, dont_use
// included (an imported netlist may instantiate one). Integrated clock gates
// (`clock_gating_integrated_cell`) are not state elements and stay out.
std::set<std::string> sequential_cell_names(const std::string& lib_files);
std::set<std::string> sequential_cell_names_text(const std::string& contents);

// Every plain POSEDGE D-flop in the whitespace-separated Liberty file list: a
// cell with an `ff(){}` group whose `clocked_on` is a bare pin (posedge, not
// `!CLK` -- that is what keeps ASAP7's negedge DFFLQ* / sky130's dfrtn out),
// `next_state` a bare pin or its complement (`!D`, `D'`, `(!D)`; no scan/enable
// logic), no async clear/preset, exactly one data + one clock input, and a Q
// (preferred) or QN output. File order; unranked.
std::vector<Dff_cell>    scan_dff_cells(const std::string& lib_files);
// Every posedge D-flop that is plain except for an asynchronous clear and/or
// preset -- each a bare input pin or its complement (`!RESET_B`, `RN'`),
// distinct from D and CLK -- with a Q/QN output whose function names a state
// var (so which pin forces which output value is known). File order; unranked;
// dont_use cells excluded.
std::vector<Dff_cell>    scan_async_dff_cells(const std::string& lib_files);
// The names of every cell marked `dont_use : true` (a separate full read;
// resolve_dff_cells fills Dff_selection::dont_use from the same pass).
std::vector<std::string> scan_dont_use_cells(const std::string& lib_files);

// The plain-flop query. With `prefer` empty the candidates are ranked
// (area asc, n_out asc, non-inverted Q first, name asc): area is the one
// number a technology library states about a flop, so it is the primary key
// (ASAP7 DFFHQNx1 over DFFHQx4; sky130 dfxtp_1 over dfxbp_1 and the x2/x4
// drives) and the rest only break exact ties deterministically. When `prefer`
// names a cell only that cell is considered. Returns nullopt when nothing
// qualifies.
std::optional<Dff_cell> find_dff_cell(const std::string& lib_files, std::string_view prefer = "");

// The drive ladder of `base`: every plain posedge flop with the SAME d/clk/q
// pin names and the same output polarity (ASAP7: DFFHQNx1 0.2916 < DFFHQNx2
// 0.30618 < DFFHQNx3 0.32076), sorted by area ascending, `base` included.
// pass.abc picks a rung by the Q net's mapped fanout: ABC's `buffer -N` tail
// never buffers a latch output (a CI), so a high-fanout register would
// otherwise sit on the weakest drive (measured br_amba_axi2axil 542 -> 637
// ps on x1 alone; x3 574).
std::vector<Dff_cell> find_dff_ladder(const std::string& lib_files, const Dff_cell& base);

// The technology proxy the built-in physical defaults are expressed in, so
// that no default is a number from one PDK (`auto` options, generated SRAM
// macros): the smallest-area single-input NOT cell and the register-mapping
// flop (find_dff_cell). The NOT's FO4 delay is the Comb_cell first-slew
// estimate intrinsic + R * 4 * C_in, a proxy, not an STA value. A value the
// Liberty does not characterize stays zero / nullopt; callers refuse or fall
// back explicitly, never to another PDK's constant.
struct Tech_proxy {
  std::string           not_cell;
  double                not_area   = 0;  // Liberty area units (um2 in every PDK the flows use)
  double                not_cin_ff = 0;  // the largest input capacitance entry
  double                not_fo4_ps = 0;  // 0 when the NOT has no delay tables or input capacitance
  std::string           flop_cell;       // empty when the Liberty has no plain posedge flop
  double                flop_area = 0, flop_clk_to_q_ps = 0, flop_setup_ps = 0;
  std::optional<double> voltage;         // library nom_voltage
};
// nullopt (with the reason in `why`) only when the Liberty has no NOT cell with an area.
std::optional<Tech_proxy> tech_proxy(const std::string& lib_files, std::string* why = nullptr);

// The library's `default_wire_load` model: wire capacitance and resistance per unit length (fF/um, ohm/um; the
// library's capacitive_load_unit and pulling_resistance_unit, 1 kohm when absent) and the fanout -> length table
// (um), extended past its last entry by `slope`. nullopt when the Liberty names no default model.
struct Wire_load_model {
  double                     cap_ff_um = 0, res_ohm_um = 0, slope_um = 0;
  std::map<unsigned, double> length_um;
};
std::optional<Wire_load_model> default_wire_load(const std::string& lib_files);

// One scan for the default or explicit register cell and the reset and gate
// ladders. An explicit `prefer` can select an async flop for a plain register
// with its control pins held inactive. The explicit ladder contains that cell.
struct Dff_selection {
  std::optional<Dff_cell>  base;
  std::vector<Dff_cell>    ladder;
  // Every cell marked `dont_use : true`, in file order: the set ABC's reader
  // skips (so no rung above names one); pass.abc reports it once per run.
  std::vector<std::string> dont_use;
  // The asynchronous-reset register cells: areset_ladder[v] maps a register
  // whose asynchronous reset loads bit value v (0: a clear to 0, 1: a preset to
  // 1). Ranked like the plain pick (area, outputs, fewest async pins, Q over
  // QN, name); front() is the pick, the rest its same-shaped drive ladder.
  // Empty = the library has no such cell, and those register bits stay native
  // flops. Independent of `prefer` (which names the plain register cell).
  std::vector<Dff_cell>    areset_ladder[2];
  // The integrated clock-gate cells a latch+AND clock gate maps onto: the
  // smallest-area cell (a test-pin-less one on an area tie), then its
  // same-pinned drive ladder by strictly increasing area (at most five rungs;
  // the read-back picks one per doubling of the clocked bits past 8). Empty =
  // the library has none, and gated
  // registers stay native flops. Independent of `prefer`.
  std::vector<Icg_cell>    icg_ladder;
  // The transparent data-latch cells (Dff_cell::latch) a level-sensitive LATCH
  // maps onto: latch_ladder[en_low][kind], kind 0 = a plain latch, 1 = one
  // whose reset forces q_pin to 0 (reset0_pin), 2 = to 1 (reset1_pin). Each is
  // ranked like the flop picks (area, then fewer outputs / reset pins, Q over
  // QN, name) -- front() is the pick, the rest its same-shaped drive ladder by
  // area. dont_use, isolation / level-shifter / clock-gate cells, and any cell
  // with an input beyond data, enable and bare clear/preset pins never
  // qualify. Empty = that latch shape stays native. Independent of `prefer`.
  std::vector<Dff_cell>    latch_ladder[2][3];
  [[nodiscard]] bool       has_latch_cells() const {
    for (const auto& pol : latch_ladder) {
      for (const auto& l : pol) {
        if (!l.empty()) {
          return true;
        }
      }
    }
    return false;
  }
};
Dff_selection resolve_dff_cells(const std::string& lib_files, std::string_view prefer = "");

// Every transparent data-latch cell (Dff_cell::latch) in the Liberty that
// qualifies for latch_ladder (see there), in file order; unranked.
std::vector<Dff_cell> scan_latch_cells(const std::string& lib_files);

// Every distinct cell a register may be mapped to under `sel`: the plain
// ladder, then each asynchronous-reset ladder (a cell serving both reset values
// once), then the data-latch ladders. What gensim models and what a netlist
// reader treats as a register.
std::vector<Dff_cell> selection_cells(const Dff_selection& sel);

// `name:d:clk:q:inverted` -- the resolved pick as one string, for the pass.abc
// incremental-cache salt (a cached mapped body names its DFF Sub decl, so the
// pick has to be part of the key, not just the raw `dff_cell` option).
std::string dff_descriptor(const Dff_cell& dff);
// dff_descriptor of the base pick plus both asynchronous-reset picks (an
// `areset` suffix per non-empty ladder, with its reset pins and polarities):
// the incremental-cache salt, since a cached mapped body names those cells too.
std::string dff_selection_descriptor(const Dff_selection& sel, std::string_view fallback = "");

// Create-or-find the 1-bit blackbox IO decl (inputs d_pin, clk_pin; output q_pin)
// for `dff` in `outlib`. Port ids: d=1, clk=2, q=3, and for an asynchronous
// cell reset0_pin=4 / reset1_pin=5 when present (a fixed convention so the
// pass.abc netlist Sub and the gensim model agree). Idempotent (find-or-create).
std::shared_ptr<hhds::GraphIO> create_dff_io(hhds::GraphLibrary& outlib, const Dff_cell& dff);

// Emit a behavioral model graph for `dff` into `outlib`: `q = Flop(clock_pin=clk,
// din=d)`, wrapped in a Not when the cell's output is QN (q_inverted). An
// asynchronous cell's Flop also carries `async` + `reset_pin` + `initial` in
// q_pin terms: one pin => reset_pin=that pin (`negreset` when active low),
// initial=its forced value; both pins => reset_pin = act0|act1 and initial =
// act1 (both_value 1) or act1&!act0 (otherwise). Mirrors
// pass.liberty gensim's combinational cell models so a mapped DFF Sub resolves
// for LEC/sim. A latch cell (Dff_cell::latch) is `q = Latch(din=d, enable=clk)`
// instead -- `enable = Not(clk)` for an active-low cell, `din = Not(d)` for a QN
// one (the state IS the pin, as for the flop), and a reset as the Latch's
// reset_pin/negreset/initial (the same q_pin-terms mapping). No-op when a model
// of that name already exists.
void emit_dff_model(hhds::GraphLibrary& outlib, const Dff_cell& dff);

// `name:clk:en:test:out` for the incremental-cache salt (dff_selection_descriptor
// appends it as `|icg=...`).
std::string icg_descriptor(const Icg_cell& icg);

// Create-or-find the 1-bit blackbox IO decl of an ICG cell. Port ids: clk=1,
// en=2, test=3 (when present), out=4.
std::shared_ptr<hhds::GraphIO> create_icg_io(hhds::GraphLibrary& outlib, const Icg_cell& icg);

// Emit the ICG's behavioral model into `outlib`: a Latch transparent while CLK
// is low (enable = !CLK) holding `en | test`, and `out = CLK & latch` -- the
// same body shape a reader produces for the RTL clock gate, so
// latch_contract::match_icg_def recognizes a mapped ICG Sub exactly like the
// source gate. No-op when a model of that name already exists.
void emit_icg_model(hhds::GraphLibrary& outlib, const Icg_cell& icg);

// Immutable, invocation-owned characterization. Read the files once, then share
// this snapshot across physical stages; no process-global or path-only cache.
struct Cell_library {
  size_t                     file_reads = 0;
  std::string                contents;
  std::vector<Dff_cell>      dffs, async_dffs, latches;
  std::vector<Icg_cell>      icgs;
  std::vector<Comb_cell>     combinational;
  std::vector<Constant_cell> constants;
  std::vector<Memory_cell>   memories;
  std::vector<Output_drive>  drives;
  explicit Cell_library(const std::string& lib_files, const std::set<std::string>& physical_ties = {});
};

}  // namespace livehd::liberty
