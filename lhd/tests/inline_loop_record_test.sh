#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"

# A specialized caller inlines an already processed comb. The seed of the
# retained loop must survive even when the caller folds the original store.
cat >"$W/priority.prp" <<'EOF'
pub comb priority<width>(data:Unsigned(bits=width)) -> (distance:Unsigned(bits=std.clog2(width))) {
  distance = width-1
  for i in 1..<width {
    if data#[i] != 0 { distance = width-1-i }
  }
}
EOF
cat >"$W/scan.prp" <<'EOF'
const priority = import("priority.priority")
pub comb scan(data:U16, fallback:U4=15) -> (y:U4) {
  const encoded = priority<width=16>(data)
  y = if data == 0 { fallback } else { encoded }
}
EOF
cat >"$W/encoder.prp" <<'EOF'
const scan = import("scan.scan")
pub mod encoder<n>(data:U16) -> (y:U4@[]) {
  y = scan(data)
}
EOF
cat >"$W/fixture.prp" <<'EOF'
const encoder = import("encoder.encoder")

mod source(data:U16) -> (pair:(lo:U8, hi:U8)@[], flag:U1@[]) {
  pair.lo = data#[0..+8]
  pair.hi = data#[8..+8]
  flag = data#[0]
}

pub mod fixture(data:U16) -> (distance:U4@[], reversed:U16@[], swapped:U16@[], flag:U1@[]) {
  distance = encoder<n=16>(data)
  const child = source(data)
  mut box:(pair:(lo:U8, hi:U8), flag:U1)
  box.flag = child.flag
  box.pair = child.pair
  swapped = (box.pair.lo << 8) | box.pair.hi
  flag = box.flag
  reversed = 0
  for i in 0..<16 {
    comptime const offset = if i < 8 { i+8 } else { i-8 }
    reversed#[i] = data#[offset]
  }
}

test fixture.check {
  mut dut = fixture
  tick 16 {
    dut.data = U16(1 << clock)
    step
    const expected = 1 << ((clock+8)%16)
    assert(dut.distance == 15-clock)
    assert(dut.swapped == expected)
    assert(dut.flag == U1(clock == 0))
    assert(dut.reversed == expected)
  }
}
EOF
"$LHD" sim "$W/fixture.prp" --workdir "$W/work" --diag-fmt pretty


# Full-window sign extension synthesizes a width read. Its folded temporary
# must disappear inside match arms, including an inner if expression.
cat >"$W/windows.prp" <<'PRP'
pub mod windows(data:U16, op:U2, narrow:Bool) -> (result:U16@[]) {
  result = 0
  match op {
    == 1 {
      const value = if narrow { data#sext[0..+8] } else { data#sext[..] }
      wrap result = value >> 1
    }
    == 2 { result = data }
  }
}
test windows.shift {
  mut dut = windows
  tick 8 {
    dut.op = clock#[0..+2]
    dut.data = 0x817e
    dut.narrow = clock >= 4
    step
    const shift = if clock < 4 { 0xc0bf } else { 0x3f }
    assert(dut.result == (if clock%4 == 1 { shift } elif clock%4 == 2 { 0x817e } else { 0 }))
  }
}
PRP
"$LHD" sim "$W/windows.prp" --workdir "$W/windows" --diag-fmt pretty

# A typed reset contains an imported record. A default argument forces
# an inner comb to inline before the outer call is specialized.
cat >"$W/pair.prp" <<'PRP'
pub type Pair = (lo:U8, hi:U8)
pub const seed:Pair = (lo=5, hi=2)
pub comb fold(pair:Pair, initial:U2=0) -> (result:U2) {
  mut x:U2 = initial
  for i in 0..<4 {
    x = x | pair.lo#[2*i..+2]
  }
  result = x
}
pub comb read(pair:Pair) -> (bits:U2) {
  bits = fold(pair)
}
PRP
cat >"$W/state.prp" <<'PRP'
const p = import("pair")
pub type State = (pair:p.Pair, id:U8)
pub const initial:State = (pair=p.seed, id=3)
pub comb sum(prior:State) -> (y:U8) {
  y = prior.pair.lo ^ prior.pair.hi
}
PRP
cat >"$W/capture.prp" <<'PRP'
const lib = import("state")
const p = import("pair")
pub mod capture<W=8>(clock:Clock, reset:Reset, data:Unsigned(bits=W), input:p.Pair) -> (y:U8@[], bits:U2@[]) {
  reg state:lib.State:[reset_pin=reset] = lib.initial
  y = lib.sum(prior=state)
  bits = p.read(pair=input)
  state.pair.lo = data
}
test capture.fields {
  mut d = capture
  d.reset = true
  d.data = 8
  d.input.lo = 0x50
  d.input.hi = 0
  step
  d.reset = false
  assert(d.y == 7)
  assert(d.bits == 1)
  d.input.lo = 0x81
  step
  assert(d.y == 10)
  assert(d.bits == 3)
}
PRP
"$LHD" sim "$W/capture.prp" --workdir "$W/record" --diag-fmt pretty
