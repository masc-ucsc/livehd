#!/usr/bin/env bash
# A library characterized for signoff is nearly all CCS, LVF and noise tables
# that no reader of `lhd synth` takes anything from. Such a library is read
# once into a slim copy under <workdir>/liberty/ and every reader (the cell
# scans, the mapper's library, the timers) is handed the copy. The same design
# synthesized with the NLDM library, with its signoff twin read whole, and with
# the twin read through its slim copy must pass with the same diagnostics, QoR
# and timing report; the copy is made once per workdir, and an NLDM library is
# left as it is.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/synth_signed_dead.v"
LIB="$PWD/lhd/tests/abc_arst_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_synth_liberty_slim_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# The signoff twin: the same cells and NLDM tables, plus current, variation and noise tables.
python3 - "$LIB" "$W/signoff.lib" <<'TWIN'
import re, sys
text = open(sys.argv[1]).read()
wave = ", ".join(f"{i * 0.001:.3f}" for i in range(120))
cell = (' dynamic_current () { related_inputs : "A"; switching_group () { pg_current (VDD) {'
        f' vector (pg) {{ reference_time : 0.1; index_3 ("{wave}"); values ("{wave}"); }} }} }} }}\n'
        '    leakage_current () { value : 1.0; }\n')
arc = (f' output_current_rise () {{ vector (ccs) {{ reference_time : 0.1; index_3 ("{wave}"); values ("{wave}"); }} }}'
       f' ocv_sigma_cell_rise (scalar) {{ sigma_type : early; values ("9.0"); }}'
       ' receiver_capacitance2_fall (scalar) { values ("9.0"); }')
text, cells = re.subn(r'(\bcell\s*\([^)]*\)\s*\{)', lambda m: m.group(1) + cell, text)
text, arcs = re.subn(r'(\btiming\s*\(\s*\)\s*\{)', lambda m: m.group(1) + arc, text)
assert cells and arcs, (cells, arcs)
open(sys.argv[2], "w").write(text)
TWIN
# An expression-valued NLDM twin exercises the small-file and streaming paths.
python3 - "$LIB" "$W/expressions.lib" <<'EXPR'
import re, sys
from pathlib import Path
text = Path(sys.argv[1]).read_text().replace("library(abc_arst_q) {", """library(abc_arst_q) {
  factor = 4;
  VDD = 0.07;
  nom_voltage : 0.63 + VDD;
  input_voltage(levels) { vil : 0.3 * VSS; vih : 0.7 * VDD; }
""")
text, count = re.subn(r"(\barea\s*:\s*)([\d.]+)", r"\g<1>(factor + 4) / 8 * \2", text)
assert count and "VDD =" in text
Path(sys.argv[2]).write_text(text)
EXPR
grep -q output_current_rise "$W/signoff.lib" || fail "the signoff twin has no CCS tables"
echo 'create_clock -name clk -period 2 [get_ports clk]' > "$W/c.sdc"
echo 'create_clock -name clk -period 3 [get_ports clk]' > "$W/c3.sdc"

