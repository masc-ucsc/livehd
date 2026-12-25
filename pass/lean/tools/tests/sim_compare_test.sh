#!/usr/bin/env bash
set -euo pipefail
# sim_compare_test.sh: one design run by `lhd sim` and by `cert_run` from the same inputs, compared
# cycle by cycle (sim/formats/vcd.md and trace.md, scripts/sim_compare.py).
#
# The design (a register, a memory, a sub-instance with its own register, an output that reads an
# input in the same cycle) runs 12 cycles of changing inputs under `lhd sim`, which writes its VCD
# and prints a TRACE line per cycle. Each register is read before the cycle's write to it: in
# Pyrope's program order a read after the write sees the written value, which reads en and din in
# the same cycle. It is exported (flattened, verified_compiler); the native
# VCD's inputs become `stim v1` (`sim_compare.py stim`) and `cert_run` runs them on ir and vc with
# `trace:` and `vcd:`. Checks:
#   vcd      the native VCD and each Lean VCD agree on every variable of both, every cycle, after
#            the edge: the clock, the inputs, the outputs, the registers acc and s.r by lhd sim's
#            names (the memory through o_mem), with no variable on one side only
#   trace    lhd sim's TRACE lines (after the edge) against the Lean VCD: the same 12 cycles
#   step     the native VCD against steps.trace (before the edge), STEP k+1 against native k, on the
#            outputs that read no input in the same cycle: o_reg and o_sub, each its register read
#            before the write (o_mem reads arr[3] in the cycle that writes it, so it reads wa, wd and
#            we too)
# Controls (each must fail):
#   input    one changed `at` line of the stimulus: the first difference is at that cycle
#   mealy    o_mix (acc ^ din) against steps.trace: the shift does not hold, and the note names the
#            inputs that changed
#   width    `stim` with an _io.json whose input has another width is refused
#
# CK_NAT=<dir with native cert_run> uses it; otherwise cert_run runs interpreted against
# formal/lean/.olean-dev.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/sim_compare_test}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
CK_NAT="${CK_NAT:-}"
TOOL="$ROOT/pass/lean/tools/scripts/sim_compare.py"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
command -v python3 >/dev/null || { echo "python3 not on PATH" >&2; exit 2; }
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
[[ -z "$CK_NAT" ]] || bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" "$CK_NAT" cert_run || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
cd "$OUT"

cert_run() { # args... -> RC, LOG
  LOG="$OUT/run_$(( ++N )).log"
  if [[ -n "$CK_NAT" ]]; then
    "$CK_NAT/cert_run" "$@" > "$LOG" 2>&1 && RC=0 || RC=$?
  else
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/sim/cert_run.lean" "$@") \
      > "$LOG" 2>&1 && RC=0 || RC=$?
  fi
}
cmpr() { # sim_compare.py args... -> RC, CMP (its output)
  CMP="$OUT/cmp_$(( ++N )).log"
  python3 -I "$TOOL" "$@" > "$CMP" 2>&1 && RC=0 || RC=$?
}
N=0

cat > x.prp <<'EOF'
/*
:name: x
:type: simulation
*/
mod leaf(en:Bool, d:U8) -> (q:U8@[0]) {
  reg r:U8 = 1
  q = r
  if en { wrap r += d }
}
mod top(en:Bool, din:U8, wa:U4, wd:U8, we:Bool) -> (o_reg:U8@[0], o_mem:U8@[0], o_sub:U8@[0], o_mix:U8@[0]) {
  reg acc:U8 = 5
  o_reg = acc
  o_mix = acc ^ din
  if en { wrap acc += din }
  reg arr:[12]U8 = nil
  if we { arr[wa] = wd }
  const s = leaf(en=en, d=din)
  o_mem = arr[3]
  o_sub = s.q
}
test top.run {
  mut t = top
  tick 12 {
    t.en = (clock & 1) == 0
    t.din = clock + 3
    t.wa = clock & 7
    t.wd = clock * 5
    t.we = (clock % 3) != 0
    step
    puts("TRACE {clock} o_reg={t.o_reg} o_mem={t.o_mem} o_sub={t.o_sub} o_mix={t.o_mix}")
  }
}
EOF

# the native run: its VCD and TRACE lines
"$LHD" sim x.prp --workdir sim --set sim.vcd=true --diag-fmt pretty > sim.log 2>&1 \
  || { tail -5 sim.log; echo "FAIL: lhd sim"; exit 1; }
[[ -s sim/top.run.vcd && $(grep -c 'puts:TRACE' sim.log) == 12 ]] \
  || { ls sim; echo "FAIL: lhd sim wrote no VCD or not 12 TRACE lines"; exit 1; }
# the certificate
"$LHD" compile x.prp --top top --emit-dir lg:top_lg --workdir cw > c.log 2>&1 \
  || { tail -3 c.log; echo "FAIL: compile"; exit 1; }
"$LHD" compile lg:top_lg --top top --workdir lw --set compile.flatten=true --emit-dir lean:top_lean \
  --set formal.lean.mode=verified_compiler > lean.log 2>&1 || { tail -3 lean.log; echo "FAIL: certificate"; exit 1; }
