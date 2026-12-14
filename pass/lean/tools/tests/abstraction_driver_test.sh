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
#     real trace, `bag` and `cap2` kept, `cap1` refuted: the point (bag, unchanged, 2). Its spec
#     with one shared pop channel (the pick a response word) is refused by the spec-facts check (not
#     Moore: the negative control); its slot form (one push and one pop channel per slot) passes,
#     and the stack refines it (safety; the bottom slot's pop and the top slot's push are not ranked:
#     a stack can starve its bottom entry)
#   abs_leaf.py on toyr.sv (toyq with a redundant flag driving empty_o): the storage templates miss
#     the flag's relation to the count, so Houdini drops the interface constraints; the
#     counterexample-driven repair (abs_repair.py) adds a guarded constant the cheap oracle mined and
#     the counterexample violates, the constraints are kept in the next round; the rank search finds
#     no rank for the pop until the progress repair adds the converse fact from a rank obligation's
#     counterexample; REFINEMENT PROVED with every channel ranked
#   abs_leaf.py on toyq at one more entry than its capacity (`--cap-plus 1`): the push's rank 0
#     fails (the spec allows a push the RTL is not ready for); abs_rank.py chooses `blocked` (it waits
#     on the pop); REFINEMENT PROVED with progress
#   abs_sim.py on toym.sv (a slave with a request/beats protocol and its own rule monitor `ok`):
#     random inputs break the rules at cycle 1; the protocol-respecting master keeps them for 3000
#     cycles, requests and last beats firing
#   scripts/abs_cegar.py on two toyq abstractions in series against a FIFO of 4: refinements driven
#     by counterexamples up to (fifo, unchanged, 2) twice, every coarsening rejected, and the final
#     vector's check INVARIANT PROVED
#   abs_cegar.py on a mixed system (cegar_mixed.json: a buffer component of the family `buffers`
#     feeding a one-place relay of the fixture family `relay`, fam_relay.py) against a FIFO of 3:
#     four refinements driven by counterexamples, across both families, to (fifo, unchanged, 2) and
#     the relay's data unchanged; every coarsening rejected with its counterexample; the final
#     vector's IC3 proof certified by certifaiger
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
expect "$L" "[s for s in r['steps'] if s['step'] == 'specfacts'][0]['result'].startswith('SPEC FACTS PROVED')" "toyq_lifo: the bag point's slot form passes the spec-facts check"
expect "$L" "r['verdict'].startswith('REFINEMENT PROVED') and r['unranked'] == ['pop_f_0', 'push_f_1']" "toyq_lifo: the stack refines its bag point (bottom pop and top push unranked)"
# the negative control: the same point with one shared pop channel is not Moore
echo '{"family": "buffers", "name": "lifo_shared", "params": {"streams": [{"name": "f", "fields": [["data", 4]]}]}, "point": {"order_f": "bag", "data_f": "unchanged", "cap_f": 2}}' > "$OUT/lifo_shared.json"
"$PY" -I "$S/abs_dsl.py" gen "$OUT/lifo_shared.json" "$OUT/lifo_shared" > /dev/null
"$LHD" compile "$OUT/lifo_shared/lifo_shared.sv" --reader yosys-slang --top lifo_shared --set yosys.setundef=zero \
  --emit-dir "lg:$OUT/lifo_shared/w/lg" --workdir "$OUT/lifo_shared/w/wc" > /dev/null 2>&1
"$LHD" compile "lg:$OUT/lifo_shared/w/lg" --top lifo_shared --workdir "$OUT/lifo_shared/w/we" --emit-dir "lean:$OUT/lifo_shared/lean" \
  --set formal.lean.mode=verified_compiler --set formal.lean.max_width=0 > /dev/null 2>&1
"$SYM_NAT/sym_refmap" specfacts "$OUT/lifo_shared/lifo_shared.specfacts" "solver:$SYM_NAT/cadical" "work:$OUT/lifo_shared/work" \
  > "$OUT/lifo_shared.log" 2>&1 || true
