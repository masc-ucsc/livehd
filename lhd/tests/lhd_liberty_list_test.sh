#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# synth.liberty as a comma-separated list, read in order like repeated OpenROAD read_liberty calls, and options read
# from a file (`lhd @FILE`, as gcc/clang response files):
#   1. one corner split into two views (and a macro of other units) maps and times as one library;
#   2. the same cells at another operating condition are another corner: the slowest maps and times setup;
#   3. one operating condition has one model per cell: the first read is kept and the other reported;
#   4. a missing list entry and a missing options file are directed errors.
set -u

LHD="${LHD:-lhd/lhd}"
T="$PWD/lhd/tests"
W="${TEST_TMPDIR:-/tmp/lhd_liberty_list_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# run NAME LIBERTY-LIST: the options go through a file, the sources stay on the command line.
run() {
  cat > "$W/$1.opts" <<OPTS
# written by lhd_liberty_list_test.sh
--top liberty_list   --workdir '$W/$1'
--set synth.mapper=abc --set "synth.liberty=$2"
${3:-}
--result-json $W/$1.json --emit diagnostics:$W/$1.diag.jsonl \\
  --emit-dir verilog:$W/$1.netv
OPTS
  "$LHD" synth "@$W/$1.opts" -- "$T/liberty_list.v" > "$W/$1.log" 2>&1
}

field() {  # field NAME PYTHON-EXPRESSION over the result (r), its qor (q) and the diagnostics (d)
  python3 - "$W/$1.json" "$W/$1.diag.jsonl" "$2" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
q = r.get('qor', {})
d = [json.loads(line) for line in open(sys.argv[2]) if line.strip()]
print(eval(sys.argv[3]))
PY
}
DELAY="q['sta']['designs'][0]['max_delay']"
LIBRARY="q['abc']['library'].split('/')[-1]"
INPUTS="sorted(i.split('/')[-1] for i in r['inputs'])"
CORNERS="[m['message'] for m in d if m['code'] == 'liberty-corners'][0]"

# 1. One corner in two views. The table template both name with different axes keeps each view's axes.
run ss "$T/liberty_list_comb_ss.lib, $T/liberty_list_seq_ss.lib,$T/liberty_list_macro.lib" || fail "ss list -> $(cat "$W/ss.json" 2>/dev/null)"
merged=$(ls "$W/ss/liberty/"*.lib) || fail "no merged library under the workdir"
[ "$(echo "$merged" | wc -l)" -eq 1 ] || fail "one corner is one merged library: $merged"
grep -q 'lu_table_template *(delay_3x3__lib1)' "$merged" || fail "the flop view lost its own table axes"
grep -q 'liberty_list_ram' "$merged" && fail "the macro of other units was merged into the standard cells"
grep -q 'DFFx1' "$W/ss.netv/liberty_list.v" || fail "no flop cell from the second view"
grep -Eq 'XOR2x1|NAND2x1|NOR2x1' "$W/ss.netv/liberty_list.v" || fail "no combinational cell from the first view"
[ "$(field ss "$INPUTS")" = "['liberty_list.v', 'liberty_list_comb_ss.lib', 'liberty_list_macro.lib', 'liberty_list_seq_ss.lib']" ] \
  || fail "the declared inputs are the files named: $(field ss "$INPUTS")"
case "$(field ss "$CORNERS")" in *"3 files, one corner P1_V0.63_T100"*) ;; *) fail "corner summary: $(field ss "$CORNERS")" ;; esac
field ss "[m['message'] for m in d if m['code'] == 'liberty-separate']" | grep -q 'liberty_list_macro.lib: kept as its own library' \
  || fail "the macro library is not reported as kept apart"
run ff "$T/liberty_list_comb_ff.lib,$T/liberty_list_seq_ff.lib" || fail "ff list -> $(cat "$W/ff.json" 2>/dev/null)"

