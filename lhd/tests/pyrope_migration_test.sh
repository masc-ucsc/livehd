#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W/lib"

cat >"$W/lib/Ref.prp" <<'EOF'
pub comb Ref(io_req_a:U8, io_req_b:U8=1) -> (io_ans:U8) {
  io_ans = io_req_a ^ io_req_b
}
EOF
cat >"$W/Top.prp" <<'EOF'
// import("missing")
const leaf = import(
  "lib/Ref.Ref"
)
pub comb Top(io_req_a:U8, io_req_b:U8=2) -> (io_ans:U8) {
  io_ans = leaf(io_req_a=io_req_a, io_req_b=io_req_b)
}
pub comb other(io_req_a:U4, io_req_c:U4) -> (io_req_b:U8) {
  io_req_b = io_req_a + io_req_c
}
EOF
"$LHD" pyrope inspect "$W/Top.prp" >"$W/graph.json"
python3 - "$W/graph.json" <<'PY'
import json, sys
graph = json.load(open(sys.argv[1]))
assert len(graph['sources']) == 2
assert graph['imports'] == [{'from':'Top','import':'lib/Ref.Ref','to':'lib/Ref'}]
assert graph['calls'][0]['arguments'][0]['type']=='U8'
request = next(r for r in graph['records'] if r['prefix']=='io_req')
fields = {f['name']:f for f in request['fields']}
assert fields['a']['type_conflict'] and fields['b']['direction_conflict']
assert fields['b']['default_conflict'] and fields['c']['optional']
assert not request['suggest_shared_record']
PY

cat >"$W/Impl.prp" <<'EOF'
pub type Pair<W> = (a:Unsigned(bits=W), b:Unsigned(bits=W))
pub comb calc<W>(item:Pair<W>) -> (out:Unsigned(bits=W)) {
  out = item.a ^ item.b
}
EOF
cat >"$W/spec.json" <<'EOF'
{"implementation":"calc","generics":{"W":8},"ports":{"io_req_a":"item.a","io_req_b":"item.b","io_ans":"out"},"records":{"item":"adapted.Pair<8>"}}
EOF
"$LHD" pyrope adapt "$W/lib/Ref.prp" "$W/Impl.prp" "$W/spec.json" -o "$W/Adapter.prp" >"$W/mapping.json"
python3 - "$W" "$LHD" <<'PY'
import json,sys,subprocess
w,lhd=sys.argv[1:]
m=json.load(open(w+'/mapping.json'))
assert m['phase']=='after_reset' and len(m['ports'])==3
out = subprocess.check_output([lhd,'lec',*m['lec_args'],'--workdir',w+'/check'], text=True)
assert '"verdict":"proven-full"' in out,out
PY
sed 's/item.b/item.a/' "$W/spec.json" >"$W/duplicate.json"
if "$LHD" pyrope adapt "$W/lib/Ref.prp" "$W/Impl.prp" "$W/duplicate.json" -o "$W/bad.prp"; then
  echo 'Duplicate destination accepted' >&2
  exit 1
fi
test ! -e "$W/bad.prp"

cat >"$W/guard.prp" <<'EOF'
pub comb tap(value:U3) -> (seen:U3) { seen = value }
test tap.check {
  mut dut = tap
  tick 320 {
    if clock >= 80 and clock < 144 {
      dut.value = 7 - (clock-80)/8
    } else {
      dut.value = 0
    }
    step
    if clock >= 80 and clock < 144 {
      assert(dut.seen == 7 - (clock-80)/8)
    }
  }
}
EOF

