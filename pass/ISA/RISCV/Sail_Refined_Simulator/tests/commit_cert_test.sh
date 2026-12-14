#!/usr/bin/env bash
# commit_cert_test.sh OUT_DIR [--text-only]: the commit level's certificates (LIFT milestone M3c,
# ../../../formats/commit_level.md), on the toy profile's C_toy.
#
#   1. C_toy's generated files (Shared/LIFT/CommitToyCert.lean, Shared/LIFT/CommitToyCert/{Enc,TV,Nodes,Bind,Step}.lean,
#      tests/fixtures/commit_toy/toyC_io.json) are what Shared/commit_cert/toy_cp.py writes.
#   2. The writer against its own evaluation: certgen's Python semantics of C_toy (`Circ.run`) against a
#      transcription of the toy profile's commit spec on every state and response (a test of the writer, not
#      part of the proof), and its control: a certificate with one output changed must differ.
#   3. No sorry, native_decide, bv_decide, axiom or implemented_by in the commit level's Lean files.
#   With --text-only it stops here (quick tier). Otherwise:
#   4. lake builds LIFT.CommitToyCert.Audit (C_toy's translation validation and certgen's bit-vector model on
#      `LIFT/CertBV.lean`, the scheme a core profile's certificate uses; Mathlib), and every gate line names only
#      propext, Classical.choice, Quot.sound.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SR="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$SR/../../../.." && pwd)"
SH="$ROOT/pass/ISA/Shared"
C="$SH/LIFT/CommitToyCert"
OUT="${1:?usage: commit_cert_test.sh OUT_DIR [--text-only]}"
MODE="${2:-}"
fail() { echo "FAIL commit_cert_test: $*"; exit 1; }
rm -rf -- "$OUT"
mkdir -p "$OUT/toy"

python3 "$SH/commit_cert/toy_cp.py" "$OUT/toy" > "$OUT/toy.log" 2>&1 || fail "toy_cp.py failed ($OUT/toy.log)"
cmp -s "$OUT/toy/CommitToyCert.lean" "$SH/LIFT/CommitToyCert.lean" || fail "LIFT/CommitToyCert.lean is not what toy_cp.py writes"
cmp -s "$OUT/toy/toyC_io.json" "$ROOT/pass/lean/tools/tests/fixtures/commit_toy/toyC_io.json" ||
  fail "fixtures/commit_toy/toyC_io.json is not what toy_cp.py writes"
n=0
for f in "$OUT"/toy/CommitToyCert/*; do
  n=$((n + 1))
  cmp -s "$f" "$C/$(basename "$f")" || fail "$C/$(basename "$f") is not what toy_cp.py writes (diff $f)"
done
[[ $n -eq 5 ]] || fail "toy_cp.py wrote $n files into CommitToyCert/, not 5"

# the writer: C_toy's Python semantics against the toy profile's commit spec on every state and response
python3 - "$SH/commit_cert" > "$OUT/selftest.log" 2>&1 <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import toy_cp

def spec(ph, pc, insn, ld, acc, o, rsp):
    """(ok, tag, o1..o8, next flops) of LIFT.Commit.spec CommitToy.sem 2 (CommitToy.lean), 2-bit words;
    o is the order (the instructions retired so far, modulo 4)"""
    m = 3
    def ret(w, d):
        if w == 3: return (0, 0, 1, 0)
        if w == 0: return (1, (acc + 1) & m, 0, (pc + 1) & m)
        if w == 1: return (1, d, 0, (pc + 1) & m)
        return (0, 0, 0, (pc + 1) & m)
    if ph == 3:
        return [0, 3, 0, 0, 0, 0, 0, 0, 0, 0], None
    if ph == 0:
        # fetch: the pc, the order, mode 3 (M), ixl 1 (32 bits), no interrupt
        return [1, 0, pc, 0, 0, 0, o, 3, 1, 0], (1, pc, rsp, ld, acc, o)
    if ph == 1:
        a = (acc, 1, 0, 0) if insn == 1 else (pc, 0, 1, acc) if insn == 2 else (0, 0, 0, 0)
        r = (0, 0, 0, 0) if insn == 3 else (1, acc, 0, 0)   # every instruction but HALT reads acc as register 1
        return [1, 1] + list(a) + list(r), (2, pc, insn, rsp, acc, o)
    rd, v, t, pn = ret(insn, ld)
    o1 = (o + 1) & m   # the retirement counts the instruction
    if t:
        return [1, 2, 0, 0, 1, 0, 1, 0, 0, 0], (3, 0, 0, 0, 0, o1)
    return [1, 2, rd & m, v, 0, pn, 0, 0, 0, 0], (0, pn, 0, 0, v if rd == 1 else acc, o1)

def check(c):
    bad = 0
    for ph in range(4):
        for pc in range(4):
            for insn in range(4):
                for ld in range(4):
                    for acc in range(4):
                        for o in range(4):
                            for rsp in range(4):
                                outs, nxt, _ = c.run([ph, pc, insn, ld, acc, o], [0, rsp])
                                want, wn = spec(ph, pc, insn, ld, acc, o, rsp)
                                if outs[0] != want[0] or (want[0] and (list(outs) != want or list(nxt) != list(wn))):
                                    bad += 1
    return bad

c = toy_cp.build()
b = check(c)
print(f'toy_cp selftest: 16384 states and responses, {b} differences')
real = c.run
def wrong(flops, inputs):
    outs, nxt, x = real(flops, inputs)
    outs = list(outs); outs[-1] = (outs[-1] + 1) & 3
    return outs, nxt, x
c.run = wrong
cb = check(c)
print(f'toy_cp control: {cb} differences (must be > 0)')
sys.exit(0 if b == 0 and cb > 0 else 1)
PY
[[ $? -eq 0 ]] || fail "the writer's selftest or its control failed ($OUT/selftest.log)"

bad=$(grep -n -E '\bsorry\b|native_decide|bv_decide|^\s*axiom\b|implemented_by' "$C"/*.lean \
  "$SH"/LIFT/Commit*.lean "$SH"/LIFT/CertBV*.lean | head -3)
[[ -z "$bad" ]] || fail "a forbidden word: $bad"
texts="C_toy's 7 generated files are toy_cp.py's; its Python semantics equal the toy's commit spec on 16384 states and responses, the control caught; no sorry/native_decide/bv_decide/axiom"
if [[ "$MODE" == --text-only ]]; then
  echo "PASS commit_cert_test: $texts (text only)"
  exit 0
fi

(cd "$ROOT/formal/lean" && lake build LIFT.CommitToyCert.Audit) > "$OUT/build.log" 2>&1 ||
  fail "lake build LIFT.CommitToyCert.Audit failed ($OUT/build.log)"
want=$(grep -c '^#audit_axioms' "$C/Audit.lean")
std='(propext|Classical\.choice|Quot\.sound)'
joined=$(awk 'NR > 1 && /^ / { sub(/^ +/, " "); line = line $0; next }
              { if (NR > 1) print line; line = $0 } END { if (NR) print line }' "$OUT/build.log")
got=$(grep -cE "CommitToyCert/Audit\.lean:.*(depends on axioms: \[$std(, $std)*\]|does not depend on any axioms)" <<< "$joined")
[[ $want -gt 0 && $got -eq $want ]] || fail "$got of $want gate lines name only standard axioms ($OUT/build.log)"
echo "PASS commit_cert_test: $texts; lake built C_toy's translation validation and bit-vector model, $got gate lines with only propext, Classical.choice, Quot.sound"
