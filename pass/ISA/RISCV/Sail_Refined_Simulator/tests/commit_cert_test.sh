#!/usr/bin/env bash
# commit_cert_test.sh OUT_DIR [--text-only]: the commit level's certificates (LIFT milestone M3c,
# ../../../formats/commit_level.md).
#
#   1. C_pico's generated modules (LIFTRVSail/Pico_Commit_Cert/{Lit,Enc,TV,Nodes,Bind,Step}.lean and
#      pico_cp_io.json) are what commit_cert/pico_cp.py writes, and C_toy's (Shared/LIFT/CommitToyCert.lean,
#      tests/fixtures/commit_toy/toyC_io.json) what Shared/commit_cert/toy_cp.py writes.
#   2. pico_cp.py --selftest 3000: the certificate against a Python transcription of the Lean spec on
#      random states and responses (a test of the transcription, not part of the proof), and its control:
#      a certificate with one output changed must differ.
#   3. No sorry, native_decide, bv_decide, axiom or implemented_by in the commit level's Lean files.
#   With --text-only it stops here (quick tier). Otherwise:
#   4. lake builds LIFTRVSail.Pico_Commit_Cert.Audit (C_pico equal to the commit spec: translation
#      validation, the bit-vector model, the agreement; Mathlib), and every gate line names only
#      propext, Classical.choice, Quot.sound.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SR="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$SR/../../../.." && pwd)"
SH="$ROOT/pass/ISA/Shared"
C="$SR/LIFTRVSail/Pico_Commit_Cert"
OUT="${1:?usage: commit_cert_test.sh OUT_DIR [--text-only]}"
MODE="${2:-}"
fail() { echo "FAIL commit_cert_test: $*"; exit 1; }
rm -rf -- "$OUT"
mkdir -p "$OUT/pico" "$OUT/toy"

python3 "$SR/commit_cert/pico_cp.py" "$OUT/pico" > "$OUT/pico.log" 2>&1 || fail "pico_cp.py failed ($OUT/pico.log)"
n=0
for f in "$OUT"/pico/*; do
  n=$((n + 1))
  cmp -s "$f" "$C/$(basename "$f")" || fail "$C/$(basename "$f") is not what pico_cp.py writes (diff $f)"
done
[[ $n -eq 7 ]] || fail "pico_cp.py wrote $n files, not 7"
python3 "$SH/commit_cert/toy_cp.py" "$OUT/toy" > "$OUT/toy.log" 2>&1 || fail "toy_cp.py failed ($OUT/toy.log)"
cmp -s "$OUT/toy/CommitToyCert.lean" "$SH/LIFT/CommitToyCert.lean" || fail "LIFT/CommitToyCert.lean is not what toy_cp.py writes"
cmp -s "$OUT/toy/toyC_io.json" "$ROOT/pass/lean/tools/tests/fixtures/commit_toy/toyC_io.json" ||
  fail "fixtures/commit_toy/toyC_io.json is not what toy_cp.py writes"

python3 "$SR/commit_cert/pico_cp.py" --selftest 3000 > "$OUT/selftest.log" 2>&1 ||
  fail "pico_cp.py --selftest: the certificate differs from the transcription ($OUT/selftest.log)"
grep -q 'pico_cp selftest: 3000 random states, 0 differences' "$OUT/selftest.log" || fail "selftest: $(tail -1 "$OUT/selftest.log")"
# the control: the same comparison on a certificate whose next pc output is off by 4 must fail
python3 - "$SR/commit_cert" > "$OUT/control.log" 2>&1 <<'EOF'
import sys
sys.path.insert(0, sys.argv[1])
import pico_cp
c = pico_cp.build()
real = c.run
def wrong(flops, inputs):
    outs, nxt, x = real(flops, inputs)
    outs = list(outs)
    outs[-1] = (outs[-1] + 4) & 0xffffffff   # o4: the next pc at wb, the write data at mem
    return outs, nxt, x
c.run = wrong
sys.exit(0 if pico_cp.selftest(c, 300) > 0 else 1)
EOF
[[ $? -eq 0 ]] || fail "the control: a certificate with a wrong output passed the selftest ($OUT/control.log)"

bad=$(grep -n -E '\bsorry\b|native_decide|bv_decide|^\s*axiom\b|implemented_by' "$C"/*.lean "$SR/LIFTRVSail/Pico_Commit.lean" \
  "$SH"/LIFT/Commit*.lean "$SH"/LIFT/CertBV*.lean | head -3)
[[ -z "$bad" ]] || fail "a forbidden word: $bad"
texts="C_pico's 7 generated files are pico_cp.py's, C_toy's toy_cp.py's; selftest 3000 states, 0 differences, the control caught; no sorry/native_decide/bv_decide/axiom"
if [[ "$MODE" == --text-only ]]; then
  echo "PASS commit_cert_test: $texts (text only)"
  exit 0
fi

(cd "$ROOT/formal/lean" && lake build LIFTRVSail.Pico_Commit_Cert.Audit) > "$OUT/build.log" 2>&1 ||
  fail "lake build LIFTRVSail.Pico_Commit_Cert.Audit failed ($OUT/build.log)"
want=$(grep -c '^#audit_axioms' "$C/Audit.lean")
std='(propext|Classical\.choice|Quot\.sound)'
joined=$(awk 'NR > 1 && /^ / { sub(/^ +/, " "); line = line $0; next }
              { if (NR > 1) print line; line = $0 } END { if (NR) print line }' "$OUT/build.log")
got=$(grep -cE "Pico_Commit_Cert/Audit\.lean:.*(depends on axioms: \[$std(, $std)*\]|does not depend on any axioms)" <<< "$joined")
[[ $want -gt 0 && $got -eq $want ]] || fail "$got of $want gate lines name only standard axioms ($OUT/build.log)"
echo "PASS commit_cert_test: $texts; lake built C_pico's proof, $got gate lines with only propext, Classical.choice, Quot.sound"
