#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# lhd --bench (core/bench.hpp): a Chrome trace-event JSON of the run's phases plus a text table.
#   1. --bench=PATH writes the trace and the table, lists both as outputs and, with -q, prints nothing;
#   2. plain --bench writes ./lhd_bench.json and prints the table;
#   3. the run_id does not change with --bench;
#   4. a synthesis run shows its steps as phases, with the memory and the busy threads of the process over time;
#   5. a process started below a traced run records into its owner's directory instead of a trace of its own;
#   6. a value-less --bench= and a value on --bench-hw are usage errors.
set -u

LHD="$PWD/${LHD:-lhd/lhd}"
T="$PWD/lhd/tests"
W="${TEST_TMPDIR:-/tmp/lhd_bench_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

check() {  # check TRACE PYTHON-EXPRESSION over the events (e) and the phase names (phases)
  python3 - "$1" "$2" <<'PY' || fail "$1: $2"
import json, sys
e = json.load(open(sys.argv[1]))
begun = [x for x in e if x['ph'] == 'B']
ended = [x for x in e if x['ph'] == 'E']
phases = [x['name'] for x in begun]
counters = {x['name'] for x in e if x['ph'] == 'C'}
sys.exit(0 if eval(sys.argv[2]) else 1)
PY
}

# 1. an explicit path, quiet
mkdir -p "$W/out/trace.json.d"
printf 'keep\n' > "$W/out/trace.json.d/keep"
"$LHD" compile "$T/liberty_list.v" --top liberty_list --emit "verilog:$W/a.v" --workdir "$W/w1" \
  --bench="$W/out/trace.json" -q --result-json "$W/r1.json" > "$W/1.out" 2> "$W/1.err" || fail "compile --bench: $(cat "$W/1.err")"
[ -s "$W/out/trace.json" ] || fail "no trace"
[ -s "$W/out/trace.txt" ] || fail "no table"
[ ! -s "$W/1.err" ] || fail "-q must keep the table off stderr: $(cat "$W/1.err")"
[ "$(cat "$W/out/trace.json.d/keep")" = "keep" ] || fail "the trace touched an existing directory"
[ -z "$(ls -A "$W/out" | grep '^\.lhd-bench-')" ] || fail "the children directory must not outlive the run"
check "$W/out/trace.json" "len(begun) == len(ended) and len(begun) >= 3"
check "$W/out/trace.json" "phases[0] == 'lhd compile verilog' and 'inou.slang' in phases"
check "$W/out/trace.json" "all(k in ended[0]['args'] for k in ('wall_ms', 'cpu_ms', 'threads', 'mem_mb', 'mem_peak_mb'))"
check "$W/out/trace.json" "'mem_mb' in counters and 'threads_busy' in counters"
grep -q '^lhd bench: lhd compile verilog: ' "$W/out/trace.txt" || fail "table header: $(cat "$W/out/trace.txt")"
grep -q '^    inou.slang ' "$W/out/trace.txt" || fail "table rows: $(cat "$W/out/trace.txt")"
python3 - "$W/r1.json" "$W/out/trace.json" "$W/out/trace.txt" <<'PY' || fail "the trace and its table are outputs of the run"
import json, sys
outputs = json.load(open(sys.argv[1]))['outputs']
sys.exit(0 if sys.argv[2] in outputs and sys.argv[3] in outputs else 1)
PY

# 2. the default path, table on stderr
mkdir -p "$W/cwd"
(cd "$W/cwd" && "$LHD" compile "$T/liberty_list.v" --top liberty_list --emit "verilog:$W/b.v" --bench \
  --result-json "$W/r2.json" > "$W/2.out" 2> "$W/2.err") || fail "compile --bench (default path): $(cat "$W/2.err")"
[ -s "$W/cwd/lhd_bench.json" ] && [ -s "$W/cwd/lhd_bench.txt" ] || fail "no ./lhd_bench.json"
grep -q '^lhd bench: lhd compile verilog: ' "$W/2.err" || fail "the table goes to stderr: $(cat "$W/2.err")"
grep -q 'trace: lhd_bench.json' "$W/2.err" || fail "the trace is named: $(cat "$W/2.err")"

# 3. not an input of the run
"$LHD" compile "$T/liberty_list.v" --top liberty_list --emit "verilog:$W/c.v" -q --result-json "$W/r3.json" > /dev/null 2>&1 \
  || fail "compile without --bench"
