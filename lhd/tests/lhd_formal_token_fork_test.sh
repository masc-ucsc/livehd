#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Tokens by identity (inou/prp/prp2lnast_goals.cpp): a token that counts has
# an allocation number, and
#   * a point with `lanes=N` holds up to N tokens in one cycle: a 2-wide pipe
#     proves, and one that swaps its lanes or fills lane 1 first is REFUTED;
#   * `fork=t.p` starts a child token at a point of its parent and `join=(..)`
#     makes the parent wait for its children: a load split into a translation
#     and a cache lookup proves, and one that answers before the lookup is back
#     is REFUTED on `join`.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_fork_$$}"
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

# ── two lanes ───────────────────────────────────────────────────────────────
cat >"$W/wide.prp" <<'EOF'
pub mod wide(v:[2]Bool, a:[2]U4, stall:Bool) -> (ov:[2]Bool@[], o:[2]U4@[])
  token op(
    fetch = (valid=v, retry=[stall, stall], data=a, lanes=2),
    exec  = (valid=ov, data=o, lanes=2),
    pair  = order,
  )
  requires(!v[1] or v[0], "packed")
  ensures[op](o == a ^ 1, "flip")
{
  reg v1:[2]Bool = false
  reg a1:[2]U4 = 0
  ov = v1
  o = [a1[0] ^ 1, a1[1] ^ 1]
  for j in 0..<2 {
    v1[j] = v[j] and !stall
    if !stall { a1[j] = a[j] }
  }
}
EOF
verify wide 0 wide.prp
for g in token.op.order token.op.lanes.exec token.op.capacity ensures.flip; do row $g PROVEN; done
bad wide swapped 's/o = \[a1\[0\] ^ 1, a1\[1\] ^ 1\]/o = [a1[1] ^ 1, a1[0] ^ 1]/'
verify swapped 10 swapped.prp
row ensures.flip REFUTED-cex
bad wide lane1 's/^  ov = v1$/  ov[0] = v1[1]\n  ov[1] = v1[0]/'
verify lane1 10 lane1.prp
row token.op.lanes.exec REFUTED-cex

# ── fork and join ───────────────────────────────────────────────────────────
cat >"$W/load.prp" <<'EOF'
pub mod load(rv:Bool, va:U4) -> (busy:Bool@[], done:Bool@[], rd:U4@[], tv:Bool@[], pa:U4@[], wv:Bool@[], w:U4@[])
  token ld(req=(valid=rv, retry=busy, data=va), resp=(valid=done, data=rd, join=(tlb, way)), pair=order)
  token tlb(req=(fork=ld.req), hit=(valid=tv, data=pa), pair=order)
  token way(req=(fork=ld.req), hit=(valid=wv, data=w), pair=order)
  ensures[tlb](pa == va ^ 8, "translate")
  ensures[way](w == va & 3, "lookup")
  ensures[ld](rd == (va ^ 8) ^ (va & 3), "load")
{
  reg inflight:Bool = false
  reg t1:Bool = false
  reg tpa:U4 = 0
  reg c1:Bool = false
  reg c2:Bool = false
  reg cva1:U4 = 0
  reg cw2:U4 = 0
  busy = inflight
  tv = t1
  pa = tpa
  wv = c2
  w = cw2
  done = c2
  rd = tpa ^ cw2
  const go = rv and !inflight
  if go { inflight = true } elif done { inflight = false }
  t1 = go
  if go { tpa = va ^ 8 }
  c2 = c1
  cw2 = cva1 & 3
  c1 = go
  if go { cva1 = va }
}
EOF
verify load 0 load.prp
for g in token.ld.join.resp token.ld.order token.tlb.order token.way.order ensures.translate ensures.lookup ensures.load; do row $g PROVEN; done
bad load early 's/done = c2/done = t1/'
verify early 10 early.prp
row token.ld.join.resp REFUTED-cex
bad load twice 's/wv = c2/wv = c2 or t1/'
verify twice 10 twice.prp
row token.way.order REFUTED-cex

echo "PASS"
