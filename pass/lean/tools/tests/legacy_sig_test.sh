#!/usr/bin/env bash
# legacy_sig_test.sh: the legacy route on three signature benchmarks.
#
# The legacy route is the per-design fast model lhd emits as a Lean literal
# (`formal.lean.emit_cert=false`), run by the driver make_legacy_sim.py --trace writes and built
# natively (-O2). Unlike route:ir, route:vc and route:ref (proved for every design) and TV (proved
# per design), it has no proof, so tests are its only check. Here the legacy model of each
# benchmark runs against route:ir (cert_trace) on the certificate lhd writes from the same
# LGraph, with the same stimulus and edge schedule, and every output must be equal at every cycle:
#   allops     vref/allops: every operator lhd's Verilog reader emits, at 8/32/65/128 bits,
#              memories with two write ports, byte enables, a $readmemh ROM, an asynchronous
#              reset asserted mid-run, two clocks firing apart (inputs from make_inputs.py). Also
#              against Verilator, and under every clock on every cycle.
#   wa_twoclk  legacy_sig/wa_twoclk.prp: what only the Pyrope front end produces. Two whole-array
#              memories: one with a bulk load, a per-entry write and a reset that restores its
#              contents, read per entry and whole; one with a bulk clear between two reads that
#              see the writes before them (program order), read whole. Their certificate
#              operators are Op_MemLoad and Op_MemToBus. And one memory written on two clocks, a
#              port on each, read on each (the certificate's commit table). Two clocks firing
#              apart, and every clock on every cycle.
#   VX_core    the complexity check: Vortex's core from the census (1017 flops, 27 memories, one
#              clock), its legacy model and certificate written by this lhd from the census row's
#              single_edge LGraph, VX_CYCLES cycles (the row's stimulus, then seeded random inputs
#              with the reset low; the driver does not compact: the model keeps its memories as data). A
#              model with one clock domain fires its clock on every cycle. Its build and run times
#              are printed (`time VX_core ...`).
# Self-contained: it exports, builds and runs everything it compares. (vref_test.sh PERDESIGN=1
# runs allops's legacy model too, against Verilator only.)
#
# Controls, each must make its comparison fail:
#   always      the stimulus with every input inverted at one cycle, run on the legacy model,
#               differs from route:ir on the original stimulus;
#   CONTROLS=1  a corrupted legacy literal differs from route:ir: allops with its 32x32 product
#               computed as a sum, wa_twoclk with the commit table's two one-clock entries
#               swapped, VX_core with its reset input tied low. Each rebuilds a model (VX_core's
#               as long as its first build).
#
# Environment:
#   LHD          lhd (default bazel-bin/lhd/lhd)
#   NATROOT      build-opt.sh ROOT for cert_trace and the legacy drivers (default $OUT/natroot)
#   OUT          results folder (default generated/legacy_sig; use a new one per run)
#   CYCLES       allops and wa_twoclk cycles (default 64); SEED (default 1)
#   CENSUS_ROWS  folder of census rows: VX_core is $CENSUS_ROWS/vortex/rows/VX_core (its s2/
#                LGraph and stim.txt); unset or missing, VX_core is a SKIP
#   VX_CYCLES    VX_core cycles (default 300)
#   CONTROLS=1   also the corrupted-literal controls
#   verilator on PATH for allops against Verilator; without it that comparison is a SKIP
# Output: `same <bench> <what>` per comparison, `control <bench> <what>` per control,
# `time <bench> ...` (seconds), `FAIL ...`, `SKIP ...`; the last line is `PASS legacy_sig_test: ...`,
# `SKIP legacy_sig_test: ...` (all that ran passed, something did not run) or
# `FAIL legacy_sig_test: ...`. The exit code is 1 on FAIL, else 0.
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
L="$ROOT/formal/lean"
S="$SCRIPT_DIR/legacy_sig"
OUT="${OUT:-$ROOT/generated/legacy_sig}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
NATROOT="${NATROOT:-$OUT/natroot}"
CYCLES="${CYCLES:-64}"
VX_CYCLES="${VX_CYCLES:-300}"
SEED="${SEED:-1}"
PY="${PYTHON:-python3}"
mkdir -p "$OUT"
bad=0; ok=0; skips=()
fail() { echo "FAIL $*"; bad=$((bad + 1)); }
skip() { echo "SKIP $*"; skips+=("$1"); }
now() { date +%s.%N; }
secs() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.1f", b - a }'; }

