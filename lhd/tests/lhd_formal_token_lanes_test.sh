#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Lanes and fork/join on tokens by identity (inou/prp/prp2lnast_goals.cpp),
# each case with a copy the solver refutes:
#   * lanes next to `stage` hops, lane to lane;
#   * tokens that enter a hop and leave it in the same cycle, with lanes;
#   * `stable` and `when` with lanes;
#   * a child token of three points, and a join two hops after the fork;
#   * a forked token with lanes.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_lanes_$$}"
mkdir -p "$W"
ROOT="$PWD"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <top> <rc> <files...>
verify() {
  local top="$1" want="$2"
  shift 2
  OUT="$W/$top.out"
  (cd "$W" && "$ROOT/$LHD" formal verify "$@" --top "$top" --set formal.bound=4 --workdir "w_$top") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$top: rc=$rc, expected $want: $(cat "$OUT")"
}
# row <goal> <verdict>: every row of the goal has the verdict
row() {
  grep -F "\"'$1'\"" "$OUT" | grep -E '^  (assert|assume)' >"$W/rows" || fail "no goal '$1': $(cat "$OUT")"
  if grep -qv -- "$2" "$W/rows"; then fail "goal '$1' is not $2: $(cat "$W/rows")"; fi
}
# bad <good> <new name> <sed edit>
bad() {
  perl -pe "s/\b$1\b/$2/g" "$W/$1.prp" >"$W/$2.same" # not sed: the one of macOS has no \b
  sed -e "$3" "$W/$2.same" >"$W/$2.prp"
  cmp -s "$W/$2.same" "$W/$2.prp" && fail "$2: the edit changes nothing"
  return 0
}

# ── lanes through `stage` hops ──────────────────────────────────────────────
cat >"$W/staged.prp" <<'EOF'
pub mod staged(v:[2]Bool, a:[2]U4) -> (ov:[2]Bool@[], o:[2]U4@[])
  token op(fetch=(valid=v, data=a, lanes=2), exec=(pair=stage, lanes=2), wb=(valid=ov, data=o, pair=stage, lanes=2))
  ensures[op](o == a ^ 3, "flip")
{
  reg v1:[2]Bool = false
  reg a1:[2]U4 = 0
  reg v2:[2]Bool = false
  reg a2:[2]U4 = 0
  ov = v2
  o = [a2[0] ^ 3, a2[1] ^ 3]
  for j in 0..<2 {
    v2[j] = v1[j]
    a2[j] = a1[j]
    v1[j] = v[j]
    a1[j] = a[j]
  }
}
EOF
verify staged 0 staged.prp
for g in token.op.stage.wb token.op.overwritten.exec ensures.flip; do row $g PROVEN; done
bad staged crossed 's/o = \[a2\[0\] ^ 3, a2\[1\] ^ 3\]/o = [a2[1] ^ 3, a2[0] ^ 3]/'
verify crossed 10 crossed.prp
row ensures.flip REFUTED-cex

# ── enter and leave in the same cycle ───────────────────────────────────────
cat >"$W/through.prp" <<'EOF'
pub mod through(v:[2]Bool, a:[2]U4) -> (ov:[2]Bool@[], o:[2]U4@[])
  token op(fetch=(valid=v, data=a, lanes=2), exec=(valid=ov, data=o, lanes=2), pair=order)
  requires(!v[1] or v[0], "packed")
  ensures[op](o == a ^ 1, "flip")
{
  ov = v
  o = [a[0] ^ 1, a[1] ^ 1]
}
EOF
verify through 0 through.prp
for g in token.op.order token.op.lanes.exec ensures.flip; do row $g PROVEN; done
bad through swapped 's/o = \[a\[0\] ^ 1, a\[1\] ^ 1\]/o = [a[1] ^ 1, a[0] ^ 1]/'
verify swapped 10 swapped.prp
row ensures.flip REFUTED-cex

# ── `stable` and `when` with lanes ──────────────────────────────────────────
cat >"$W/held.prp" <<'EOF'
pub mod held(v:[2]Bool, a:[2]U4, keep:[2]Bool, st:Bool) -> (ov:[2]Bool@[], o:[2]U4@[])
  token op(
    fetch = (valid=v, retry=[st, st], data=(a, keep), lanes=2),
    exec  = (valid=ov, retry=[st, st], data=o, stable=true, when=keep, pair=stage, lanes=2),
  )
  ensures[op](o == a, "same")
{
  reg v1:[2]Bool = false
  reg a1:[2]U4 = 0
  ov = v1
  o = a1
  if !st {
    for j in 0..<2 {
      v1[j] = v[j] and keep[j]
      a1[j] = a[j]
    }
  }
}
EOF
verify held 0 held.prp
for g in token.op.stable.exec token.op.stage.exec ensures.same; do row $g PROVEN; done
bad held moved 's/^  if !st {$/  if true {/'
verify moved 10 moved.prp
row token.op.stable.exec REFUTED-cex
bad held unkept 's/v1\[j\] = v\[j\] and keep\[j\]/v1[j] = v[j]/'
verify unkept 10 unkept.prp
row token.op.stage.exec REFUTED-cex

