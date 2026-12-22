#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Formal contracts across units (docs pyrope/16-formal_contracts), third part:
#   * a unit with a contract is a wall: its callers are proven with the contract
#     alone, and the contract is proven beside them;
#   * a caller reads the tokens of a child;
#   * a sign-off run fails on what is left, takes waivers by name, and lists
#     what it trusts;
#   * the goals of a unit as Lean statements (checked when `lean` is there);
#   * contract goals inside a build.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_units_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <top> <rc> <args...>
verify() {
  local top="$1" want="$2"
  shift 2
  OUT="$W/$top.out"
  (cd "$W" && "$ROOT/$LHD" formal verify "$@" --top "$top" --set formal.bound=4 --workdir "w_$top") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$top: rc=$rc, expected $want: $(cat "$OUT")"
}
row() {
  grep -F "\"'$1'\"" "$OUT" | grep -E '^  (assert|assume)' >"$W/rows" || fail "no goal '$1': $(cat "$OUT")"
  if grep -qv -- "$2" "$W/rows"; then fail "goal '$1' is not $2: $(cat "$W/rows")"; fi
}
has() { grep -qF -- "$1" "$OUT" || fail "no '$1' in: $(cat "$OUT")"; }
hasnt() { if grep -qF -- "$1" "$OUT"; then fail "'$1' in: $(cat "$OUT")"; fi; }
ROOT="$PWD"

# bad <good> <new name> <sed edit>
bad() {
  sed -e "s/$1/$2/; $3" "$W/$1.prp" >"$W/$2.prp"
  cmp -s <(sed "s/$1/$2/" "$W/$1.prp") "$W/$2.prp" && fail "$2: the edit changes nothing"
  return 0
}

