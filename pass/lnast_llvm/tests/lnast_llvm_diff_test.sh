#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Compare native kernel schedules and the Pyrope testbench driver cycle by cycle.
# LHD_EXTERNAL_SIM adds original RTL simulation for selected designs.
set -uo pipefail
LHD="${LHD:-lhd/lhd}"
LHD_ABS="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
RUN="$(cd "$(dirname "pass/lnast_llvm/lnast_llvm_run")" && pwd)/lnast_llvm_run"
SRC="$(cd pass/lnast_llvm/tests && pwd)"
W="${TEST_TMPDIR:-/tmp/lnast_llvm_diff_$$}"
CYCLES=96
JOBS=4
mkdir -p "$W"

# one_design NAME KIND: KIND is `sv` (SystemVerilog source) or `prp` (Pyrope source; these are also
# run with every loop kept rolled). Prints `ok NAME` and returns 0, or a FAIL line and returns 1.
one_design() {
  local design=$1 kind=$2 top d
  d="$W/$design"
  mkdir -p "$d"
  fail() { echo "FAIL: $*" >&2; return 1; }
  if [ "$kind" = sv ]; then
    top="$design"
    "$LHD_ABS" compile "$SRC/$design.sv" --reader slang --top "$top" --emit-dir "lg:$d/lg" -q >"$d/c.log" 2>&1 \
      || { cat "$d/c.log" >&2; fail "$design: compile to lg failed"; return 1; }
    "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" --set pass.lg2lnast.passes=balance --emit-dir "sim:$d/k" -q >"$d/g.log" 2>&1 \
      || { cat "$d/g.log" >&2; fail "$design: lnast-llvm failed"; return 1; }
    python3 -I "$SRC/gen_tb.py" "$d/k/kernel.dut.json" "$top" "$top" "$CYCLES" >"$d/tb.prp" || { fail "$design: testbench generation"; return 1; }
  else
    top="$design.$design"
    "$LHD_ABS" compile "$SRC/$design.prp" --top "$design" --emit-dir "lg:$d/lg" --workdir "$d/tw" -q >"$d/c.log" 2>&1 \
      || { cat "$d/c.log" >&2; fail "$design: compile to lg failed"; return 1; }
    "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" --emit-dir "sim:$d/k" -q >"$d/g.log" 2>&1 \
      || { cat "$d/g.log" >&2; fail "$design: lnast-llvm failed"; return 1; }
    python3 -I "$SRC/gen_tb.py" "$d/k/kernel.dut.json" "$top" "$top" "$CYCLES" 1 >"$d/tb.prp" || { fail "$design: testbench generation"; return 1; }
  fi
  "$RUN" "$d/k" "$CYCLES" >"$d/new.trace" || { fail "$design: kernel run failed"; return 1; }
  # the reference: the same design driven by the generated Pyrope testbench through `lhd sim` (a different driver than
  # the standalone kernel runner above)
  (cd "$d" && "$LHD_ABS" sim lg:lg tb.prp --workdir w --set sim.init_zero=true --diag-fmt pretty >sim.log 2>&1) \
    || { cat "$d/sim.log" >&2; fail "$design: reference sim failed"; return 1; }
  grep -a 'puts:TRACE' "$d/sim.log" | sed 's/.*puts://' >"$d/ref.trace"
  [ "$(wc -l <"$d/ref.trace")" -eq "$CYCLES" ] || { fail "$design: reference trace has $(wc -l <"$d/ref.trace") lines, want $CYCLES"; return 1; }
  cmp -s "$d/new.trace" "$d/ref.trace" || { diff "$d/new.trace" "$d/ref.trace" | head -10 >&2; fail "$design: traces differ"; return 1; }
  case "${LHD_EXTERNAL_SIM:-}:$design" in
    ?*:comb_reg|?*:reduce_shift|?*:setmask|?*:repeated_state|?*:near_dup_tiles)
      python3 -I "$SRC/gen_tb.py" "$d/k/kernel.dut.json" "$top" "$top" "$CYCLES" --iverilog >"$d/oracle.sv" &&
        iverilog -g2012 -s oracle -o "$d/oracle" "$SRC/$design.sv" "$d/oracle.sv" &&
        vvp "$d/oracle" >"$d/rtl.trace" &&
        diff -u "$d/rtl.trace" "$d/ref.trace" || { fail "$design: Icarus RTL trace differs"; return 1; }
      ;;
  esac
  # The same design cut into many small kernels: values crossing kernels through state words,
  # registers that can no longer be written in place (pending words and the commit copy). A small
  # design is otherwise always ONE kernel, so only the large benchmarks would ever run these paths.
  local lg2lnast=()
  [ "$kind" = sv ] && lg2lnast=(--set pass.lg2lnast.passes=balance)
  LHD_SIM_LNAST_CHUNK=1 "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" ${lg2lnast[@]+"${lg2lnast[@]}"} --emit-dir "sim:$d/kc" -q >"$d/gc.log" 2>&1 \
    || { cat "$d/gc.log" >&2; fail "$design: lnast-llvm (small kernels) failed"; return 1; }
  "$RUN" "$d/kc" "$CYCLES" >"$d/cut.trace" || { fail "$design: small-kernel run failed"; return 1; }
  cmp -s "$d/cut.trace" "$d/ref.trace" || { diff "$d/cut.trace" "$d/ref.trace" | head -10 >&2; fail "$design: small-kernel traces differ"; return 1; }
  # Activity gating (a kernel runs only when something it reads changed), which a small design does
  # not get on its own: whole, and cut into small kernels (where nearly every value crosses kernels
  # and every register, memory and latch is read by some other kernel).
  local chunk
  for chunk in 0 1; do
    LHD_SIM_LNAST_GATE=1 LHD_SIM_LNAST_CHUNK=$chunk "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" ${lg2lnast[@]+"${lg2lnast[@]}"} \
      --emit-dir "sim:$d/kg$chunk" -q >"$d/gg$chunk.log" 2>&1 \
      || { cat "$d/gg$chunk.log" >&2; fail "$design: lnast-llvm (gated, chunk $chunk) failed"; return 1; }
    "$RUN" "$d/kg$chunk" "$CYCLES" >"$d/gated$chunk.trace" || { fail "$design: gated run (chunk $chunk) failed"; return 1; }
    cmp -s "$d/gated$chunk.trace" "$d/ref.trace" \
      || { diff "$d/gated$chunk.trace" "$d/ref.trace" | head -10 >&2; fail "$design: gated traces differ (chunk $chunk)"; return 1; }
  done
  if [ "$design" = repeated_state ]; then
    python3 -I - "$d/kg1/kernel.dut.json" <<'CHECK_LAYOUT' || { fail "$design: expected shared code and distinct instance frames"; return 1; }
