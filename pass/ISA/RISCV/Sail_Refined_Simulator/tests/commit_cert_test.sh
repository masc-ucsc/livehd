#!/usr/bin/env bash
# commit_cert_test.sh OUT_DIR [--text-only]: the commit level's generic files (LIFT milestone M3c,
# ../../../formats/commit_level.md). LiveHD has no instance of the commit level (a larger design will be
# added to the CI later), so this test checks only the generic parts.
#
#   1. certgen (Shared/commit_cert/certgen.py) compiles.
#   2. No sorry, native_decide, bv_decide, axiom or implemented_by in the commit level's Lean files
#      (Shared/LIFT/Commit*.lean, Shared/LIFT/CertBV*.lean, Shared/commit_cert/*.lean).
#   With --text-only it stops here (quick tier). Otherwise:
#   3. lake builds LIFT.CertBVAudit (the base lemmas of a certificate's bit-vector model,
#      `LIFT/CertBV.lean`, the scheme a core profile's certificate uses; Mathlib), and every gate line
#      names only propext, Classical.choice, Quot.sound.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SR="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$SR/../../../.." && pwd)"
SH="$ROOT/pass/ISA/Shared"
OUT="${1:?usage: commit_cert_test.sh OUT_DIR [--text-only]}"
MODE="${2:-}"
fail() { echo "FAIL commit_cert_test: $*"; exit 1; }
rm -rf -- "$OUT"
mkdir -p "$OUT"

python3 -c 'import py_compile, sys; py_compile.compile(sys.argv[1], cfile=sys.argv[2], doraise=True)' \
  "$SH/commit_cert/certgen.py" "$OUT/certgen.pyc" > "$OUT/compile.log" 2>&1 ||
  fail "certgen.py does not compile ($OUT/compile.log)"

files=("$SH"/LIFT/Commit*.lean "$SH"/LIFT/CertBV*.lean "$SH"/commit_cert/*.lean)
bad=$(grep -n -E '\bsorry\b|native_decide|bv_decide|^\s*axiom\b|implemented_by' "${files[@]}" | head -3)
[[ -z "$bad" ]] || fail "a forbidden word: $bad"
texts="certgen compiles; no sorry/native_decide/bv_decide/axiom/implemented_by in ${#files[@]} Lean files"
if [[ "$MODE" == --text-only ]]; then
  echo "PASS commit_cert_test: $texts (text only)"
  exit 0
fi

A="$SH/LIFT/CertBVAudit.lean"
(cd "$ROOT/formal/lean" && lake build LIFT.CertBVAudit) > "$OUT/build.log" 2>&1 ||
  fail "lake build LIFT.CertBVAudit failed ($OUT/build.log)"
want=$(grep -c '^#audit_axioms' "$A")
std='(propext|Classical\.choice|Quot\.sound)'
joined=$(awk 'NR > 1 && /^ / { sub(/^ +/, " "); line = line $0; next }
              { if (NR > 1) print line; line = $0 } END { if (NR) print line }' "$OUT/build.log")
got=$(grep -cE "CertBVAudit\.lean:.*(depends on axioms: \[$std(, $std)*\]|does not depend on any axioms)" <<< "$joined")
[[ $want -gt 0 && $got -eq $want ]] || fail "$got of $want gate lines name only standard axioms ($OUT/build.log)"
echo "PASS commit_cert_test: $texts; lake built the bit-vector model's base lemmas, $got gate lines with only propext, Classical.choice, Quot.sound"