# 2. Both corners in one list, in any order: mapped and setup-timed at the slow one.
both_libs="$T/liberty_list_comb_ff.lib,$T/liberty_list_seq_ss.lib,$T/liberty_list_seq_ff.lib,$T/liberty_list_comb_ss.lib"
run both "$both_libs" \
  || fail "two-corner list -> $(cat "$W/both.json" 2>/dev/null)"
[ "$(ls "$W/both/liberty/"*.lib | wc -l)" -eq 2 ] || fail "two corners are two merged libraries"
case "$(field both "$CORNERS")" in
  *"4 files, 2 corners (ranked by inverter FO4 delay)"*"P1_V0.77_T0 = hold"*"P1_V0.63_T100 = setup"*) ;;
  *) fail "corner summary: $(field both "$CORNERS")" ;;
esac
case "$(field both "$LIBRARY")" in *.P1_V0.63_T100.lib) ;; *) fail "mapped with $(field both "$LIBRARY"), not the slow corner" ;; esac
[ "$(field both "$DELAY")" = "$(field ss "$DELAY")" ] || fail "setup delay $(field both "$DELAY") is not the slow corner's $(field ss "$DELAY")"
python3 -c "import sys; sys.exit(0 if float(sys.argv[1]) > 1.5 * float(sys.argv[2]) else 1)" "$(field ss "$DELAY")" "$(field ff "$DELAY")" \
  || fail "the slow corner ($(field ss "$DELAY")) is not slower than the fast one ($(field ff "$DELAY"))"
grep '"severity":"warning"' "$W/both.diag.jsonl" | grep -qv '"code":"unplaced-wire-estimate"' && fail "a clean two-corner list warns: $(cat "$W/both.diag.jsonl")"
cat > "$W/hold.sdc" <<'SDC'
create_clock -name clk -period 1000 [get_ports clk]
set_propagated_clock [get_clocks clk]
SDC
run hold "$both_libs" "--set 'synth.sdc=$W/hold.sdc'" || fail "two-corner clock timing: $(cat "$W/hold.log")"
CLOCK_CORNERS="sorted(set(p['corner'].split('/')[-1].split('.', 1)[1] for p in q['sta']['designs'][0]['propagated_clock_sinks']))"
[ "$(field hold "$CLOCK_CORNERS")" = "['P1_V0.63_T100.lib', 'P1_V0.77_T0.lib']" ] || fail "fast STA did not load both corners"

# 3. The same cell twice at ONE operating condition: the first definition, and a warning that names the file.
sed 's/values("20, 22, 26"/values("90, 92, 96"/' "$T/liberty_list_comb_ss.lib" > "$W/stale_ss.lib"
cmp -s "$T/liberty_list_comb_ss.lib" "$W/stale_ss.lib" && fail "the stale library does not differ"
run stale "$T/liberty_list_comb_ss.lib,$T/liberty_list_seq_ss.lib,$W/stale_ss.lib" || fail "stale list -> $(cat "$W/stale.json" 2>/dev/null)"
field stale "[m['message'] for m in d if m['severity'] == 'warning']" | grep -q 'stale_ss.lib: 2 cells are defined earlier.*first definition is kept (INVx1, NAND2x1)' \
  || fail "no warning for the cell defined twice: $(cat "$W/stale.diag.jsonl")"
[ "$(field stale "$DELAY")" = "$(field ss "$DELAY")" ] || fail "the later definition changed the timing"

# 4. Directed errors.
run missing "$T/liberty_list_comb_ss.lib,$W/absent.lib" && fail "a missing list entry was accepted"
[ "$(field missing "r['error']['class']")" = missing_file ] || fail "missing entry: $(cat "$W/missing.json")"
field missing "r['error']['message']" | grep -q "absent.lib" || fail "the error does not name the missing file"
"$LHD" synth "@$W/absent.opts" --result-json "$W/noopts.json" > "$W/noopts.log" 2>&1 && fail "a missing options file was accepted"
grep -q 'options file not found' "$W/noopts.log" "$W/noopts.json" 2>/dev/null || fail "missing options file: $(cat "$W/noopts.log")"
echo PASS
