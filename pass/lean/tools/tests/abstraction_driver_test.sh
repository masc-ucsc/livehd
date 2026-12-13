#!/usr/bin/env bash
set -euo pipefail
# abstraction_driver_test.sh: the abstraction driver's search on toy designs (fixtures/abstraction).
# Needs lhd (LHD), the native proof tools (SYM_NAT), Verilator on PATH, and the rIC3 tool bundle
# (RIC3_TOOLS, default ~/.local/opt/ric3-tools).
#
#   scripts/abs_leaf.py on toyq.sv (a two-entry FIFO): the faithful search keeps `ord`, `bag` and
#     `cap2` and refutes `cap1` with a real trace; the point (fifo, unchanged, 2); its spec facts and
#     REFINEMENT PROVED (the map and the invariant kept by Houdini); the cheap oracle finds no
#     violation and IC3 seeded with the candidates proves them
#   abs_leaf.py on toyq_lifo.sv (the same storage popping the newest entry): `ord` refuted with a
#     real trace, `bag` and `cap2` kept, `cap1` refuted: the point (bag, unchanged, 2), whose spec
#     the spec-facts check refuses (a bag's pop is not Moore: the negative control of the family)
#   scripts/abs_cegar.py on two toyq abstractions in series against a FIFO of 4: refinements driven
#     by counterexamples up to (fifo, unchanged, 2) twice, every coarsening rejected, and the final
#     vector's check INVARIANT PROVED
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/abstraction_driver_test}"
FX="$SCRIPT_DIR/fixtures/abstraction"
S="$ROOT/pass/lean/tools/scripts"
PY="${PYTHON:-python3}"
: "${LHD:?set LHD}" "${SYM_NAT:?set SYM_NAT}"
command -v verilator >/dev/null || { echo "FAIL: verilator not on PATH"; exit 1; }
for t in sym_verify sym_refmap; do bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" "$SYM_NAT/$t" >/dev/null 2>&1 || true; done
rm -rf -- "$OUT"; mkdir -p "$OUT"
expect() { # <json file> <python expression over r> <what>
  "$PY" -I -c "import json,sys; r=json.load(open(sys.argv[1])); sys.exit(0 if ($2) else 1)" "$1" \
    || { cat "$1"; echo "FAIL: $3"; exit 1; }
  echo "ok: $3"
}
"$PY" -I "$S/abs_leaf.py" toyq "$OUT/toyq" "$FX/toyq.sv" > "$OUT/toyq.log" 2>&1 || { cat "$OUT/toyq.log"; echo "FAIL: abs_leaf toyq"; exit 1; }
L="$OUT/toyq/leaf.json"
expect "$L" "r['point'] == {'order_f': 'fifo', 'data_f': 'unchanged', 'cap_f': 2}" "toyq: the point (fifo, unchanged, 2)"
expect "$L" "{x['constraint']: x['verdict'] for x in r['lattice']} == {'ord_f': 'sound', 'bag_f': 'sound', 'cap2_f': 'sound', 'cap1_f': 'refuted'}" "toyq: ord, bag, cap2 sound; cap1 refuted"
expect "$L" "r['verdict'].startswith('REFINEMENT PROVED')" "toyq: REFINEMENT PROVED from the kept map"
expect "$L" "'\"violation\": null' in r['simulation'] and '\"last\": \"proved\"' in r['ic3_seeded']" "toyq: no violation in simulation; IC3 seeded proves the candidates"
"$PY" -I "$S/abs_leaf.py" toyq_lifo "$OUT/lifo" "$FX/toyq_lifo.sv" > "$OUT/lifo.log" 2>&1 || { cat "$OUT/lifo.log"; echo "FAIL: abs_leaf toyq_lifo"; exit 1; }
L="$OUT/lifo/leaf.json"
expect "$L" "{x['constraint']: x['verdict'] for x in r['lattice']} == {'ord_f': 'refuted', 'bag_f': 'sound', 'cap2_f': 'sound', 'cap1_f': 'refuted'}" "toyq_lifo: ord refuted (a real trace), bag and cap2 sound, cap1 refuted"
expect "$L" "r['point'] == {'order_f': 'bag', 'data_f': 'unchanged', 'cap_f': 2}" "toyq_lifo: the point (bag, unchanged, 2)"
expect "$L" "[s for s in r['steps'] if s['step'] == 'specfacts'][0]['result'].startswith('SPEC FACTS FAIL: [moore pop_f')" "toyq_lifo: the bag spec refused by the spec-facts check (not Moore)"
"$PY" -I "$S/abs_cegar.py" "$FX/cegar_toyq2.json" "$OUT/cegar" > "$OUT/cegar.log" 2>&1 || { cat "$OUT/cegar.log"; echo "FAIL: abs_cegar"; exit 1; }
C="$OUT/cegar/cegar.json"
expect "$C" "r['final']['vector'] == [{'order_f': 'fifo', 'data_f': 'unchanged', 'cap_f': 2}] * 2" "cegar: the adequate vector (fifo, unchanged, 2) twice"
expect "$C" "sum(1 for s in r['steps'] if s['phase'] == 'refine' and s.get('refined')) >= 3 and all(s['goal'] == 'fails' and s['witness'] for s in r['steps'] if s['phase'] == 'coarsen')" "cegar: refinements driven by counterexamples; every coarsening rejected with its counterexample"
expect "$C" "r['final']['trusted'].startswith('  RESULT: INVARIANT PROVED')" "cegar: the final vector's check INVARIANT PROVED"
echo "PASS abstraction_driver_test"
