#!/usr/bin/env bash
# rv64_bridge_test.sh OUT_DIR [--text-only]: route 1's RV64 bridge (LIFT G5c stage 1, LIFTRV64Sail/Sail_Bridge).
#   1. no LIFTRV64Sail module has a `sorry`, `native_decide`, `bv_decide`, `axiom` or `implemented_by`;
#   (--text-only stops here: the quick tier)
#   2. Sail/intake/fetch_runtime.sh, then lake builds LIFTRV64Sail.Sail_Bridge.Audit: the reading of Sail's RV64
#      `execute` (every term of the generated module LIFTRV64Sail/ISemTerms.lean checked against it), the
#      per-instruction theorems `sail_read64.<NAME>` (the reading's proof) and the `#audit_axioms` lines;
#   3. the build printed every gate line of Sail_Bridge/Audit.lean, each naming only axioms among propext,
#      Classical.choice and Quot.sound;
#   4. LIFTRV64Sail/ISemTerms.lean is byte for byte what pass/ISA/Generator/gen_isem_terms.py --profile rv64imac
#      writes from that reading (--check);
#   5. LIFTRV64Sail/Sail_Bridge/Gen/Xregs.lean is byte for byte what Sail_Bridge/gen_xregs64.py writes.
# Prints `PASS rv64_bridge_test: ...` (exit 0) or `FAIL rv64_bridge_test: ...` (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SR="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$SR/../../../.." && pwd)"
P="$SR/LIFTRV64Sail"
OUT="${1:?usage: rv64_bridge_test.sh OUT_DIR [--text-only]}"
MODE="${2:-}"
fail() { echo "FAIL rv64_bridge_test: $*"; exit 1; }
mkdir -p "$OUT"
bad=$(grep -rn -E '\bsorry\b|native_decide|bv_decide|^\s*axiom\b|implemented_by' "$P" --include=*.lean | head -3)
[[ -z "$bad" ]] || fail "a forbidden word in LIFTRV64Sail: $bad"
texts="no sorry/native_decide/bv_decide/axiom in LIFTRV64Sail"
if [[ "$MODE" == --text-only ]]; then
  echo "PASS rv64_bridge_test: $texts (text only)"
  exit 0
fi
bash "$SR/Sail/intake/fetch_runtime.sh" > "$OUT/fetch_runtime.log" 2>&1 || fail "fetch_runtime.sh failed ($OUT/fetch_runtime.log)"
(cd "$ROOT/formal/lean" && lake build LIFTRV64Sail.Sail_Bridge.Audit -v) > "$OUT/build.log" 2>&1 ||
  fail "lake build LIFTRV64Sail.Sail_Bridge.Audit failed ($OUT/build.log)"
want=$(grep -c '^#audit_axioms' "$P/Sail_Bridge/Audit.lean")
std='(propext|Classical\.choice|Quot\.sound)'
joined=$(awk 'NR > 1 && /^ / { sub(/^ +/, " "); line = line $0; next }
              { if (NR > 1) print line; line = $0 } END { if (NR) print line }' "$OUT/build.log")
got=$(grep -cE "Sail_Bridge/Audit\.lean:.*(depends on axioms: \[$std(, $std)*\]|does not depend on any axioms)" <<< "$joined")
[[ $want -gt 0 && $got -eq $want ]] || fail "$got of $want gate lines name only standard axioms ($OUT/build.log)"
nthm=$(grep -c '^#audit_axioms.*sail_read64\.' "$P/Sail_Bridge/Audit.lean")
python3 "$ROOT/pass/ISA/Generator/gen_isem_terms.py" --profile rv64imac --check --keep "$OUT/gen_isem" > "$OUT/gen_isem.log" 2>&1 ||
  fail "LIFTRV64Sail/ISemTerms.lean is not what gen_isem_terms.py --profile rv64imac writes ($OUT/gen_isem.log)"
python3 "$P/Sail_Bridge/gen_xregs64.py" "$OUT/gen_xregs" > /dev/null 2>&1 &&
  cmp -s "$OUT/gen_xregs/Xregs.lean" "$P/Sail_Bridge/Gen/Xregs.lean" ||
  fail "LIFTRV64Sail/Sail_Bridge/Gen/Xregs.lean is not what gen_xregs64.py writes"
echo "PASS rv64_bridge_test: $texts; lake built the bridge ($nthm per-instruction theorems), $got gate lines with only propext, Classical.choice, Quot.sound; ISemTerms.lean is gen_isem_terms.py's reading of Sail; Gen/Xregs.lean is gen_xregs64.py's"
