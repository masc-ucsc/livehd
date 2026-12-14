#!/usr/bin/env bash
set -euo pipefail
# abstraction_selftest.sh: the abstraction driver's tools on its fixtures (fixtures/abstraction_selftest),
# each with its negative controls. Needs no lhd: the fixtures are port tables (`_io.json`) and
# manifests; the wire toy's sidecars are fixtures/refmap_wire_test's.
#
#   channel inference (scripts/abs_channels.py) on four port tables (fifo_test, slice_test, port_test,
#     mem_test): a FIFO (push/full, pop/empty,
#     a fill level left over), a register slice (unprefixed valid/ready), an AXI-style port (a
#     request channel and an ID-keyed response channel, a configuration input left over) and a
#     memory port (req/gnt and a valid-only response): each output equals its .expected file
#   the manifest checker (proof/sym_abstract.lean manifest, Abstraction.Manifest.check):
#     refmap_wire_test.manifest (the wire toy) MANIFEST OK, its emitted Lean file builds (`wf : M.WF` by the
#       kernel's `decide` on the checker) and its axioms are the standard three;
#     chain_test.manifest, written from the inferred channels of the slice and the FIFO and one wire,
#       MANIFEST OK;
#     nine wrong manifests MANIFEST REFUSED, each naming its fault: a missing port, a width
#       mismatch, a dangling channel, an undriven input, a wire in the wrong direction, different
#       fields at a wire's two ends, a channel used twice, a port shared by two channels, a valid and
#       a ready of the wrong directions
#   Houdini (sym_verify conj: houdini, Kit.Houdini) on the wire toy's producer: two lines kept, one
#     dropped as failing from the start state, one as not preserved, houdini.tsv exactly so; the same
#     spec without houdini refused (COUNTEREXAMPLE (base))
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/abstraction_selftest}"
FX="$SCRIPT_DIR/fixtures/abstraction_selftest"
TOOLS="$ROOT/pass/lean/tools"
PY="${PYTHON:-python3}"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT"
cp -r "$FX" "$OUT/abstraction_selftest"
cp -r "$SCRIPT_DIR/fixtures/refmap_wire_test" "$OUT/wire_toy"
lean_in() { (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean "$@"); }

# 1. channel inference
for t in fifo_test slice_test port_test mem_test; do
  "$PY" -I "$TOOLS/scripts/abs_channels.py" "$OUT/abstraction_selftest/${t}_io.json" > "$OUT/$t.channels"
  if ! diff -u "$FX/$t.channels.expected" "$OUT/$t.channels"; then
    echo "FAIL: abs_channels.py $t differs from $t.channels.expected"; exit 1
  fi
  echo "ok: abs_channels $t ($(grep -vc '^rest:' "$OUT/$t.channels") channels)"
done

# 2. the manifest checker
N=0
man() { # <manifest> <expect: OK | REFUSED> [<fault substring>] [emit]
  local m=$1 expect=$2 sub=${3:-} log="$OUT/man_$(( ++N )).log" rc
  local extra=()
  [[ "${4:-}" == emit ]] && extra=("emit:$OUT/AbstractionSelftestManifest.lean" "ns:AbstractionSelftest.Manifest")
  lean_in --run "$TOOLS/proof/sym_abstract.lean" manifest "$OUT/abstraction_selftest/$m" "${extra[@]}" > "$log" 2>&1 && rc=0 || rc=$?
  case "$expect" in
    OK) grep -q 'RESULT: MANIFEST OK' "$log" && [[ $rc == 0 ]] || { cat "$log"; echo "FAIL: $m expected MANIFEST OK, exit $rc"; exit 1; } ;;
    REFUSED) grep -q 'RESULT: MANIFEST REFUSED' "$log" && [[ $rc == 1 ]] && grep -q -- "$sub" "$log" \
      || { cat "$log"; echo "FAIL: $m expected MANIFEST REFUSED naming '$sub', exit $rc"; exit 1; } ;;
  esac
  echo "ok: manifest $m -> $expect${sub:+ ($sub)}"
}
man refmap_wire_test.manifest OK "" emit
lean_in "$OUT/AbstractionSelftestManifest.lean" > "$OUT/AbstractionSelftestManifest.out" 2>&1 || { cat "$OUT/AbstractionSelftestManifest.out"; echo "FAIL: AbstractionSelftestManifest.lean"; exit 1; }
grep -q "'AbstractionSelftest.Manifest.wf' depends on axioms: \[propext, Classical.choice, Quot.sound\]" "$OUT/AbstractionSelftestManifest.out" \
  || grep -q "'AbstractionSelftest.Manifest.wf' depends on axioms: \[propext\]" "$OUT/AbstractionSelftestManifest.out" \
  || grep -q "'AbstractionSelftest.Manifest.wf' does not depend on any axioms" "$OUT/AbstractionSelftestManifest.out" \
  || { cat "$OUT/AbstractionSelftestManifest.out"; echo "FAIL: AbstractionSelftestManifest.lean axioms"; exit 1; }
