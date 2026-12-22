#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Goals of the formal contracts (docs pyrope/16-formal_contracts), as
# `lhd formal verify` generates them (inou/prp/prp2lnast_goals.cpp):
#   * each movement rule (stage, order, tag) proves on a correct design and is
#     REFUTED on a broken copy, under the name `token.<t>.<rule>`;
#   * a claim about a token reads what the token carried from earlier points;
#   * `requires` is a disclosed constraint at the verified top and an
#     obligation of the caller at an instance;
#   * a `formal` block about a lambda with a contract is a set of helper facts;
#   * `serves` and `uses` split a protocol between its two sides;
#   * what is not supported is an OPEN goal, never counted as proven.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_contracts_$$}"
mkdir -p "$W"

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
ROOT="$PWD"

# ── stage: two stages that stall and can be killed ──────────────────────────
stages() {  # <name> <when stage 1 loads its payload>
  cat >"$W/$1.prp" <<EOF
pub mod $1(go:Bool, a:U8, hold:Bool, kill:Bool) -> (o:U8@[], done:Bool@[])
  token t(s0=(valid=go, retry=hold and v1, data=a), s1=(valid=v1, retry=hold, drop=kill), s2=(valid=v2, data=o), pair=stage)
  ensures[t](o == a, "payload")
{
  reg v1:Bool:[ordering="old"] = false
  reg x1:U8@[t.s1]:[ordering="old"] = nil
  reg v2:Bool = false
  reg x2:U8@[t.s2] = nil
  assert[t](x1 == a, "carry")
  o = x2
  done = v2
  v2 = v1 and !hold and !kill
  x2 = x1
  if !(hold and v1) or kill { v1 = go and !(hold and v1) }
  if $2 { x1 = a }
}
EOF
}
stages stg '!(hold and v1)'
verify stg 0 stg.prp
for g in token.t.stage.s1 token.t.stage.s2 token.t.overwritten.s1 assert.carry ensures.payload; do row $g PROVEN-full; done
stages stg_bad true  # a stalled stage takes the payload of the next token
verify stg_bad 10 stg_bad.prp
row assert.carry REFUTED-cex
row token.t.stage.s1 PROVEN

