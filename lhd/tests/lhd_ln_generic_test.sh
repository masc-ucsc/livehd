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

# Adding a hardware leaf to an inferred mutable copy must preserve the source.
cat > "$W/extend.prp" <<'PRP'
pub mod extend(tag:U4, data:U8) -> (result:U12@[]) {
  const request = (const tag=tag, const valid=tag!=0)
  mut packet = request
  packet.payload = data
  cassert(!(request has "payload"))
  result = (packet.payload << 4) | packet.tag
}
test extend.read {
  mut dut = extend
  tick 16 {
    dut.tag = clock
    dut.data = clock + 128
    step
    assert(dut.result == ((clock + 128) << 4) + clock)
  }
}
PRP
"$LHD" sim "$W/extend.prp" --workdir "$W/extension"

cat > "$W/narrow.prp" <<'PRP'
type Slot<bits> = (data:Unsigned(bits=bits), valid:U1)
mod sink<n,bits>(items:[n]Slot<bits>) -> (out:Unsigned(bits=bits)@[]) {
  out = items[1].data
}
pub mod bridge(x:U12) -> (result:U8@[]) {
  mut payload:[2]Slot<12> = nil
  for i in 0..<2 { payload[i] = (data=x, valid=1) }
  result = sink<n=2,bits=8>(items=payload)
}
PRP
if "$LHD" compile "$W/narrow.prp" --workdir "$W/mismatch" --diag-fmt pretty > "$W/log" 2>&1; then
  echo "record-array port silently narrowed a payload"
  exit 1
fi
grep -F 'payload[0].data' "$W/log"
grep -F 'items[0].data' "$W/log"
grep -F '12 bits' "$W/log"
grep -F '8 bits' "$W/log"

cat > "$W/drivers.prp" <<'PRP'
type Slot = (data:U8, valid:U1)
pub mod bridge(x:U8) -> (result:U8@[]) {
  wire payload:[2]Slot = nil
  payload[0] = (data=x, valid=1)
  result = payload[1].data
}
PRP
check_driver() {
  if "$LHD" compile "$W/drivers.prp" --workdir "$W/$1" --diag-fmt pretty > "$W/log" 2>&1; then
    echo "expected array driver error ($1)"
    exit 1
  fi
  grep -F "$2" "$W/log"
}
check_driver missing "payload[1].data' is never driven"
awk '/^  result =/ { print "  payload[0].data = 1" } { print }' "$W/drivers.prp" > "$W/drivers.tmp"
mv "$W/drivers.tmp" "$W/drivers.prp"
check_driver duplicate 'overlapping drivers at payload[0].data'
grep -F 'first driver' "$W/log"
grep -F 'overlapping driver' "$W/log"