id() { sed 's/.*"run_id":"\([^"]*\)".*/\1/' "$1"; }
[ -n "$(id "$W/r3.json")" ] && [ "$(id "$W/r2.json")" = "$(id "$W/r3.json")" ] || fail "--bench changed the run_id"
cmp -s "$W/b.v" "$W/c.v" || fail "--bench changed the output"

# 4. a synthesis run: its steps are phases
LIBS="$T/liberty_list_comb_ss.lib,$T/liberty_list_seq_ss.lib"
"$LHD" synth "$T/liberty_list.v" --top liberty_list --workdir "$W/w4" --set synth.mapper=abc --set "synth.liberty=$LIBS" \
  --bench="$W/synth.json" --bench-hw -q --result-json "$W/r4.json" > "$W/4.out" 2>&1 || fail "synth --bench: $(cat "$W/4.out")"
check "$W/synth.json" "phases[0] == 'lhd synth verilog'"
check "$W/synth.json" "all(p in phases for p in ('synth.liberty', 'inou.slang', 'pass.abc'))"
check "$W/synth.json" "len(begun) == len(ended)"
grep -q 'max thr' "$W/synth.txt" || fail "table columns: $(cat "$W/synth.txt")"
grep -q '^    pass.abc ' "$W/synth.txt" || fail "pass.abc row: $(cat "$W/synth.txt")"
if grep -rqs -e '--bench' "$W/w4" --include='*.json' --include='*.txt'; then
  fail "--bench must not be part of the recorded invocation: $(grep -rls -e '--bench' "$W/w4")"
fi
(cd "$W/w4/synth" && "$LHD" synth --bench=replay.json -q --result-json "$W/replay.json") \
  > "$W/replay.out" 2>&1 || fail "synth replay --bench: $(cat "$W/replay.out")"
[ -s "$W/w4/synth/replay.json" ] && [ -s "$W/w4/synth/replay.txt" ] || fail "replay trace belongs in the invoking directory"
python3 - "$W/replay.json" "$W/w4/synth/replay.json" "$W/w4/synth/replay.txt" <<'PY' || fail "replay lost its bench outputs"
import json, sys
outputs = json.load(open(sys.argv[1]))['outputs']
sys.exit(0 if sys.argv[2] in outputs and sys.argv[3] in outputs else 1)
PY

# 5. below a traced run: a fragment in the owner's directory, no trace of its own
mkdir -p "$W/owner.d" "$W/child"
(cd "$W/child" && LHD_BENCH_CHILDREN="$W/owner.d" "$LHD" compile "$T/liberty_list.v" --top liberty_list --emit "verilog:$W/d.v" \
  --bench -q --result-json "$W/r5.json" > "$W/5.out" 2>&1) || fail "compile below a traced run: $(cat "$W/5.out")"
[ ! -e "$W/child/lhd_bench.json" ] || fail "a child must not write a trace of its own"
ls "$W/owner.d"/*.json > /dev/null 2>&1 || fail "no fragment in the owner's directory"
ls "$W/owner.d"/*.sum > /dev/null 2>&1 || fail "no summary line in the owner's directory"
(printf '[\n{"ph":"M","pid":0,"tid":0,"name":"process_name","args":{"name":"owner"}}'; cat "$W/owner.d"/*.json; printf '\n]\n') > "$W/merged.json"
check "$W/merged.json" "'inou.slang' in phases and len(begun) == len(ended)"

# 6. usage errors
"$LHD" compile "$T/liberty_list.v" --top liberty_list --bench= -q > "$W/6a.out" 2>&1 && fail "--bench= must fail"
grep -q 'expects a file path' "$W/6a.out" || fail "--bench= message: $(cat "$W/6a.out")"
"$LHD" compile "$T/liberty_list.v" --top liberty_list --bench-hw=1 -q > "$W/6b.out" 2>&1 && fail "--bench-hw=1 must fail"
grep -q 'does not take a value' "$W/6b.out" || fail "--bench-hw=1 message: $(cat "$W/6b.out")"
"$LHD" compile "$T/liberty_list.v" --bench="$W/invalid.json" --bogus -q > "$W/6c.out" 2>&1 && fail "unknown option must fail"
[ ! -e "$W/invalid.json" ] || fail "an invalid invocation wrote a trace"

echo "PASS: lhd_bench_test"
