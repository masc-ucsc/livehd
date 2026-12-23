#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# End-to-end test for the sequential `lhd pass <mapper>` knobs:
# technology-map a colored SEQUENTIAL design to a standard-cell netlist and prove
# it LEC-equivalent to the original logic, exercising both register-mapping modes
# and both memory-mapping modes.
#
#   pass.abc.register=true   flops -> library DFF cells (DFFx1 in the test lib;
#                            the QN-only DFFNx1 + DFFNx2 drive ladder in test_qn.lib)
#   pass.abc.register=false  flops kept native (`always @(posedge)`)
#   synth.memory=flops     memory RTL lowered and mapped inside a child module
#   synth.memory=macro    memory kept as a native boundary instance
#   synth.memory=auto     (the default) per memory: fold within memory_max_bits
#                            (1024) or over 3 ports, keep the rest native
#
# Registers cross into ABC as 1-bit latches (so ABC can optimize the
# surrounding logic) with a synchronous reset folded into D (`rst ? rval :
# (en ? din : q)`, reset over enable, exactly cgen's if/else-if); on read-back
# register=true maps each latch to a plain DFF cell under the register's name
# (an asynchronous-reset register or a resetless power-on init stays native so
# its contract survives), while register=false rebuilds a native flop. Sub
# instances are blackbox boundaries; a memory is
# either a boundary (memory=false) or lowered to flops+mux gates (memory=true).
# Each mode's mapped netlist must be sequentially LEC-equivalent (yosys miter +
# BMC/induction, via `lhd lec`) to its `partition` twin.
#
#   prp -> lg
#   pass color synth                       (the abc driver coloring)
#   pass <mapper> --set pass.<mapper>.seq=true        (partition + ABC seq tech-map)
#   pass partition                          (same module structure, original logic)
#   pass liberty gensim test.lib            (behavioral model per comb cell)
#   cgen net + models -> impl.v ; cgen re -> ref.v
#   lhd lec (impl vs ref): must be sequentially LEC-equivalent
#
# LEC soundness of this `lhd lec` / gensim pipeline (a corrupted reference must
# FAIL) is covered by the combinational lhd_abc_test's negative control. A
# sequential negative control is intentionally omitted here: disproving
# sequential inequivalence drives yosys onto a slow temporal-induction search,
# and lgcheck already pins reset to avoid vacuous sequential passes. This test's
# guards against a vacuous pass are the structural checks below (real standard
# cells AND a surviving sequential `always` block per fixture) plus three
# independent positive proofs (flops, memory, hierarchy).
#
# Fixtures (inou/prp/tests/pyrope): abc_seq (two flat registers + comb cones),
# abc_mem (1rd/1wr register-array memory as a blackbox), hier_seq (3-level
# pipeline: top -> stage_unit x2 -> delayer, flops + Sub blackbox boundaries).
# Hermetic: small vendored Liberty (inou/prp/tests/abc/test.lib), not the PDK.
#
# MAPPER=bsyn keeps every semantic claim (LEC against the original logic, register
# count/names/reset, no fabricated init, native async reset, QN cell and drive
# ladder, the memory modes with their negative control). It has no
# register=false and no user `flow`, so those modes stay gated.
set -u

# One script, both technology mappers: MAPPER=abc (default) runs `lhd pass abc`
# and MAPPER=bsyn runs `lhd pass bsyn`; lhd/tests/BUILD generates the `_bsyn`
# twin from this same file. ABC-internal modes are gated on `$MAPPER = abc`.
MAPPER="${MAPPER:-abc}"
case "$MAPPER" in
  abc | bsyn) ;;
  *)
    echo "FAIL: bad MAPPER=$MAPPER (expected abc|bsyn)" >&2
    exit 1
    ;;
esac

LHD="${LHD:-lhd/lhd}"
LIB=inou/prp/tests/abc/test.lib
W="${TEST_TMPDIR:-/tmp/lhd_abc_seq_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

[ -f "$LIB" ] || fail "missing liberty $LIB"

# Keep independently useful register, QN-cell, and memory regressions below a
# minute in debug builds. A direct invocation still runs all three groups.
group="${1:-all}"
case "$group" in all|registers|qn|memory|memory_native|memory_lowered|memory_auto|memory_limited) ;; *) fail "unknown test group: $group" ;; esac
selected() { [ "$group" = all ] || [ "$group" = "$1" ]; }

