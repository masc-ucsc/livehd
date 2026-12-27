#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# Reuse the restart fixture. Verify that both forked writers and the
# independently launched restart append to the caller's file.
set -euo pipefail
: "${TEST_TMPDIR:?run with bazel test or set TEST_TMPDIR}"
export LHD_SIM_EVENTS="$TEST_TMPDIR/sim.events"
printf 'sentinel\n' > "$LHD_SIM_EVENTS"
bash lhd/tests/lhd_sim_restart_pre_read_test.sh
python3 - "$LHD_SIM_EVENTS" <<'PY'
from pathlib import Path
import sys

lines = Path(sys.argv[1]).read_text().splitlines()
assert lines[0] == "sentinel"
events = []
for line in lines[1:]:
    op, pid, a, b, c = line.split()
    events.append((op, int(pid), int(a), int(b), int(c)))
published = [(cycle, pid, err) for op, pid, cycle, err, _ in events if op == "publish"]
assert [cycle for cycle, _, _ in published] == [4, 8, 12, 16], events
for cycle, child, err in published:
    assert err == 0
    assert ("complete", child, cycle, 0, 0) in events
    assert any(op == "reap" and pid != child and a == child and b == 1 for op, pid, a, b, _ in events)
assert [(a, b) for op, _, a, b, _ in events if op == "restore"] == [(16, 17)], events
PY
