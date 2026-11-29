#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid TG: token-region kernels (LHD_SIM_LNAST_REGION, todo/pyrope/3f-fluid.html). A region is the
# exclusive cone of one predicate's guarded registers, cut into kernels the caller runs only while the
# predicate holds (no dirty bit, no data compare). Per fixture:
#   - every REGION x GATE x CHUNK variant of the kernels prints the trace of the plain kernels
#     (lnast_llvm_run, the standalone dispatcher), and REGION=1 really makes region kernels;
#   - an idle region's kernels are never called, and the others run less than every cycle;
#   - the Pyrope testbench through `lhd sim` (the tb_llvm dispatcher) agrees, gated and not, and
#     sim.eval_counts shows the idle region kernels with no call;
#   - a checkpoint taken while regions are idle replays to the same trace.
# The closed-form stimulus drives the implicit reset too, so resets land while regions are idle.
set -uo pipefail
LHD="${LHD:-lhd/lhd}"
LHD_ABS="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
RUN="$(cd "$(dirname "pass/lnast_llvm/lnast_llvm_run")" && pwd)/lnast_llvm_run"
SRC="$(cd pass/lnast_llvm/tests && pwd)"
W="${TEST_TMPDIR:-/tmp/token_region_$$}"
CYCLES=160
mkdir -p "$W"

# fixture KIND MIN_KEPT IDLE NEG: MIN_KEPT region kernels at least with REGION=1 (CHUNK=8); IDLE=1: some
# region kernel must never be called (a token that never comes in the run); NEG=1: some region kernel
# runs while its predicate is ZERO (edge_guards neg 1 in kernel.json and the lhd sim descriptor), and
# it runs on some cycles and is skipped on others.
one_design() {
  local design=$1 kind=$2 min_kept=$3 idle=$4 neg=$5 top d lgflag=()
  d="$W/$design"
  mkdir -p "$d"
  fail() { echo "FAIL: $design: $*" >&2; return 1; }
  if [ "$kind" = sv ]; then
    top="$design"
    lgflag=(--set pass.lg2lnast.passes=balance)
    "$LHD_ABS" compile "$SRC/$design.sv" --reader slang --top "$top" --emit-dir "lg:$d/lg" -q >"$d/c.log" 2>&1 \
      || { cat "$d/c.log" >&2; fail "compile to lg failed"; return 1; }
  else
    top="$design.$design"
    "$LHD_ABS" compile "$SRC/$design.prp" --top "$design" --emit-dir "lg:$d/lg" --workdir "$d/tw" -q >"$d/c.log" 2>&1 \
      || { cat "$d/c.log" >&2; fail "compile to lg failed"; return 1; }
  fi
  "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" ${lgflag[@]+"${lgflag[@]}"} --emit-dir "sim:$d/k" -q >"$d/g.log" 2>&1 \
    || { cat "$d/g.log" >&2; fail "lnast-llvm failed"; return 1; }
  "$RUN" "$d/k" "$CYCLES" >"$d/base.trace" || { fail "plain run failed"; return 1; }
  [ "$(wc -l <"$d/base.trace")" -eq "$CYCLES" ] || { fail "plain trace is short"; return 1; }
  local region gate chunk v
  for region in 0 1; do
    for gate in 0 1; do
      for chunk in 1 8 20; do
        v="r${region}g${gate}c${chunk}"
        LHD_SIM_LNAST_REGION=$region LHD_SIM_LNAST_REGION_MIN=1 LHD_SIM_LNAST_GATE=$gate LHD_SIM_LNAST_CHUNK=$chunk LHD_SIM_LNAST_TIME=1 \
          "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" ${lgflag[@]+"${lgflag[@]}"} --emit-dir "sim:$d/k_$v" -q >"$d/g_$v.log" 2>&1 \
          || { cat "$d/g_$v.log" >&2; fail "lnast-llvm ($v) failed"; return 1; }
        "$RUN" "$d/k_$v" "$CYCLES" "$d/calls_$v.txt" >"$d/$v.trace" || { fail "run ($v) failed"; return 1; }
        cmp -s "$d/$v.trace" "$d/base.trace" || { diff "$d/$v.trace" "$d/base.trace" | head -6 >&2; fail "traces differ ($v)"; return 1; }
        if [ "$region" = 1 ]; then
          python3 -I - "$d/calls_$v.txt" "$CYCLES" "$min_kept" "$idle" "$chunk" "$neg" "$d/k_$v/kernel.json" <<'CHECK_CALLS' || { cat "$d/calls_$v.txt" >&2; fail "region kernel calls ($v)"; return 1; }
import json, sys
calls_file, cycles, min_kept, idle, chunk, neg = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4] == "1", int(sys.argv[5]), sys.argv[6] == "1"
rows = [line.split() for line in open(calls_file)]
token = [int(r[1]) for r in rows if len(r) > 2 and r[2] == "token"]
if chunk == 8:
    assert len(token) >= min_kept, f"{len(token)} region kernels, want {min_kept}"
