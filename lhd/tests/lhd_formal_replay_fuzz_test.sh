#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A randomized differential test of the encodings of `lhd formal verify`: small
# Pyrope units with contracts, generated from a seed, each with registers that a
# reset sets and registers that none sets, and an array that none sets. Every
# refuted goal's counterexample runs again on every route of the exported unit
# (lhd/lhd_formal_replay.hpp):
# the Lean model of the goals, LiveHD's Lean simulators (cert_run ir, vc, fp)
# and lhd sim, from the solver's start state. Each replay must agree with the
# solver. The control breaks one route of one unit (formal.replay_break): every
# replay of that unit must disagree.
#
# FUZZ_UNITS units of FUZZ_GOALS goals each (default 16 x 25 = 400 goals), seed
# FUZZ_SEED. The Lean routes run when LEAN_PATH and LEAN are set (as in
# lhd_formal_replay_test.sh); without them only lhd sim runs, and the test says so.
# Under bazel the units are split over the test's shards (unit u runs in shard
# u mod TEST_TOTAL_SHARDS); shard 0 runs the control.

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_formal_replay_fuzz_$$}"
mkdir -p "$W"
ROOT="$PWD"
case "$LHD" in /*) ;; *) LHD="$ROOT/$LHD" ;; esac
UNITS="${FUZZ_UNITS:-16}"
GOALS="${FUZZ_GOALS:-25}"
SEED="${FUZZ_SEED:-1}"
SHARDS="${TEST_TOTAL_SHARDS:-1}"
SHARD="${TEST_SHARD_INDEX:-0}"
if [ -n "${TEST_SHARD_STATUS_FILE:-}" ]; then
  touch "$TEST_SHARD_STATUS_FILE"
fi

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

ROUTES=sim
LEAN_BIN="${LEAN:-}"
if [ -z "$LEAN_BIN" ] && command -v lean >/dev/null 2>&1; then
  LEAN_BIN=lean
fi
if [ -n "${LEAN_PATH:-}" ] && [ -n "$LEAN_BIN" ]; then
  ROUTES=model,ir,vc,fp,sim
  BREAK=cert
  BROKEN=ir
else
  echo "SKIP the Lean routes (model, ir, vc, fp): LEAN_PATH or LEAN is not set; only lhd sim runs"
  LEAN_BIN=lean
  BREAK=sim
  BROKEN=sim
fi

python3 - "$W" "$UNITS" "$GOALS" "$SEED" <<'PYEOF'
import random, sys
w, units, goals, seed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
rng = random.Random(seed)
regs = ["r0", "r1", "r2"]

def val(depth, names):
    if depth == 0 or rng.random() < 0.3:
        return rng.choice(names + [str(rng.randrange(16))])
    op = rng.choice(["^", "&", "|", "+"])
    x, y = val(depth - 1, names), val(depth - 1, names)
    if op == "+":
        return f"({x} + {y})#[0..<4]"
    return f"({x} {op} {y})"

for u in range(units):
    name = f"fz{u}"
    ins = ["a", "b"]
    outs = ["o0", "o1", "o2", "o3"]
    lines = []
    for g in range(goals):
        x = val(1, ins + outs)
        c = rng.randrange(16)
        pred = rng.choice([f"{x} != {c}", f"{x} < {c}", f"{x} >= {c}", f"{x} != {rng.choice(ins + outs)}"])
        lines.append(f'  ensures({pred}, "g{g}")')
    body = []
    inits = [rng.choice(["nil", str(rng.randrange(16))]) for _ in regs]
    if "nil" not in inits:  # at least one register that no reset sets
        inits[rng.randrange(len(regs))] = "nil"
    for r, init in zip(regs, inits):
        body.append(f"  reg {r}:U4 = {init}")
    for o, r in zip(outs, regs):
        body.append(f"  {o} = {val(1, [r] + ins)}")
    for r in regs:
        e = val(2, regs + ins)
        while e == r:  # `r = r` is refused (irrelevant assignment)
            e = val(2, regs + ins)
        if rng.random() < 0.5:
            body.append(f"  if go {{ {r} = {e} }}")
        else:
            body.append(f"  {r} = {e}")
    # an array no reset sets: read at a, written at b
    body.append("  reg mm:[4]U4 = nil")
    body.append("  o3 = mm[a#[0..<2]]")
    body.append(f"  if go {{ mm[b#[0..<2]] = {val(1, regs + ins)} }}")
    text = (f"pub mod {name}(a:U4, b:U4, go:Bool) -> (o0:U4@[], o1:U4@[], o2:U4@[], o3:U4@[])\n" + "\n".join(lines) + "\n{\n" + "\n".join(body)
            + "\n}\n")
    open(f"{w}/{name}.prp", "w").write(text)
PYEOF
[ -f "$W/fz0.prp" ] || fail "no unit was generated"

# verify <unit> <tag> <args...>: the run's refuted goals and their replay lines
verify() {
  local unit="$1" tag="$2"
  shift 2
  OUT="$W/$tag.out" # the rows alone: a diagnostic can land in the middle of one
  (cd "$W" && "$LHD" formal verify "$unit.prp" --top "$unit" --set formal.bound=6 --set formal.replay=true --set formal.replay_routes="$ROUTES" \
    --set formal.replay_lean="$LEAN_BIN" --workdir "w_$tag" "$@") >"$OUT" 2>"$OUT.err"
  local rc=$?
  [ "$rc" -eq 0 ] || [ "$rc" -eq 10 ] || fail "$tag: rc=$rc: $(tail -n 20 "$OUT" "$OUT.err")"
  REFUTED=$(grep -cE '^  assert .*REFUTED-cex' "$OUT")
  AGREE=$(grep -c '^    replay: agree' "$OUT")
  DISAGREE=$(grep -c '^    replay: DISAGREE' "$OUT")
}

total=0
agreed=0
t0=$(date +%s)
for ((u = SHARD; u < UNITS; u += SHARDS)); do
  verify "fz$u" "fz$u"
  [ "$AGREE" -eq "$REFUTED" ] || fail "fz$u: $REFUTED refuted goal(s), $AGREE replay(s) agree: $(grep -E '^    replay: ' "$OUT" | grep -v agree | head -5)"
  total=$((total + REFUTED))
  agreed=$((agreed + AGREE))
done
t1=$(date +%s)
[ "$total" -gt 0 ] || fail "no goal was refuted"
echo "replays: $agreed of $total refuted goals agree on $ROUTES (units $SHARD, $((SHARD + SHARDS)), ... of $UNITS, seed $SEED, $((t1 - t0)) s)"

# The control: one route of one unit broken.
if [ "$SHARD" -ne 0 ]; then
  echo "PASS"
  exit 0
fi
verify fz0 control --set formal.replay_break=$BREAK
[ "$REFUTED" -gt 0 ] || fail "control: nothing refuted"
[ "$DISAGREE" -eq "$REFUTED" ] || fail "control: $REFUTED refuted goal(s), $DISAGREE disagree"
grep -q "^    replay: DISAGREE (the encodings differ: $BROKEN: " "$OUT" || fail "control: the broken route is not named: $(grep replay: "$OUT" | head -3)"

echo "PASS"
