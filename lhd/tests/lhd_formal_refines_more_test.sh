#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `formal.refines` beyond plain streams (lhd/lhd_formal_refines.hpp):
#   * formal.refines_within=N, a bounded response counted in the cycles the
#     receiver takes: an inserted stage proves with N=1 and is refuted with
#     N=0; a stage that keeps a token until the next one comes is refuted;
#   * a token that leaves by tag: an out-of-order responder refines its
#     in-order original; one that swaps two answers of one tag does not;
#   * a `drop` where tokens leave: the versions drop the same tokens;
#   * a burst (`beats`) is one token: an inserted stage proves, beats swapped
#     inside a burst are refuted;
#   * a `when` point: the tokens it sends on are compared, a stage inserted;
#   * a token that starts inside the unit (its first valid is no input);
#   * formal.refines_context=<caller>: the caller with the old unit is written
#     by the run; the arbiter that grants by `retry` is refuted with its
#     trace, a caller that only passes tokens is proven.

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_formal_refines_more_$$}"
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
  (cd "$W" && "$LHD" formal verify "$@" --set formal.bound=10 --workdir "w_$name") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$name: rc=$rc, expected $want: $(cat "$OUT")"
}
row() {  # <goal> <verdict>
  grep -E "^  assert .*\"'$1'\"" "$OUT" | grep -q -- "$2" || fail "goal $1 is not $2: $(grep -E '^  (assert|assume)' "$OUT")"
}

# ── bounded response ────────────────────────────────────────────────────────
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

// keeps its token until the next one is offered
pub mod hold(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg v:Bool = false
  reg d:U8 = 0
  const go = v and iv
  ov = go
  od = d
  const out = go and ordy
  irdy = !v or out
  if !v or out {
    v = iv
    if iv { d = id }
  }
}
EOF
verify within1 0 pipe.prp --top two --set formal.refines=one --set formal.refines_within=1
grep -q "within 1 cycle(s) in which the point's retry is low" "$OUT" || fail "the bound is not stated: $(cat "$OUT")"
row refines.t.within PROVEN
verify within0 10 pipe.prp --top two --set formal.refines=one --set formal.refines_within=0
row refines.t.within REFUTED-cex
verify hold_safe 0 pipe.prp --top hold --set formal.refines=one
row refines.t PROVEN
verify hold_within 10 pipe.prp --top hold --set formal.refines=one --set formal.refines_within=3
row refines.t.within REFUTED-cex
row refines.t PROVEN

# ── tokens that leave by tag ────────────────────────────────────────────────
resp() {  # <name> <when the newer entry answers first>
  cat <<EOF
pub mod $1(rv:Bool, rt:U2, rd:U8, take:Bool) -> (free:Bool@[], av:Bool@[], at:U2@[], ad:U8@[])
  token m::[max=2](req=(valid=rv, retry=!free, tag=rt, data=rd), rsp=(valid=av, retry=!take, tag=at, data=ad), pair=tag)
{
  reg n:U2 = 0
  reg t0:U2 = 0
  reg d0:U8 = 0
  reg t1:U2 = 0
  reg d1:U8 = 0
  const pick1 = $2
  free = n < 2
  av = n != 0
  at = if pick1 { t1 } else { t0 }
  ad = if pick1 { d1 } else { d0 }
  const pop = av and take
  const push = rv and n < 2
  const m = if pop { (n - 1)#[0..<2] } else { n }
  if pop and !pick1 {
    t0 = t1
    d0 = d1
  }
  if push {
    if m == 0 {
      t0 = rt
      d0 = rd
    } else {
      t1 = rt
      d1 = rd
    }
  }
  n = if push { (m + 1)#[0..<2] } else { m }
}
EOF
}
{
  resp ino false
  resp ooo 'n == 2 and t0 != t1'
  resp swap 'n == 2'
} >"$W/resp.prp"
verify tag_ooo 0 resp.prp --top ooo --set formal.refines=ino
row refines.m PROVEN
verify tag_swap 10 resp.prp --top swap --set formal.refines=ino
row refines.m REFUTED-cex

# ── a drop where tokens leave: a zero token is dropped when the receiver takes
#    (a dropped token is gone, as a delivered one) ─────────────────────────────
drops() {  # <name> <what leaves for d>
  cat <<EOF
pub mod $1(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, drop=od == 0 and ordy, data=od), pair=order)
{
  reg v1:Bool = false
  reg d1:U8 = 0
  reg v2:Bool = false
  reg d2:U8 = 0
  const r2 = !v2 or ordy
  const r1 = !v1 or r2
  irdy = r1
  ov = v2
  od = $2
  if r2 {
    v2 = v1
    if v1 { d2 = d1 }
  }
  if r1 {
    v1 = iv
    if iv { d1 = id }
  }
}
EOF
}
{
  cat <<'EOF'
pub mod drop1(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, drop=od == 0 and ordy, data=od), pair=order)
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
EOF
  drops drop2 d2
  drops drop_bad 'if d2 == 1 { 0 } else { d2 }'
} >"$W/drop.prp"
verify drop_ok 0 drop.prp --top drop2 --set formal.refines=drop1
row refines.t PROVEN
verify drop_bad 10 drop.prp --top drop_bad --set formal.refines=drop1
row refines.t REFUTED-cex