IO="$OUT/top_lean/top_io.json"

# the bridge: the native VCD's inputs as stim v1
python3 -I "$TOOL" stim sim/top.run.vcd "$IO" > in.stim 2> stim.err || { cat stim.err; echo "FAIL: stim"; exit 1; }
grep -qx 'stim: 12 cycles, 6 inputs' stim.err && grep -qx 'at 4 in 1 8 7' in.stim \
  || { cat stim.err; head in.stim; echo "FAIL: stim's lines (din, ordinal 1, is 7 in cycle 4)"; exit 1; }

for r in ir vc; do
  cert_run "$OUT/top_lean/top.dcert" stim:"$OUT/in.stim" max:12 route:$r trace:"$OUT/t_$r" vcd:"$OUT/l_$r.vcd"
  [[ $RC == 0 ]] && grep -qx 'RESULT: limit' "$LOG" || { tail -5 "$LOG"; echo "FAIL: cert_run route:$r"; exit 1; }
  # vcd: every variable, every cycle, after the edge
  cmpr diff sim/top.run.vcd "l_$r.vcd"
  [[ $RC == 0 ]] && ! grep -q '^only' "$CMP" && grep -qx 'same: 12 cycles (0..11, after the edge), 13 variables: acc clock din en o_mem o_mix o_reg o_sub reset s.r wa wd we' "$CMP" \
    || { cat "$CMP"; echo "FAIL: the native and $r VCDs differ"; exit 1; }
done
cmp -s t_ir/steps.trace t_vc/steps.trace || { echo "FAIL: ir and vc traces differ"; exit 1; }
echo "ok: vcd (native and Lean VCDs the same on ir and vc: 12 cycles, 13 variables)"

# trace: lhd sim's TRACE lines against the Lean VCD, both after the edge
cmpr diff sim.log l_ir.vcd
[[ $RC == 0 ]] && grep -qx 'same: 12 cycles (0..11, after the edge), 4 variables: o_mem o_mix o_reg o_sub' "$CMP" \
  || { cat "$CMP"; echo "FAIL: TRACE against the Lean VCD"; exit 1; }
echo "ok: trace (TRACE lines against the Lean VCD)"

# step: STEP k+1 against native k on the outputs that read no input
cmpr diff sim/top.run.vcd t_ir/steps.trace --io "$IO" --signals o_reg,o_sub
[[ $RC == 0 ]] && grep -q '^same: 11 cycles (native 0\.\.10 against STEP 1\.\.11, .*), 2 variables: o_reg o_sub$' "$CMP" \
  || { cat "$CMP"; echo "FAIL: STEP against the native VCD"; exit 1; }
echo "ok: step (STEP k+1 against native k: o_reg, o_sub)"

# control input: din of cycle 4 changed, so acc after cycle 4's edge differs
sed 's/^at 4 in 1 8 7$/at 4 in 1 8 6/' in.stim > in_bad.stim
cmp -s in.stim in_bad.stim && { echo "FAIL: the control's stimulus is not changed"; exit 1; }
cert_run "$OUT/top_lean/top.dcert" stim:"$OUT/in_bad.stim" max:12 vcd:"$OUT/l_bad.vcd"
[[ $RC == 0 ]] || { tail -5 "$LOG"; echo "FAIL: cert_run on the control's stimulus"; exit 1; }
cmpr diff sim/top.run.vcd l_bad.vcd
[[ $RC == 1 ]] && grep -qx 'DIFFER: cycle 4 acc: native 20 lean 19' "$CMP" && grep -qx 'agreed before it: 4 cycles' "$CMP" \
  || { cat "$CMP"; echo "FAIL: control input: the changed input was not found at cycle 4"; exit 1; }
echo "ok: control input (DIFFER: cycle 4 acc: native 20 lean 19)"

# control mealy: o_mix reads din in the same cycle, so STEP k+1 is not native k
cmpr diff sim/top.run.vcd t_ir/steps.trace --io "$IO" --signals o_mix
[[ $RC == 1 ]] && grep -q '^DIFFER: cycle 0 o_mix: native 11 lean 12 (STEP 1)$' "$CMP" \
  && grep -q '^note: STEP lines are before the edge.*inputs that changed between cycles 0 and 1: din, en, wa, wd, we$' "$CMP" \
  || { cat "$CMP"; echo "FAIL: control mealy"; exit 1; }
echo "ok: control mealy (o_mix against STEP differs at cycle 0, with the note)"

# control width: an _io.json whose din is 9 bits wide
python3 -I -c 'import json,sys; j=json.load(open(sys.argv[1]))
for p in j["inputs"]:
    if p["name"] == "din": p["width"] = 9
json.dump(j, open(sys.argv[2], "w"))' "$IO" io_bad.json
cmpr stim sim/top.run.vcd io_bad.json
[[ $RC == 2 ]] && grep -q 'input din is 8 bits wide, the _io.json says 9' "$CMP" \
  || { cat "$CMP"; echo "FAIL: control width"; exit 1; }
echo "ok: control width (stim refuses an input of another width)"

echo "PASS sim_compare_test: $N runs"
