#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# lhd_ff_merge (inou/yosys/yosys_ff_merge.cpp): a variable written by more than one clocked process
# (IEEE-illegal for always_ff) keeps every write, and the process later in the source wins in a cycle where
# several write (the native slang reader's rule; simulators differ in that cycle). Both yosys readers used to
# build one flop per process and the importer kept only one of them (yosys-slang lost the first process's
# writes, yosys-verilog the second's).
#
#   * ff_merge.sv through both yosys readers: a warning names each variable and its processes, and the
#     netlist is equivalent to the source read by the native reader (which already had this rule);
#   * ff_merge_two_clocks.sv: writers on different clocks cannot share one flop, so both readers refuse it;
#   * ff_merge_unread.sv: the same with a variable whose stored value nothing reads (a static function's loop
#     counter) is accepted, and the netlist has only the flops of the outputs;
#   * ff_merge_unread_bad.sv: one path reads the stored value, so it is refused.
set -u
W="${TEST_TMPDIR:-/tmp/yosys_ff_merge_$$}"
mkdir -p "$W"
LHD="${LHD:-$PWD/lhd/lhd}"
[[ -x "$LHD" ]] || LHD="$PWD/bazel-bin/lhd/lhd"
T=inou/yosys/tests
fail() { echo "FAIL: $*" >&2; exit 1; }

for reader in yosys-slang yosys-verilog; do
  "$LHD" compile "$T/ff_merge.sv" --reader "$reader" --top ff_merge --workdir "$W/w_$reader" \
    --emit "verilog:$W/ff_merge_$reader.v" >"$W/$reader.log" 2>&1 \
    || { tail -20 "$W/$reader.log" >&2; fail "ff_merge.sv ($reader): compile failed"; }
  for v in x y z; do
    grep -q "\\\\$v.* is written by [23] clocked processes" "$W/$reader.log" \
      || { grep -i warn "$W/$reader.log" >&2; fail "ff_merge.sv ($reader): no warning for variable $v"; }
  done
  grep -q "Merged 3 variable(s)" "$W"/w_$reader/logs/*yosys_tolg*.log \
    || fail "ff_merge.sv ($reader): lhd_ff_merge did not merge the three variables"
  "$LHD" lec --impl "verilog:$W/ff_merge_$reader.v" --ref "verilog:$T/ff_merge.sv" --top ff_merge \
    --workdir "$W/lec_$reader" -q >"$W/lec_$reader.log" 2>&1 \
    || { cat "$W/lec_$reader.log" >&2; fail "ff_merge.sv ($reader): the netlist is not equivalent to the source"; }

  for top in ff_merge_two_clocks ff_merge_unread_bad; do
    if "$LHD" compile "$T/$top.sv" --reader "$reader" --top "$top" \
      --workdir "$W/w_${top}_$reader" >"$W/${top}_$reader.log" 2>&1; then
      fail "$top.sv ($reader): writers on two clocks were accepted"
    fi
    grep -rq "different clocks or edges" "$W/${top}_$reader.log" "$W/w_${top}_$reader" \
      || { tail -20 "$W/${top}_$reader.log" >&2; fail "$top.sv ($reader): refused without the reason"; }
  done

  "$LHD" compile "$T/ff_merge_unread.sv" --reader "$reader" --top ff_merge_unread --workdir "$W/w3_$reader" \
    --emit "verilog:$W/ff_merge_unread_$reader.v" >"$W/unread_$reader.log" 2>&1 \
    || { tail -20 "$W/unread_$reader.log" >&2; fail "ff_merge_unread.sv ($reader): a variable nothing reads was refused"; }
  # The yosys-verilog reader expands each call with its own variables, so only read_slang shares the counter.
  [[ "$reader" == yosys-verilog ]] || grep -q "nothing reads the stored value" "$W"/w3_$reader/logs/*yosys_tolg*.log \
    || fail "ff_merge_unread.sv ($reader): lhd_ff_merge did not drop the counter's flops"
  "$LHD" lec --impl "verilog:$W/ff_merge_unread_$reader.v" --ref "verilog:$T/ff_merge_unread.sv" --top ff_merge_unread \
    --workdir "$W/lec3_$reader" -q >"$W/lec3_$reader.log" 2>&1 \
    || { cat "$W/lec3_$reader.log" >&2; fail "ff_merge_unread.sv ($reader): the netlist is not equivalent to the source"; }
done
echo "PASS: every clocked writer of a shared variable is kept; the later one wins; two clocks are refused, unless nothing reads the variable"