import json
import sys

with open(sys.argv[1]) as f:
    dut = json.load(f)
assert len(dut["objects"]) < len(dut["edge"]) + len(dut["settle"])
words = {f["name"]: f["word"] for f in dut["fields"] if f["kind"] in (2, 3)}
frames = [(words[f"lanes_{i}_lane.acc"], words[f"lanes_{i}_lane.prev"]) for i in range(4)]
assert len({word for frame in frames for word in frame}) == 8, frames
assert len({previous - accumulator for accumulator, previous in frames}) == 1, frames
CHECK_LAYOUT
  fi
  if [ "$design" = near_dup_tiles ]; then
    LHD_SIM_LNAST_GATE=1 LHD_SIM_LNAST_CHUNK=4 "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" ${lg2lnast[@]+"${lg2lnast[@]}"} \
      --emit-dir "sim:$d/kg4" -q >"$d/gg4.log" 2>&1 \
      || { cat "$d/gg4.log" >&2; fail "$design: lnast-llvm (gated, chunk 4) failed"; return 1; }
    "$RUN" "$d/kg4" "$CYCLES" >"$d/gated4.trace" || { fail "$design: gated run (chunk 4) failed"; return 1; }
    cmp -s "$d/gated4.trace" "$d/ref.trace" \
      || { diff "$d/gated4.trace" "$d/ref.trace" | head -10 >&2; fail "$design: gated traces differ (chunk 4)"; return 1; }
    python3 -I - "$d/kg4/kernel.dut.json" <<'CHECK_NEAR_DUP' || { fail "$design: expected shared kernel objects across near-duplicate tiles"; return 1; }
