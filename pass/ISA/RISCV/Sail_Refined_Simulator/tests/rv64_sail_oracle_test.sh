#!/usr/bin/env bash
# rv64_sail_oracle_test.sh: the RV64 reference builds and runs (LIFT G5c, stage 1).
#   1. Sail/intake/fetch_runtime.sh: lean-sail at its pinned commit, with its patch;
#   2. lake builds the RV64IMAC model (LeanRV64IMAC), LIFTRV64Sail.SailAudit (its #audit_axioms lines fail
#      the build on any axiom beyond the standard three) and lift_oracle64;
#   3. `lift_oracle64 selftest`: two programs assembled in Lean, a pass and a fail control.
# Prints the self-test's `PASS lift_oracle64_selftest: ...` line (exit 0), else fails (exit 1).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
bash "$HERE/../Sail/intake/fetch_runtime.sh"
cd "$ROOT/formal/lean"
lake build LIFTRV64Sail.SailAudit lift_oracle64
.lake/build/bin/lift_oracle64 selftest
