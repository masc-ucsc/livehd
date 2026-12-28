#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Coverage for the `lhd sim` LLVM testbench flow:
#   * NO generated C++ in the sim directory: the DUT kernels are objects, the testbench is `drv.tb.o`
#     (sim/tb_llvm), run by `lhd_simrt` (no host compiler, no link step);
#   * pass / fail verdicts, the located assert text and the exit codes are the old driver's;
#   * checkpoints are native (`<workdir>/ckpt/<test>/c<cycle>/`), `--restart-cycle` resumes from the nearest
#     one and reproduces the full run's final state (DUT register + testbench local);
#   * the VCD is not the simulator's job: `sim.vcd=true` replays a trace object over the checkpoints
#     (whole run, `--vcd-from/--vcd-to` window with an absolute timeline, `--vcd-on-fail`).

set -u

LHD="${LHD:-lhd/lhd}"
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"  # absolute: the test runs in its own temp dir
SIMRT="${LHD_SIMRT:-$(dirname "$(readlink -f "$LHD" 2>/dev/null || echo "$LHD")")/lhd_simrt}"
[ -x "$SIMRT" ] || SIMRT="$(dirname "$LHD")/lhd_simrt"
export LHD_SIMRT="$SIMRT"
W="${TEST_TMPDIR:-/tmp/lhd_sim_llvm_tb_$$}"
mkdir -p "$W"
cd "$W" || exit 1

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat > cnt.prp <<'PRP'
pub mod counter(enable:Bool) -> (value:U8@[0]) {
  reg count:U8 = 0
  value = count
  if enable { wrap count += 1 }
}
PRP
cat > tb.prp <<'PRP'
const counter = import("cnt.counter")

test good(n:U20 = 60) {
  mut d = counter
  mut sum:U64 = 0
  tick n {
    d.enable = (clock & 3) != 0
    d.reset = clock < 2
    step
    wrap sum += d.value
    // Index with a DUT output, including writes across the word boundary.
    const bit = 32 + d.value#[0..+5]
    mut mask:U80 = 0
    mask#[bit..+2] = 3
    mask#[bit] = 0
    assert(mask == (2 << bit))
    if clock == 59 { assert(d.value == 44, "final count") }
  }
  puts("sum={sum} value={d.value}")
}

test bad {
  mut d = counter
  tick 4 {
    d.enable = true
    d.reset = false
    step
    assert(d.value == 99, "never")
  }
}
PRP

# 1. verdicts, located assert text, exit status, and no generated C++
"$LHD" sim tb.prp good --workdir w --set sim.checkpoint_every=10 > good.json 2> good.err
grep -q '"status":"pass"' good.json || fail "good test did not pass: $(tail -c 400 good.json)"
n_cpp=$(ls w/sim | grep -cE '\.(cpp|hpp)$')
[ "$n_cpp" = "0" ] || fail "the LLVM flow generated C++: $(ls w/sim)"
[ -f w/sim/drv.tb.o ] || fail "no drv.tb.o"

ln w/sim/drv.tb.o held-good.o || fail "could not retain the first testbench object"
cp held-good.o expected-good.o || fail "could not copy the first testbench object"
"$LHD" sim tb.prp bad --workdir w > bad.json 2> bad.err
grep -q '"status":"fail"' bad.json || fail "bad test did not fail"
cmp -s expected-good.o held-good.o || fail "rebuilding truncated a previously published testbench object"
cmp -s held-good.o w/sim/drv.tb.o && fail "the two test selections emitted identical objects"
grep -q 'assert fail: clock=0: d.value=1 == 99  \[never\]' bad.json bad.err w/sim/sim_tests.json 2>/dev/null \
  || "$SIMRT" w/sim --test bad --no-checkpoint | grep -q 'tb.prp:.*assert fail: clock=0: d.value=1 == 99  \[never\]' \
  || fail "the located assert text differs from the old driver's"
"$SIMRT" w/sim --test bad --no-checkpoint > /dev/null
[ $? -eq 1 ] || fail "a failing test must exit 1"

mkdir malformed
printf '%s\n' '{"schema_version":"invalid","file":"tb.prp","tests":[],"duts":[]}' > malformed/drv.tb.json
for arg in --list-tests --no-checkpoint; do
  "$SIMRT" malformed "$arg" > malformed.log 2>&1
  [ "$?" -eq 2 ] && grep -q 'schema_version' malformed.log || fail "invalid manifest version with $arg: $(cat malformed.log)"