grep -q "SPEC FACTS FAIL: \[moore pop_f" "$OUT/lifo_shared.log" || { cat "$OUT/lifo_shared.log"; echo "FAIL: the shared-pop bag spec was not refused"; exit 1; }
echo "ok: the shared-pop bag spec refused by the spec-facts check (not Moore)"
"$PY" -I "$S/abs_leaf.py" toyr "$OUT/toyr" "$FX/toyr.sv" > "$OUT/toyr.log" 2>&1 || { cat "$OUT/toyr.log"; echo "FAIL: abs_leaf toyr"; exit 1; }
L="$OUT/toyr/leaf.json"
expect "$L" "r['repair']['constraints']['rounds'][0]['ok']['ok_ord_f'] == 'dropped' and any(n.startswith('kg_') for n in r['repair']['constraints']['rounds'][0]['added']['invs'])" "toyr: constraints dropped at first; the repair adds a guarded constant from the counterexample"
expect "$L" "{x['constraint']: x['verdict'] for x in r['lattice']} == {'ord_f': 'sound', 'bag_f': 'sound', 'cap2_f': 'sound', 'cap1_f': 'refuted'}" "toyr: after the repair ord, bag, cap2 sound; cap1 refuted"
expect "$L" "r['rank_search'][0]['chosen']['pop_f'] is None and r['progress_repair'][0]['added'] and r['rank_search'][-1]['chosen'] == {'push_f': 0, 'pop_f': 0}" "toyr: no rank for the pop until the progress repair adds the converse fact"
expect "$L" "r['verdict'].startswith('REFINEMENT PROVED') and r['unranked'] == []" "toyr: REFINEMENT PROVED, every channel ranked"
"$PY" -I "$S/abs_leaf.py" toyq "$OUT/toyq3" "$FX/toyq.sv" --cap-plus 1 > "$OUT/toyq3.log" 2>&1 || { cat "$OUT/toyq3.log"; echo "FAIL: abs_leaf toyq --cap-plus 1"; exit 1; }
L="$OUT/toyq3/leaf.json"
expect "$L" "r['point']['cap_f'] == 3 and r['rank_search'][-1]['chosen'] == {'push_f': 1, 'pop_f': 0}" "toyq at capacity 3: the push's rank zero fails, blocked (waits on the pop) chosen"
expect "$L" "r['verdict'].startswith('REFINEMENT PROVED') and r['unranked'] == []" "toyq at capacity 3: REFINEMENT PROVED with progress"
# the protocol-respecting master on toym
"$LHD" compile "$FX/toym.sv" --reader yosys-slang --top toym --set yosys.setundef=zero --emit-dir "lg:$OUT/toym/w/lg" \
  --workdir "$OUT/toym/w/wc" > /dev/null 2>&1
"$LHD" compile "lg:$OUT/toym/w/lg" --top toym --workdir "$OUT/toym/w/we" --emit-dir "lean:$OUT/toym/lean" \
  --set formal.lean.mode=verified_compiler --set formal.lean.max_width=0 > /dev/null 2>&1
"$PY" -I "$S/abs_sim.py" toym "$OUT/toym/lean/toym_io.json" "$OUT/toym/rand" "$FX/toym.sv" --hold rst_ni=1 --asm ok --cycles 3000 > /dev/null
expect "$OUT/toym/rand/sim.json" "r['asm_failed'] is not None and r['asm_failed'] < 10" "toym: random inputs break the master's rules within 10 cycles"
"$PY" -I "$S/abs_sim.py" toym "$OUT/toym/lean/toym_io.json" "$OUT/toym/master" "$FX/toym.sv" --hold rst_ni=1 --asm ok --cycles 3000 \
  --master "$FX/toym_master.json" --record "1:a_valid,a_ready,d_valid,d_ready,d_last" > /dev/null
expect "$OUT/toym/master/sim.json" "r['asm_failed'] is None and r['cycles'] == 3000 and sum(1 for x in r['records']['1'] if x[0] and x[1]) > 100 and sum(1 for x in r['records']['1'] if x[2] and x[3] and x[4]) > 100" "toym: the master keeps the rules for 3000 cycles (over 100 requests and last beats)"
"$PY" -I "$S/abs_cegar.py" "$FX/cegar_toyq2.json" "$OUT/cegar" > "$OUT/cegar.log" 2>&1 || { cat "$OUT/cegar.log"; echo "FAIL: abs_cegar"; exit 1; }
C="$OUT/cegar/cegar.json"
expect "$C" "r['final']['vector'] == [{'order_f': 'fifo', 'data_f': 'unchanged', 'cap_f': 2}] * 2" "cegar: the adequate vector (fifo, unchanged, 2) twice"
expect "$C" "sum(1 for s in r['steps'] if s['phase'] == 'refine' and s.get('refined')) >= 3 and all(s['goal'] == 'fails' and s['witness'] for s in r['steps'] if s['phase'] == 'coarsen')" "cegar: refinements driven by counterexamples; every coarsening rejected with its counterexample"
expect "$C" "r['final']['trusted'].startswith('  RESULT: INVARIANT PROVED')" "cegar: the final vector's check INVARIANT PROVED"
"$PY" -I "$S/abs_cegar.py" "$FX/cegar_mixed.json" "$OUT/cegar_mixed" > "$OUT/cegar_mixed.log" 2>&1 || { cat "$OUT/cegar_mixed.log"; echo "FAIL: abs_cegar mixed"; exit 1; }
C="$OUT/cegar_mixed/cegar.json"
expect "$C" "r['final']['vector'] == {'q': {'order_f': 'fifo', 'data_f': 'unchanged', 'cap_f': 2}, 'r': {'data': 'unchanged'}}" "cegar mixed: the adequate vector across two families"
expect "$C" "{s['refined']['component'] for s in r['steps'] if s['phase'] == 'refine' and s.get('refined')} == {'q', 'r'} and all(s['goal'] == 'fails' and s['witness'] for s in r['steps'] if s['phase'] == 'coarsen')" "cegar mixed: refinements of both components driven by counterexamples; every coarsening rejected"
expect "$C" "r['final']['certified'] is True" "cegar mixed: the final vector's IC3 proof certified by certifaiger"
echo "PASS abstraction_driver_test"
