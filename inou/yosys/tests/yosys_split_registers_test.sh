#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# yosys.split_registers: a register that separate processes write in slices becomes one flop per bit by default.
# `false` keeps one flop per slice. Both yosys readers, the names of the flops, and the equivalence of both forms with
# the source. Any other value is refused.
set -u
W="${TEST_TMPDIR:-/tmp/yosys_split_registers_$$}"
mkdir -p "$W"
LHD="${LHD:-$PWD/lhd/lhd}"
[[ -x "$LHD" ]] || LHD="$PWD/bazel-bin/lhd/lhd"
fail() { echo "FAIL: $*" >&2; exit 1; }

# Two entries of a small array: a process each, with its own enable. `n` is written whole.
cat >"$W/slices.v" <<'V'
module slices(input clk, rst, input [1:0] we, input [3:0] d, input sel, output [3:0] q, output reg [1:0] n);
  reg [7:0] m;
  always @(posedge clk) if (rst) m[3:0] <= 4'd0; else if (we[0]) m[3:0] <= d;
  always @(posedge clk) if (rst) m[7:4] <= 4'd0; else if (we[1]) m[7:4] <= d;
  always @(posedge clk) if (rst) n <= 2'd0; else n <= n + 2'd1;
  assign q = sel ? m[7:4] : m[3:0];
endmodule
V

# A wrong second slice, for the control of the equivalence check.
sed 's/m\[7:4\] <= d/m[7:4] <= ~d/' "$W/slices.v" >"$W/wrong.v"

# name:width:flops of each register, in order
registers() { # lg folder
  "$LHD" tool register "lg:$1" --top slices | python3 -c '
import json, sys
rows = [json.loads(line) for line in sys.stdin if line.startswith("{\"t\":\"register\"")]
print(*sorted("%s:%d:%d" % (r["name"], r["width"], r["cells"]) for r in rows))'
}
verdict() { # ref impl workdir
  "$LHD" lec --ref "$1" --impl "$2" --top slices --workdir "$3" --set formal.effort=proof 2>/dev/null | grep -o '"verdict":"[^"]*"' | head -1
}

for reader in yosys-slang yosys-verilog; do
  for value in unset true false; do
    run="$W/$reader-$value"
    set --
    [[ $value == unset ]] || set -- --set "yosys.split_registers=$value"
    "$LHD" compile "$W/slices.v" --reader "$reader" --top slices --workdir "$run/w" --emit-dir "lg:$run/lg" "$@" >"$run.log" 2>&1 \
      || { tail -20 "$run.log" >&2; fail "$reader, $value: compile failed"; }
    want="m:8:8 n:2:1"
    [[ $value == false ]] && want="m[3:0]:4:1 m[7:4]:4:1 n:2:1"
    got=$(registers "$run/lg")
    [[ "$got" == "$want" ]] || fail "$reader, $value: registers '$got', expected '$want'"
    v=$(verdict "verilog:$W/slices.v" "lg:$run/lg" "$run/lec")
    [[ "$v" == *proven-full* || "$v" == *proven-bounded* ]] || fail "$reader, $value: not proven equivalent to the source ($v)"
  done
  v=$(verdict "verilog:$W/wrong.v" "lg:$W/$reader-false/lg" "$W/$reader-wrong")
  [[ "$v" == *refuted* ]] || fail "$reader: a wrong slice was not refuted ($v)"
done

if "$LHD" compile "$W/slices.v" --reader yosys-slang --top slices --workdir "$W/bad" --set yosys.split_registers=maybe >"$W/bad.log" 2>&1; then
  fail "yosys.split_registers=maybe was accepted"
fi
grep -q "unrecognized split_registers maybe option" "$W/bad.log" || { tail -5 "$W/bad.log" >&2; fail "refused without the reason"; }
echo "PASS: slices of a register split into bits by default, stay whole with yosys.split_registers=false, and are equivalent either way"
