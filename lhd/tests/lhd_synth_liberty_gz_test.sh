#!/usr/bin/env bash
# A gzipped Liberty works for the whole `lhd synth` flow (fpu pyrope2 nit): the
# mapper (ABC) always read a .lib.gz, but the timing report, the fast ranker,
# the stage timer, the domino/PCRS Liberty readers, the SDC time unit
# (liberty_sdc_units) and the pass/liberty cell scans (DFF pick, tech proxy)
# took the compressed bytes as Liberty text. The same design synthesized with
# the plain and the gzipped library (abc_arst_q.lib, time_unit 1ns, with an
# SDC so the period is scaled by that unit) must pass with the same
# diagnostics, QoR and timing report.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/synth_signed_dead.v"
LIB="$PWD/lhd/tests/abc_arst_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_synth_liberty_gz_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

gzip -c "$LIB" > "$W/lib.lib.gz"
echo 'create_clock -name clk -period 2 [get_ports clk]' > "$W/c.sdc"
for kind in plain gz; do
  lib="$LIB"
  [ "$kind" = plain ] || lib="$W/lib.lib.gz"
  "$LHD" synth --result-json "$W/$kind.json" --reader slang --top synth_signed_dead --workdir "$W/W_$kind" \
    --emit diagnostics:"$W/$kind.diag.jsonl" \
    --set synth.mapper=abc --set synth.liberty="$lib" --set synth.sdc="$W/c.sdc" -- "$SRC" > "$W/$kind.log" 2>&1 \
    || fail "$kind synth -> $(cat "$W/$kind.json" 2>/dev/null)"
  [ -s "$W/W_$kind/synth/timing.json" ] || fail "$kind synth wrote no timing report"
done
python3 - "$W/W_plain/synth/qor.json" "$W/W_gz/synth/qor.json" "$W/plain.diag.jsonl" "$W/gz.diag.jsonl" \
  "$W/W_plain/synth/timing.json" "$W/W_gz/synth/timing.json" <<'CHECK' || exit 1
import json, os, sys
# The library path itself is recorded; every measured number must agree.
a, b = (json.load(open(f))["total"] for f in sys.argv[1:3])
keys = ("gates", "area", "module_gates", "module_area", "max_delay")
na = {k: a.get(k) for k in keys}
nb = {k: b.get(k) for k in keys}
if not na["gates"] or na != nb:
    raise SystemExit(f"FAIL: qor.json differs between the plain and the gzipped Liberty: {na} vs {nb}")
def codes(path):
    if not os.path.exists(path):
        return []
    out = []
    for line in open(path):
        line = line.strip()
        if line:
            rec = json.loads(line)
            out.append((rec.get("severity"), rec.get("code")))
    return sorted(out)
da, db = codes(sys.argv[3]), codes(sys.argv[4])
if da != db:
    raise SystemExit(f"FAIL: diagnostics differ between the plain and the gzipped Liberty: {da} vs {db}")
def numbers(v, path=""):
    # Every number of the timing report (paths to files are strings, skipped).
    if isinstance(v, dict):
        for k, x in v.items():
            yield from numbers(x, f"{path}.{k}")
    elif isinstance(v, list):
        for i, x in enumerate(v):
            yield from numbers(x, f"{path}[{i}]")
    elif isinstance(v, (int, float)) and not isinstance(v, bool):
        yield path, v
ta = dict(numbers(json.load(open(sys.argv[5]))))
tb = dict(numbers(json.load(open(sys.argv[6]))))
diff = {k: (ta.get(k), tb.get(k)) for k in set(ta) | set(tb) if ta.get(k) != tb.get(k) and "ms" not in k.lower()}
if diff:
    raise SystemExit(f"FAIL: timing.json differs between the plain and the gzipped Liberty: {dict(list(diff.items())[:8])}")
CHECK
echo PASS
