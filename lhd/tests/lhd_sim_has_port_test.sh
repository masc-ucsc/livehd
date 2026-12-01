#!/usr/bin/env bash
# One Pyrope testbench drives three variants of the same DUT through `import("lg:dut")`: a Pyrope module with an
# extra output port, one without it, and a Verilog module compiled to an lg: library (no extra port either).
# `acc has "extra"` is a compile-time constant in a test: the arm reading `acc.extra` must be dropped for the DUTs
# without the port, before any field resolution (it used to fail "instance 'acc' used as a value" on the Pyrope
# DUT and "unknown field 'extra' on instance 'acc'" on the Verilog lg).
set -euo pipefail

LHD="${LHD_BIN:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_sim_has_port_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat >"$W/with.prp" <<'EOF'
mod dut(a:U8) -> (o:U9@[0], extra:U9@[0]) {
  o = a + 1
  extra = a + 7
}
EOF

cat >"$W/without.prp" <<'EOF'
mod dut(a:U8) -> (o:U9@[0]) {
  o = a + 1
}
EOF

cat >"$W/without.v" <<'EOF'
module dut(input [7:0] a, output [8:0] o);
  assign o = {1'b0, a} + 9'd1;
endmodule
EOF

cat >"$W/tb.prp" <<'EOF'
const d = import("lg:dut")

test d.probe() {
  mut acc = d
  acc.a = 3
  step
  assert(acc.o == 4)
  if acc has "extra" {
    if acc.extra != 0 {
      const stamp = acc.extra - 1
      puts("EXTRA {stamp}")
    }
  } else {
    puts("NOEXTRA")
  }
  const v = if acc has 'extra' { acc.extra } else { 0 }
  puts("V {v}")
}
EOF

run() {  # run TAG DESIGN -> the sim log
  "$LHD" sim "$2" "$W/tb.prp" --workdir "$W/sim_$1" --diag-fmt pretty >"$W/$1.log" 2>&1 \
    || { cat "$W/$1.log" >&2; fail "$1: lhd sim failed"; }
  grep -q "PASS d.probe" "$W/$1.log" || { cat "$W/$1.log" >&2; fail "$1: test did not pass"; }
}

run with "$W/with.prp"
grep -q "puts:EXTRA 9" "$W/with.log" || fail "with: the has-true arm did not run"
grep -q "puts:V 10" "$W/with.log" || fail "with: the has-true if-value is wrong"
! grep -q "NOEXTRA" "$W/with.log" || fail "with: the has-false arm ran"

run without "$W/without.prp"
grep -q "puts:NOEXTRA" "$W/without.log" || fail "without: the has-false arm did not run"
grep -q "puts:V 0" "$W/without.log" || fail "without: the has-false if-value is wrong"

"$LHD" compile verilog --top dut --emit-dir lg:"$W/lg" --workdir "$W/compile" -q -- "$W/without.v" \
  || fail "the Verilog DUT did not compile"
run verilog "lg:$W/lg"
grep -q "puts:NOEXTRA" "$W/verilog.log" || fail "verilog: the has-false arm did not run"
grep -q "puts:V 0" "$W/verilog.log" || fail "verilog: the has-false if-value is wrong"

echo "PASS: \`inst has \"port\"\` picks the test arms per DUT variant (Pyrope with/without the port, Verilog lg)"