cat >"$W/lanes.prp" <<'EOF'
pub comb send(data:U512) -> (result:U512) { result = data }
test send.check {
  mut dut = send
  tick 3 {
    mut x:U64 = clock
    for i in 0..<8 {
      x = x + i
    }
    const b:U64 = 0xdeadbeef
    dut.data = (x,b,x,b,x,b,x,b)#[..]
    step
    assert(dut.result#[0..+64] == 28+clock)
    assert(dut.result#[448..+64] == 0xdeadbeef)
  }
}
EOF

cat >"$W/shape.prp" <<'EOF'
pub comb shape(x:U8) -> (z:U8) {
  mut box:(pair:(lo:U8,hi:U8),valid:U1)
  box.valid = 0
  box.pair = (lo=x,other=x)
  z = box.pair.lo
}
EOF

"$LHD" sim "$W/guard.prp" --workdir "$W/guard"
"$LHD" sim "$W/lanes.prp" --workdir "$W/lanes"

# The true arm needs three bits and the else path retains the original bounds.
sed 's/value:U3/value:U2/' "$W/guard.prp" >"$W/narrow.prp"
sed 's/dut.value = 0/dut.value = clock/' "$W/guard.prp" >"$W/escape.prp"
sed 's|dut.value = 7 - (clock-80)/8|const index:U3 = clock#[0..+3]\n      dut.value = U5(1 << index)#[0..+3]|' "$W/guard.prp" >"$W/shift.prp"
for bad in narrow escape shift; do
  if "$LHD" sim "$W/$bad.prp" --workdir "$W/$bad" --diag-fmt pretty >"$W/$bad.out" 2>&1; then
    echo "unsafe $bad accepted" >&2
    exit 1
  fi
done
grep -F 'under guard 80 <= clock <= 143' "$W/narrow.out"
grep -F 'range [0, 319]' "$W/escape.out"
grep -F 'cast range [0, 31]' "$W/shift.out"
if "$LHD" compile "$W/shape.prp" --workdir "$W/shape" --diag-fmt pretty >"$W/shape.out" 2>&1; then
  exit 1
fi
grep -F 'selected `box.pair`, expected {hi, lo}, got {lo, other}' "$W/shape.out"

cat >"$W/repack.prp" <<'EOF'
pub comb repack(x:U8, y:U8, choose:Bool) -> (data:U8) {
  type Op = (first:U8, second:U8)
  type Row = (op:Op, active:Bool)
  mut payload:Op = (first=x, second=y)
  payload.second = x ^ y
  const row:Row = (op=payload, active=choose)
  data = if row.active { row.op.second } else { row.op.first }
}

test repack.current {
  mut dut = repack
  tick 2 {
    dut.x = 0x32
    dut.y = 0x37
    dut.choose = clock != 0
    step
    assert(dut.data == (if clock != 0 { 5 } else { 0x32 }))
  }
}
EOF
"$LHD" sim "$W/repack.prp" --workdir "$W/repack"

cat >"$W/records.prp" <<'EOF'
pub type Op = (a:U8,b:U8)

mod pass<P>(clock:Clock, item:P) -> (output:P@[], active:U1@[]) {
  output = item
  active = 1
}

mod relay<Payload,ways=4>(clock:Clock, item:Payload, choose:Bool) -> (value:U8@[]) {
  type Row = (op:Payload, ways:Unsigned(bits=ways))
  const input:Row = (op=item, ways=9)
  const sent = pass<P=Row>(clock=clock,item=input)
  const next:Row = if choose { sent.output } else { input }
  mut copy = next
  copy.op.a = next.op.a ^ next.ways
  value = copy.op.a ^ next.op.b
}

pub mod records(clock:Clock, x:U8, choose:Bool) -> (value:U8@[]) {
  const item:Op = (a=x,b=x^3)
  const out = relay<Payload=Op>(clock=clock,item=item,choose=choose)
  value = out.value
}

test records.specialized {
  mut dut = records
  tick 4 {
    dut.x = clock
    dut.choose = clock != 0
    step
    assert(dut.value == 10)
  }
}
EOF
"$LHD" sim "$W/records.prp" --workdir "$W/records"
# Defer a generic shape check only until the concrete type is known.
sed 's/const input:Row = (op=item/const input:Row = (op=(a=3, c=3)/' "$W/records.prp" >"$W/mismatch.prp"
if "$LHD" compile "$W/mismatch.prp" --top records --workdir "$W/mismatch" --diag-fmt pretty >"$W/mismatch.out" 2>&1; then
  echo "specialization silently accepted the wrong fields" >&2
  exit 1
fi
grep -F 'expected {op.a, op.b, ways}, got {op.a, op.c, ways}' "$W/mismatch.out"
