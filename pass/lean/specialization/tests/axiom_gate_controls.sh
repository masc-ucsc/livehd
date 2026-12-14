#!/usr/bin/env bash
# Negative and positive controls for the axiom gate (Projection/AxiomGate.lean).
#
# The controls file pins every expected message with `#guard_msgs`, so it
# compiles cleanly exactly when the gate accepts the standard axioms and
# refuses `sorryAx`, a user axiom and a `_native` axiom (the native variant
# admitting only the last), and refuses a user axiom that `#print axioms` misses
# behind an imported structure (fixtures/axiom_gate_controls_test/AxGateStruct.lean,
# compiled here to an olean first, in a temporary folder). Needs the gate's
# olean: run `formal/lean/.build-proj.sh Projection/AxiomGate` first.
#
# Then the build's own `sorry` check: lean only warns on a `sorry`, and .build-proj.sh's build_one
# fails the module on that warning (prints FAIL, sets rc=1). The control runs build_one itself,
# read from .build-proj.sh, on a module with a `sorry` (must FAIL) and on the same module proved
# (must pass), in a temporary folder.
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$R/formal/lean"
if [ ! -f .olean-dev/LeanSemanticPrimitives/Projection/AxiomGate.olean ]; then
  echo "axiom_gate_controls: build the gate first (.build-proj.sh Projection/AxiomGate)" >&2
  exit 2
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/axiom_gate_controls.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
fx="$R/pass/lean/specialization/tests/fixtures/axiom_gate_controls_test"
mkdir -p "$tmp/fx"
fxout=$(lean -R "$fx" -o "$tmp/fx/AxGateStruct.olean" "$fx/AxGateStruct.lean" 2>&1) || {
  echo "$fxout"; echo "axiom_gate_controls: FAIL (the import fixture did not compile)"; exit 1; }
[ -z "$fxout" ] || { echo "$fxout"; echo "axiom_gate_controls: FAIL (the import fixture printed output)"; exit 1; }
out=$(LEAN_PATH="$PWD/.olean-dev:$tmp/fx" lean "$R/pass/lean/specialization/tests/axiom_gate_controls.lean" 2>&1) || {
  echo "$out"; echo "axiom_gate_controls: FAIL"; exit 1; }
# The only permitted diagnostics are the two `sorry` declarations the controls need.
extra=$(echo "$out" | grep -v 'declaration uses `sorry`' | grep -v '^$' || true)
if [ -n "$extra" ]; then echo "$extra"; echo "axiom_gate_controls: FAIL (unexpected output)"; exit 1; fi

fn=$(sed -n '/^build_one() {$/,/^}$/p' .build-proj.sh)
[ -n "$fn" ] || { echo "axiom_gate_controls: FAIL (no build_one in .build-proj.sh)"; exit 1; }
eval "$fn"
printf 'theorem sorryControl : (2 : Nat) = 2 := sorry\n' > "$tmp/SorryControl.lean"
printf 'theorem sorryControl : (2 : Nat) = 2 := rfl\n' > "$tmp/ProvedControl.lean"
rc=0
build_one SorryControl "$tmp" "$tmp/SorryControl.lean" "$tmp/o/SorryControl.olean" > "$tmp/sorry.out" || true
if [ "$rc" != 1 ] || ! grep -q ' FAIL .*(declaration uses sorry)' "$tmp/sorry.out"; then
  cat "$tmp/sorry.out"; echo "axiom_gate_controls: FAIL (build_one passed a module with a sorry)"; exit 1
fi
rc=0
build_one ProvedControl "$tmp" "$tmp/ProvedControl.lean" "$tmp/o/ProvedControl.olean" > "$tmp/proved.out" || true
if [ "$rc" != 0 ] || ! grep -q ' ok ' "$tmp/proved.out"; then
  cat "$tmp/proved.out"; echo "axiom_gate_controls: FAIL (build_one failed a module with no sorry)"; exit 1
fi
echo "axiom_gate_controls: PASS (11 controls; build_one fails a module with a sorry and passes it proved)"