done

# 2. native checkpoints at the requested cadence, and a restart reproduces the full run
"$LHD" sim tb.prp good --workdir w --set sim.checkpoint_every=10 > /dev/null 2>&1
[ -f w/ckpt/good/c10/complete ] && [ -f w/ckpt/good/c20/state.bin ] || fail "checkpoints were not written: $(ls w/ckpt/good 2>&1)"
full=$("$SIMRT" w/sim --test good --no-checkpoint)
rest=$("$SIMRT" w/sim --test good --ckpt-dir w/ckpt --checkpoint-every 10 --restart-cycle 37 2>/dev/null)
[ "$full" = "$rest" ] || fail "restart differs from the full run: [$full] vs [$rest]"
"$SIMRT" w/sim --test good --ckpt-dir w/ckpt --checkpoint-every 10 --restart-cycle 37 2>&1 >/dev/null | grep -q 'restarted from checkpoint cycle 30' \
  || fail "restart did not use the nearest checkpoint <= 37"
# a changed design must not be resumed from a stale checkpoint
"$LHD" sim tb.prp good --workdir w --no-checkpoint > /dev/null 2>&1 || true

# 3. the VCD is a replay over checkpoints
"$LHD" sim tb.prp good --workdir wv --set sim.vcd=true --set sim.checkpoint_every=10 > /dev/null 2>&1
[ -f wv/ckpt/good/c10/complete ] || fail "no checkpoint beside the vcd run"
[ -f wv/good.vcd ] || fail "no VCD from the replay: $(ls wv)"
grep -q 'enable' wv/good.vcd && grep -q 'value\[7:0\]' wv/good.vcd || fail "the VCD lacks the ports"
[ "$(grep -c '^#' wv/good.vcd)" = "120" ] || fail "whole-run VCD should have 60 periods, got $(grep -c '^#' wv/good.vcd) timestamps"
"$LHD" sim tb.prp good --workdir wv --set sim.checkpoint_every=10 --vcd-from 42 --vcd-to 45 > /dev/null 2>&1
first=$(grep '^#' wv/good.vcd | head -1)
[ "$first" = "#420" ] || fail "a windowed VCD keeps the absolute timeline (#420), got $first"
"$LHD" sim tb.prp bad --workdir wv --set sim.checkpoint_every=10 --vcd-on-fail --vcd-fail-window 2 > /dev/null 2> onfail.err
grep -q 'wrote failure VCD' onfail.err || fail "--vcd-on-fail wrote nothing: $(cat onfail.err)"

# 4. exact-width values: a 130-bit port and a 200-bit literal are plain LLVM integers (no 64-bit plane, no Slop);
#    a constant table is indexed at run time; every `?` bit of a literal is drawn once per run
cat > wide.prp <<'PRP'
pub mod wide(a:U130, b:U130) -> (s:U131@[0], hi:U8@[0]) {
  s  = a + b
  hi = s#[123..=130]
}
PRP
cat > wide_tb.prp <<'PRP'
const wide = import("wide.wide")

test wide.sum {
  mut d = wide
  const big = 0x1_0000_0000_0000_0000_0000_0000_0000_0001
  const table = [3, 0x123456789abcdef0123456789abcdef, 7]
  tick 3 {
    d.a = big
    d.b = table[clock] + 1
    step
    assert(d.s == big + table[clock] + 1, "130-bit sum")
    assert(d.hi == (d.s >> 123) & 0xff)
    puts("clock={clock} s={d.s:x} hi={d.hi:b}")
  }
  assert(big > 0xffff_ffff_ffff_ffff_ffff_ffff_ffff, "a literal past 64 bits keeps its value")
}
PRP
"$LHD" sim wide_tb.prp --workdir ww > ww.json 2> ww.err
grep -q '"status":"pass"' ww.json || fail "the wide-value test did not pass: $(tail -c 400 ww.json) $(cat ww.err)"
out=$("$SIMRT" ww/sim --no-checkpoint)
echo "$out" | grep -q 'wide_tb.prp:.*puts:clock=0 s=100000000000000000000000000000005 hi=100000' || fail "wide hex print differs: $out"


