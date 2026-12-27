#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `lhd formal verify --set formal.refines=<old>` (lhd/lhd_formal_refines.hpp):
# in the same environment, the new version of a unit delivers the tokens the old
# one delivers, in order, never before it.
#   * an elastic stage inserted in a one-stage pipeline refines it (proven);
#   * a buffer that hands out the newest token first does not (refuted, with
#     the counterexample's test bench);
#   * a skid slot that takes a token while the stage is stalled refines the
#     plain stage alone, and does not inside an arbiter that grants by the
#     unit's `retry`: the earlier take changes the winner (refuted, with the trace);
#   * a unit with other ports, or without a token, is refused.

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_formal_refines_$$}"
mkdir -p "$W/old"
ROOT="$PWD"
case "$LHD" in /*) ;; *) LHD="$ROOT/$LHD" ;; esac

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <name> <rc> <args...>
verify() {
  local name="$1" want="$2"
  shift 2
  OUT="$W/$name.out"
  (cd "$W" && "$LHD" formal verify "$@" --workdir "w_$name") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$name: rc=$rc, expected $want: $(cat "$OUT")"
}
row() {  # <goal> <verdict>
  grep -E "^  assert .*\"'refines\.$1'\"" "$OUT" | grep -q -- "$2" || fail "goal refines.$1 is not $2: $(cat "$OUT")"
}

# ── an inserted elastic stage, and a reordering buffer ──────────────────────
cat >"$W/pipe.prp" <<'EOF'
pub mod one(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg v:Bool = false
  reg d:U8 = 0
  const take = !v or ordy
  irdy = take
  ov = v
  od = d
  if take {
    v = iv
    if iv { d = id }
  }
}

pub mod two(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg v1:Bool = false
  reg d1:U8 = 0
  reg v2:Bool = false
  reg d2:U8 = 0
  const r2 = !v2 or ordy
  const r1 = !v1 or r2
  irdy = r1
  ov = v2
  od = d2
  if r2 {
    v2 = v1
    if v1 { d2 = d1 }
  }
  if r1 {
    v1 = iv
    if iv { d1 = id }
  }
}

pub mod lifo(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg n:U2 = 0
  reg s0:U8 = 0
  reg s1:U8 = 0
  irdy = n < 2
  ov = n != 0
  od = if n == 2 { s1 } else { s0 }
  const pop = n != 0 and ordy
  const push = iv and n < 2
  const m = if pop { (n - 1)#[0..<2] } else { n }
  if push {
    if m == 0 { s0 = id } else { s1 = id }
  }
  n = if push { (m + 1)#[0..<2] } else { m }
}
EOF
verify stage 0 pipe.prp --top two --set formal.refines=one --set formal.bound=10
grep -q "^formal refines: does 'two' refine 'pipe.one'?" "$OUT" || fail "no refines header: $(cat "$OUT")"
grep -q "inputs: \`t\` arrives when iv is 1, with id; each version takes it when its own retry allows; the same ordy for both" "$OUT" \
  || fail "the coupling is not stated: $(cat "$OUT")"
row t PROVEN
row t.lag PROVEN
[ -f "$W/w_stage/refines/refines_two.prp" ] || fail "no product unit"

verify reorder 10 pipe.prp --top lifo --set formal.refines=one --set formal.bound=10
row t REFUTED-cex
grep -q 'counterexample inputs: ' "$OUT" || fail "no counterexample: $(cat "$OUT")"
ls "$W"/w_reorder/simfail_*.prp >/dev/null 2>&1 || fail "no counterexample test bench: $(ls "$W/w_reorder")"

# ── early acceptance in an arbiter ──────────────────────────────────────────
arb() {  # <file> <stage body>
  cat >"$1" <<EOF
pub mod stg(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
$2
}

// A has priority; the stage takes the granted request
pub mod sys(av:Bool, ad:U8, bv:Bool, bd:U8, ordy:Bool) -> (ardy:Bool@[], brdy:Bool@[], ov:Bool@[], od:U8@[])
  token a(i=(valid=av, retry=!ardy, data=ad), o=(valid=ov, retry=!ordy, data=od), pair=order)
  token b(i=(valid=bv, retry=!brdy, data=bd), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  const u = stg(iv=av or bv, id=if av { ad } else { bd }, ordy=ordy)
  ardy = u.irdy
  brdy = u.irdy and !av
  ov = u.ov
  od = u.od
}
EOF
}
arb "$W/old/arb.prp" '  reg v:Bool = false
  reg d:U8 = 0
  const take = !v or ordy
  irdy = take
  ov = v
  od = d
  if take {
    v = iv
    if iv { d = id }
  }'
# The new stage takes a request into a skid slot while it is stalled.
arb "$W/arb.prp" '  reg v:Bool = false
  reg d:U8 = 0
  reg sv:Bool = false
  reg sd:U8 = 0
  const take = !v or ordy
  irdy = !sv
  ov = v
  od = d
  const in_v = sv or iv
  const in_d = if sv { sd } else { id }
  if take {
    v = in_v
    if in_v { d = in_d }
    sv = false
  } elif iv and !sv {
    sv = true
    sd = id
  }'
verify skid 0 arb.prp --top stg --set formal.refines=old/arb.prp --set formal.bound=10
grep -q "^formal refines: does 'stg' refine 'arb_old.stg'?" "$OUT" || fail "the old file is not read from its copy: $(cat "$OUT")"
row t PROVEN
verify arbiter 10 arb.prp --top sys --set formal.refines=old/arb.prp --set formal.bound=10
grep -Eq "^  assert .*\"'refines\.(a|b)'\".*REFUTED-cex" "$OUT" || fail "the arbiter's new winner is not caught: $(cat "$OUT")"
grep -q 'counterexample inputs: ' "$OUT" || fail "no counterexample trace: $(cat "$OUT")"
grep -q '"verdict": "refuted' "$W/w_arbiter/formal_report.json" || fail "formal_report.json: $(head -20 "$W/w_arbiter/formal_report.json")"

# ── what is refused ─────────────────────────────────────────────────────────
cat >"$W/other.prp" <<'EOF'
pub mod wide(iv:Bool, id:U16, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U16@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  irdy = ordy
  ov = iv
  od = id
}
pub mod bare(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[]) {
  irdy = ordy
  ov = iv
  od = id
}
EOF
cp "$W/pipe.prp" "$W/pipe2.prp"
cat "$W/other.prp" >>"$W/pipe2.prp"
verify ports 2 pipe2.prp --top wide --set formal.refines=one
grep -q 'the two versions have other ports' "$OUT" || fail "other ports are not refused: $(cat "$OUT")"
verify bare 2 pipe2.prp --top bare --set formal.refines=one
grep -q "declares no token" "$OUT" || fail "a unit without a token is not refused: $(cat "$OUT")"

echo "PASS"