import json
import sys

with open(sys.argv[1]) as f:
    dut = json.load(f)
total_kernels = len(dut["edge"]) + len(dut["settle"])
assert len(dut["objects"]) * 2 <= total_kernels + 2, (len(dut["objects"]), total_kernels)
CHECK_NEAR_DUP
  fi
  if [ "$kind" = prp ]; then
    # Loops stay rolled, except an innermost loop of fewer than five trips. The same trace must come
    # out with every loop rolled, with every loop unrolled, and with lane access at an index-dependent
    # position left as arithmetic on the whole value (no lane buffers).
    local variant
    for variant in LHD_SIM_LNAST_UNROLL=0 LHD_SIM_LNAST_UNROLL=256 LHD_SIM_LNAST_NO_LANES=1; do
      env "$variant" "$LHD_ABS" pass lnast-llvm --top "$top" "lg:$d/lg" --emit-dir "sim:$d/k_$variant" -q >"$d/g_$variant.log" 2>&1 \
        || { cat "$d/g_$variant.log" >&2; fail "$design: lnast-llvm ($variant) failed"; return 1; }
      "$RUN" "$d/k_$variant" "$CYCLES" >"$d/$variant.trace" || { fail "$design: kernel run ($variant) failed"; return 1; }
      cmp -s "$d/$variant.trace" "$d/ref.trace" \
        || { diff "$d/$variant.trace" "$d/ref.trace" | head -10 >&2; fail "$design: traces differ ($variant)"; return 1; }
    done
  fi
  echo "ok $design"
}

# SystemVerilog designs: registers, resets, memories (ports, arrays, byte enables), hierarchy, and the
# clock-phase cases (a negedge register against a posedge one; a hi/lo latch pair that is a ring).
# inst_ring: instances that depend on each other in a ring, and one that reads its own output.
SV="comb_reg reset_enable reduce_shift struct_port hier async_reset m3_memory m3_memory_array mem_reset mem_reload mem_update
    mem_collide nary_ops mem_bytes setmask negedge_reg latch_pair inst_ring repeated_state near_dup_tiles"
# Pyrope designs. Compact loops: a `for` with its body inline -- carries, finals, nested loops, a
# memory read in place (also while this cycle's write to it is visible), strided domains, calls in the
# body. loop_lanes: lanes of a wide value read and written at index-dependent positions. clock_gate: a register on `Clock(clock_pin=, enable=)` next to one on the free clock.
PRP="loop_mem loop_overlay loop_nested loop_step loop_call loop_lanes clock_gate"

pids=()
names=()
failed=0
reap() {  # wait for the oldest running design
  wait "${pids[0]}" || { failed=1; echo "FAILED ${names[0]}" >&2; }
  pids=("${pids[@]:1}")
  names=("${names[@]:1}")
}
# Bazel shards (shard_count in BUILD): shard i of n takes every n-th design.
SHARD="${TEST_SHARD_INDEX:-0}"
SHARDS="${TEST_TOTAL_SHARDS:-1}"
[ -n "${TEST_SHARD_STATUS_FILE:-}" ] && touch "$TEST_SHARD_STATUS_FILE"
index=0
for entry in $(for s in $SV; do echo "$s:sv"; done) $(for p in $PRP; do echo "$p:prp"; done); do
  index=$((index + 1))
  [ $(((index - 1) % SHARDS)) -eq "$SHARD" ] || continue
  design=${entry%%:*}
  kind=${entry##*:}
  one_design "$design" "$kind" &
  pids+=($!)
  names+=("$design")
  if [ "${#pids[@]}" -ge "$JOBS" ]; then
    reap
  fi
done
while [ "${#pids[@]}" -gt 0 ]; do
  reap
done
[ "$failed" -eq 0 ] || { echo "FAIL: at least one design differs (see above)" >&2; exit 1; }