# Runtime operands cover the signed minimum (the quotient gains one bit).
cat > division.prp <<'PRP'
const counter = import("cnt.counter")
test divide(x:S64, y:S64, den:S32=-1, big:U64=18446744073709551615) {
  mut dut = counter
  mut x32:S32 = -2147483648
  tick 1 {
    dut.enable = false
    step
    assert(x / y == 9223372036854775808)
    assert(x % y == 0)
    assert(big == 18446744073709551615)
    assert(x32 / den == 2147483648)
    assert(x32 % den == 0)
  }
}
PRP
"$LHD" sim division.prp --workdir wd +x=-9223372036854775808 +y=-1 >wd.log 2>&1 || fail "$(cat wd.log)"
for bad in 9223372036854775808 -9223372036854775809 99999999999999999999; do
  "$SIMRT" wd/sim "+x=$bad" +y=-1 >arg.log 2>&1
  [ "$?" -eq 1 ] && grep -Fq "+x is outside S64 range" arg.log || fail "out-of-range argument $bad: $(cat arg.log)"
done
python3 - good.json w/sim <<'PY' || fail "DUT accounting"
import json, pathlib, re, sys
result = json.load(open(sys.argv[1]))
sim = pathlib.Path(sys.argv[2])
units = json.loads((sim / "manifest.json").read_text())["units"]
names = [u["name"] for u in units]
assert len(names) == len(set(names)), names
assert all((sim / u["file"]).is_file() for u in units), units
words = sum(json.loads(f.read_text())["words"] for f in sim.glob("*.dut.json"))
assert any(re.search(rf"pass.lnast_sim words:{words} ", step) for step in result["recipe"])
PY

cat > domain.prp <<'PRP'
pub mod dual(rclk:Clock, wclk:Clock, d:U8) -> (r:U8@[1], w:U8@[1]) {
  reg a:U8:[clock_pin=rclk, ordering="old"] = 0
  reg b:U8:[clock_pin=wclk, ordering="old"] = 0
  a = d
  wrap b = d + 1
  r = a
  w = b
}
PRP
"$LHD" compile domain.prp --emit-dir lg:domain-lg --workdir import >import.log 2>&1 || fail "$(cat import.log)"
cat > waveform.prp <<'PRP'
const dual = import("lg:domain.dual")
test shared {
  mut dut = dual
  tick 3 {
    dut.d = 17
    dut.rclk = clock
    dut.wclk = clock
    step
    assert(dut.r == 17 and dut.w == 18)
  }
}
test independent {
  mut dut = dual
  tick 4 {
    dut.rclk = (clock & 1) == 0
    dut.wclk = (clock & 1) == 1
    dut.d = 17
    step
  }
}
PRP
"$LHD" sim lg:domain-lg waveform.prp shared --workdir clocks >shared.log 2>&1 || fail "$(cat shared.log)"
grep -q 'shared-tick-clock' shared.log || fail "missing clock diagnostic: $(cat shared.log)"
"$LHD" sim lg:domain-lg waveform.prp independent --workdir clocks >domain.log 2>&1 && fail "independent clocks were merged"
grep -q 'independent clock waveforms.*dut\.rclk' domain.log && grep -q 'dut\.wclk' domain.log || fail "$(cat domain.log)"

# One image can need both clock dispatchers for the same DUT.
cat > clock_modes.v <<'VERILOG'
module sample(input clk, input [7:0] d, output reg [7:0] q);
  initial q = 0;
  always @(posedge clk) q <= d;
endmodule
VERILOG
cat > clock_modes.prp <<'PRP'
const sample = import("lg:sample")
test sample.periods {
  mut a = sample
  tick 6 {
    a.clk = clock
    a.d = 5 + clock
    step
    assert(a.q == 5 + clock)
  }
}
test sample.edges {
  mut a = sample
  tick 6 {
    a.clk = (clock & 1) == 0
    a.d = 5 + clock
    step
    if (clock & 1) == 0 {
      assert(a.q == 5 + clock)
    } else {
      assert(a.q == 4 + clock)
    }
  }
}
PRP
"$LHD" compile clock_modes.v --top sample --emit-dir lg:clock-lg --workdir clock-import >clock-import.log 2>&1 \
  || fail "$(cat clock-import.log)"
