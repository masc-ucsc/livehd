#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# One model for proofs and simulation (lhd/README.md, "Formal verify: one model
# for proofs and simulation"): `lhd formal verify` runs each counterexample
# again on the unit as exported for Lean, on every route that reads it.
#   * a refuted goal replays the same on the Lean model of the goals, LiveHD's
#     Lean simulators (cert_run ir, vc, fp) and lhd sim: `replay: agree`, and
#     formal_report.json carries the verdict;
#   * a broken copy of the unit (formal.replay_break, a test-only option that
#     inverts its goals) is caught: `replay: DISAGREE ... the encodings differ`;
#   * a sign-off with formal.consistency runs random inputs on every route and
#     passes when they agree, and fails on the broken copy;
#   * every route starts from the solver's start state: a register no reset
#     sets, arrays no reset sets (one in a child instance, one written whole),
#     and the start ABC's engine reports with its trace.
# The Lean routes run when LEAN_PATH names a build of formal/lean
# (formal/lean/.olean-dev, `bash formal/lean/.build-proj.sh`); without it only
# lhd sim runs, and the test says so.

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_formal_replay_$$}"
mkdir -p "$W"
ROOT="$PWD"
case "$LHD" in /*) ;; *) LHD="$ROOT/$LHD" ;; esac

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# The Lean routes need LEAN_PATH, the build of formal/lean (formal/lean/.olean-dev,
# `bash formal/lean/.build-proj.sh`), and LEAN, its toolchain's `lean` (or a
# `lean` on PATH). bazel passes both through (env_inherit):
#   LEAN_PATH=$PWD/formal/lean/.olean-dev LEAN=~/.elan/toolchains/<pin>/bin/lean bazel test ...
ROUTES=sim
LEAN_BIN="${LEAN:-}"
if [ -z "$LEAN_BIN" ] && command -v lean >/dev/null 2>&1; then
  LEAN_BIN=lean
fi
if [ -n "${LEAN_PATH:-}" ] && [ -n "$LEAN_BIN" ]; then
  ROUTES=model,ir,vc,fp,sim
else
  echo "SKIP the Lean routes (model, ir, vc, fp): LEAN_PATH or LEAN is not set; only lhd sim runs"
  LEAN_BIN=lean
fi

# verify <name> <rc> <args...>
verify() {
  local name="$1" want="$2"
  shift 2
  OUT="$W/$name.out"
  (cd "$W" && "$LHD" formal verify "$@" --set formal.replay_routes="$ROUTES" --set formal.replay_lean="$LEAN_BIN" --workdir "w_$name") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$name: rc=$rc, expected $want: $(cat "$OUT")"
}

# A sum that passes 200 after a few cycles: its `ensures` is refuted. Every
# register has a reset value, so the trace fixes the whole run.
cat >"$W/acc.prp" <<'EOF'
pub mod acc(go:Bool, a:U8) -> (o:U8@[], big:Bool@[])
  requires(a < 100, "in")
  ensures(o < 200, "small")
{
  reg s:U8 = 3
  o = s
  big = s > 150
  if go { wrap s += a }
}
EOF

# ── a refuted goal replays the same on every route ──────────────────────────
verify agree 10 acc.prp --top acc --set formal.bound=8 --emit-dir lean:lean
grep -q 'ensures.small.*REFUTED-cex' "$OUT" || fail "the goal is not refuted: $(cat "$OUT")"
line=$(grep '^    replay: ' "$OUT") || fail "no replay line: $(cat "$OUT")"
echo "$line" | grep -q "replay: agree (${ROUTES//,/, } reproduce the failure at cycle [0-9]*)" || fail "the routes do not agree: $line"
grep -q '"replay": {"verdict": "agree", "goal": "goal' "$W/w_agree/formal_report.json" || fail "no replay in formal_report.json: $(cat "$W/w_agree/formal_report.json")"
[ -f "$W/lean/acc_Goals.lean" ] || fail "the goals were not exported"

# ── the goals are stated over the runs the solver checked ───────────────────
# Three registers with no reset: the solver holds reset for 3 cycles (the
# pipeline's depth, more than formal.reset_cycles=2), and so do the goals.
cat >"$W/chain.prp" <<'EOF'
pub mod chain(x:U8) -> (o:U8@[])
  requires(x < 128, "in")
  ensures(o < 128, "small")
{
  reg a:U8 = nil
  reg b:U8 = nil
  reg c:U8 = nil
  o = c
  c = b
  b = a
  a = x
}
EOF
verify chain 0 chain.prp --top chain --set formal.bound=6 --emit-dir lean:lean_chain
grep -q 'checked steps after 3 reset-hold' "$OUT" || fail "the solver's reset is not 3 cycles: $(cat "$OUT")"
grep -q '∀ i s n, 3 ≤ n → Run i s n' "$W/lean_chain/chain_Goals.lean" || fail "the goals are not over the same runs: $(cat "$W/lean_chain/chain_Goals.lean")"

# ── registers that no reset sets start where the solver started them ───────
# `s` holds its start value until `a` is 200 and no reset sets it: the solver
# refutes the goal by starting it at 77, and the replay starts it there too
# (`s` has an enable: it holds the start value in cycle 0 with the enable low).
cat >"$W/hold.prp" <<'EOF'
pub mod hold(a:U8) -> (o:U8@[], p:U8@[])
  ensures(o != 77, "not77")
{
  reg s:U8 = nil
  reg t:U8 = 1
  o = s
  p = t
  if a == 200 { s = 0 }
  wrap t = t + a
}
EOF
verify unreset 10 hold.prp --top hold --set formal.bound=4 --emit-dir lean:lean_hold
grep -q "^    replay: agree (${ROUTES//,/, } reproduce the failure at cycle [0-9]*)" "$OUT" || fail "the unreset register is not replayed: $(grep replay "$OUT")"
grep -q '"start": {' "$W/w_unreset/simfail_hold.json" || fail "the counterexample has no start state: $(cat "$W/w_unreset/simfail_hold.json")"
grep -q '"key": "s", "value": "77"' "$W/w_unreset/simfail_hold.json" || fail "s does not start at 77: $(cat "$W/w_unreset/simfail_hold.json")"
for copy in sim cert; do
  case "$copy" in
    sim) route=sim ;;
    cert) route=ir ;;
  esac
  case ",$ROUTES," in *",$route,"*) ;; *) continue ;; esac
  verify "unreset_break_$copy" 10 hold.prp --top hold --set formal.bound=4 --emit-dir lean:lean_hold_b --set formal.replay_break=$copy
  grep -q "^    replay: DISAGREE (the encodings differ: $route: " "$OUT" || fail "the broken $copy copy is not caught: $(grep replay "$OUT")"
done

# ── arrays start where the solver started them ──────────────────────────────
# Each goal is refuted only by an array's start contents: 77 at some address.
# `m` is the unit's, `x.m` a child instance's, `w` an array written whole.
cat >"$W/arrs.prp" <<'EOF'
mod cell(a:U4, b:Bool) -> (o:U8@[])
{
  reg m:[16]U8 = nil
  o = m[a]
  if b { m[a] = 1 }
}
pub mod arrs(a:U4, b:Bool, c:U2) -> (o:U8@[], p:U8@[], q:U8@[])
  ensures(o != 77, "top")
  ensures(p != 77, "child")
  ensures(q != 77, "whole")
{
  reg m:[4]U8 = nil
  o = m[c]
  if b and c == 3 { m[c] = 0 }
  const x = cell(a=a, b=b)
  p = x.o
  reg w:[4]U8 = nil
  q = w[c]
  if b and c == 0 { w = [1, 2, 3, 4] }
}
EOF
verify arrays 10 arrs.prp --top arrs --set formal.bound=4 --emit-dir lean:lean_arrs
[ "$(grep -c "^    replay: agree (${ROUTES//,/, } reproduce the failure at cycle [0-9]*)" "$OUT")" -eq 3 ] \
  || fail "the arrays' starts are not replayed: $(grep replay "$OUT")"
for name in m x_m w; do
  grep -q "\"name\": \"$name\"" "$W/w_arrays/simfail_arrs.json" || fail "the counterexample has no start for array $name: $(cat "$W/w_arrays/simfail_arrs.json")"
done
for copy in sim cert; do
  case "$copy" in
    sim) route=sim ;;
    cert) route=ir ;;
  esac
  case ",$ROUTES," in *",$route,"*) ;; *) continue ;; esac
  verify "arrays_break_$copy" 10 arrs.prp --top arrs --set formal.bound=4 --emit-dir lean:lean_arrs_b --set formal.replay_break=$copy
  [ "$(grep -c "^    replay: DISAGREE (the encodings differ: $route: " "$OUT")" -eq 3 ] || fail "the broken $copy copy is not caught: $(grep replay "$OUT")"
done

# ── a trace of the ABC engine carries its start state ───────────────────────
verify unreset_abc 10 hold.prp --top hold --set formal.bound=4 --set formal.abc=true --emit-dir lean:lean_hold_abc
grep -q "abc bmc3 pre-pass: 0 of 1 proven, 1 refuted with a trace" "$OUT" || fail "ABC did not refute the goal: $(cat "$OUT")"
grep -q "^    replay: agree (${ROUTES//,/, } reproduce the failure at cycle [0-9]*)" "$OUT" || fail "the ABC trace is not replayed: $(grep replay "$OUT")"
grep -q '"key": "s", "value": "77"' "$W/w_unreset_abc/simfail_hold.json" || fail "the ABC trace does not start s at 77: $(cat "$W/w_unreset_abc/simfail_hold.json")"

# ── a broken copy of the unit is caught ─────────────────────────────────────
for copy in sim cert model; do
  case "$copy" in
    sim) route=sim ;;
    cert) route=ir ;;
    model) route=model ;;
  esac
  case ",$ROUTES," in *",$route,"*) ;; *) continue ;; esac
  verify "break_$copy" 10 acc.prp --top acc --set formal.bound=8 --emit-dir lean:lean_b --set formal.replay_break=$copy
  grep -q "^    replay: DISAGREE (the encodings differ: $route: " "$OUT" || fail "the broken $copy copy is not caught: $(grep replay "$OUT")"
done

# ── the sign-off's consistency check on random inputs ───────────────────────
sed -e 's/ensures(o < 200, "small")/ensures(big == (o > 150), "big")/; s/pub mod acc(/pub mod acc_ok(/' "$W/acc.prp" >"$W/acc_ok.prp"
if [ "$ROUTES" = sim ]; then
  verify alone 7 acc_ok.prp --top acc_ok --set formal.bound=4 --set formal.signoff=true --set formal.consistency=2
  grep -q 'LEFT     the routes of the exported unit differ: fewer than two routes ran' "$OUT" || fail "one route is not a check: $(cat "$OUT")"
else
  verify consistent 0 acc_ok.prp --top acc_ok --set formal.bound=4 --set formal.signoff=true --set formal.consistency=3 --set formal.consistency_cycles=12
  grep -q "^sign-off: 'acc_ok.acc_ok' PASS" "$OUT" || fail "the sign-off does not pass: $(cat "$OUT")"
  grep -Eq "^  model    3 random trace\(s\) of 12 cycle\(s\) after [0-9]+ of reset \(seed 0\) on 5 route\(s\): .*: the same outputs" "$OUT" \
    || fail "no consistency line: $(cat "$OUT")"
  grep -q '"consistency": {' "$W/w_consistent/signoff/signoff.json" || fail "signoff.json has no consistency: $(cat "$W/w_consistent/signoff/signoff.json")"
  verify inconsistent 7 acc_ok.prp --top acc_ok --set formal.bound=4 --set formal.signoff=true --set formal.consistency=2 --set formal.replay_break=cert
  grep -Eq "^  LEFT     the routes of the exported unit differ: trace 0: cycle [0-9]+ output goal[0-9]+: model 1, ir 0" "$OUT" \
    || fail "the broken certificate is not caught by the sign-off: $(cat "$OUT")"
fi

echo "PASS (routes: $ROUTES)"