if token:
    assert min(token) < cycles, f"every region kernel ran every cycle: {token}"
    if idle:
        assert min(token) == 0, f"an idle region kernel was called: {token}"
if neg:
    k = json.load(open(sys.argv[7]))
    guards = k.get("edge_guards", [])
    negs = {k["edge"][i] for i in range(len(k["edge"])) if guards[4 * i] >= 0 and guards[4 * i + 3] == 1}
    assert negs, "no when-zero region kernel"
    counts = {r[0]: int(r[1]) for r in rows if len(r) > 2 and r[2] == "token"}
    for name in negs:
        assert name in counts and 0 < counts[name] < cycles, f"when-zero kernel {name}: {counts.get(name)} calls of {cycles}"
CHECK_CALLS
        fi
      done
    done
  done
  # The Pyrope testbench (lhd sim, the tb_llvm dispatcher): plain, then regions gated and not.
  if [ "$kind" = sv ]; then
    python3 -I "$SRC/gen_tb.py" "$d/k/kernel.json" "$top" "$top" "$CYCLES" >"$d/tb.prp" || { fail "testbench generation"; return 1; }
  else
    python3 -I "$SRC/gen_tb.py" "$d/k/kernel.json" "$top" "$top" "$CYCLES" 1 >"$d/tb.prp" || { fail "testbench generation"; return 1; }
  fi
  for v in plain r1g0 r1g1; do
    region=0; gate=0
    [ "$v" = plain ] || region=1
    [ "$v" = r1g1 ] && gate=1
    (cd "$d" && LHD_SIM_LNAST_REGION=$region LHD_SIM_LNAST_REGION_MIN=1 LHD_SIM_LNAST_GATE=$gate LHD_SIM_LNAST_CHUNK=8 \
      "$LHD_ABS" sim lg:lg tb.prp --workdir "w_$v" --set sim.init_zero=true --set sim.eval_counts=true --diag-fmt pretty >"sim_$v.log" 2>&1) \
      || { cat "$d/sim_$v.log" >&2; fail "lhd sim ($v) failed"; return 1; }
    grep -a "puts:TRACE" "$d/sim_$v.log" | sed "s/.*puts://" >"$d/sim_$v.trace"
    cmp -s "$d/sim_$v.trace" "$d/base.trace" || { diff "$d/sim_$v.trace" "$d/base.trace" | head -6 >&2; fail "lhd sim trace differs ($v)"; return 1; }
  done
  if [ "$idle" = 1 ]; then
    python3 -I - "$d/w_r1g1/sim" <<'CHECK_EVAL' || { fail "sim.eval_counts: an idle region kernel ran"; return 1; }
import json, os, sys
sim = sys.argv[1]
duts = [json.load(open(os.path.join(sim, f))) for f in os.listdir(sim) if f.endswith(".dut.json")]
guards = duts[0]["edge_guards"]
token = {duts[0]["edge"][i] for i in range(len(duts[0]["edge"])) if guards[4 * i] >= 0}
assert token, "no region kernel in the descriptor"
calls = {}
for line in open(os.path.join(sim, "eval_kernels.txt")):
    parts = line.split()
    for name in token:
        if name in parts:
            nums = [int(p) for p in parts if p.isdigit()]
            calls[name] = nums[0] if nums else None
assert calls and min(c for c in calls.values() if c is not None) == 0, calls
CHECK_EVAL
  fi
  if [ "$neg" = 1 ]; then
    python3 -I - "$d/w_r1g1/sim" <<'CHECK_NEG' || { fail "lhd sim descriptor: no when-zero region kernel"; return 1; }
