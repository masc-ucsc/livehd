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
