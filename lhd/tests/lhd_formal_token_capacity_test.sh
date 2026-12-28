#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `capacity` without `max` and without helper facts (inou/prp/prp2lnast_goals.cpp):
# the goals mode proposes `candidate.` facts, the tokens in a hop against one
# register of the design or a sum of its valid bits, and the solver keeps the
# ones it proves for every cycle:
#   * FIFOs of 16, 64 and 128 entries prove `order` and `capacity` on every cycle;
#   * a load that forks two lookups, and a 2-wide pipe, do too;
#   * a design no candidate fits still passes (the candidates are dropped, and
#     the summary counts them apart from refuted assumes);
#   * a FIFO deeper than its `max` still refutes `capacity`.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_capacity_$$}"
mkdir -p "$W"
ROOT="$PWD"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <top> <rc> <bound> <args...>
verify() {
  local top="$1" want="$2" bound="$3"
  shift 3
  OUT="$W/$top.out"
  (cd "$W" && "$ROOT/$LHD" formal verify "$@" --top "$top" --set formal.bound="$bound" --workdir "w_$top") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$top: rc=$rc, expected $want: $(cat "$OUT")"
}
# row <goal> <verdict>: every row of the goal has the verdict
row() {
  grep -F "\"'$1'\"" "$OUT" | grep -E '^  (assert|assume)' >"$W/rows" || fail "no goal '$1': $(cat "$OUT")"
  if grep -qv -- "$2" "$W/rows"; then fail "goal '$1' is not $2: $(cat "$W/rows")"; fi
}
# kept <prefix>: some candidate fact with this prefix is proven for every cycle
kept() {
  grep -E '^  assume' "$OUT" | grep -F "'candidate.$1." | grep -q PROVEN-full || fail "no candidate.$1 proven: $(cat "$OUT")"
}

# fifo <name> <entries> <pointer bits> [<max>]: a FIFO in a memory
fifo() {
  local max=""
  [ $# -ge 4 ] && max="::[max=$4]"
  cat >"$W/$1.prp" <<EOF
pub mod $1(offer:Bool, x:U4, take:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items$max(enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order)
  ensures[items](head == x, "data")
{
  reg mem:[$2]U4:[ordering="old"] = 0
  reg rd:U$3:[ordering="old"] = 0
  reg wr:U$3:[ordering="old"] = 0
  reg n:U$(($3 + 1)):[ordering="old"] = 0
  space = n < $2
  avail = n != 0
  head = mem[rd]
  const pop = take and avail
  const push = offer and space
  if push {
    mem[wr] = x
    wrap wr += 1
  }
  if pop { wrap rd += 1 }
  if push and !pop { wrap n += 1 } elif pop and !push { wrap n -= 1 }
}
EOF
}

for d in 16:4 64:6 128:7; do
  name="fifo${d%%:*}"
  fifo "$name" "${d%%:*}" "${d##*:}"
  verify "$name" 0 4 "$name.prp" --set "formal.goal=$name.token.*"
  for g in token.items.order token.items.capacity; do row $g PROVEN-full; done
  kept token.items.deq
done

# ── a load that forks two lookups ───────────────────────────────────────────
cat >"$W/load.prp" <<'EOF'
pub mod load(rv:Bool, va:U4) -> (busy:Bool@[], done:Bool@[], rd:U4@[], tv:Bool@[], pa:U4@[], wv:Bool@[], w:U4@[])
  token ld(req=(valid=rv, retry=busy, data=va), resp=(valid=done, data=rd, join=(tlb, way)), pair=order)
  token tlb(req=(fork=ld.req), hit=(valid=tv, data=pa), pair=order)
  token way(req=(fork=ld.req), hit=(valid=wv, data=w), pair=order)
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
verify load 0 4 load.prp
for g in token.ld.capacity token.tlb.capacity token.way.capacity; do row $g PROVEN-full; done

# ── a 2-wide pipe ───────────────────────────────────────────────────────────
cat >"$W/wide.prp" <<'EOF'
pub mod wide(v:[2]Bool, a:[2]U4, stall:Bool) -> (ov:[2]Bool@[], o:[2]U4@[])
  token op(fetch=(valid=v, retry=[stall, stall], data=a, lanes=2), exec=(valid=ov, data=o, lanes=2), pair=order)
  requires(!v[1] or v[0], "packed")
{
  reg v1:[2]Bool = false
  reg a1:[2]U4 = 0
  ov = v1
  o = a1
  for j in 0..<2 {
    v1[j] = v[j] and !stall
    if !stall { a1[j] = a[j] }
  }
}
EOF
verify wide 0 4 wide.prp
row token.op.capacity PROVEN-full

# ── the count kept by two pointers: their difference fits ───────────────────
cat >"$W/ptrs.prp" <<'EOF'
pub mod ptrs(offer:Bool, x:U4, take:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items(enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order)
{
  reg mem:[4]U4 = 0
  reg rd:U3 = 0
  reg wr:U3 = 0
  space = (wr - rd)#[0..<3] < 4
  avail = wr != rd
  head = mem[rd#[0..<2]]
  if offer and space {
    mem[wr#[0..<2]] = x
    wrap wr += 1
  }
  if take and avail { wrap rd += 1 }
}
EOF
verify ptrs 0 4 ptrs.prp
for g in token.items.order token.items.capacity; do row $g PROVEN-full; done

# ── no candidate fits (a count in a thermometer code): the run still passes ─
cat >"$W/therm.prp" <<'EOF'
pub mod therm(offer:Bool, x:U4, take:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items(enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order)
{
  reg e0:U4 = 0
  reg e1:U4 = 0
  reg occ:U2 = 0
  space = occ#[1] == 0
  avail = occ#[0] == 1
  head = e0
  const pop = take and avail
  const push = offer and space
  if pop {
    e0 = e1
    occ = (occ >> 1)#[0..<2]
  }
  if push {
    if occ#[0] == 0 { e0 = x } else { e1 = x }
    occ = ((occ << 1) | 1)#[0..<2]
  }
}
EOF
verify therm 0 4 therm.prp
row token.items.order PROVEN
grep -qE '^  assumes .* 0 refuted, .* proposed and dropped\)' "$OUT" || fail "therm: dropped facts are not counted apart: $(grep '^  assumes' "$OUT")"

# ── `max` is still a claim ──────────────────────────────────────────────────
fifo small 16 4 8
verify small 10 12 small.prp --set "formal.goal=small.token.items.capacity"
row token.items.capacity REFUTED-cex

echo "PASS"
