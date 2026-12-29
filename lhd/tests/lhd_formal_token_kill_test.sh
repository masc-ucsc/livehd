#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Tokens by identity and age (inou/prp/prp2lnast_goals.cpp), where a `kill`
# takes a token only with every younger one:
#   * an `order` hop counts its tokens and the ones a kill takes (the youngest);
#     a FIFO flushed whole, and one flushed but for its oldest token, prove, and
#     copies that keep a killed token are REFUTED;
#   * an `order` hop after a `tag` hop keeps a map by tag, each token with its
#     age (no queue of 8): a reorder buffer of 8 entries proves, and copies that
#     retire too early or give a tag still held are REFUTED;
#   * each token's status (unborn, live, delivered, cancelled) only moves forward.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_kill_$$}"
mkdir -p "$W"
ROOT="$PWD"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <top> <rc> <bound> <files...>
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
# bad <good> <new name> <sed edit>
bad() {
  perl -pe "s/\b$1\b/$2/g" "$W/$1.prp" >"$W/$2.same" # not sed: the one of macOS has no \b
  sed -e "$3" "$W/$2.same" >"$W/$2.prp"
  cmp -s "$W/$2.same" "$W/$2.prp" && fail "$2: the edit changes nothing"
  return 0
}

# ── a FIFO whose flush kills every token ────────────────────────────────────
cat >"$W/flushall.prp" <<'EOF'
pub mod flushall(offer:Bool, x:U4, take:Bool, flush:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items(enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order, kill=flush)
  ensures[items](head == x, "data")
{
  reg mem:[4]U4 = 0
  reg rd:U2 = 0
  reg wr:U2 = 0
  reg n:U3 = 0
  space = n < 4
  avail = n != 0
  head = mem[rd]
  const pop = take and avail
  const push = offer and space
  if flush {
    n = 0
    rd = wr
  } else {
    if push {
      mem[wr] = x
      wrap wr += 1
    }
    if pop { wrap rd += 1 }
    if push and !pop { wrap n += 1 } elif pop and !push { wrap n -= 1 }
  }
}
EOF
verify flushall 0 5 flushall.prp
for g in token.items.order token.items.capacity ensures.data; do row $g PROVEN; done
bad flushall flushkeep 's/^    n = 0$/    n = if n != 0 { 1 } else { 0 }/'
verify flushkeep 10 5 flushkeep.prp
row token.items.order REFUTED-cex

# ── a flush that kills the tokens younger than the one at `deq` ─────────────
cat >"$W/flushold.prp" <<'EOF'
pub mod flushold(offer:Bool, x:U4, take:Bool, flush:Bool) -> (space:Bool@[], head:U4@[], avail:Bool@[])
  token items(enq=(valid=offer, retry=!space, data=x), deq=(valid=avail, retry=!take, data=head), pair=order, kill=flush and self.after(deq))
  ensures[items](head == x, "data")
{
  reg mem:[4]U4 = 0
  reg rd:U2 = 0
  reg wr:U2 = 0
  reg n:U3 = 0
  space = n < 4
  avail = n != 0
  head = mem[rd]
  const pop = take and avail
  const push = offer and space and !(flush and avail)
  if flush and avail {
    if pop {
      n = 0
      wrap rd += 1
      wr = rd
    } else {
      n = 1
      wrap wr = rd + 1
    }
  } else {
    if push {
      mem[wr] = x
      wrap wr += 1
    }
    if pop { wrap rd += 1 }
    if push and !pop { wrap n += 1 } elif pop and !push { wrap n -= 1 }
  }
}
EOF
verify flushold 0 5 flushold.prp
for g in token.items.order token.items.capacity ensures.data; do row $g PROVEN; done
bad flushold flushtwo 's/^      n = 1$/      n = if n > 1 { 2 } else { n }/; s/^      wrap wr = rd + 1$/      wrap wr = rd + n/'
verify flushtwo 10 5 flushtwo.prp
row token.items.order REFUTED-cex

# ── reorder buffers: a map by tag, each token with its age ──────────────────
# rob <name> <entries> <tag bits>
rob() {
  local n=$2 b=$3
  cat >"$W/$1.prp" <<EOF
pub mod $1(dv:Bool, dpc:U4, wv:Bool, wt:U$b, wmis:Bool) -> (stall:Bool@[], rv:Bool@[], rpc:U4@[]) {
  reg head:U$b = 0
  reg tail:U$b = 0
  reg n:U$((b + 1)) = 0
  reg fin:U$n = 0
  reg inrob:U$n = 0
  reg pc:[$n]U4 = 0
  const wok = wv and inrob#[wt] != 0 and fin#[wt] == 0
  const mis = wok and wmis
  stall = n == $n or mis
  rv = n != 0 and fin#[head] != 0
  rpc = pc[head]
  token i(
    dec = (valid=dv, retry=stall, tag=tail, data=dpc),
    done = (valid=wok, pair=tag, tag=wt),
    ret = (valid=rv, pair=order, data=rpc),
    kill = mis and self.after(done),
  )
  assert[i](rpc == dpc, "program_order")
  const age_w = (wt - head)#[0..<$b]
  if wok { fin#[wt] = 1 }
  mut left:U$((b + 1)) = n
  if mis { left = age_w + 1 }
  mut keep:U$n = inrob
  for k in 0..<$n {
    if (k - head)#[0..<$b] >= left { keep#[k] = 0 }
  }
  inrob = keep
  if mis { wrap tail = head + left }
  if rv {
    inrob#[head] = 0
    wrap head += 1
    wrap left -= 1
  }
  if dv and !stall {
    pc[tail] = dpc
    inrob#[tail] = 1
    fin#[tail] = 0
    wrap tail += 1
    wrap left += 1
  }
  n = left
}
EOF
}
rob rob8 8 3
verify rob8 0 6 rob8.prp
for g in token.i.program_order.ret token.i.order.ret token.i.tag_reuse.ret token.i.status assert.program_order; do row $g PROVEN; done
rob rob2 2 1
verify rob2 0 6 rob2.prp
for g in token.i.program_order.ret token.i.tag_reuse.ret token.i.status assert.program_order; do row $g PROVEN; done
bad rob2 early2 's/rv = n != 0 and fin#\[head\] != 0/rv = n != 0/'
verify early2 10 6 early2.prp
row token.i.program_order.ret REFUTED-cex
bad rob2 reuse2 's/stall = n == 2 or mis/stall = n == 3 or mis/'
verify reuse2 10 6 reuse2.prp
row token.i.tag_reuse.ret REFUTED-cex

echo "PASS"