# ── a child of three points; a join two hops after the fork ─────────────────
cat >"$W/load3.prp" <<'EOF'
pub mod load3(rv:Bool, va:U4) -> (busy:Bool@[], done:Bool@[], rd:U4@[], m1:Bool@[], tv:Bool@[], pa:U4@[])
  token ld(req=(valid=rv, retry=busy, data=va), mid=(valid=m1, pair=stage), resp=(valid=done, data=rd, pair=stage, join=tlb))
  token tlb(req=(fork=ld.req), look=(pair=stage), hit=(valid=tv, data=pa, pair=stage))
  ensures[tlb](pa == va ^ 8, "translate")
  ensures[ld](rd == va ^ 8, "load")
{
  reg inflight:Bool = false
  reg s1:Bool = false
  reg s2:Bool = false
  reg x1:U4 = 0
  reg x2:U4 = 0
  busy = inflight
  m1 = s1
  done = s2
  tv = s2
  pa = x2
  rd = x2
  const go = rv and !inflight
  if go { inflight = true } elif done { inflight = false }
  s2 = s1
  x2 = x1
  s1 = go
  if go { x1 = va ^ 8 }
}
EOF
verify load3 0 load3.prp
for g in token.ld.join.resp token.tlb.stage.hit ensures.translate ensures.load; do row $g PROVEN; done
# the child takes one more cycle, and the parent does not wait for it
perl -pe 's/\bload3\b/early3/g' "$W/load3.prp" | sed -e 's/look=(pair=stage), hit=/look=(pair=stage), look2=(pair=stage), hit=/; s/^  tv = s2$/  tv = s3/; s/^  pa = x2$/  pa = x3/; s/^  reg s2:Bool = false$/  reg s2:Bool = false\n  reg s3:Bool = false\n  reg x3:U4 = 0/; s/^  s2 = s1$/  s3 = s2\n  x3 = x2\n  s2 = s1/' >"$W/early3.prp"
verify early3 10 early3.prp
row token.ld.join.resp REFUTED-cex
row ensures.translate PROVEN

# ── a forked token with lanes: two loads a cycle, each with its translation ─
cat >"$W/wload.prp" <<'EOF'
pub mod wload(rv:[2]Bool, va:[2]U4) -> (done:[2]Bool@[], rd:[2]U4@[], tv:[2]Bool@[], pa:[2]U4@[])
  token ld(req=(valid=rv, data=va, lanes=2), resp=(valid=done, data=rd, lanes=2, join=tlb), pair=stage)
  token tlb(req=(fork=ld.req), hit=(valid=tv, data=pa, lanes=2), pair=stage)
  requires(!rv[1] or rv[0], "packed")
  ensures[tlb](pa == va ^ 8, "translate")
  ensures[ld](rd == va ^ 8, "load")
{
  reg s1:[2]Bool = false
  reg x1:[2]U4 = 0
  done = s1
  tv = s1
  pa = x1
  rd = x1
  for j in 0..<2 {
    s1[j] = rv[j]
    x1[j] = va[j] ^ 8
  }
}
EOF
verify wload 0 wload.prp
for g in token.ld.join.resp token.tlb.stage.hit ensures.translate ensures.load; do row $g PROVEN; done
# the translations take one more cycle, and the loads do not wait for them
perl -pe 's/\bwload\b/wearly/g' "$W/wload.prp" | sed -e 's/req=(fork=ld.req), hit=/req=(fork=ld.req), look=(lanes=2), hit=/; s/^  tv = s1$/  tv = s2/; s/^  pa = x1$/  pa = x2/; s/^  reg x1:\[2\]U4 = 0$/  reg x1:[2]U4 = 0\n  reg s2:[2]Bool = false\n  reg x2:[2]U4 = 0/; s/^    s1\[j\] = rv\[j\]$/    s2[j] = s1[j]\n    x2[j] = x1[j]\n    s1[j] = rv[j]/' >"$W/wearly.prp"
verify wearly 10 wearly.prp
row token.ld.join.resp REFUTED-cex

echo "PASS"
