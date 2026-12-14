#!/usr/bin/env bash
set -euo pipefail
# prodref_selftest.sh: `sym_refmap prodref` (Check.ProdRef, the end-spec link): a wired
# product of spec certificates refines an end-spec certificate. Needs no lhd: the certificates are
# lhd's exports, committed in fixtures/prodref_selftest/ (the .sv files are their sources; the *_Lgraph.lean
# files their Lean literals, cert_module.py's output).
#
#   prBuf            the components' spec: a one-place buffer of 4-bit words (`in`, `out`)
#   prE2             the end spec: a two-place FIFO (`push`, `pop`)
#   prGlue           the glue: the FIFO's state from the two buffers' (the older word in B)
#   prE2m            a WRONG end spec: a LIFO (pop presents the newest word)
#   prEn, prGlueN    an end spec that keeps the low bits only, its glue with an invariant
#
#   toy           A -> B (A.out is B.in) refines prE2                     PRODUCT REFINEMENT PROVED
#                 emitted as an F1 file on the literals, which builds; ProdrefSelftestUse.lean builds
#                 (ProdRefPasses.toRef, prodRef_exec), its axioms the standard three + checked
#   toy_revwire   a WRONG wiring (B -> A, A.out the pop)                  NOT A REFINEMENT [aout | obs ...]
#   toy_illwire   an ILL-FORMED wiring (a response word A.out lacks)      REFUSED (exit 4)
#   toy_badend    the WRONG end spec prE2m                               NOT A REFINEMENT [bout | obs #0 pop]
#   toy_badinit   the end spec's init wrong (cnt 1)                       COUNTEREXAMPLE (base)
#   toy_guard     prEn under the guard `rok ain 1 1`                      PRODUCT REFINEMENT PROVED
#   toy_noguard   the same without the guard                              NOT A REFINEMENT [ain | pres]
#   toy, a lying solver (an empty LRAT file)                              CHECK REJECTED (exit 6)
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/prodref_selftest}"
FX="$SCRIPT_DIR/fixtures/prodref_selftest"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/fx" "$OUT/thm" "$OUT/olean"
cp "$FX"/*.dcert "$FX"/*_io.json "$FX"/*.specfacts "$FX"/*.prodref "$FX"/*.txt "$FX"/*_Lgraph.lean "$OUT/fx/"

lean_in() { # <lean args...>: against .olean-dev and $OUT/olean
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$OUT/olean" lean "$@")
}
rc_of() {
  case "$1" in
    "PRODUCT REFINEMENT PROVED") echo 0 ;;
    "NOT A REFINEMENT"|"COUNTEREXAMPLE") echo 1 ;;
    "REFUSED") echo 4 ;;
    "CHECK REJECTED") echo 6 ;;
    *) echo x ;;
  esac
}
N=0
run1() { # <expect> <prodref> args...: the last RESULT is exactly <expect>, with its exit code
  local expect=$1 pr=$2; shift 2
  local log="$OUT/run_$(( ++N )).log" rc got
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" prodref "$OUT/fx/$pr.prodref" "$@" \
    "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: prodref $pr $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: prodref $pr -> $got (exit $rc)"
}
has_last() { # <regex>: the last run's log has it
  grep -q -E "$1" "$OUT/run_$N.log" || { tail -4 "$OUT/run_$N.log"; echo "FAIL: run $N: no '$1'"; exit 1; }
}

run1 "PRODUCT REFINEMENT PROVED" toy sim:vc
run1 "PRODUCT REFINEMENT PROVED" toy sim:ir
run1 "PRODUCT REFINEMENT PROVED" toy emit:f1:"$OUT/thm/ProdToy.lean" lit
has_last 'route sim:fp'
run1 "NOT A REFINEMENT" toy_revwire;  has_last 'NOT A REFINEMENT \(step\): \[aout \| obs #0 pop'
run1 "REFUSED"          toy_illwire;  has_last 'REFUSED \(product channel ab: a wire'
run1 "NOT A REFINEMENT" toy_badend;   has_last 'NOT A REFINEMENT \(step\): \[bout \| obs #0 pop\]$'
run1 "COUNTEREXAMPLE"   toy_badinit;  has_last 'COUNTEREXAMPLE \(base\)'
run1 "PRODUCT REFINEMENT PROVED" toy_guard
run1 "NOT A REFINEMENT" toy_noguard;  has_last 'NOT A REFINEMENT \(step\): \[ain \| pres\]$'
# a counterexample report names the end-spec register that differs and the product state
grep -q 'hi0: end spec after its events' "$OUT"/work_4/cti_aout___comm_hi0.txt \
  || { echo "FAIL: toy_revwire's report does not name hi0"; exit 1; }
# the verified check refuses proofs from a lying solver (an empty LRAT file proves nothing)
cat > "$OUT/liar.sh" <<'EOF2'
#!/usr/bin/env bash
# claims UNSAT and leaves an empty LRAT file: a proof of nothing ($2 is the LRAT path)
printf 's UNSATISFIABLE\n'; : > "$2"; exit 20
EOF2
chmod +x "$OUT/liar.sh"
run1 "CHECK REJECTED" toy "solver:$OUT/liar.sh"

# the literal modules, the F1 file (its guards tie each literal to its certificate file), its use
for m in prBuf prE2 prGlue; do
  lean_in -R "$OUT/fx" -o "$OUT/olean/${m}_Lgraph.olean" "$OUT/fx/${m}_Lgraph.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -5 "$OUT/$m.out"; echo "FAIL: ${m}_Lgraph.lean"; exit 1; }
done
lean_in -R "$OUT/thm" -o "$OUT/olean/ProdToy.olean" "$OUT/thm/ProdToy.lean" > "$OUT/ProdToy.out" 2>&1 \
  || { tail -8 "$OUT/ProdToy.out"; echo "FAIL: the theorem file ProdToy.lean does not build"; exit 1; }
echo "ok: the F1 file builds (the literals' guards pass)"
cp "$FX/ProdrefSelftestUse.lean" "$OUT/thm/ProdrefSelftestUse.lean"
lean_in -R "$OUT/thm" "$OUT/thm/ProdrefSelftestUse.lean" > "$OUT/ProdrefSelftestUse.out" 2>&1 \
  || { tail -12 "$OUT/ProdrefSelftestUse.out"; echo "FAIL: ProdrefSelftestUse.lean does not build"; exit 1; }
for t in toy_prod toy_exec; do
  ax=$(tr '\n' ' ' < "$OUT/ProdrefSelftestUse.out" | grep -o "'ProdrefSelftestUse.$t' depends on axioms: \[[^]]*\]" | sed 's/.*\[//; s/\]//' \
    | tr ',' '\n' | sed 's/^ *//' | LC_ALL=C sort | tr '\n' ' ')
  want="Classical.choice Quot.sound RefMapF1.ProdToy.checked propext "
  [[ "$ax" == "$want" ]] || { echo "FAIL: ProdrefSelftestUse.$t's axioms: '$ax'"; exit 1; }
done
echo "ok: ProdrefSelftestUse.lean: ProdRefPasses.toRef and prodRef_exec on the verdict; axioms standard + checked"
echo "PASS prodref_selftest: the product refines its end spec on three routes, a wrong wiring, a wrong end spec, a wrong init and a missing guard fail, an ill-formed wiring is refused, a lying solver is rejected"