# Library models and the original partition do not depend on the ABC mode.
# Reuse them within this test; each mapping still gets a private graph copy and
# its own workdir, and every distinct mapped result is checked by LEC below.
prepare_models() {
  local lib="$1" tag="$2"
  if [ ! -d "$W/models_$tag" ]; then
    "$LHD" pass liberty gensim "$lib" --emit-dir lg:"$W/models_$tag" \
      --emit-dir verilog:"$W/modelsv_$tag" --workdir "$W/models_work_$tag" -q \
      || fail "gensim $lib"
  fi
}

prepare_fixture() {
  local source="$1" top="$2" tag="$3"
  local base="$W/base_$tag"
  if [ ! -d "$base/re" ]; then
    "$LHD" compile "$source" --top "$top" --emit-dir lg:"$base/lg" --workdir "$base/compile" -q \
      || fail "compile $source"
    # The fixtures are smaller than the reuse threshold (pass.color.reuse_min_ge, default 64 GE): pin reuse on.
    "$LHD" pass color synth --top "$top" --set pass.color.reuse_min_ge=0 lg:"$base/lg" --workdir "$base/color" -q \
      || fail "color $source"
    "$LHD" pass partition --top "$top" lg:"$base/lg" --emit-dir lg:"$base/re" \
      --emit-dir verilog:"$base/rev" --workdir "$base/partition" -q || fail "partition $source"
  fi
}

# run_abc_lec <fix> <top> <register> <memory> [extra pass.abc --set ...]:
# tech-map with the given knobs, build the original-logic twin + gensim models,
# and prove the netlist equivalent.
# <memory> = true|false|auto is passed explicitly; `default` leaves pass.abc.memory
# unset so the run exercises whatever the pass defaults to.
# MAPPER=bsyn has no register=false mode.
# Leaves the netlist verilog dir in the global NETV and the pass.abc diagnostics
# stream in ABCDIAG for the caller's structural asserts.
NETV=""
ABCDIAG=""
run_abc_lec() {
  local fix="$1" top="$2" reg="$3" mem="$4"
  shift 4
  local prp="inou/prp/tests/pyrope/${fix}.prp"
  if [ "$fix" = abc_mem ]; then
    # Four entries retain every native/blasted/threshold/negative-control case
    # while halving the equivalence model. Preserve the source's file/top name.
    local original="$prp"
    mkdir -p "$W/fixtures"
    prp="$W/fixtures/abc_mem.prp"
    if [ ! -f "$prp" ]; then
      sed -e 's/waddr:U3/waddr:U2/' -e 's/raddr:U3/raddr:U2/' -e 's/\[8\]U8/[4]U8/' "$original" > "$prp"
    fi
  fi
  # The extra --set values are part of the run identity: two runs that differ
  # only in them must not share a workdir.
  local extra_tag=""
  [ $# -eq 0 ] || extra_tag="_$(printf '%s' "$*" | tr -c 'A-Za-z0-9' '_')"
  local d="$W/${fix}_r${reg}_m${mem}${extra_tag}"
  mkdir -p "$d"
  local r="$d/r.json"
  run() { "$LHD" "$@" -q --result-json "$r" || fail "$* -> $(cat "$r" 2>/dev/null)"; }
  local regset=()
  local memset=()
  [ "$reg" = true ] || regset=(--set "pass.$MAPPER.register=$reg")
  case "$mem" in true) memset=(--set synth.memory=flops) ;; false) memset=(--set synth.memory=macro) ;; esac

  [ -f "$prp" ] || fail "missing fixture $prp"
  prepare_models "$LIB" plain
  prepare_fixture "$prp" "$top" "$fix"
  cp -R "$W/base_$fix/lg" "$d/lg"
  ABCDIAG="$d/diag.jsonl"
  run pass "$MAPPER" -d pass.abc,pass.bsyn --top "$top" lg:"$d/lg" --emit-dir lg:"$d/net" --emit-dir verilog:"$d/netv" \
      --set synth.liberty="$LIB" \
      ${regset[@]+"${regset[@]}"} \
      ${memset[@]+"${memset[@]}"} "$@" --emit diagnostics:"$ABCDIAG" --workdir "$d/w3"

  # the netlist really is a standard-cell netlist (Sub instances of Liberty cells)
  grep -hq "NAND2x1\|NOR2x1\|INVx1\|XOR2x1\|BUFx1" "$d/netv/"*.v \
    || fail "$fix[reg=$reg,mem=$mem]: no standard cells in the mapped netlist"

  cat "$d/netv/"*.v "$W/modelsv_plain/"*.v > "$d/impl.v"
  cat "$W/base_$fix/rev/"*.v > "$d/ref.v"

  # The refutation below is an independent solver run over files that already
  # exist, so start it alongside the proof rather than after it. It also skips
  # the counterexample REPLAY build (`lhd lec` writes the witness either way,
  # but building and running the Pyrope replay is ~5.5s of host clang, and this
  # check reads only the exit code).
  local neg_pid=""
  if [ "$fix" = abc_mem ] && [ "$mem" = true ] && [ $# -eq 0 ]; then
    # Preserve all hierarchy and state names while corrupting one stored bit.
    # The memory/bank relation must verify the write logic, not assume it.
    sed "s/<= wdata;/<= wdata ^ 8'h01;/" "$d/ref.v" > "$d/bad_ref.v"
    cmp -s "$d/ref.v" "$d/bad_ref.v" && fail "memory negative control changed nothing"
    (
      "$LHD" lec --set formal.effort=proof --impl "$d/impl.v" --ref "$d/bad_ref.v" --top "$top" \
        --set formal.simfail_run=false \
        --workdir "$d/wc_bad" -q --result-json "$d/bad.json" > "$d/bad.log" 2>&1
      [ $? -eq 10 ]
    ) &
    neg_pid=$!
  fi

  # LEC: the tech-mapped netlist must equal the original logic in every mode.
  # Two modes that emit a byte-identical (impl, ref) pair pose the SAME query --
  # abc_mem folds to the identical blasted netlist under memory=true, under the
  # `auto` default and under memory=true with memory_max_bits=31 -- so prove each
  # distinct pair once and record the identity for the repeats. The key is the
  # content, so a change that ever makes two modes diverge puts the solver back
  # on both of them automatically.
  # `md5sum` is coreutils-only (absent on macOS); shasum ships with both, with
  # sha256sum as the fallback. An empty digest would key every mode to the SAME
  # file and silently skip every proof after the first, so it is a hard failure.
  local digest key
  digest="$(cat "$d/impl.v" "$d/ref.v" <(printf '%s' "$top") \
            | (shasum -a 256 2>/dev/null || sha256sum) | cut -d' ' -f1)"
  [ -n "$digest" ] || fail "no working hasher (shasum/sha256sum) to key the LEC dedup"
  key="$W/proven.$digest"
  if [ -e "$key" ]; then
    echo "LEC: $fix[reg=$reg,mem=$mem] emits the impl+ref already proven by $(cat "$key")"
    # The asserts below read the LEC verdict out of $r, so the recorded run's
    # result JSON stands in for the one this identical query would have produced.
    cp "$key.json" "$r"
  else
    run lec --set formal.effort=proof --impl verilog:"$d/impl.v" --ref verilog:"$d/ref.v" --top "$top" --workdir "$d/wc"
    cp "$r" "$key.json"
    printf '%s' "${d##*/}" > "$key"
  fi
  if [ -n "$neg_pid" ]; then
    grep -q '"bounded":false' "$r" || fail "mapped memory only proved to a bounded depth"
    wait "$neg_pid" || fail "mapped memory corruption was not refuted: $(cat "$d/bad.log")"
  fi
  NETV="$d/netv"
}

