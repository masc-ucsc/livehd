#!/usr/bin/env bash
# sail_oracle_test.sh: route 1's reference builds and runs.
#   1. Sail/intake/fetch_runtime.sh: lean-sail at its pinned commit, with its patch (network on the
#      first run; LEAN_SAIL_URL may name a local clone);
#   2. lake builds the model, LIFTRV32Sail.SailAudit (its #audit_axioms lines fail the build on any
#      axiom beyond the standard three) and lift_oracle;
#   3. `lift_oracle selftest`: two programs assembled in Lean, a pass and a fail control.
# Prints the self-test's `PASS lift_oracle_selftest: ...` line (exit 0), else fails (exit 1).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
bash "$HERE/../Sail/intake/fetch_runtime.sh"
cd "$ROOT/formal/lean"
lake build LIFTRV32Sail.SailAudit lift_oracle
.lake/build/bin/lift_oracle selftest