echo "ok: AbstractionSelftestManifest.lean builds (wf by decide), standard axioms only"
# a manifest from the inferred channels: the slice's output wired into the FIFO's push
{
  echo "manifest chain_test"
  echo "comp slice slice_test.dcert"
  echo "comp fifo fifo_test.dcert"
  "$PY" -I "$TOOLS/scripts/abs_channels.py" "$OUT/abstraction_selftest/slice_test_io.json" --manifest --name slice
  "$PY" -I "$TOOLS/scripts/abs_channels.py" "$OUT/abstraction_selftest/fifo_test_io.json" --manifest --name fifo
  echo "wire slice.valid_out > fifo.push"
  echo "open slice.valid_in"
  echo "open fifo.pop"
} > "$OUT/abstraction_selftest/chain_test.manifest"
man chain_test.manifest OK
man bad_missing_port_test.manifest REFUSED "missing port: A.put field hi names d_high"
man bad_width_test.manifest REFUSED "width mismatch: A.put > B.in field lo: 3 bits against 1"
man bad_dangling_test.manifest REFUSED "dangling channel: B.out"
man bad_undriven_test.manifest REFUSED "undriven input: B.clk"
man bad_direction_test.manifest REFUSED "wire direction: B.in > A.put"
man bad_fields_test.manifest REFUSED "field mismatch: A.put > B.in"
man bad_double_test.manifest REFUSED "channel used 2 times: B.in"
man bad_shared_test.manifest REFUSED "shared port: B.o_rdy plays a role in 2 channels"
man bad_role_test.manifest REFUSED "bad role: A.put valid is port rdy"

# 3. Houdini (sym_verify conj:<spec> houdini, Kit.Houdini) on the wire toy's producer: of four lines,
# `valid` fails from the start state, `rank` is not preserved, `inv` and `nohi` are kept; the
# verdict is the last round's verified check; without `houdini` the same spec is refused
sv() { # <log> <args...>: sym_verify, native when SYM_NAT is set, else interpreted
  local log=$1; shift
  if [[ -n "${SYM_NAT:-}" ]]; then "$SYM_NAT/sym_verify" "$@" > "$log" 2>&1
  else lean_in --run "$TOOLS/proof/sym_verify.lean" "$@" > "$log" 2>&1; fi
}
cp "$FX/houdini_wireA_test.conj" "$OUT/wire_toy/"
sv "$OUT/houdini.log" "$OUT/wire_toy/wireA.dcert" "conj:$OUT/wire_toy/houdini_wireA_test.conj" houdini "work:$OUT/work_houdini" || true
grep -q 'RESULT: INVARIANT PROVED (conjunctive, k=1; Houdini kept 2 of 4 lines)' "$OUT/houdini.log" \
  || { cat "$OUT/houdini.log"; echo "FAIL: Houdini on houdini_wireA_test.conj"; exit 1; }
printf 'line\tverdict\tround\treason\ninv\tkept\t3\tproved\nnohi\tkept\t3\tproved\nvalid\tdropped\t1\tfails from the start state\nrank\tdropped\t2\tnot preserved\n' > "$OUT/houdini.expected"
diff -u "$OUT/houdini.expected" "$OUT/work_houdini/houdini.tsv" || { echo "FAIL: houdini.tsv"; exit 1; }
echo "ok: Houdini kept inv, nohi; dropped valid (start state), rank (not preserved)"
sv "$OUT/houdini_off.log" "$OUT/wire_toy/wireA.dcert" "conj:$OUT/wire_toy/houdini_wireA_test.conj" "work:$OUT/work_houdini_off" && rc=0 || rc=$?
grep -q 'RESULT: COUNTEREXAMPLE (base)' "$OUT/houdini_off.log" && [[ $rc == 1 ]] \
  || { cat "$OUT/houdini_off.log"; echo "FAIL: the same spec without houdini must fail its base (exit 1)"; exit 1; }
echo "ok: without houdini the spec is refused (COUNTEREXAMPLE (base), exit 1)"
echo "PASS abstraction_selftest"
