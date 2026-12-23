#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# Saved deferred templates retain their signature and specialize in a fresh process.
set -eu
LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_ln_generic_$$}"
mkdir -p "$W"
cat > "$W/templates.prp" <<'PRP'
pub mod add_node<T>::[timecheck=false](a:T, b:T) -> (s:T@[0]) {
  reg s_r:T = 0
  s = s_r
  wrap s_r = a + b
}
pub mod multiply<FAST=false>::[timecheck=false](a:U8) -> (s:U8@[0]) {
  s = if FAST { a ^ 3 } else { a }
}
pub mod top::[timecheck=false](a:U8, b:U8) -> (s:U8@[0]) {
  const mul = multiply<FAST=true>(a=a)
  s = add_node<U8>(a=mul, b=b)
}
pub mod default_chain::[timecheck=false](a:U8, b:U8) -> (s:U8@[0]) {
  const mul = multiply(a=a)
  s = add_node<U8>(a=mul, b=b)
}
pub mod signed_chain::[timecheck=false](a:S4, b:S4) -> (s:S10@[0]) {
  const first = add_node<S10>(a=a, b=b)
  const second = add_node<S10>(a=first, b=first)
  const third = add_node<S10>(a=second, b=second)
  s = add_node<S10>(a=third, b=third)
}
PRP
"$LHD" compile "$W/templates.prp" --emit-dir "ln:$W/library_first" --workdir "$W/export"
"$LHD" compile "ln:$W/library_first" --emit-dir "ln:$W/library" --workdir "$W/republish"
"$LHD" lec --set formal.effort=proof --impl "ln:$W/library" --ref "$W/templates.prp" --top top \
  --workdir "$W/reload" --result-json "$W/reload.json"
grep -q '"verdict":"proven-full".*"bounded":false' "$W/reload.json"
"$LHD" lec --set formal.effort=proof --impl "ln:$W/library" --ref "$W/templates.prp" --top default_chain \
  --workdir "$W/default_chain" --result-json "$W/default_chain.json"
grep -q '"verdict":"proven-full".*"bounded":false' "$W/default_chain.json"
"$LHD" lec --set formal.effort=proof --impl "ln:$W/library" --ref "$W/templates.prp" --top signed_chain \
  --set formal.engine=ind --workdir "$W/signed_chain" --result-json "$W/signed_chain.json"
grep -q '"verdict":"proven-full".*"bounded":false' "$W/signed_chain.json"
# Hide the source so the importer cannot silently rediscover it. Exercise a
# new specialization and an omitted default in a source + ln: invocation.
cat > "$W/consumer.prp" <<'PRP'
const lib = import("templates")
const add = import("templates.add_node")
pub mod consumer::[timecheck=false](a:U8, b:U8) -> (s:U8@[0]) {
  const plain = lib.multiply(a=a)
  const mul = lib.multiply<FAST=true>(a=plain)
  s = add<U8>(a=mul, b=b)
}
PRP
cat > "$W/reference.prp" <<'PRP'
pub mod consumer::[timecheck=false](a:U8, b:U8) -> (s:U8@[0]) {
  reg s_r:U8 = 0
  s = s_r
  wrap s_r = (a ^ 3) + b
}
PRP
mv "$W/templates.prp" "$W/templates.hidden"
"$LHD" compile "$W/consumer.prp" "ln:$W/library" --top consumer \
  --emit-dir "lg:$W/consumer_lg" --workdir "$W/import"
"$LHD" lec --set formal.effort=proof --impl "lg:$W/consumer_lg" --ref "$W/reference.prp" --top consumer \
  --workdir "$W/proof" --result-json "$W/proof.json"
grep -q '"verdict":"proven-full".*"bounded":false' "$W/proof.json"
echo 'PASS: saved generic templates and fresh importer'

