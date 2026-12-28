#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# An `order` hop counts its tokens and follows one arbitrary token
# (inou/prp/prp2lnast_goals.cpp), so a goal holds however many tokens are in
# flight:
#   * FIFOs of 16, 64 and 128 entries pass `order` and `capacity` on every
#     cycle (a queue model of 8 entries refuted `capacity`);
#   * `::[max=N]` is a claim: a FIFO deeper than N refutes it;
#   * a FIFO that drops, repeats or reorders a token is REFUTED on its claim;
#   * with helper facts about the followed token, the goals are proven for
#     every cycle.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_count_$$}"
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

# counting <name> <entries>: helper facts that tie the FIFO's count to the model
counting() {
  cat >"$W/$1.verify.prp" <<EOF
const dut = import("$1.$1")
formal $1.count {
  mut q = dut
  assume(q.n == q.items.len(), "count")
  assume(q.n <= $2, "most")
}
EOF
}

# ── deep FIFOs: no queue to overflow ────────────────────────────────────────
# A queue model of 8 entries refuted `capacity` on each of them; with the count
# tied to the model, `order` and `capacity` now hold on every cycle.
# (The claim is checked to 4 cycles on 16 and 64 entries; 128 keeps the token goals.)
for d in 16:4 64:6 128:7; do
  name="fifo${d%%:*}"
  fifo "$name" "${d%%:*}" "${d##*:}"
  counting "$name" "${d%%:*}"
  goals=()
  [ "${d%%:*}" = 128 ] && goals=(--set "formal.goal=$name.token.*")
  verify "$name" 0 4 "$name.prp" "$name.verify.prp" ${goals[@]+"${goals[@]}"}
  for g in token.items.order token.items.capacity count most; do row $g PROVEN-full; done
  [ "${d%%:*}" = 128 ] || row ensures.data PROVEN
done

# ── `max` is a claim about the design ───────────────────────────────────────
fifo small 16 4 8
verify small 10 12 small.prp --set "formal.goal=small.token.items.capacity"
row token.items.capacity REFUTED-cex
fifo exact 16 4 16
counting exact 16
verify exact 0 4 exact.prp exact.verify.prp --set "formal.goal=exact.token.*"
row token.items.capacity PROVEN-full
fifo large 128 7 128
counting large 128
verify large 0 4 large.prp large.verify.prp --set "formal.goal=large.token.*"
row token.items.capacity PROVEN-full

# ── a token dropped, repeated or reordered ──────────────────────────────────
# bad <good> <new name> <sed edit>
bad() {
  perl -pe "s/\b$1\b/$2/g" "$W/$1.prp" >"$W/$2.same" # not sed: the one of macOS has no \b
  sed -e "$3" "$W/$2.same" >"$W/$2.prp"
  cmp -s "$W/$2.same" "$W/$2.prp" && fail "$2: the edit changes nothing"
  return 0
}
bad fifo16 dropped 's/if pop { wrap rd += 1 }/if pop { wrap rd += if n == 2 { 2 } else { 1 } }/'
bad fifo16 repeated 's/if pop { wrap rd += 1 }/if pop and n != 2 { wrap rd += 1 }/'
bad fifo16 reordered 's/head = mem\[rd\]/head = if n == 2 { mem[(rd + 1)#[0..<4]] } else { mem[rd] }/; s/if pop { wrap rd += 1 }/if pop and n == 2 { mem[(rd + 1)#[0..<4]] = mem[rd] }\n  if pop { wrap rd += 1 }/'
for m in dropped repeated reordered; do
  verify "$m" 10 4 "$m.prp"
  row ensures.data REFUTED-cex
done

# ── every cycle: helper facts about the followed token ──────────────────────
# `q.items[i]` is the followed token's entry when it is the i-th oldest.
fifo quad 4 2
cat >"$W/quad.verify.prp" <<'EOF'
const dut = import("quad.quad")
formal quad.storage {
  mut q = dut
  assume(q.n == q.items.len(), "count")
  assume(q.n <= 4, "most")
  assume(q.wr == (q.rd + q.n)#[0..<2], "ptr")
  for i in 0..<4 {
    assume(i < q.items.len() implies q.mem[(q.rd + i)#[0..<2]] == q.items[i], "slot")
  }
}
EOF
verify quad 0 4 quad.prp quad.verify.prp
for g in token.items.order token.items.capacity ensures.data count most ptr slot; do row $g PROVEN-full; done

echo "PASS"