[[ -x "$LHD" ]] || { echo "FAIL legacy_sig_test: no lhd at $LHD"; exit 1; }
# build-opt.sh is incremental: a NATROOT already built at this commit costs a few seconds
(cd "$L" && OPT=-O2 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
   Futamura_Projection_Scripts/cert_trace.lean) > "$OUT/cert_trace.build.log" 2>&1 \
  || { echo "FAIL legacy_sig_test: cert_trace build (log $OUT/cert_trace.build.log)"; exit 1; }
CT="$NATROOT/nat/cert_trace"

# run <out> <program> <args...>: STEP lines into <out>, the rest into <out>.out and <out>.err
run() {
  local out=$1; shift
  (ulimit -s unlimited 2> /dev/null; "$@") > "$out.out" 2> "$out.err"
  grep '^STEP' "$out.out" > "$out"
}

# first_diff <trace> <reference> <io.json>: the first cycle that differs and its outputs
first_diff() {
  "$PY" -I - "$1" "$2" "$3" <<'EOF'
import json, sys
a = [l.split() for l in open(sys.argv[1])]
b = [l.split() for l in open(sys.argv[2])]
outs = [p["name"] for p in sorted(json.load(open(sys.argv[3]))["outputs"], key=lambda p: p["ordinal"])]
nd = sum(1 for x, y in zip(a, b) if x != y)
for x, y in zip(a, b):
    if x != y:
        d = [f"{outs[i] if i < len(outs) else i} {u} vs {v}" for i, (u, v) in enumerate(zip(x[2:], y[2:])) if u != v]
        print(f"{nd} of {min(len(a), len(b))} cycles differ, first cycle {x[1]}, {len(d)} outputs: "
              f"{'; '.join(d[:3])}{' ...' if len(d) > 3 else ''}")
        break
else:
    print(f"{len(a)} cycles vs {len(b)}")
EOF
}

# same <bench> <what> <trace> <reference> <cycles> <io.json>: equal, with <cycles> STEP lines
same() {
  local b=$1 what=$2 t=$3 r=$4 cyc=$5 io=$6
  if [[ $(wc -l < "$t") -ne $cyc ]]; then
    fail "$b $what: $(wc -l < "$t") STEP lines, expected $cyc ($(head -c 300 "$t.err"))"
  elif [[ $(wc -l < "$r") -ne $cyc ]]; then
    fail "$b $what: the reference has $(wc -l < "$r") STEP lines, expected $cyc"
  elif ! cmp -s "$t" "$r"; then
    fail "$b $what: $(first_diff "$t" "$r" "$io")"
  else
    echo "same $b $what ($cyc cycles)"; ok=$((ok + 1))
  fi
}

# differs <bench> <what> <trace> <reference> <cycles> <io.json>: a control: a full trace that
# differs from the reference
differs() {
  local b=$1 what=$2 t=$3 r=$4 cyc=$5 io=$6
  if [[ $(wc -l < "$t") -ne $cyc ]]; then
    fail "$b control ($what): $(wc -l < "$t") STEP lines, expected $cyc ($(head -c 300 "$t.err"))"
  elif cmp -s "$t" "$r"; then
    fail "$b control ($what): equal to route:ir, so the comparison would not see it"
  else
    echo "control $b $what: differs from route:ir: $(first_diff "$t" "$r" "$io")"; ok=$((ok + 1))
  fi
}

# legacy_build <dir> <lg dir> <top> <io.json> [driver name]: the legacy literal (lhd, unless
# <dir>/leg/<top>_Lgraph.lean is there already), its driver, the native build; prints the driver
# path. <dir>/legacy.time gets `emit <s> build <s>`.
legacy_build() {
  local d=$1 lg=$2 top=$3 io=$4 name=${5:-} t0 t1 t2 lgs
  t0=$(now)
  if [[ ! -s "$d/leg/${top}_Lgraph.lean" ]]; then
    (cd "$d" && "$LHD" compile "lg:$lg" --top "$top" --workdir legw --emit-dir lean:leg \
       --set formal.lean.emit_cert=false) > "$d/legacy.log" 2>&1 || { echo "lhd legacy emission (log $d/legacy.log)"; return 1; }
  fi
  "$PY" -I "$ROOT/pass/lean/Legacy_Fast_Model_Simulator/scripts/make_legacy_sim.py" "$d/leg/${top}_Lgraph.lean" \
    --trace --io "$io" --out "$d/lg" > "$d/lg.gen.log" 2>&1 || { echo "make_legacy_sim.py (log $d/lg.gen.log)"; return 1; }
  lgs="$d/lg/${top}_LegacyTrace.lean"
  [[ -s "$lgs" ]] || { echo "make_legacy_sim.py wrote no $lgs"; return 1; }
  if [[ -n "$name" ]]; then mv "$lgs" "$d/lg/$name.lean"; lgs="$d/lg/$name.lean"; fi
  t1=$(now)
  (cd "$L" && EXTRA_MODULES=Translation/LegacyFast OPT=-O2 ROOT="$NATROOT" \
     bash Futamura_Projection_Scripts/build-opt.sh "$lgs") > "$d/lg.build.log" 2>&1 \
    || { echo "legacy driver build (log $d/lg.build.log)"; return 1; }
  t2=$(now)
  echo "emit $(secs "$t0" "$t1") build $(secs "$t1" "$t2")" > "$d/legacy.time"
  echo "$NATROOT/nat/$(basename "$lgs" .lean)"
}