import json, os, sys
sim = sys.argv[1]
duts = [json.load(open(os.path.join(sim, f))) for f in os.listdir(sim) if f.endswith(".dut.json")]
guards = duts[0].get("edge_guards", [])
assert any(guards[4 * i] >= 0 and guards[4 * i + 3] == 1 for i in range(len(guards) // 4)), guards
CHECK_NEG
  fi
  # A checkpoint while regions are idle: the replay from it prints the same trace.
  (cd "$d" && LHD_SIM_LNAST_REGION=1 LHD_SIM_LNAST_REGION_MIN=1 LHD_SIM_LNAST_GATE=1 LHD_SIM_LNAST_CHUNK=8 \
    "$LHD_ABS" sim lg:lg tb.prp --workdir w_ck --set sim.init_zero=true --set sim.checkpoint_every=16 --diag-fmt pretty >ck_full.log 2>&1 \
    && LHD_SIM_LNAST_REGION=1 LHD_SIM_LNAST_REGION_MIN=1 LHD_SIM_LNAST_GATE=1 LHD_SIM_LNAST_CHUNK=8 \
    "$LHD_ABS" sim lg:lg tb.prp --workdir w_ck --set sim.init_zero=true --run-only --restart-cycle 100 --diag-fmt pretty >ck_replay.log 2>&1) \
    || { cat "$d/ck_full.log" "$d/ck_replay.log" >&2; fail "checkpoint replay failed"; return 1; }
  grep -a "puts:TRACE" "$d/ck_replay.log" | sed "s/.*puts://" >"$d/ck_replay.trace"
  [ -s "$d/ck_replay.trace" ] || { cat "$d/ck_replay.log" >&2; fail "checkpoint replay printed nothing"; return 1; }
  python3 -I - "$d/ck_replay.trace" "$d/base.trace" <<'CHECK_REPLAY' || { fail "checkpoint replay trace differs"; return 1; }
import sys
base = {line.split()[1]: line for line in open(sys.argv[2])}
rows = list(open(sys.argv[1]))
assert rows, "empty replay"
for line in rows:
    assert base[line.split()[1]] == line, (line, base[line.split()[1]])
CHECK_REPLAY
  echo "ok $design"
}

# token_lanes: four 3-stage pipe lanes started under tokens of different rates (one never comes) and
# a conditionally called stateful mod (its clock-gate latch is the predicate).
# token_traps: reset values under rare enables, a multi-bit enable, an else-arm update, a loop in a
# region, an issue-slot entry, a register read after its writer.
# token_when_zero: a register that holds while its condition is ONE (Verilog; the hold mux has a second
# reader, so pass.enableopt leaves it a mux): the when-zero polarity of the dispatch.
DESIGNS="${TOKEN_REGION_DESIGNS:-token_lanes:prp:5:1:0 token_traps:prp:4:0:0 token_when_zero:sv:2:0:1}"
SHARD="${TEST_SHARD_INDEX:-0}"
SHARDS="${TEST_TOTAL_SHARDS:-1}"
[ -n "${TEST_SHARD_STATUS_FILE:-}" ] && touch "$TEST_SHARD_STATUS_FILE"
index=0
failed=0
for entry in $DESIGNS; do
  index=$((index + 1))
  [ $(((index - 1) % SHARDS)) -eq "$SHARD" ] || continue
  IFS=: read -r design kind min_kept idle neg <<<"$entry"
  one_design "$design" "$kind" "$min_kept" "$idle" "${neg:-0}" || failed=1
done
# Pyrope sim fixtures with tokens (stage payloads, a conditional pipe call in flight, a fluid buffer
# under random retry, a gated fluid pipe): with regions, gated and not, they pass and print what they
# print without.
one_sim() {
  local name=$1 f d v
  f="$(cd inou/prp/tests/sim && pwd)/$name.prp"
  d="$W/sim_$name"
  mkdir -p "$d"
  for v in r0 r1g0 r1g1; do
    local region=1 gate=0
    [ "$v" = r0 ] && region=0
    [ "$v" = r1g1 ] && gate=1
    (cd "$d" && LHD_SIM_LNAST_REGION=$region LHD_SIM_LNAST_REGION_MIN=1 LHD_SIM_LNAST_GATE=$gate LHD_SIM_LNAST_CHUNK=8 \
      "$LHD_ABS" sim "$f" --workdir "w_$v" --diag-fmt pretty >"$v.log" 2>&1) || { cat "$d/$v.log" >&2; echo "FAIL: $name: lhd sim ($v)" >&2; return 1; }
    grep -a "puts:" "$d/$v.log" >"$d/$v.puts"
    if [ "$v" != r0 ]; then
      cmp -s "$d/$v.puts" "$d/r0.puts" || { diff "$d/$v.puts" "$d/r0.puts" | head -6 >&2; echo "FAIL: $name: output differs ($v)" >&2; return 1; }
    fi
  done
  echo "ok sim/$name"
}
for name in ${TOKEN_REGION_SIMS-cond_acc_inflight stage_payload_enable fbuf_random_retry fluid_pipe_gated}; do
  index=$((index + 1))
  [ $(((index - 1) % SHARDS)) -eq "$SHARD" ] || continue
  one_sim "$name" || failed=1
done
[ "$failed" -eq 0 ] || { echo "FAIL: token regions (see above)" >&2; exit 1; }