# A named actual inside an elaborated branch can share a name with a
# record output. It must remain a call argument through the SSA walk.
cat > "$W/record_calls.prp" <<'PRP'
type Pair = (a:U8, b:U8)
comb update<N>(p:Pair, x:U8) -> (out:Pair) {
  mut next = p
  if x != 0 { next.a = (x + N)#[0..+8] }
  out = next
}

mod accept<N>(request:Pair) -> (value:U8@[]) {
  value = (request.a + request.b + N)#[0..+8]
}

mod handler<enabled=true>(clock:Clock, x:U8) -> (request:Pair@[], y:U8@[]) {
  const original:Pair = (a=1,b=2)
  const edited = update<N=1>(p=original,x)
  request = original
  if enabled {
    const result = accept<N=3>(request=edited)
    y = result.value
  } else { y = 0 }

}

pub mod record_calls(clock:Clock, x:U8) -> (a:U8@[],b:U8@[],y:U8@[]) {
  const h=handler<enabled=true>(clock,x)
  a=h.request.a
  b=h.request.b
  y=h.y
}

test record_calls.copies {
  mut d = record_calls
  tick 8 {
    d.x = clock
    step
    assert(d.y == clock + 6)
    assert(d.a == 1 and d.b == 2)
  }
}
PRP
"$LHD" sim "$W/record_calls.prp" --workdir "$W/record_calls" --diag-fmt pretty

# Array bounds lowered into temporaries use the current iteration's names.
cat > "$W/extent.prp" <<'PRP'
pub mod extent(clock:Clock, x:U8) -> (prev:U8@[]) {
  comptime const rows = 16
  prev = 0
  for i in 0..<2 {
    reg data:[rows/2]U8 = nil
    if x#[0]==i { prev = data[x#[1..+3]] }
    data[0] = (x+i)#[0..+8]
  }
}
PRP
"$LHD" compile "$W/extent.prp" --workdir "$W/extent" --diag-fmt pretty

# A mutable record array written through a run-time index, whole nested paths
# included, must take effect in program order on exactly one row.
cat > "$W/rows.prp" <<'PRP'
type Slot = (data:U8, tag:(a:U3, b:U2))
pub comb rows(a:U2, b:U2, en:Bool, d:U8, x:U8, r:U2) -> (y:U8, z:U3, w:U2) {
  mut m:[4]Slot = nil
  for i in 0..<4 {
    m[i] = (data=x, tag=(a=1, b=2))
  }
  if en {
    m[a].data = d
    m[a].tag.a = 5
  }
  m[b].tag.b = 3
  m[1].data = 7
  m[b].data = m[a].data
  y = m[r].data
  z = m[r].tag.a
  w = m[r].tag.b
}
PRP
cat > "$W/rows_ref.v" <<'V'
module rows(input [1:0] a, input [1:0] b, input en, input [7:0] d, input [7:0] x, input [1:0] r, output [7:0] y, output [2:0] z, output [1:0] w);
 reg [7:0] dd[0:3]; reg [2:0] ta[0:3]; reg [1:0] tb[0:3]; integer i;
 always @* begin
  for (i=0;i<4;i=i+1) begin dd[i]=x; ta[i]=1; tb[i]=2; end
  if (en) begin dd[a]=d; ta[a]=5; end
  tb[b]=3; dd[1]=7; dd[b]=dd[a];
 end
 assign y=dd[r]; assign z=ta[r]; assign w=tb[r];
endmodule
V
"$LHD" compile "$W/rows.prp" --top rows --workdir "$W/rows" --emit "verilog:$W/rows.v" -q > /dev/null
"$LHD" formal lec --impl "verilog:$W/rows.v" --ref "verilog:$W/rows_ref.v" --top rows --workdir "$W/rows_lec" \
  --set formal.effort=proof --diag-fmt pretty > "$W/log" 2>&1
grep -F 'PROVEN-full' "$W/log"
sed 's/m\[b\].data = m/m[b].size = m/' "$W/rows.prp" > "$W/rows_bad.prp"
if "$LHD" compile "$W/rows_bad.prp" --top rows --workdir "$W/rows_bad" --diag-fmt pretty > "$W/log" 2>&1; then
  echo "accepted a write to an unknown field of a run-time row"
  exit 1
fi

# Qualified callees and caller-side constant generics use different scopes.
cat > "$W/line.prp" <<'PRP'
pub comb banks<N>(x:U8) -> (y:U8) {
  y = x ^ N
}
PRP
cat > "$W/caller.prp" <<'PRP'
const line = import("line")
pub mod caller<banks=32>(x:U8) -> (y:U8@[]) {
  y = line.banks<N=banks>(x)
}
PRP
"$LHD" compile "$W/caller.prp" --top caller --workdir "$W/caller" --emit "verilog:$W/caller.v" -q > /dev/null
cat > "$W/caller_ref.v" <<'V'
module caller(input [7:0] x, output [7:0] y);
 assign y = x ^ 8'd32;
endmodule
V
"$LHD" formal lec --impl "verilog:$W/caller.v" --ref "verilog:$W/caller_ref.v" --top caller --workdir "$W/caller_lec" \
  --set formal.effort=proof --diag-fmt pretty > "$W/log" 2>&1
grep -F 'PROVEN-full' "$W/log"

# Inferred array copies keep their three lanes across an indexed update.
cat > "$W/copy_lanes.prp" <<'PRP'
comb combine<P>(lanes:[P]U8) -> (y:U24) {
  y = (lanes[2] << 16) | (lanes[1] << 8) | lanes[0]
}
pub mod copy_lanes<P=3>(lanes:[P]U8, t:U8) -> (y:U24@[]) {
  mut data = lanes
  data[1] = t
  y = combine<P>(lanes=data)
}
PRP
cat > "$W/copy_lanes_ref.v" <<'V'
module copy_lanes(input [23:0] lanes, input [7:0] t, output [23:0] y);
 assign y = {lanes[23:16],t,lanes[7:0]};
endmodule
V
"$LHD" compile "$W/copy_lanes.prp" --top copy_lanes --workdir "$W/copy_lanes" --emit "verilog:$W/copy_lanes.v" -q > /dev/null
"$LHD" formal lec --impl "verilog:$W/copy_lanes.v" --ref "verilog:$W/copy_lanes_ref.v" --top copy_lanes --workdir "$W/copy_lec" \
  --set formal.effort=proof --diag-fmt pretty > "$W/log" 2>&1
grep -F 'PROVEN-full' "$W/log"