# corrupt <in.lean> <out.lean> <regex> <replacement>: a control's literal; at least one match
corrupt() {
  "$PY" -I - "$@" <<'EOF'
import re, sys
src, dst, pat, rep = sys.argv[1:5]
text, k = re.subn(pat, rep, open(src).read())
if k == 0:
    sys.exit(f"corrupt: no match for {pat!r} in {src}")
open(dst, "w").write(text)
print(f"{k} replacements")
EOF
}

# control_literal <bench> <dir> <lg> <top> <io> <cycles> <edges> <cert> <ir reference> <what> <regex> <replacement>
control_literal() {
  local b=$1 d=$2 lg=$3 top=$4 io=$5 cyc=$6 edges=$7 cert=$8 ref=$9 what=${10} pat=${11} rep=${12} c exe
  c="$d/ctl"; mkdir -p "$c/leg"
  corrupt "$d/leg/${top}_Lgraph.lean" "$c/leg/${top}_Lgraph.lean" "$pat" "$rep" > "$c/corrupt.log" 2>&1 \
    || { fail "$b control ($what): $(cat "$c/corrupt.log")"; return; }
  exe=$(legacy_build "$c" "$lg" "$top" "$io" "${top}_LegacyCtl") || { fail "$b control ($what): $exe"; return; }
  run "$c/legacy.txt" "$exe" "$cert" "$cyc" "$d/stim.txt" "$edges"
  differs "$b" "$what, $(cat "$c/corrupt.log")" "$c/legacy.txt" "$ref" "$cyc" "$io"
}

# the case's folder under OUT
case_dir() { local d="$OUT/$1"; mkdir -p "$d"; echo "$d"; }