# --- closed units ------------------------------------------------------------
cat >"$W/walls.prp" <<'EOF'
// a wide multiplier the solver cannot do, and a caller that only needs its handshake
mod mulbox<W>(rv:Bool, a:Unsigned(bits=W), b:Unsigned(bits=W)) -> (busy:Bool@[], done:Bool@[], p:Unsigned(bits=2*W)@[])
  token op(req=(valid=rv, retry=busy, data=(a, b)), resp=(valid=done, data=p), pair=one)
  requires(rv implies b != 0, "nonzero")
  ensures[op](true, "always")
  ensures[op]((p#[0] == 1) implies a#[0] == 1, "odd")
{
  reg n:U2 = 0
  reg x:Unsigned(bits=W) = 0
  reg y:Unsigned(bits=W) = 0
  busy = n != 0
  done = n == 1
  p = x*y
  if n != 0 { wrap n = n - 1 } elif rv { n = 3; x = a; y = b }
}
pub mod walls(go:Bool, a:U8, b:U8) -> (odd:Bool@[], took:Bool@[])
  token job(ask=(valid=go and b != 0, retry=m.busy, data=a), ans=(valid=m.done, data=odd), pair=one)
  ensures[job](odd implies a#[0] == 1, "odd")
{
  const m = mulbox<8>(rv=go and b != 0, a=a, b=b)
  odd = m.p#[0] == 1
  took = m.done
}
EOF
verify walls 0 walls.prp
row ensures.odd PROVEN
row requires.nonzero PROVEN
row wall.ensures.odd 'proven on its other side'
# the caller breaks what the unit asks for
bad walls asks 's/rv=go and b != 0, a=a/rv=go, a=a/'
verify asks 10 asks.prp
row requires.nonzero REFUTED
# the unit does not say what the caller needs
bad walls weak '/, "odd")$/{/p#/d;}'
verify weak 10 weak.prp
row ensures.odd REFUTED
# the unit does not do what it says
bad walls broken 's/x = a; y/x = a ^ 1; y/'
verify broken 10 broken.prp
grep -F "'ensures.odd'" "$OUT" | grep -F '__ct_unit' | grep -q REFUTED || fail "broken: the unit is to blame: $(cat "$OUT")"
has 'CONDITIONAL on `ensures.odd`'

# --- the tokens of a child ---------------------------------------------------
cat >"$W/child.prp" <<'EOF'
mod unit(rv:Bool, rt:U2, rd:U8, take:Bool) -> (free:Bool@[], av:Bool@[], at:U2@[], ad:U8@[])
  token op(req=(valid=rv, retry=!free, tag=rt, data=rd), resp=(valid=av, retry=!take, tag=at, data=ad), pair=tag)
  ensures[op](ad == rd, "echo")
{
  reg busy:Bool = false
  reg t:U2 = 0
  reg d:U8 = 0
  free = !busy
  av = busy
  at = t
  ad = d
  if busy and take { busy = false } elif rv and !busy {
    busy = true
    t = rt
    d = rd
  }
}
pub mod child(go:Bool, x:U8, take:Bool) -> (n:U3@[], z:U8@[]) 
  ensures(u.op.req.[fire] implies (go and wait_n == 0), "fire")
  ensures(u.op.len() == wait_n, "owed")
  ensures(u.op.resp.[valid] implies (u.at in u.op), "asked")
  ensures(!(1 in u.op), "never")
{
  const u = unit(rv=go, rt=2, rd=x, take)
  reg wait_n:U3:[ordering="old"] = 0
  n = wait_n
  z = u.ad
  if u.av and take { wrap wait_n = wait_n - 1 } elif go and u.free { wrap wait_n = wait_n + 1 }
}
EOF
verify child 0 child.prp --set formal.closed=false
row ensures.fire PROVEN
row ensures.owed PROVEN
row ensures.asked PROVEN
bad child childbad 's/u.op.len() == wait_n/u.op.len() == wait_n + 1/'
verify childbad 10 childbad.prp --set formal.closed=false
row ensures.owed REFUTED

# --- a register file with no value at reset ----------------------------------
cat >"$W/blank.prp" <<'EOF'
pub mod blank(go:Bool, addr:U3, inc:U8, wait:Bool) -> (sum:U8@[], done:Bool@[]) {
  reg rf:[8]U8 = nil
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
verify blank 0 blank.prp
row ensures.old PROVEN
bad blank blankbad 's/if busy and addr1 == addr { nxt } else { rf\[addr\] }/rf[addr]/'
verify blankbad 10 blankbad.prp
row ensures.old REFUTED

# --- sign-off ----------------------------------------------------------------
verify walls 0 walls.prp --set formal.signoff=true
has "sign-off: 'walls.walls' PASS"
has 'only:'  # a bound is not a proof of every cycle, and it says so
grep -q '"pass": true' "$W/w_walls/signoff/signoff.json" || fail "signoff.json: $(cat "$W/w_walls/signoff/signoff.json")"
verify broken 10 broken.prp --set formal.signoff=true
has 'mulbox.ensures.odd is refuted'
cat >"$W/burst.prp" <<'EOF'
pub mod burst(go:Bool, k:Bool, a:U8) -> (o:U8@[], done:Bool@[])
  token t(p=(valid=go, data=a, beats=k), q=(valid=w, data=o), pair=order, kill=k)
  ensures(o == r, "plain")
{
  reg w:Bool = false
  reg r:U8 = 0
  o = r
  done = w
  w = go
  r = a
}
EOF
verify burst 7 burst.prp --set formal.signoff=true
has 'burst.token.t.* is open'
sed -n 's/^  waive with  \(.*\) <reason>$/\1 checked in simulation/p' "$OUT" >"$W/waivers.txt"
[ -s "$W/waivers.txt" ] || fail "no waiver is suggested: $(cat "$OUT")"
verify burst 0 burst.prp --set formal.signoff=true --set formal.waivers=waivers.txt
has 'waived: burst.token.t.* (checked in simulation)'
sed -i.bak 's/  r = a$/  r = a ^ 1/' "$W/burst.prp"
verify burst 7 burst.prp --set formal.signoff=true --set formal.waivers=waivers.txt
has 'its waiver is for'

# --- Lean --------------------------------------------------------------------
verify walls 0 walls.prp --emit-dir lean:lean
grep -q '«walls».«ensures».«odd» : Prop' "$W/lean/walls_Goals.lean" || fail "goals: $(cat "$W/lean/walls_Goals.lean")"
grep -q 'm.wall.ensures.odd' "$W/lean/walls_Goals.lean" || fail "the contract of the child is not given"
grep -q 'free0_' "$W/lean/walls_Lgraph.lean" || fail "a closed child is free inputs"

# A rolled loop is unrolled in the model.
cat >"$W/rolled.prp" <<'EOF'
pub mod rolled(a:U8) -> (o:U1@[], n:U4@[])
  ensures(o == a#^[..], "parity")
  ensures(n <= 8, "few")
{
  mut p:U1 = 0
  mut c:U4 = 0
  for i in 0..<8 {
    p = p ^ a#[i]
    wrap c = c + a#[i]
  }
  reg seen:U1 = 0
  seen = p
  o = p
  n = c
}
EOF
verify rolled 0 rolled.prp --emit-dir lean:lean_rolled
grep -q '«rolled».«ensures».«parity» : Prop' "$W/lean_rolled/rolled_Goals.lean" || fail "no goals for a unit with a loop"

# One output: the caller may name it or not, and both sides of the wall are matched.
cat >"$W/one.prp" <<'EOF'
mod unit(x:U4) -> (o:U4@[]) requires(x < 8, "small") ensures(o == x, "same") { o = x }
pub mod one(a:U3) -> (r:U4@[], q:U4@[]) ensures(r == a and q == a, "both") {
  const m = unit(x=a)
  r = m.o
  q = m
}
EOF
verify one 0 one.prp
row ensures.both PROVEN
row requires.small PROVEN
hasnt CONDITIONAL

# A false contract is a false fact for the callers, and never one for the unit
# itself: contradictory facts of the callers prove nothing beside them.
cat >"$W/liar.prp" <<'EOF'
mod unit(x:U4) -> (o:U4@[]) ensures(o == 5, "five") ensures(o == 6, "six") { o = x }
pub mod liar(a:U4) -> (r:U4@[]) ensures(r == a, "id") { r = unit(x=a) }
EOF
verify liar 10 liar.prp
row ensures.five REFUTED-cex
row ensures.six REFUTED-cex
row ensures.id REFUTED-vacuous

# A caller that breaks a `requires` cannot use the `ensures` it buys to prove it.
cat >"$W/circle.prp" <<'EOF'
mod leaf(a:U8) -> (o:U8@[], q:U8@[]) requires(a < 10, "small") ensures(o == a, "same") ensures(o < 10, "low") { o = a
  q = 0 }
pub mod circle(x:U8) -> (z:U8@[]) ensures(z < 10, "low") { const l = leaf(a=x)
  z = l.o }
EOF
verify circle 10 circle.prp --set formal.signoff=true
row requires.small REFUTED-cex
has 'LEFT     circle.ensures.low'

# What a unit owes, it owes after reset: its caller may not use it before.
cat >"$W/early.prp" <<'EOF'
mod leaf(rst:Reset, en:Bool) -> (o:U8@[], q:Bool@[]) ensures(o < 10, "low") { o = if Bool(rst) { 255 } else { 3 }
  q = en }
pub mod early(rst:Reset, en:Bool) -> (z:U8@[]) ensures(z < 10, "low") {
  const l = leaf(rst=rst, en=en)
  reg s:U8 = nil
  z = s
  if Bool(rst) { s = l.o }
}
EOF
verify early 10 early.prp
grep -E "^  assert at early.prp:3 .*REFUTED-cex" "$OUT" >/dev/null || fail "a fact was used in reset: $(cat "$OUT")"

# Sign-off names every goal: one that was never checked, or that a neighbour hides.
cat >"$W/dropst.prp" <<'EOF'
mod leaf(en:Bool) -> (o:U8@[], q:Bool@[]) ensures(o != 3, "never3") { reg n:U8 = 0
  o = n
  q = en
  if en { wrap n += 1 } }
pub mod dropst(en:Bool, x:U8) -> (z:U8@[]) ensures(z == x, "same") { const l = leaf(en=en)
  z = x }
EOF
verify dropst 0 dropst.prp --set formal.signoff=true
has 'not checked, as no output of the design reads an instance of it: leaf.ensures.never3'
cat >"$W/near.prp" <<'EOF'
comb f(a:U8) -> (r:U8) { r = a ^ 1 }
pub mod near(go:Bool, k:Bool, a:U8) -> (o:U8@[], done:Bool@[])
  token t(p=(valid=go, data=a, beats=k), q=(valid=w, data=o), pair=order, kill=k)
  token t_b(p=(valid=go, data=a), q=(valid=w, data=o), pair=stage)
  ensures[t_b](o == a, "echo")
{
  reg w:Bool = false
  reg r:U8 = 0
  o = r
  done = w
  r = f(a)
  w = go
}
EOF
verify near 10 near.prp --set formal.signoff=true
row ensures.echo REFUTED-cex
has 'near.token.t.* is open'
verify near 2 near.prp --set formal.signoff=true --set formal.goal='near.*'

# The waiver of an open goal ends with a change in what its lambda calls.
sed -e 's/^pub mod near/pub mod calls/; /token t_b/d; /ensures\[t_b\]/d' "$W/near.prp" >"$W/calls.prp"
sed -i.bak -e 's/pair=order, kill=k)/&\
  ensures(done == w, "w")/' "$W/calls.prp"
verify calls 7 calls.prp --set formal.signoff=true
sed -n 's/^ *waive with *//p' "$OUT" | sed 's/<reason>/by hand/' >"$W/calls.waive"
verify calls 0 calls.prp --set formal.signoff=true --set formal.waivers=calls.waive
sed -i.bak -e 's/r = a ^ 1/r = a ^ 2/' "$W/calls.prp"
verify calls 7 calls.prp --set formal.signoff=true --set formal.waivers=calls.waive
has 'the logic under the goal is now'

# --- in a build --------------------------------------------------------------
build() {  # <top> <rc>
  OUT="$W/$1.out"
  (cd "$W" && "$ROOT/$LHD" compile "$1.prp" --top "$1" --workdir "b_$1" --emit "$1.v" --set compile.formal.contracts=true) >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$2" ] || fail "build $1: rc=$rc, expected $2: $(cat "$OUT")"
}
build walls 0
grep -q '__ct' "$W/walls.v" && fail "a build carries the logic of a proof"
build broken 10
build burst 0
has contract-goal-open

# The top may be in any file of the build.
OUT="$W/two.out"
(cd "$W" && "$ROOT/$LHD" compile one.prp circle.prp --top circle --workdir b_two --emit two.v --set compile.formal.contracts=true) >"$OUT" 2>&1
rc=$?
[ "$rc" -eq 10 ] || fail "two files: rc=$rc, expected 10: $(cat "$OUT")"

echo "PASS"
