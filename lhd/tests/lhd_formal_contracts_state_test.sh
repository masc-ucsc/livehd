#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Goals of the formal contracts (docs pyrope/16-formal_contracts), second part.
# Each design proves, and a copy with one line changed is REFUTED on the goal
# that names the mistake:
#   * a claim that reads state sees it as the token that writes last left it
#     (bypasses, late writes, the debug model of a child);
#   * `kill` takes the younger tokens away, and an `order` hop after a `tag`
#     hop restores program order;
#   * a clause of a `pipe` relates the operands and the result of one call;
#   * a fluid port is a point, and the unit owes its own side of the handshake;
#   * a value with a home does not take data of another stage.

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
  (cd "$W" && "$ROOT/$LHD" formal verify "$@" --top "$top" --set formal.bound="${BOUND:-4}" --workdir "w_$top") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$top: rc=$rc, expected $want: $(cat "$OUT")"
}
# row <goal> <verdict>: every row of the goal has the verdict
row() {
  grep -F "\"'$1'\"" "$OUT" | grep -E '^  (assert|assume)' >"$W/rows" || fail "no goal '$1': $(cat "$OUT")"
  if grep -qv -- "$2" "$W/rows"; then fail "goal '$1' is not $2: $(cat "$W/rows")"; fi
}
ROOT="$PWD"

# bad <good> <new name> <sed edit>
bad() {
  sed -e "s/$1/$2/; $3" "$W/$1.prp" >"$W/$2.prp"
  cmp -s <(sed "s/$1/$2/" "$W/$1.prp") "$W/$2.prp" && fail "$2: the edit changes nothing"
}

# ── a bypass over state ─────────────────────────────────────────────────────
cat >"$W/bypass.prp" <<'EOF'
pub mod bypass(go:Bool, addr:U3, inc:U8, wait:Bool) -> (sum:U8@[], done:Bool@[]) {
  reg rf:[8]U8 = 0
  reg busy:Bool = false
  token op(
    rd = (valid=go,   retry=wait, data=(addr, inc)),
    ex = (valid=busy, retry=wait, data=sum),
    pair = stage,
  )
  reg addr1:U3@[op.ex] = 0
  reg old1:U8@[op.ex] = 0
  reg inc1:U8@[op.ex] = 0
  mut nxt:U8 = 0
  wrap nxt = old1 + inc1
  const old@[op.rd] ensures[op](self == rf[addr]) = if busy and addr1 == addr { nxt } else { rf[addr] }
  sum  = nxt
  done = busy and not wait
  if not wait {
    if busy { rf[addr1] = nxt }
  }
  if not wait {
    busy  = go
    addr1 = addr
    old1  = old
    inc1  = inc
  }
}
EOF
verify bypass 0 bypass.prp
row ensures.old PROVEN
row ensures.old.writer PROVEN
bad bypass no_bypass 's/= if busy and addr1 == addr { nxt } else { rf\[addr\] }/= rf[addr]/'
verify no_bypass 10 no_bypass.prp
row ensures.old REFUTED-cex
bad bypass wrong_bypass 's/{ nxt } else/{ inc1 } else/'
verify wrong_bypass 10 wrong_bypass.prp
row ensures.old REFUTED-cex

