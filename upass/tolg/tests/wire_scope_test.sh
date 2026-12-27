#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/wire_scope.XXXXXX")
trap 'rm -rf "$W"' EXIT

# The 2-bit local after the elaborated arm must not retarget the 4-bit
# forward reference read by the register in that arm.
cat > "$W/shadow.prp" <<'PRP'
pub mod shadow<use=true>(clock:Clock, reset:Reset, x:U4) -> (y:U4@[], z:U2@[]) {
  if use {
    wire selected:U4 = nil
    reg saved:U4:[reset_pin=reset] = 0
    y = saved
    saved = selected
    selected = x
  } else { y = 0 }
  mut selected:U2 = 0
  selected = x#[0..+2]
  z = selected
}

test shadow.scope {
  mut d = shadow
  d.reset = true
  d.x = 0
  step
  d.reset = false
  d.x = 11
  step
  assert(d.y == 11 and d.z == 3)
  d.x = 6
  step
  assert(d.y == 6 and d.z == 2)
}
PRP
"$LHD" sim "$W/shadow.prp" --workdir "$W/run" --set sim.vcd=false