has() { grep -hq "$2" "$1/"*.v; }

if selected registers; then
  # abc_seq/hier_seq declare concrete initial values, which request Pyrope's
  # implicit SYNCHRONOUS reset (`reset_pin` + `initial`, no `async`). That reset
  # is a D-cone mux, so register=true folds it into the latch and maps every
  # register to plain DFFx1 cells named `<reg>[<bit>]` (core/bus_name.hpp,
  # emitted as the escaped identifier `\<reg>[<bit>] `); the `initial` is the reset
  # value realized on D, never a power-on value, so no native `always` survives.
  # The default LEC LEC (reset pinned, then free) proves the fold; abc_async_reset
  # below adds the graph-native cvc5 proof, which seeds power-on state.
  run_abc_lec abc_seq abc_seq.abc_seq true false
  ! has "$NETV" "posedge" || fail "abc_seq register=true: a synchronous-reset register stayed a native flop"
  [ "$(grep -h '^DFFx1 ' "$NETV"/*.v | wc -l | tr -d ' ')" = 8 ] \
    || fail "abc_seq register=true: expected 8 DFFx1 cells (p, q x 4 bits), got $(grep -h '^DFFx1 ' "$NETV"/*.v | wc -l)"
  for r in p q; do
    for b in 0 1 2 3; do
      has "$NETV" "^DFFx1 \\\\${r}\\[${b}\\] (" || fail "abc_seq register=true: DFF cell for '${r}[${b}]' is not named \\${r}[${b}]: $(grep -h '^DFFx1 ' "$NETV"/*.v)"
    done
  done
  echo "PASS: register=true folds the synchronous reset into D and maps the registers to named DFF cells (abc_seq)"

  # hier_seq: six 8-bit registers (delayer.r x4, stage_unit.r x2) -> 48 DFFx1
  # physical cells; shared definitions are counted at each instance. Each
  # register retains its (hierarchical, `\a.d1.r[<bit>] `) name.
  run_abc_lec hier_seq hier_seq.top true false
  ! has "$NETV" "posedge" || fail "hier_seq register=true: a synchronous-reset register stayed a native flop"
  [ "$(python3 lhd/tests/mapped_cells.py "$NETV" hier_seq.top DFFx1)" = 48 ] \
    || fail "hier_seq register=true: expected 48 physical DFFx1 cells (6 registers x 8 bits)"
  grep -hqE "^DFFx1 \\\\([a-z0-9.]+\.)?r\\[[0-7]\\] \(" "$NETV"/*.v \
    || fail "hier_seq register=true: registers did not map to DFFx1 cells under their name: $(grep -h '^DFFx1 ' "$NETV"/*.v | head -8)"
  echo "PASS: register=true maps synchronous-reset registers to DFF cells across hierarchy (hier_seq)"

  # A synchronous reset expressed in the D cone does NOT specify power-on state.
  # ABC is free to choose zero for its internal don't-care latch init, but the
  # read-back must recover the source LGraph's absent init rather than turn that
  # optimization witness into a hardware guarantee.  The graph-native LEC checks
  # arbitrary equal startup state, which the Yosys backend intentionally ignores.
  RSD="$W/abc_resetless_sync"
  mkdir -p "$RSD"
  RSR="$RSD/r.json"
  rsrun() { "$LHD" "$@" -q --result-json "$RSR" || fail "$* -> $(cat "$RSR" 2>/dev/null)"; }
  rsrun compile lhd/tests/abc_resetless_sync.prp --top abc_resetless_sync \
    --emit-dir lg:"$RSD/lg" --workdir "$RSD/w1"
  rsrun pass color synth --top abc_resetless_sync lg:"$RSD/lg" --workdir "$RSD/w2"
  rsrun pass partition --top abc_resetless_sync lg:"$RSD/lg" --emit-dir lg:"$RSD/re" --workdir "$RSD/w3"
  rsrun pass "$MAPPER" --top abc_resetless_sync lg:"$RSD/lg" --emit-dir lg:"$RSD/net" --set synth.liberty="$LIB" \
    --workdir "$RSD/w4"
  prepare_models "$LIB" plain
  rsrun lec --impl lg:"$RSD/net" --ref lg:"$RSD/re" --lib lg:"$W/models_plain" --top abc_resetless_sync \
    --workdir "$RSD/wlec"
  rsrun compile lg:"$RSD/net" --top abc_resetless_sync --emit-dir verilog:"$RSD/netv" --workdir "$RSD/w6"
  has "$RSD/netv" "DFFx1 " || fail "abc_resetless_sync: init-less flop was not mapped to DFF cells"
  ! has "$RSD/netv" "posedge" || fail "abc_resetless_sync: fake ABC init kept the flop native"
  echo "PASS: ABC's internal don't-care init does not become a netlist power-on value"

fi

# QN-only DFF cell (test_qn.lib = test.lib + an ASAP7-shaped QN flop family).
# The register pick is the smallest-area plain POSEDGE flop: DFFNx1 (area 5,
# `next_state : "!D"`, lone QN output) over DFFx1 (6); the negedge decoy DFFNLx1
# (area 4, `clocked_on : "!CLK"`) must never win. The cell's QN pin is wired as
# the register's Q and the D side carries the complement: under the built-in
# flow the latch crosses ABC as ~D and the mapper absorbs it (no `__dinv`
# inverter Sub); a user-authored flow may retime, so the AIG stays honest and
# the read-back absorbs the inversion locally -- a NAND2 D-cone root becomes
# its inverting twin AND2x1 (abc_qn_twin), anything it cannot absorb gets one
# inverter `<reg>__dinv` on D. The gensim model is Flop(Not(D)) (the model's
# state is the QN pin, which pass/lec shares with the source register's
# power-on symbol), through which cvc5 proves every netlist against the
# original logic. The drive ladder puts a
# fanout-20 register (abc_qn_fanout) on the second rung DFFNx2 while fanout-1
# registers stay on DFFNx1.
QLIB=inou/prp/tests/abc/test_qn.lib
[ -f "$QLIB" ] || fail "missing liberty $QLIB"
count() { grep -h "$2" "$1/"*.v | wc -l | tr -d '[:space:]'; }
# run_qn <tag> <fixture> <top> [extra --set ...]: map <fixture> under test_qn.lib,
# prove it with cvc5 through the gensim models, leave netv in QNV / models in QNM.
# The DFF pick report (abc.json `dff`) is pass.abc's.
QNV=""
QNM=""
run_qn() {
  local tag="$1" fix="$2" top="$3"
  shift 3
  local d="$W/qn_$tag"
  mkdir -p "$d"
  local r="$d/r.json"
  qrun() { "$LHD" "$@" -q --result-json "$r" || fail "$* -> $(cat "$r" 2>/dev/null)"; }
  # The DFF drive ladder sizes a register from the fanout of its Q net INSIDE the region ABC mapped. A coloring that
  # puts the loads in other regions sees fanout 1 and picks the base rung; cross-boundary drive is the
  # partition-boundary environment's job (pass/abc/abc_boundary.cpp), which re-picks no ladder rung today. So
  # abc_qn_fanout pins itself to one color.
  prepare_models "$QLIB" qn
  prepare_fixture "lhd/tests/${fix}.prp" "$top" "qn_$fix"
  cp -R "$W/base_qn_$fix/lg" "$d/lg"
  local qorset=(--emit-dir report:"$d/rep")
  qrun pass "$MAPPER" --top "$top" lg:"$d/lg" --emit-dir lg:"$d/net" --emit-dir verilog:"$d/netv" \
    --set synth.liberty="$QLIB" "${qorset[@]}" "$@" --workdir "$d/w4"
  qrun lec --impl lg:"$d/net" --ref lg:"$W/base_qn_$fix/re" --lib lg:"$W/models_qn" --top "$top" \
    --workdir "$d/wlec"
  QNV="$d/netv"
  QNM="$W/modelsv_qn"
  [ "$MAPPER" = abc ] || return 0
  grep -q '"dff":{"cell":"DFFNx1","q_inverted":true,"ladder":\["DFFNx1","DFFNx2"\]' "$d/rep/qor.json" \
    || fail "qn_$tag: abc.json does not report the QN cell pick: $(grep -o '"dff":{[^}]*}[^}]*}' "$d/rep/qor.json")"
}

if selected qn; then
  run_qn builtin abc_resetless_sync abc_resetless_sync
  has "$QNV" "DFFNx1 " || fail "qn: smallest-area QN flop DFFNx1 was not picked"
  has "$QNV" "\.QN(" || fail "qn: DFFNx1's QN pin is not wired"
  ! has "$QNV" "DFFNLx1" || fail "qn: negedge decoy DFFNLx1 was mapped onto a posedge register"
  ! has "$QNV" "DFFx1 " || fail "qn: the larger Q-only DFFx1 was picked over DFFNx1"
  ! has "$QNV" "DFFNx2 " || fail "qn: a fanout-1 register left the x1 rung"
  ! has "$QNV" "__dinv" || fail "qn: built-in flow added a read-back inverter instead of folding ~D into the mapping"
  ! has "$QNV" "posedge" || fail "qn: init-less flop was kept native"
  grep -q "^module DFFNx1" "$QNM"/*.v || fail "qn: gensim emitted no model for DFFNx1"
  grep -q "^module DFFNx2" "$QNM"/*.v || fail "qn: gensim emitted no model for the ladder rung DFFNx2"
  [ "$(count "$QNV" "^DFFNx1 ")" = 4 ] || fail "qn: expected 4 DFFNx1 cells, got $(count "$QNV" "^DFFNx1 ")"
  echo "PASS: QN-only DFF cell picked by area, inversion folded into the D cone, LEC proven via Flop(Not(D)) model"

  # A user flow owns its command list (it may retime), so the AIG stays honest
  # and the read-back absorbs the inversion: the toy library has no OR2 twin for
  # a NOR2 root, so some registers get a `__dinv` inverter on D -- never more
  # than one per cell -- and the netlist still proves.
  # pass.abc's alone.
  if [ "$MAPPER" = abc ]; then
    run_qn user abc_resetless_sync abc_resetless_sync --set "pass.$MAPPER.flow=strash; dc2; map"
    has "$QNV" "DFFNx1 " || fail "qn user flow: DFFNx1 not mapped"
    has "$QNV" "\.QN(" || fail "qn user flow: DFFNx1's QN pin is not wired"
    [ "$(count "$QNV" "^INVx1 [a-z_0-9]*__dinv(")" -le 4 ] \
      || fail "qn user flow: more read-back inverters than DFFNx1 cells: $(count "$QNV" "__dinv(")"
    echo "PASS: QN-only DFF cell under a user flow absorbs the inversion on read-back, LEC proven"
  fi
  run_qn timing abc_resetless_sync abc_resetless_sync --set synth.delay=1000
  has "$QNV" "DFFNx1 " || fail "qn timing flow: DFFNx1 not mapped"
  echo "PASS: timing flow preserves QN register semantics, LEC proven"

  # Twin swap: a NAND2 next state. Built-in flow: ABC maps ~f = AND2 itself;
  # user flow: the read-back swaps the mapped NAND2 root for AND2x1 (3.5 < 3 + 1).
  # Both netlists: one AND2x1 into the DFFNx1, no NAND2x1, no inverter at all.
  qflows=(builtin)
  [ "$MAPPER" != abc ] || qflows+=(user)
  for qflow in "${qflows[@]}"; do
    extra=()
    [ "$qflow" = user ] && extra=(--set "pass.$MAPPER.flow=strash; dc2; map")
    run_qn "twin_$qflow" abc_qn_twin abc_qn_twin ${extra[@]+"${extra[@]}"}
    [ "$(count "$QNV" "^DFFNx1 ")" = 1 ] || fail "qn twin ($qflow): expected one DFFNx1"
    # Which cell absorbs the inversion is a pass.abc mapping fact (the LEC above proves either).
    [ "$MAPPER" = abc ] || continue
    [ "$(count "$QNV" "^AND2x1 ")" = 1 ] || fail "qn twin ($qflow): expected one AND2x1, got $(count "$QNV" "^AND2x1 ")"
    ! has "$QNV" "NAND2x1 " || fail "qn twin ($qflow): NAND2 root survived next to a QN cell"
    ! has "$QNV" "INVx1 " || fail "qn twin ($qflow): an inverter was minted where the AND2x1 twin absorbs the inversion"
  done
  if [ "$MAPPER" = abc ]; then
    echo "PASS: QN inversion absorbed into the D-cone root (mapper under the built-in flow, twin swap under a user flow)"
  else
    echo "PASS: QN twin maps to one DFFNx1 and is LEC proven (bsyn: the D-cone cell mix is QoR, not asserted)"
  fi

  # Drive ladder: the fanout-20 register takes DFFNx2; its port-fed D is the one
  # place the D-side inversion cannot be absorbed, so exactly one INVx1 remains.
  run_qn fanout abc_qn_fanout abc_qn_fanout
  has "$QNV" "DFFNx2 " || fail "qn fanout: fanout-20 register did not move to the DFFNx2 rung"
  ! has "$QNV" "DFFNx1 " || fail "qn fanout: the fanout-20 register stayed on DFFNx1"
  [ "$MAPPER" != abc ] || [ "$(count "$QNV" "^INVx1 ")" = 1 ] || fail "qn fanout: expected exactly one INVx1 (the port-fed D), got $(count "$QNV" "^INVx1 ")"
  echo "PASS: DFF drive ladder picks the stronger rung for a high-fanout Q net"

fi

# The test Liberty's plain DFFx1 cannot implement an ASYNCHRONOUS reset: it is
# an event, and folding it into D would make it land only on a clock edge
# (lgcheck toggles reset independently of clk, so that miscompile is caught
# directly). It stays native, `always @(posedge clk or posedge rst)`, with its
# XOR data cone still mapped. The SYNCHRONOUS register is a D-cone mux and maps
# to DFFx1 cells `sync_state[<bit>]` with its 0ub1111 reset value realized on D;
# the default LEC LEC (reset pinned, then free) and the graph-native cvc5 LEC (which
# seeds power-on state from the source's `initial` and encodes its `reset_pin`
# as ITE(rst, initial, ...)) both prove the mixed netlist.
if selected registers; then
  ARD="$W/abc_async_reset"
  mkdir -p "$ARD"
  ARR="$ARD/r.json"
  arrun() { "$LHD" "$@" -q --result-json "$ARR" || fail "$* -> $(cat "$ARR" 2>/dev/null)"; }
  arrun compile lhd/tests/abc_async_reset.prp --top abc_async_reset \
    --emit-dir lg:"$ARD/lg" --workdir "$ARD/w1"
  arrun pass color synth --top abc_async_reset lg:"$ARD/lg" --workdir "$ARD/w2"
  arrun pass partition --top abc_async_reset lg:"$ARD/lg" --emit-dir lg:"$ARD/re" --workdir "$ARD/w3"
  arrun pass "$MAPPER" --top abc_async_reset lg:"$ARD/lg" --emit-dir lg:"$ARD/net" --set synth.liberty="$LIB" \
    --workdir "$ARD/w4"
  prepare_models "$LIB" plain
  arrun compile lg:"$ARD/net" --top abc_async_reset --emit-dir verilog:"$ARD/netv" --workdir "$ARD/w6"
  arrun compile lg:"$ARD/re" --top abc_async_reset --emit-dir verilog:"$ARD/rev" --workdir "$ARD/w8"
  cat "$ARD/netv/"*.v "$W/modelsv_plain/"*.v > "$ARD/impl.v"
  cat "$ARD/rev/"*.v > "$ARD/ref.v"
  arrun lec --impl verilog:"$ARD/impl.v" --ref verilog:"$ARD/ref.v" \
    --top abc_async_reset --workdir "$ARD/wc"
  arrun lec --impl lg:"$ARD/net" --ref lg:"$ARD/re" --lib lg:"$W/models_plain" --top abc_async_reset \
    --workdir "$ARD/wlec"
  has "$ARD/netv" "or posedge rst" || fail "abc_async_reset: asynchronous reset edge did not survive mapping"
  ! grep -h "always @" "$ARD/netv/"*.v | grep -qv "or posedge rst" \
    || fail "abc_async_reset: a synchronous-reset register stayed a native flop: $(grep -h 'always @' "$ARD/netv/"*.v)"
  has "$ARD/netv" "XOR2x1\|NAND2x1\|NOR2x1\|INVx1\|BUFx1" \
    || fail "abc_async_reset: surrounding data cone was not mapped"
  [ "$(grep -h '^DFFx1 ' "$ARD/netv"/*.v | wc -l | tr -d ' ')" = 4 ] \
    || fail "abc_async_reset: expected 4 DFFx1 cells for sync_state, got $(grep -h '^DFFx1 ' "$ARD/netv"/*.v | wc -l)"
  for b in 0 1 2 3; do
    has "$ARD/netv" "^DFFx1 \\\\sync_state\\[${b}\\] (" || fail "abc_async_reset: sync_state[${b}] is not a DFFx1 named \\sync_state[${b}]: $(grep -h '^DFFx1 ' "$ARD/netv"/*.v)"
  done
  ! has "$ARD/netv" "DFFx1 async_state" || fail "abc_async_reset: asynchronous-reset register incorrectly mapped to plain DFFx1"
  # Both registers survive: 4 native async bits + 4 mapped sync bits.
  echo "PASS: asynchronous reset stays native, synchronous reset folds into D and maps to named DFF cells, LEC-equivalent (default LEC on Verilog and graphs)"

fi

# The same fixture under the QN-only cell: the sync-reset register composes with
# the D-side inversion on both paths. Built-in flow: the latch crosses as ~(rst ?
# rval : d^k), the mapper absorbs it, no `__dinv`. User flow: the honest AIG plus
# the read-back absorption (twin swap or at most one INVx1 per cell). The async
# register stays native either way; cvc5 proves both through Flop(Not(D)).
if selected qn; then
  run_qn sreset_builtin abc_async_reset abc_async_reset
  [ "$(count "$QNV" "^DFFNx1 \\\\sync_state\\[[0-3]\\] (")" = 4 ] \
    || fail "qn sync reset (builtin): expected 4 DFFNx1 cells named sync_state[<bit>], got $(grep -h '^DFFNx1 ' "$QNV"/*.v)"
  has "$QNV" "or posedge rst" || fail "qn sync reset (builtin): asynchronous-reset register did not stay native"
  ! has "$QNV" "__dinv" || fail "qn sync reset (builtin): built-in flow minted a read-back inverter"
  ! has "$QNV" "DFFNx1 async_state" || fail "qn sync reset (builtin): asynchronous-reset register mapped to a cell"
  # The user-flow read-back absorption is pass.abc's alone (BSYN has no flow).
  if [ "$MAPPER" = abc ]; then
    run_qn sreset_user abc_async_reset abc_async_reset --set "pass.$MAPPER.flow=strash; dc2; map"
    [ "$(count "$QNV" "^DFFNx1 \\\\sync_state\\[[0-3]\\] (")" = 4 ] \
      || fail "qn sync reset (user): expected 4 DFFNx1 cells named sync_state[<bit>], got $(grep -h '^DFFNx1 ' "$QNV"/*.v)"
    has "$QNV" "or posedge rst" || fail "qn sync reset (user): asynchronous-reset register did not stay native"
    [ "$(count "$QNV" "^INVx1 \\\\sync_state\\[[0-3]\\]__dinv (")" -le 4 ] \
      || fail "qn sync reset (user): more read-back inverters than cells"
  fi
  if [ "$MAPPER" = abc ]; then
    echo "PASS: synchronous reset composes with the QN cell's D-side inversion (built-in fold and read-back absorption), LEC proven"
  else
    echo "PASS: synchronous reset composes with the QN cell's D-side inversion (native mapping), LEC proven"
  fi

fi

if selected registers && [ "$MAPPER" = abc ]; then
  # register=false: flops kept native (`always @(posedge)`), never a DFF cell.
  run_abc_lec abc_seq abc_seq.abc_seq false false
  has "$NETV" "posedge" || fail "abc_seq register=false: no native flop survived (flops lost?)"
  ! has "$NETV" "DFFx1 " || fail "abc_seq register=false: unexpected DFF cell (flop should stay native)"
  ! has "$NETV" "set_mask_" || fail "abc_seq register=false: native flop D was rebuilt as a quadratic Set_mask chain"
  echo "PASS: register=false keeps flops native (abc_seq)"
fi

if selected memory || [[ "$group" = memory_* ]]; then
  # abc_mem's `reg mem:[8]U8 = 0` carries a reset value, i.e. a one-cycle
  # whole-array reset. The default LEC engine compares both graph and Verilog
  # representations against the source memory.

  if selected memory || selected memory_native; then
  # memory=false: the memory stays
  # a native boundary instance (not bit-blasted).
  run_abc_lec abc_mem abc_mem.abc_mem true false
  # (inside its region module under bsyn, printed as an address-indexed array)
  { has "$NETV" "cgen_memory" || has "$NETV" "\[waddr\] <= wdata;"; } && ! has "$NETV" "_blasted" \
    || fail "abc_mem memory=false: memory not preserved as a native instance"
  echo "PASS: memory=false keeps the memory as a native instance (abc_mem)"
  fi

  if selected memory || selected memory_lowered; then
  # memory=true: the instance remains, with mapped gates inside its module.
  run_abc_lec abc_mem abc_mem.abc_mem true true
  has "$NETV" "cgen_memory_.*_blasted" || fail "abc_mem memory=true: lowered memory module missing"
  ! has "$NETV" '`include.*cgen_memory' || fail "abc_mem memory=true: native memory survived"
  echo "PASS: memory=true bit-blasts the memory to gates (abc_mem)"
  fi

  if selected memory || selected memory_auto; then
  # The default (`auto`) folds this 4 x 8 = 32-bit memory: it is well within
  # memory_max_bits, so flops are the realization a 32-bit array would have anyway.
  run_abc_lec abc_mem abc_mem.abc_mem true default
  has "$NETV" "cgen_memory_.*_blasted" || fail "abc_mem default (auto): a 32-bit memory was not folded"
  ! has "$NETV" '`include.*cgen_memory' || fail "abc_mem default (auto): native memory survived"
  echo "PASS: the default memory mode folds a small memory (abc_mem)"
  fi

  if selected memory || selected memory_limited; then
  # ...and `auto` keeps the SAME memory native once it is over memory_max_bits,
  # with the one-line note naming it. memory=true ignores the threshold entirely.
  run_abc_lec abc_mem abc_mem.abc_mem true auto --set synth.memory.max_bits=31
  # Native = the shipped wrapper (`include cgen_memory_*.v) for a reset-less
  # memory, or the boundary module a memory with a whole-array reset is enclosed in
  # (the wrappers have no reset port). That boundary module is the macro-instance
  # form: `cgen_memory_<nr>rd_<nw>wr_<hash>` with NO `_blasted` suffix -- the suffix
  # is what marks the bit-blasted realization.
  { has "$NETV" '`include.*cgen_memory' \
    || { has "$NETV" 'cgen_memory_' && ! has "$NETV" 'cgen_memory_.*_blasted'; }; } \
    || fail "abc_mem auto/max_bits=31: memory was folded anyway"
  ! has "$NETV" "cgen_memory_.*_blasted" || fail "abc_mem auto/max_bits=31: unexpectedly lowered"
  grep -q '"code":"memory-max-bits"' "$ABCDIAG" \
    || fail "abc_mem auto/max_bits=31: no memory-max-bits note: $(cat "$ABCDIAG")"
  echo "PASS: auto keeps an over-memory_max_bits memory native with a note (abc_mem)"

  run_abc_lec abc_mem abc_mem.abc_mem true true --set synth.memory.max_bits=31
  has "$NETV" "cgen_memory_.*_blasted" || fail "abc_mem memory=true: memory_max_bits was consulted"
  echo "PASS: memory=true folds regardless of memory_max_bits (abc_mem)"
  fi

  echo "PASS: $MAPPER memory bit-blast and native boundary modes remain equivalent"

fi

echo "PASS: sequential $MAPPER $group checks"