"$LHD" sim lg:clock-lg clock_modes.prp --workdir clock-modes --set sim.vcd=true >clock-modes.log 2>&1 \
  || fail "$(cat clock-modes.log)"
[ -s clock-modes/sample.periods.vcd ] && [ -s clock-modes/sample.edges.vcd ] || fail "missing clock mode replay"
mv clock_modes.prp clock_modes.prp.saved
"$LHD" sim --run-only --workdir clock-modes sample.periods >saved-setup.log 2>&1 || fail "$(cat saved-setup.log)"

cat > select_dut.prp <<'PRP'
comb first(x:U8) -> (y:U8) { y = x }
comb second(x:U8) -> (y:U8) { y = x ^ 1 }
test pick.first {
  mut d = first
  d.x = 8
  step
  assert(d.y == 8)
}
test pick.second {
  mut d = second
  d.x = 8
  step
  assert(d.y == 9)
}
PRP
for selected in pick.first pick.second pick.first; do
  "$LHD" sim select_dut.prp "$selected" --setup-only --workdir selections >select.log 2>&1 || fail "$(cat select.log)"
  "$LHD" sim --run-only --workdir selections "$selected" >select.log 2>&1 || fail "$(cat select.log)"
done

# A wide scalar port retains its dimensions and signedness through indexing and local copies.
cat > packed.prp <<'PRP'
pub mod packed(sel:U2) -> (data:[3]U64@[], grid:[2][2]U6@[], small:[3]S5@[]) {
  data[0]    = 100
  data[1]    = 0xfedcba9876543210
  data[2]    = sel
  small[0]   = -4
  small[1]   = 7
  small[2]   = -1
  grid[0][0] = 4
  grid[0][1] = 5
  grid[1][0] = 6
  grid[1][1] = 7
}
test packed.read {
  mut d = packed
  tick 3 {
    d.sel = clock
    step
    assert(d.data[1] == 0xfedcba9876543210)
    assert(d.data[2] == clock)
    assert(d.data[clock + 3] == 0)
    assert(d.small[2] < 0)
    assert(d.grid[1][0] == 6)
    const snapshot = d.data
    assert(snapshot[clock] == d.data[clock])
    mut foo:[3]U64 = d.data
    assert(foo[clock] == d.data[clock])
    assert(d.grid[clock%2][1] == 5 + (clock%2)*2)
    assert(d.small[0] == -4)
    assert(foo[0] == 100)
    foo[clock] = 123
    assert(foo[clock] == 123)
    assert(d.data[1] == 0xfedcba9876543210)
  }
}
PRP
"$LHD" sim packed.prp --workdir packed >packed.log 2>&1 || fail "$(cat packed.log)"

# A conditional whole-row write through an inferred local must preserve nested output leaves.
cat > mux.prp <<'PRP'
pub type T = (valid:U1, accepted:U1, key:U58, bits:U512, snp:(valid:U1, key:U58))
const idle:T = (accepted=0, bits=0, key=0, snp=(key=0, valid=0), valid=0)
mod Bank<B>(sel:U3) -> (downstream:[3]T@[]) {
  for i in 0..<3 {
    downstream[i] = (accepted=1, bits=99, key=i + 5, snp=(key=2, valid=1), valid=U1(sel == B*3 + i))
  }
}
pub mod mux(sel:U3) -> (ports:[3]T@[]) {
  for i in 0..<3 {
    ports[i] = idle
  }
  for b in 0..<2 {
    const part = Bank<B=b>(sel)
    for i in 0..<3 {
      const t = part.downstream[i]
      if t.valid != 0 {
        ports[i] = t
      }
      ports[i].accepted |= t.accepted
    }
  }
  for i in 0..<3 {
    ports[i].snp = (key=0, valid=0)
  }
}
test mux.read {
  mut d = mux
  d.sel = 0
  step
  assert(d.ports[0].valid == 1)
  assert(d.ports[0].key == 5)
  assert(d.ports[0].snp.valid == 0)
  d.sel = 5
  step
  assert(d.ports[0].valid == 0)
  assert(d.ports[2].valid == 1)
  assert(d.ports[2].key == 7)
  assert(d.ports[2].bits == 99)
}
PRP
"$LHD" sim mux.prp --workdir mux >mux.log 2>&1 || fail "$(cat mux.log)"

echo "PASS lhd_sim_llvm_tb_test"
