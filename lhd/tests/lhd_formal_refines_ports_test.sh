#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `formal.refines` on points that mix inputs and outputs, and on fluid ports
# (lhd/lhd_formal_refines.hpp):
#   * a point whose valid reads an output and an input (`ov and ordy`) is
#     compared as each version sees it: an inserted stage proves, a buffer
#     that hands out the newest token first is refuted;
#   * a `fluid` unit whose token names its fluid ports (`token op(req, resp)`):
#     a fluid stage inserted proves, a version that changes the data is
#     refuted, and a fluid against a `mod` is refused;
#   * a `fluid` unit with several fluid inputs or outputs: each fluid port no
#     token names is a channel of its own (a join: the token `op` from `a` to
#     `s` and the channel `b`; a fork: the channels `i`, `x` and `y`). Stages
#     inserted prove; a changed value is refuted on its channel.

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_formal_refines_ports_$$}"
mkdir -p "$W"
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

# ── a point that mixes an output and an input ───────────────────────────────
mixed() {  # <name> <body>
  cat <<EOF
pub mod $1(iv:Bool, id:U8, ordy:Bool) -> (irdy:Bool@[], ov:Bool@[], od:U8@[])
  token t::[max=4](i=(valid=iv, retry=!irdy, data=id), o=(valid=ov and ordy, data=od), pair=order)
{
$2
}
EOF
}
{
  mixed one '  reg v:Bool = false
  reg d:U8 = 0
  const take = !v or ordy
  irdy = take
  ov = v
  od = d
  if take {
    v = iv
    if iv { d = id }
  }'
  mixed two '  reg v1:Bool = false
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
  }'
  mixed lifo '  reg n:U2 = 0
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
  n = if push { (m + 1)#[0..<2] } else { m }'
} >"$W/mixed.prp"
verify mixed_ok 0 mixed.prp --top two --set formal.refines=one
row refines.t PROVEN
verify mixed_bad 10 mixed.prp --top lifo --set formal.refines=one
row refines.t REFUTED-cex

# ── fluid ports as points ───────────────────────────────────────────────────
cat >"$W/fl.prp" <<'EOF'
type Req = (a:U8, tag:U3)
type Resp = (d:U8, tag:U3)

pub fluid f1(req:Req) -> (resp:Resp)
  token op::[max=4](req, resp, pair=order)
{
  fluid stage[1] t = req
  resp = (d = t.a, tag = t.tag)
}

pub fluid f2(req:Req) -> (resp:Resp)
  token op::[max=4](req, resp, pair=order)
{
  fluid stage[1] t = req
  fluid stage[1] u = t
  resp = (d = u.a, tag = u.tag)
}

pub fluid f_bad(req:Req) -> (resp:Resp)
  token op::[max=4](req, resp, pair=order)
{
  fluid stage[1] t = req
  mut x:U8 = 0
  wrap x = t.a + 1
  resp = (d = x, tag = t.tag)
}

pub mod m1(req:Req) -> (resp:Resp@[])
  token op(i=(valid=true, data=req), o=(valid=true, data=resp), pair=order)
{
  resp = (d = req.a, tag = req.tag)
}
EOF
verify fluid_ok 0 fl.prp --top f2 --set formal.refines=f1
grep -q "inputs: \`op\` arrives when req_valid is 1, with req" "$OUT" || fail "the fluid handshake is not the coupling: $(cat "$OUT")"
row refines.op PROVEN
verify fluid_bad 10 fl.prp --top f_bad --set formal.refines=f1
row refines.op REFUTED-cex
verify fluid_kind 2 fl.prp --top m1 --set formal.refines=f1
grep -q 'one version is a `fluid` and the other a `mod`' "$OUT" || fail "a fluid against a mod is not refused: $(cat "$OUT")"

# ── several fluid inputs and outputs: a channel per port ────────────────────
cat >"$W/multi.prp" <<'EOF'
pub fluid j1(a:U8, b:U8) -> (s:U8)
  token op::[max=2](a, s, pair=order)
{
  fluid stage[1] t = a ^ b
  s = t
}
pub fluid j2(a:U8, b:U8) -> (s:U8)
  token op::[max=2](a, s, pair=order)
{
  fluid stage[1] ta = a
  fluid stage[1] tb = b
  fluid stage[1] t = ta ^ tb
  s = t
}
pub fluid j_bad(a:U8, b:U8) -> (s:U8)
  token op::[max=2](a, s, pair=order)
{
  fluid stage[1] t = (a ^ b) + 1
  s = t
}
pub fluid g1(i:U8) -> (x:U8, y:U8) {
  fluid stage[1] t = i
  x = t
  y = t ^ 1
}
pub fluid g2(i:U8) -> (x:U8, y:U8) {
  fluid stage[1] t = i
  fluid stage[1] u = t
  x = u
  y = u ^ 1
}
pub fluid g_bad(i:U8) -> (x:U8, y:U8) {
  fluid stage[1] t = i
  fluid stage[1] u = t
  x = u
  y = u ^ 2
}
EOF
verify join_ok 0 multi.prp --top j2 --set formal.refines=j1
grep -q "inputs: \`op\` arrives when a_valid is 1, with a; \`b\` arrives when b_valid is 1, with b;" "$OUT" || fail "the join's channels are not the coupling: $(cat "$OUT")"
row refines.op PROVEN
verify join_bad 10 multi.prp --top j_bad --set formal.refines=j1
row refines.op REFUTED-cex
verify fork_ok 0 multi.prp --top g2 --set formal.refines=g1
grep -q "\`x\` is compared as its own stream; \`y\` is compared as its own stream" "$OUT" || fail "the fork's outputs are not channels: $(cat "$OUT")"
row refines.x PROVEN
row refines.y PROVEN
verify fork_bad 10 multi.prp --top g_bad --set formal.refines=g1
row refines.x PROVEN
row refines.y REFUTED-cex

echo "PASS"