# ── a burst is one token ────────────────────────────────────────────────────
burst() {  # <name> <first beat> <second beat>
  cat <<EOF
pub mod $1(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od, beats=2), pair=order)
{
  reg v:Bool = false
  reg d:U8 = 0
  reg b:Bool = false
  ov = v
  od = if b { $3 } else { $2 }
  const fire = v and ordy
  const done = fire and b
  irdy = !v or done
  if fire { b = !b }
  if !v or done {
    v = iv
    if iv { d = id }
  }
}
EOF
}
{
  burst bur1 d '(d + 1)#[0..<8]'
  burst bur_bad '(d + 1)#[0..<8]' d
  cat <<'EOF'
pub mod bur2(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od, beats=2), pair=order)
{
  reg v1:Bool = false
  reg d1:U8 = 0
  const core = bur1(iv=v1, id=d1, ordy=ordy)
  irdy = !v1 or core.irdy
  ov = core.ov
  od = core.od
  if !v1 or core.irdy {
    v1 = iv
    if iv { d1 = id }
  }
}
EOF
} >"$W/burst.prp"
verify burst_ok 0 burst.prp --top bur2 --set formal.refines=bur1
row refines.t PROVEN
verify burst_bad 10 burst.prp --top bur_bad --set formal.refines=bur1
row refines.t REFUTED-cex

# ── a `when` point, and a token that starts inside the unit ─────────────────
cat >"$W/when.prp" <<'EOF'
// a zero token stops inside: `o` takes the others
pub mod flt1(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t::[max=2](i=(valid=iv, retry=!irdy, data=id), k=(valid=v), o=(valid=ov, retry=!ordy, data=od, when=d != 0), pair=order)
{
  reg v:Bool = false
  reg d:U8 = 0
  const take = !v or ordy or d == 0
  irdy = take
  ov = v and d != 0
  od = d
  if take {
    v = iv
    if iv { d = id }
  }
}
pub mod flt2(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t::[max=2](i=(valid=iv, retry=!irdy, data=id), k=(valid=v2), o=(valid=ov, retry=!ordy, data=od, when=d2 != 0), pair=order)
{
  reg v1:Bool = false
  reg d1:U8 = 0
  reg v2:Bool = false
  reg d2:U8 = 0
  const r2 = !v2 or ordy or d2 == 0
  const r1 = !v1 or r2
  irdy = r1
  ov = v2 and d2 != 0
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
// tokens made inside: a count, one per cycle the receiver takes
pub mod gen1(ordy:Bool) -> (ov:Bool@[], od:U8@[])
  token t(g=(valid=mk), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg c:U8 = 0
  const mk = true
  ov = mk
  od = c
  if ordy { wrap c += 1 }
}
pub mod gen2(ordy:Bool) -> (ov:Bool@[], od:U8@[])
  token t(g=(valid=mk), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg c:U8 = 0
  reg v:Bool = false
  reg d:U8 = 0
  const mk = true
  ov = v
  od = d
  if !v or ordy {
    v = mk
    d = c
    wrap c += 1
  }
}
EOF
verify when_ok 0 when.prp --top flt2 --set formal.refines=flt1
row refines.t PROVEN
verify inside_ok 0 when.prp --top gen2 --set formal.refines=gen1
grep -q '`t` starts inside the unit' "$OUT" || fail "the coupling does not say the token starts inside: $(cat "$OUT")"
row refines.t PROVEN

# ── the caller of a unit, compared with the old unit by the run ─────────────
ctx() {  # <file> <stage body>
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

// passes tokens through a stage and the unit
pub mod chain(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t(i=(valid=iv, retry=!irdy, data=id), o=(valid=ov, retry=!ordy, data=od), pair=order)
{
  reg v:Bool = false
  reg d:U8 = 0
  const u = stg(iv=v, id=d, ordy=ordy)
  irdy = !v or u.irdy
  ov = u.ov
  od = u.od
  if !v or u.irdy {
    v = iv
    if iv { d = id }
  }
}
EOF
}
ctx "$W/old/arb.prp" '  reg v:Bool = false
  reg d:U8 = 0
  const take = !v or ordy
  irdy = take
  ov = v
  od = d
  if take {
    v = iv
    if iv { d = id }
  }'
ctx "$W/arb.prp" '  reg v:Bool = false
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
verify ctx_arbiter 10 arb.prp --top stg --set formal.refines=old/arb.prp --set formal.refines_context=sys
grep -q "^formal refines: does 'sys' with the new 'stg' refine it with the old one" "$OUT" || fail "no context header: $(cat "$OUT")"
[ -f "$W/w_ctx_arbiter/refines/ctx_sys_old.prp" ] || fail "the caller with the old unit was not written"
grep -Eq "^  assert .*\"'refines\.(a|b)'\".*REFUTED-cex" "$OUT" || fail "the arbiter's new winner is not caught: $(cat "$OUT")"
grep -q 'counterexample inputs: ' "$OUT" || fail "no counterexample trace: $(cat "$OUT")"
verify ctx_chain 0 arb.prp --top stg --set formal.refines=old/arb.prp --set formal.refines_context=chain
row refines.t PROVEN

echo "PASS"