# A plain imported tuple has the same contextual fill widths as a local one.
cat >"$W/Bus.prp" <<'PRP'
pub type Row = (addr:U20, tag:U1)
PRP
cat >"$W/fill.prp" <<'PRP'
const bus = import("Bus")
pub mod fill(a:U20, valid:Bool) -> (out:bus.Row@[]) {
  out.addr = if valid { a } else { 0b? }
  // A forward wire must keep the same imported shape nested inside a record.
  wire feedback:(enabled:Bool, row:bus.Row) = nil
  out.tag = feedback.row.tag & U1(feedback.enabled)
  feedback = (enabled=valid, row=(tag=U1(valid), addr=a))
}
test fill.width {
  mut d = fill
  tick 2 {
    d.a = 0xabcde
    d.valid = clock == 1
    step
    assert(d.out.tag == U1(clock == 1))
    assert(d.out.addr == (if clock == 1 { 0xabcde } else { 0 }))
  }
}
PRP
"$LHD" sim "$W/fill.prp" --set compile.unknown_zero=true --workdir "$W/filled"

# Exercise both directions of a generic record-array port. Upper bits
# distinguish an eight-bit field from the old signed one-bit fallback.
cat > "$W/rows.prp" <<'PRP'
pub type Item<b> = (a:Unsigned(bits=b), aux:U3)
pub comb pick<n, b>(idx:U2, valid:Bool, x:[n]Item<b>) -> (y:[n]Item<b>, z:Item<b>) {
  comptime const ports = n
  mut tmp:[ports]Item<b> = nil
  mut blank:Item<b>  = nil
  for key in blank.keys() {
    blank[key] = 0
  }
  for i in 0..<n {
    tmp[i] = x[i]
  }
  for i in 0..<n {
    y[i] = if valid { tmp[i] } else { blank }
  }
  z = tmp[idx]
}
pub mod probe(a:U8, idx:U2) -> (out:U8@[], second:U8@[]) {
  comptime const ports = 1
  mut v:[4]Item<8> = nil
  for i in 0..<4 {
    v[i] = (a=a ^ i, aux=i)
  }
  const r = pick<b=8, n=4>(idx, valid=a != 0, x=v)
  out    = r.z.a
  second = r.y[2].a
}
test probe.check {
  mut d = probe
  tick 4 {
    d.a   = if clock == 0 { 0 } else { 0xa8 }
    d.idx = clock
    step
    assert(d.out == (d.a ^ clock))
    assert(d.second == (if clock == 0 { 0 } else { 0xaa }))
  }
}
PRP
"$LHD" sim "$W/rows.prp" --workdir "$W/arrays" >"$W/rows.log" 2>&1 || { cat "$W/rows.log"; exit 1; }
if grep -F 'declared but never set and never used' "$W/rows.log"; then exit 1; fi

# A projected output contains named subrecords alongside scalar fields.
cat > "$W/link.prp" <<'PRP'
pub type Flush<bits> = (valid:U1, addr:Unsigned(bits=bits))
pub type Link<bits>  = (active:U1, flush:Flush<bits>)
pub mod produce<bits>(x:Unsigned(bits=bits)) -> (y:Link<bits>@[], z:U1@[]) {
  y.active = x#[0]
  y.flush  = (addr=x, valid=x#[1])
  z        = x#[2]
}
pub mod consume<bits>(y:Link<bits>) -> (v:Unsigned(bits=bits)@[]) {
  v = if y.active != 0 and y.flush.valid != 0 { y.flush.addr } else { 0 }
}
pub mod link(a:U8) -> (out:U8@[], fixed:U8@[]) {
  const src = produce<bits=8>(x=a)
  out = consume<bits=8>(y=src.y)
  fixed = consume<bits=8>(y=(active=a#[0], flush=(valid=1, addr=0xac)))
}
test link.forward {
  mut d = link
  tick 4 {
    d.a = 0xa0 + clock
    step
    assert(d.out == (if clock == 3 { 0xa3 } else { 0 }))
    assert(d.fixed == (if clock%2 == 1 { 0xac } else { 0 }))
  }
}
PRP
"$LHD" sim "$W/link.prp" --workdir "$W/linked"