# ── order: a two-entry queue, with helper facts ─────────────────────────────
fifo() {  # <name> <condition to accept>
  cat >"$W/$1.prp" <<EOF
pub mod $1(offer:Bool, x:U4, take:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items::[max=2](enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order)
  ensures[items](head == x, "order")
  ensures(avail == (items.len() != 0), "avail")
{
  reg n:U2:[ordering="old"] = 0
  reg e0:U4:[ordering="old"] = nil
  reg e1:U4:[ordering="old"] = nil
  space = $2
  avail = n != 0
  head = e0
  const pop = take and avail
  const push = offer and space
  const m = if pop { (n - 1)#[0..<2] } else { n }
  if pop { e0 = e1 }
  if push { if m == 0 { e0 = x } else { e1 = x } }
  n = if push { (m + 1)#[0..<2] } else { m }
}
EOF
}
fifo ff 'n < 2'
cat >"$W/ff.verify.prp" <<'EOF'
const dut = import("ff.ff")
formal ff.storage {
  mut q = dut
  assume(q.n == q.items.len(), "count")
  for i in 0..<2 {
    assume(i < q.items.len() implies (if i == 0 { q.e0 } else { q.e1 }) == q.items[i], "slot")
  }
}
EOF
verify ff 0 ff.prp ff.verify.prp
for g in ensures.order ensures.avail token.items.order token.items.capacity count slot; do row $g PROVEN-full; done
fifo ff_bad 'true'
verify ff_bad 10 ff_bad.prp
row token.items.capacity REFUTED-cex

# ── tag: answers in any order; one arbitrary tag stands for all of them ─────
tags() {  # <name> <what tag 3 stores>
  cat >"$W/$1.prp" <<EOF
pub mod $1(rv:Bool, rt:U2, rd:U8, av:Bool, at:U2) -> (free:Bool@[], od:U8@[])
  token m(req=(valid=rv, retry=!free, tag=rt, data=rd), rsp=(valid=av, tag=at, data=od), pair=tag)
  ensures[m](od == rd, "data")
  ensures(free == !(rt in m), "free")
{
  reg busy:U4:[ordering="old"] = 0
  reg m0:U8:[ordering="old"] = nil
  reg m1:U8:[ordering="old"] = nil
  reg m2:U8:[ordering="old"] = nil
  reg m3:U8:[ordering="old"] = nil
  free = busy#[rt] == 0
  od = if busy#[at] == 0 { rd } else { match at { == 0 { m0 } == 1 { m1 } == 2 { m2 } else { m3 } } }
  if av { busy#[at] = 0 }
  if rv and free and !(av and at == rt) {
    busy#[rt] = 1
    match rt { == 0 { m0 = rd } == 1 { m1 = rd } == 2 { m2 = rd } else { m3 = $2 } }
  }
}
EOF
}
tags tg rd
verify tg 0 tg.prp
row ensures.data PROVEN
row ensures.free PROVEN
row token.m.tag.rsp UNCHECKED  # the answers come from outside
tags tg_bad 5
verify tg_bad 10 tg_bad.prp
row ensures.data REFUTED-cex

# ── requires: a constraint at the top, an obligation at an instance ─────────
cat >"$W/half.prp" <<'EOF'
pub mod half(a:U8) -> (o:U8@[])
  requires(a < 200, "small")
  ensures(o < 100, "half")
{
  o = a >> 1
}
EOF
for v in "half_ok:100" "half_bad:255"; do
  cat >"$W/${v%%:*}.prp" <<EOF
const half = import("half.half")
pub mod ${v%%:*}(a:U8) -> (o:U8@[]) {
  o = half(a=if a > ${v##*:} { 100 } else { a })
}
EOF
done
verify half 0 half.prp
row requires.small UNCHECKED
row ensures.half PROVEN-full
verify half_ok 0 half_ok.prp
row requires.small PROVEN-full
row ensures.half PROVEN-full
verify half_bad 10 half_bad.prp
row requires.small REFUTED-cex

# ── protocol: a relay serves one side and uses the other ────────────────────
cat >"$W/Link.prp" <<'EOF'
pub comb len(size:U2) -> (n:U4) { n = 1 << size }

pub protocol link(a) -> (d)
  token tx(req=(port=a), resp=(port=d, beats=len(size=d.size)), pair=tag)
  requires[tx](a.size < 3, "size")
  ensures[tx](d.size == a.size, "echo")
EOF
relay() {  # <name> <size sent on>
  cat >"$W/$1.prp" <<EOF
const link = import("Link.link")
pub mod $1(av:Bool, a:(size:U2, id:U1), br:Bool, ev:Bool, e:(size:U2, id:U1)) -> (ar:Bool@[], bv:Bool@[], b:(size:U2, id:U1)@[], dv:Bool@[], d:(size:U2, id:U1)@[])
  serves up = link(a=(valid=av, retry=!ar, tag=a.id, data=a), d=(valid=dv, tag=d.id, data=d))
  uses down = link(a=(valid=bv, retry=!br, tag=b.id, data=b), d=(valid=ev, tag=e.id, data=e))
  ensures((1 in up.tx) == (1 in down.tx), "same")
{
  ar = br
  bv = av
  b.size = $2
  b.id = a.id
  dv = ev
  d = e
}
EOF
}
relay relay 'a.size'
verify relay 0 relay.prp
row requires.up.size UNCHECKED
row ensures.up.echo PROVEN
row requires.down.size PROVEN
row ensures.down.echo UNCHECKED
row ensures.same PROVEN
row token.down.tx.tag_reuse.resp PROVEN
relay relay_bad '1'
verify relay_bad 10 relay_bad.prp
row ensures.up.echo REFUTED-cex

# ── an unsupported goal is open, and an unhomed operand is an error ─────────
cat >"$W/opened.prp" <<'EOF'
pub mod opened(v:Bool, k:Bool, last:Bool, a:U8) -> (o:U8@[])
  token t(p=(valid=v, data=a, beats=last), q=(valid=w), pair=order, kill=k)
  ensures(o == r, "plain")
{
  reg w:Bool = false
  reg r:U8:[ordering="old"] = 0
  o = r
  w = v and !k
  r = a
}
EOF
verify opened 0 opened.prp
grep -q 'contract-goal-open.*open goal: `opened.token.t' "$OUT" || fail "an unsupported token must be reported as open: $(cat "$OUT")"
row ensures.plain PROVEN-full
sed -e 's/opened/unhomed/; s/, beats=last//; s/pair=order, kill=k/pair=stage/; s/^  o = r$/  const x = r + 1\n  assert[t](a == x)\n  o = r/' "$W/opened.prp" | sed 's/\\n/\'$'\n''/g' >"$W/unhomed.prp"
verify unhomed 6 unhomed.prp
grep -q 'claim-home' "$OUT" || fail "an operand with no home must be an error: $(cat "$OUT")"

echo "PASS"