# ---- allops: lhd's Verilog reader, every operator; also against Verilator
b=allops; d=$(case_dir $b); cp "$SCRIPT_DIR/vref/allops"/* "$d"/
if (cd "$d" && "$LHD" compile allops.v --reader slang --top allops --emit-dir lg:lg --workdir cw > compile.log 2>&1 \
      && "$LHD" compile lg:lg --top allops --workdir lw --emit-dir lean:lean \
           --set formal.lean.mode=verified_compiler > export.log 2>&1) \
   && "$PY" -I "$d/make_inputs.py" "$d/lean/allops_io.json" "$CYCLES" "$SEED" "$d" > "$d/make_inputs.log" 2>&1; then
  cert="$d/lean/allops.dcert"; io="$d/lean/allops_io.json"
  run "$d/ir.txt" "$CT" "$cert" "$CYCLES" "$d/stim.txt" "edges:file:$d/edges.txt" route:ir
  run "$d/ir_all.txt" "$CT" "$cert" "$CYCLES" "$d/stim.txt" edges:all route:ir
  if exe=$(legacy_build "$d" "$d/lg" allops "$io"); then
    t0=$(now); run "$d/legacy.txt" "$exe" "$cert" "$CYCLES" "$d/stim.txt" "edges:file:$d/edges.txt"; t1=$(now)
    run "$d/legacy_all.txt" "$exe" "$cert" "$CYCLES" "$d/stim.txt" edges:all
    same $b "legacy = route:ir, two clocks apart" "$d/legacy.txt" "$d/ir.txt" "$CYCLES" "$io"
    same $b "legacy = route:ir, every clock every cycle" "$d/legacy_all.txt" "$d/ir_all.txt" "$CYCLES" "$io"
    echo "time $b $(cat "$d/legacy.time") run $(secs "$t0" "$t1") ($CYCLES cycles)"
    if command -v verilator > /dev/null; then
      if (cd "$d" && verilator --binary --timing -Wno-fatal -Wno-lint -Wno-style --top-module tb -Mdir vobj \
            tb.v allops.v > verilator.build.log 2>&1 && ./vobj/Vtb > verilator.out 2>&1); then
        grep '^STEP' "$d/verilator.out" > "$d/verilator.txt"
        same $b "legacy = Verilator" "$d/legacy.txt" "$d/verilator.txt" "$CYCLES" "$io"
      else fail "$b: Verilator (logs in $d)"; fi
    else
      skip "$b-verilator" "verilator is not on PATH: allops against Verilator not run"
    fi
    "$PY" -I "$S/stim.py" invert "$io" "$d/stim.txt" $((CYCLES / 4)) "$d/stim_ctl.txt" > /dev/null
    run "$d/legacy_ctl.txt" "$exe" "$cert" "$CYCLES" "$d/stim_ctl.txt" "edges:file:$d/edges.txt"
    differs $b "stimulus inverted at cycle $((CYCLES / 4))" "$d/legacy_ctl.txt" "$d/ir.txt" "$CYCLES" "$io"
    [[ "${CONTROLS:-0}" == 1 ]] && control_literal $b "$d" "$d/lg" allops "$io" "$CYCLES" "edges:file:$d/edges.txt" \
      "$cert" "$d/ir.txt" "the 32x32 product a32 * b32 computed as a sum" \
      '(\(\(bv_zext \(i\.in_a32\)\) : BitVec 64\)) \* ' '\1 + '
  else fail "$b legacy: $exe"; fi
else fail "$b: lhd export or make_inputs.py (logs in $d)"; fi

# ---- wa_twoclk: Pyrope whole-array memories and a memory written on two clocks
b=wa_twoclk; d=$(case_dir $b); cp "$S/wa_twoclk.prp" "$d"/
if (cd "$d" && "$LHD" compile wa_twoclk.prp --top wa_twoclk --emit-dir lg:lg --workdir cw > compile.log 2>&1 \
      && "$LHD" compile lg:lg --top wa_twoclk --workdir lw --emit-dir lean:lean \
           --set formal.lean.mode=verified_compiler > export.log 2>&1); then
  cert="$d/lean/wa_twoclk.dcert"; io="$d/lean/wa_twoclk_io.json"; lit="$d/lean/wa_twoclk_Lgraph.lean"
  # the design still has what it is here for
  nload=$(grep -c 'Op_MemLoad' "$lit"); nbus=$(grep -c 'Op_MemToBus' "$lit")
  if [[ $nload -lt 3 || $nbus -lt 2 ]] || ! grep -q 'commits := #\[{ mask := 1, nextImg := [0-9]* }, { mask := 2, nextImg := [0-9]* }\]' "$lit"; then
    fail "$b: the certificate lacks a whole-array operator or the two-clock commit table ($nload Op_MemLoad, $nbus Op_MemToBus)"
  fi
  "$PY" -I "$S/stim.py" gen "$io" "$CYCLES" "$SEED" "$d" --reset rst --rare ld,clr > "$d/stim.log" 2>&1
  run "$d/ir.txt" "$CT" "$cert" "$CYCLES" "$d/stim.txt" "edges:file:$d/edges.txt" route:ir
  run "$d/ir_all.txt" "$CT" "$cert" "$CYCLES" "$d/stim.txt" edges:all route:ir
  if exe=$(legacy_build "$d" "$d/lg" wa_twoclk "$io"); then
    t0=$(now); run "$d/legacy.txt" "$exe" "$cert" "$CYCLES" "$d/stim.txt" "edges:file:$d/edges.txt"; t1=$(now)
    run "$d/legacy_all.txt" "$exe" "$cert" "$CYCLES" "$d/stim.txt" edges:all
    same $b "legacy = route:ir, two clocks apart" "$d/legacy.txt" "$d/ir.txt" "$CYCLES" "$io"
    same $b "legacy = route:ir, every clock every cycle" "$d/legacy_all.txt" "$d/ir_all.txt" "$CYCLES" "$io"
    echo "time $b $(cat "$d/legacy.time") run $(secs "$t0" "$t1") ($CYCLES cycles)"
    "$PY" -I "$S/stim.py" invert "$io" "$d/stim.txt" $((CYCLES / 4)) "$d/stim_ctl.txt" > /dev/null
    run "$d/legacy_ctl.txt" "$exe" "$cert" "$CYCLES" "$d/stim_ctl.txt" "edges:file:$d/edges.txt"
    differs $b "stimulus inverted at cycle $((CYCLES / 4))" "$d/legacy_ctl.txt" "$d/ir.txt" "$CYCLES" "$io"
    [[ "${CONTROLS:-0}" == 1 ]] && control_literal $b "$d" "$d/lg" wa_twoclk "$io" "$CYCLES" "edges:file:$d/edges.txt" \
      "$cert" "$d/ir.txt" "commit table's one-clock entries swapped" \
      '(if e\.edge_clk_a && !e\.edge_clk_b then )(\S+)( else if !e\.edge_clk_a && e\.edge_clk_b then )(\S+)' '\1\4\3\2'
  else fail "$b legacy: $exe"; fi
else fail "$b: lhd export (logs in $d)"; fi

# ---- VX_core: a real design, for the build and run cost
row="${CENSUS_ROWS:-}/vortex/rows/VX_core"
if [[ -z "${CENSUS_ROWS:-}" ]]; then
  skip VX_core "CENSUS_ROWS is not set"
elif [[ ! -d "$row/s2" || ! -s "$row/stim.txt" ]]; then
  skip VX_core "no census row at $row (s2/, stim.txt)"
else
  b=VX_core; d=$(case_dir $b); top=VX_core_wrap
  t0=$(now)
  if (cd "$d" && "$LHD" compile "lg:$row/s2" --top $top --workdir lw --emit-dir lean:lean \
        --set formal.lean.mode=verified_compiler > export.log 2>&1); then
    t1=$(now)
    cert="$d/lean/$top.dcert"; io="$d/lean/${top}_io.json"
    "$PY" -I "$S/stim.py" extend "$io" "$row/stim.txt" "$VX_CYCLES" "$SEED" "$d/stim.txt" --hold reset=0 > "$d/stim.log" 2>&1
    t2=$(now); run "$d/ir.txt" "$CT" "$cert" "$VX_CYCLES" "$d/stim.txt" edges:all route:ir; t3=$(now)
    if exe=$(legacy_build "$d" "$row/s2" $top "$io"); then
      t4=$(now); run "$d/legacy.txt" "$exe" "$cert" "$VX_CYCLES" "$d/stim.txt" edges:all; t5=$(now)
      same $b "legacy = route:ir, every cycle" "$d/legacy.txt" "$d/ir.txt" "$VX_CYCLES" "$io"
      # the model keeps its memories as data (LMem): the driver compacts only when asked, and a run
      # of any length needs no compaction
      if grep -q '^compactions' "$d/legacy.txt.err"; then
        fail "$b: the legacy driver compacted without being asked ($(head -c 200 "$d/legacy.txt.err"))"
      fi
      echo "time $b certificate $(secs "$t0" "$t1") $(cat "$d/legacy.time") run $(secs "$t4" "$t5")" \
           "(route:ir run $(secs "$t2" "$t3")) ($VX_CYCLES cycles)"
      "$PY" -I "$S/stim.py" invert "$io" "$d/stim.txt" $((VX_CYCLES / 4)) "$d/stim_ctl.txt" > /dev/null
      run "$d/legacy_ctl.txt" "$exe" "$cert" "$VX_CYCLES" "$d/stim_ctl.txt" edges:all
      differs $b "stimulus inverted at cycle $((VX_CYCLES / 4))" "$d/legacy_ctl.txt" "$d/ir.txt" "$VX_CYCLES" "$io"
      [[ "${CONTROLS:-0}" == 1 ]] && control_literal $b "$d" "$row/s2" $top "$io" "$VX_CYCLES" edges:all \
        "$cert" "$d/ir.txt" "reset input tied low" '\bi\.in_reset\b' '(0#1)'
    else fail "$b legacy: $exe"; fi
  else fail "$b: lhd export (log $d/export.log)"; fi
fi

if [[ $bad -gt 0 ]]; then echo "FAIL legacy_sig_test: $bad failures, $ok checks passed"; exit 1; fi
if [[ ${#skips[@]} -gt 0 ]]; then
  echo "SKIP legacy_sig_test: $ok checks passed; not run: ${skips[*]}"; exit 0
fi
echo "PASS legacy_sig_test: $ok checks passed (allops, wa_twoclk, VX_core)"
