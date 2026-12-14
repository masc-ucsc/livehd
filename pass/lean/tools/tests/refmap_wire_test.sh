#!/usr/bin/env bash
set -euo pipefail
# refmap_wire_test.sh: the wired product of two checked designs (Check.refmap_wire1)
# on a toy: a producer and a consumer wired by one registered channel. Needs no lhd:
# the certificates are lhd's exports, committed in fixtures/refmap_wire_test/ (the .sv files are their
# sources; the *Lit.lean files their Lean literals, cert_module.py's output).
#
#   wireAS, wireBS   the specs: a counter presenting 0..7 (and a top bit 0) on `put`; a one-place
#                    buffer of 4-bit words (`in` takes a word, `out` presents it)
#   wireA            the producer: a registered (v, d_lo, d_hi) channel; its map's `active !d_hi` is
#                    its guarantee to the consumer (the wire's top data bit is 0)
#   wireB            the consumer: stores 3 bits, so it refines wireBS only under `in in_dhi=0`
#   wireAm, wireBm   mutants: wireAm's counter wraps at 16 (its guarantee fails); wireBm stores the
#                    word plus 1 (its refinement fails)
#
#   specfacts wireAS, wireBS     SPEC FACTS PROVED, emitted as F1 files on the literals
#   refmap wireA, wireB          REFINEMENT PROVED, emitted as F1 files on the literals
#   refmap wireAm                NOT A REFINEMENT, `active` among the failed targets
#   refmap wireBm                NOT A REFINEMENT (step): [comm wlo]
#   the four theorem files build (their guards tie each literal to its certificate file)
#   RefmapWireTest.lean (fixtures/refmap_wire_test) builds: Check.refmap_wire1 applied to the four verdicts, the
#     consumer's assumption discharged by the producer's guarantee through the wiring; its axioms are
#     the standard three and the four verdicts' `checked`
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/refmap_wire_test}"
FX="$SCRIPT_DIR/fixtures/refmap_wire_test"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/thm" "$OUT/olean"
cp "$FX"/*.dcert "$FX"/*_io.json "$FX"/*.refmap "$FX"/*.inv "$OUT/"

lean_in() { # <lean args...>: against .olean-dev and $OUT/olean
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$OUT/olean" lean "$@")
}
rc_of() {
  case "$1" in
    "SPEC FACTS PROVED"|"REFINEMENT PROVED") echo 0 ;;
    "NOT A REFINEMENT") echo 1 ;;
    *) echo x ;;
  esac
}
N=0
run1() { # <mode> <expect> <refmap> args...: the last RESULT is exactly <expect>, with its exit code
  local mode=$1 expect=$2 rm=$3; shift 3
  local log="$OUT/run_$(( ++N )).log" rc got
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" "$mode" "$OUT/$rm.refmap" "$@" \
    "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: $mode $rm $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: $mode $rm -> $got (exit $rc)"
}

# the literal modules
for m in WireALit WireASLit WireBLit WireBSLit; do
  lean_in -R "$FX" -o "$OUT/olean/$m.olean" "$FX/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -5 "$OUT/$m.out"; echo "FAIL: $m.lean"; exit 1; }
done
LA="litI:WireALit=wireA_designCert"; LAS="litS:WireASLit=wireAS_designCert"
LB="litI:WireBLit=wireB_designCert"; LBS="litS:WireBSLit=wireBS_designCert"
run1 specfacts "SPEC FACTS PROVED" wireAS emit:f1:"$OUT/thm/SpecFA.lean" lit "$LAS"
run1 specfacts "SPEC FACTS PROVED" wireBS emit:f1:"$OUT/thm/SpecFB.lean" lit "$LBS"
run1 refmap "REFINEMENT PROVED" wireA emit:f1:"$OUT/thm/WireA.lean" lit "$LA" "$LAS"
run1 refmap "REFINEMENT PROVED" wireB emit:f1:"$OUT/thm/WireB.lean" lit "$LB" "$LBS"
run1 refmap "NOT A REFINEMENT" wireAm
grep -q 'NOT A REFINEMENT (step): \[.*active' "$OUT/run_$N.log" \
  || { tail -4 "$OUT/run_$N.log"; echo "FAIL: wireAm's check does not fail on active (its guarantee)"; exit 1; }
run1 refmap "NOT A REFINEMENT" wireBm
grep -q 'NOT A REFINEMENT (step): \[comm wlo\]' "$OUT/run_$N.log" \
  || { tail -4 "$OUT/run_$N.log"; echo "FAIL: wireBm's check does not fail on comm wlo"; exit 1; }

for m in SpecFA SpecFB WireA WireB; do
  lean_in -R "$OUT/thm" -o "$OUT/olean/$m.olean" "$OUT/thm/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -8 "$OUT/$m.out"; echo "FAIL: the theorem file $m.lean does not build"; exit 1; }
done
echo "ok: the theorem files build (the literals' guards pass)"

cp "$FX/RefmapWireTest.lean" "$OUT/thm/RefmapWireTest.lean"
lean_in -R "$OUT/thm" "$OUT/thm/RefmapWireTest.lean" > "$OUT/RefmapWireTest.out" 2>&1 \
  || { tail -12 "$OUT/RefmapWireTest.out"; echo "FAIL: RefmapWireTest.lean does not build"; exit 1; }
ax=$(tr '\n' ' ' < "$OUT/RefmapWireTest.out" | grep -o "'RefmapWireTest.toy_wired' depends on axioms: \[[^]]*\]" | sed 's/.*\[//; s/\]//' | tr ',' '\n' \
  | sed 's/^ *//' | LC_ALL=C sort | tr '\n' ' ')
want="Classical.choice Quot.sound RefMapF1.SpecFA.checked RefMapF1.SpecFB.checked RefMapF1.WireA.checked RefMapF1.WireB.checked propext "
[[ "$ax" == "$want" ]] || { echo "FAIL: RefmapWireTest.lean's axioms: '$ax'"; exit 1; }
echo "ok: RefmapWireTest.lean: refmap_wire1 applied to the four verdicts, the consumer's assumption from the producer's guarantee; axioms standard + the four checked"
echo "PASS refmap_wire_test: spec facts, both designs pass, both mutants fail, the wired product refines the product of the specs"