run() { # name library sdc slim-floor
  env LHD_LIBERTY_SLIM_MIN_BYTES="$4" "$LHD" synth --result-json "$W/$1.json" --reader slang --top synth_signed_dead \
    --workdir "$W/W_$1" --emit diagnostics:"$W/$1.diag.jsonl" \
    --set synth.mapper=abc --set synth.liberty="$2" --set synth.sdc="$3" -- "$SRC" > "$W/$1.log" 2>&1 \
    || fail "$1 synth -> $(cat "$W/$1.json" 2>/dev/null)"
  [ -s "$W/W_$1/synth/timing.json" ] || fail "$1 synth wrote no timing report"
}
run nldm "$LIB" "$W/c.sdc" 999999999
run whole "$W/signoff.lib" "$W/c.sdc" 999999999
run slim "$W/signoff.lib" "$W/c.sdc" 1
run kept "$LIB" "$W/c.sdc" 1
run expr_small "$W/expressions.lib" "$W/c.sdc" 999999999
run expr_stream "$W/expressions.lib" "$W/c.sdc" 1
for kind in expr_small expr_stream; do
  grep -Fq 'nom_voltage : 0.7;' "$W/W_$kind"/liberty/*.slim.lib || fail "$kind lost the nominal voltage"
done

[ -z "$(ls "$W/W_whole/liberty" 2>/dev/null)" ] || fail "a library below the floor got a copy: $(ls "$W/W_whole/liberty")"
copy=$(ls "$W"/W_slim/liberty/*.slim.lib 2>/dev/null) || fail "no slim copy under $W/W_slim/liberty"
[ "$(echo "$copy" | wc -l)" -eq 1 ] || fail "more than one slim copy: $copy"
if grep -q -E "output_current|dynamic_current|ocv_sigma|receiver_capacitance|leakage_current" "$copy"; then
  fail "the slim copy still holds signoff tables"
fi
grep -q "cell_rise" "$copy" || fail "the slim copy lost its NLDM tables"
[ "$(wc -c < "$copy")" -lt "$(($(wc -c < "$W/signoff.lib") / 2))" ] || fail "the slim copy is not smaller"
grep -q "slim.lib" "$W/slim.json" || fail "the flow did not read the slim copy"
# An NLDM library has nothing to leave out: no copy, and the next run does not try again.
[ -z "$(ls "$W"/W_kept/liberty/*.slim.lib 2>/dev/null)" ] || fail "an NLDM library got a slim copy"
[ -n "$(ls "$W"/W_kept/liberty/*.whole 2>/dev/null)" ] || fail "an NLDM library was not remembered as read whole"

python3 - "$W" <<'CHECK' || exit 1
import json, os, sys
w = sys.argv[1]
runs = ("nldm", "whole", "slim", "kept", "expr_small", "expr_stream")
def qor(run):
    total = json.load(open(f"{w}/W_{run}/synth/qor.json"))["total"]
    return {k: total.get(k) for k in ("gates", "area", "module_gates", "module_area", "max_delay")}
def codes(run):
    out = []
    path = f"{w}/{run}.diag.jsonl"
    if os.path.exists(path):
        for line in open(path):
            if line.strip():
                rec = json.loads(line)
                if rec.get("code") != "liberty-slim":  # the one record only the slim run has
                    out.append((rec.get("severity"), rec.get("code")))
    return sorted(out)
def numbers(v, path=""):
    if isinstance(v, dict):
        for k, x in v.items():
            yield from numbers(x, f"{path}.{k}")
    elif isinstance(v, list):
        for i, x in enumerate(v):
            yield from numbers(x, f"{path}[{i}]")
    elif isinstance(v, (int, float)) and not isinstance(v, bool):
        if "ms" not in path.lower():
            yield path, v
def timing(run):
    return dict(numbers(json.load(open(f"{w}/W_{run}/synth/timing.json"))))
base = (qor("nldm"), codes("nldm"), timing("nldm"))
if not base[0]["gates"]:
    raise SystemExit(f"FAIL: nothing was mapped: {base[0]}")
for run in runs[1:]:
    got = (qor(run), codes(run), timing(run))
    for what, a, b in zip(("qor.json", "diagnostics", "timing.json"), base, got):
        if a != b:
            diff = {k: (a.get(k), b.get(k)) for k in set(a) | set(b) if a.get(k) != b.get(k)} if isinstance(a, dict) else (a, b)
            raise SystemExit(f"FAIL: {what} of the {run} run differs from the NLDM library's: {str(diff)[:600]}")
CHECK

# The copy is made once: another run in the workdir (a new SDC, so the flow runs) reads the one that is there.
stamp() { python3 -c 'import os, sys; s = os.stat(sys.argv[1]); print(s.st_ino, s.st_mtime_ns)' "$1"; }
before=$(stamp "$copy")
env LHD_LIBERTY_SLIM_MIN_BYTES=1 "$LHD" synth --result-json "$W/again.json" --reader slang --top synth_signed_dead \
  --workdir "$W/W_slim" --set synth.mapper=abc --set synth.liberty="$W/signoff.lib" --set synth.sdc="$W/c3.sdc" -- "$SRC" \
  > "$W/again.log" 2>&1 || fail "second slim synth -> $(cat "$W/again.json" 2>/dev/null)"
[ "$(stamp "$copy")" = "$before" ] || fail "the slim copy was made again"
[ "$(ls "$W"/W_slim/liberty/*.slim.lib | wc -l)" -eq 1 ] || fail "a second slim copy appeared"
echo PASS
