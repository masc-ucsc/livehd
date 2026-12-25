#!/usr/bin/env bash
# bridge_test.sh OUT_DIR [--text-only]: the bridge, `RV32_Arch_Model` equal to Sail's model on ClassI
# (milestone M2.4, LIFTRV32Sail/Sail_Bridge).
#   1. LIFTRV32Sail/Sail_Bridge/Gen/*.lean is what Sail_Bridge/gen_bridge.py makes (the 32-way register
#      lemmas come from one template);
#   2. no Sail_Bridge module has a `sorry`, `native_decide`, `bv_decide`, `axiom` or `implemented_by`;
#   (--text-only stops here: the quick tier)
#   3. Sail/intake/fetch_runtime.sh, then lake builds LIFTRV32Sail.Sail_Bridge.Audit: the bridge and its
#      `#audit_axioms` lines, each of which fails the build on an axiom beyond the standard three;
#   4. the build printed every gate line of Audit.lean, each naming only axioms among propext,
#      Classical.choice and Quot.sound (the build also checks every term of the generated module
#      LIFTRV32Sail/ISemTerms.lean against the reading of Sail's execute, milestone G5a:
#      Sail_Bridge/ISemSailRead.lean);
#   5. LIFTRV32Sail/ISemTerms.lean is byte for byte what pass/ISA/Generator/gen_isem_terms.py writes from
#      that reading (--check).
# Prints `PASS bridge_test: ...` (exit 0) or `FAIL bridge_test: ...` (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SR="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$SR/../../../.." && pwd)"
B="$SR/LIFTRV32Sail/Sail_Bridge"
OUT="${1:?usage: bridge_test.sh OUT_DIR [--text-only]}"
MODE="${2:-}"
fail() { echo "FAIL bridge_test: $*"; exit 1; }
mkdir -p "$OUT"

python3 "$B/gen_bridge.py" "$OUT/gen" > /dev/null || fail "gen_bridge.py failed"
n=0
for f in "$OUT"/gen/*.lean; do
  n=$((n + 1))
  cmp -s "$f" "$B/Gen/$(basename "$f")" || fail "$B/Gen/$(basename "$f") is not what gen_bridge.py makes (diff $f)"
done
[[ $n -gt 0 ]] || fail "gen_bridge.py wrote no file"
[[ $(ls "$B"/Gen/*.lean | wc -l) -eq $n ]] || fail "Sail_Bridge/Gen has a file gen_bridge.py does not make"
bad=$(grep -rn -E '\bsorry\b|native_decide|bv_decide|^\s*axiom\b|implemented_by' "$B" --include=*.lean | head -3)
[[ -z "$bad" ]] || fail "a forbidden word in the bridge: $bad"
texts="Gen ($n files) is gen_bridge.py's, no sorry/native_decide/bv_decide/axiom"
if [[ "$MODE" == --text-only ]]; then
  echo "PASS bridge_test: $texts (text only)"
  exit 0
fi

bash "$SR/Sail/intake/fetch_runtime.sh" > "$OUT/fetch_runtime.log" 2>&1 || fail "fetch_runtime.sh failed ($OUT/fetch_runtime.log)"
(cd "$ROOT/formal/lean" && lake build LIFTRV32Sail.Sail_Bridge.Audit) > "$OUT/build.log" 2>&1 ||
  fail "lake build LIFTRV32Sail.Sail_Bridge.Audit failed ($OUT/build.log)"
want=$(grep -c '^#audit_axioms' "$B/Audit.lean")
std='(propext|Classical\.choice|Quot\.sound)'
# a message longer than Lean's width (120) wraps its axiom list over several lines, each continuation
# line starting with a space: join them to the message's first line before counting
joined=$(awk 'NR > 1 && /^ / { sub(/^ +/, " "); line = line $0; next }
              { if (NR > 1) print line; line = $0 } END { if (NR) print line }' "$OUT/build.log")
got=$(grep -cE "Sail_Bridge/Audit\.lean:.*(depends on axioms: \[$std(, $std)*\]|does not depend on any axioms)" <<< "$joined")
# lake replays a cached build's messages, so the lines are there on a rebuild too
[[ $want -gt 0 && $got -eq $want ]] || fail "$got of $want gate lines name only standard axioms ($OUT/build.log)"
python3 "$ROOT/pass/ISA/Generator/gen_isem_terms.py" --check --keep "$OUT/gen_isem" > "$OUT/gen_isem.log" 2>&1 ||
  fail "LIFTRV32Sail/ISemTerms.lean is not what gen_isem_terms.py writes ($OUT/gen_isem.log)"
echo "PASS bridge_test: $texts; lake built the bridge, $got gate lines with only propext, Classical.choice, Quot.sound; ISemTerms.lean is gen_isem_terms.py's reading of Sail"