# ── a late write by tag, and the model of the register file ─────────────────
cat >"$W/late_w.prp" <<'EOF'
mod rfile(we:Bool, wa:U2, wd:U4, ra:[2]U2) -> (q0:U4@[0], q1:U4@[0], reg regs:[4]U4@[0]:[debug] = 0) {
  q0 = if we and wa == ra[0] { wd } else { regs[ra[0]] }
  q1 = if we and wa == ra[1] { wd } else { regs[ra[1]] }
  if we { regs[wa] = wd }
}
pub mod late_w(go:Bool, slow:Bool, r0:U2, r1:U2, rd:U2, imm:U4, lv:Bool, lt:U2, ld:U4) -> (z:U4@[], stall:Bool@[]) {
  reg v1:Bool = false
  reg v2:Bool = false
  reg pend:U4 = 0
  reg slow2:Bool = false
  const late = lv and pend#[lt] != 0 and !(v2 and !slow2)
  token i(
    id = (valid=go, retry=stall, data=(r0, r1, rd, imm, slow)),
    ex = (valid=v1, drop=false),
    wb = (valid=v2, tag=rd2, data=(d2, slow2)),
    late = (valid=late, tag=lt, pair=tag, when=slow2, data=ld),
    pair = stage,
  )
  reg rd1:U2@[i.ex] = 0
  reg rd2:U2@[i.wb] = 0
  reg slow1:Bool@[i.ex] = false
  reg imm1:U4@[i.ex] = 0
  reg d2:U4@[i.wb] = 0
  const ra:[2]U2@[i.id] = [r0, r1]
  mut d1:U4 = 0
  reg o1:U4@[i.ex] = 0
  wrap d1 = o1 + imm1
  const we = (v2 and !slow2 and !late) or late
  const f = rfile(we, wa=if late { lt } else { rd2 }, wd=if late { ld } else { d2 }, ra)
  const raw:[2]U4 = [f.q0, f.q1]
  mut ops:[2]U4 = [0, 0]
  for k in 0..<2 {
    const op:U4@[i.id] ensures[i](self == f.regs[ra[k]]) =
      if v1 and rd1 == ra[k] { d1 } elif v2 and rd2 == ra[k] { d2 } else { raw[k] }
    ops[k] = op
  }
  const busyreg = pend#[r0] != 0 or pend#[r1] != 0 or pend#[rd] != 0
  stall = busyreg or (v1 and slow1) or (v2 and slow2) or lv
  z = d2
  if late { pend#[lt] = 0 }
  if v2 and slow2 { pend#[rd2] = 1 }
  v2 = v1
  rd2 = rd1
  slow2 = slow1
  d2 = d1
  v1 = go and !stall
  rd1 = rd
  slow1 = slow
  imm1 = imm
  wrap o1 = ops[0] + ops[1]
}
EOF
BOUND=6 verify late_w 0 late_w.prp
row ensures.op PROVEN
row ensures.op.late PROVEN
bad late_w no_score 's/ or pend#\[r1\] != 0//'
BOUND=6 verify no_score 10 no_score.prp
row ensures.op REFUTED-cex
bad late_w reuse 's/ or pend#\[rd\] != 0//'
BOUND=6 verify reuse 10 reuse.prp
row token.i.tag_reuse.late REFUTED-cex

# ── kill and program order: a reorder buffer ────────────────────────────────
cat >"$W/rob.prp" <<'EOF'
pub mod rob(dv:Bool, dbr:Bool, dpc:U4, wv:Bool, wt:U2, wmis:Bool) -> (stall:Bool@[], rv:Bool@[], rpc:U4@[]) {
  reg head:U2 = 0
  reg tail:U2 = 0
  reg n:U3 = 0
  reg fin:U4 = 0
  reg inrob:U4 = 0
  reg pc:[4]U4 = 0
  const wok = wv and inrob#[wt] != 0 and fin#[wt] == 0
  const mis = wok and wmis
  stall = n == 4 or mis
  rv = n != 0 and fin#[head] != 0
  rpc = pc[head]
  token i::[max=4](
    dec = (valid=dv, retry=stall, tag=tail, data=dpc),
    done = (valid=wok, pair=tag, tag=wt),
    ret = (valid=rv, pair=order, data=rpc),
    kill = mis and self.after(done),
  )
  assert[i](rpc == dpc, "program_order")
  // what a squash leaves
  const age_w = (wt - head)#[0..<2]
  if wok { fin#[wt] = 1 }
  mut left:U3 = n
  if mis { left = age_w + 1 }
  mut keep:U4 = inrob
  for k in 0..<4 {
    if (k - head)#[0..<2] >= left { keep#[k] = 0 }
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
verify rob 0 rob.prp
row token.i.program_order.ret PROVEN
row assert.program_order PROVEN
bad rob squash 's/age_w + 1/age_w + 2/'
BOUND=6 verify squash 10 squash.prp
row token.i.tag.done REFUTED-cex
bad rob early 's/rv = n != 0 and fin#\[head\] != 0/rv = n != 0/'
BOUND=6 verify early 10 early.prp
row token.i.program_order.ret REFUTED-cex

# ── the clauses of a pipe ───────────────────────────────────────────────────
cat >"$W/mac.prp" <<'EOF'
pub pipe[3] mac(a:U8, b:U8) -> (s:U10)
  ensures(s == a + b + b, "sum")
{
  reg x:U9 = 0
  reg b1:U8 = 0
  s = x + b1
  x = a + b
  b1 = b
}
EOF
verify mac 0 mac.prp
row ensures.sum PROVEN
bad mac mac_bad 's/x = a + b$/x = a/'
verify mac_bad 10 mac_bad.prp
row ensures.sum REFUTED-cex
cat >"$W/call.prp" <<'EOF'
pipe[2] mulp(a:U4, b:U4) -> (p:U8)
  requires(b != 0, "nonzero")
  ensures(p == a*b, "product")
{
  p = a*b
}
pub mod call(a:U4, b:U4, go:Bool) -> (z:U8@[]) {
  mut r:U8 = 0
  if go and b != 0 { stage[2] m = mulp(a, b)
    r = m }
  z = r
}
EOF
verify call 0 call.prp
row requires.nonzero PROVEN
row ensures.product PROVEN
bad call call_bad 's/ and b != 0//'
verify call_bad 10 call_bad.prp
row requires.nonzero REFUTED-cex

# ── fluid ports as points ───────────────────────────────────────────────────
cat >"$W/echo1.prp" <<'EOF'
pub fluid echo1(req:(a:U8, tag:U3)) -> (resp:(d:U8, tag:U3))
  token op(req, resp, pair=one)
  requires[op](req.a < 200, "small")
  ensures[op](resp.tag == req.tag, "tag")
  ensures[op](resp.d == req.a, "data")
{
  reg held:(a:U8, tag:U3) = nil
  if held.[valid] {
    resp = (d=held.a, tag=held.tag)
    held = nil
  } else {
    held = req
  }
}
EOF
verify echo1 0 echo1.prp
row ensures.data PROVEN
row token.op.order PROVEN
row token.op.stable.resp PROVEN  # its own side is an obligation
row token.op.stable.req UNCHECKED
bad echo1 lossy 's/d=held.a,/d=if held.a == 199 { 0 } else { held.a },/'
verify lossy 10 lossy.prp
row ensures.data REFUTED-cex
cat >"$W/twice.prp" <<'EOF'
pub fluid twice(req:(a:U8, tag:U3)) -> (resp:(d:U8, tag:U3))
  token op(req, resp, pair=one)
  requires[op](req.a < 200, "small")
  ensures[op](resp.tag == req.tag, "tag")
  ensures[op](resp.d == req.a, "data")
{
  reg held:(a:U8, tag:U3) = nil
  reg again:Bool = false
  if held.[valid] {
    resp = (d=held.a, tag=held.tag)
    if again { held = nil }
    again = not again
  } else {
    held = req
  }
}
EOF
verify twice 10 twice.prp
row token.op.order REFUTED-cex

# ── homes: checked by every build, without a solver ─────────────────────────
cat >"$W/homes.prp" <<'EOF'
pub mod homes(v:Bool, a:U8, k:U8) -> (rv:Bool@[], r:U9@[]) {
  token i(id=(valid=v), ex=(pair=stage), wb=(pair=stage))
  reg ex_v:Bool = false
  reg wb_v:Bool = false
  reg ex_a:U8@[i.ex] = 0
  reg wb_a:U8@[i.wb] = 0
  rv = wb_v
  const out:U9@[i.wb] = wb_a
  r = out
  wb_v = ex_v
  ex_v = v
  wb_a = ex_a
  ex_a = a
}
EOF
homes() {  # <name> <rc>
  (cd "$W" && "$ROOT/$LHD" compile "$1.prp" --top "$1" --workdir "w_$1") >"$W/$1.out" 2>&1
  local rc=$?
  if [ "$2" = ok ]; then
    [ "$rc" -eq 0 ] || fail "$1: $(cat "$W/$1.out")"
  else
    [ "$rc" -ne 0 ] && grep -q 'home-mix' "$W/$1.out" || fail "$1: expected home-mix: $(cat "$W/$1.out")"
  fi
}
homes homes ok
bad homes mixed 's/i.wb\] = wb_a$/i.wb] = wb_a + ex_a/'
homes mixed bad
bad homes compared 's/i.wb\] = wb_a$/i.wb] = if ex_a == wb_a { wb_a } else { 0 }/'
homes compared ok

echo "PASS"
