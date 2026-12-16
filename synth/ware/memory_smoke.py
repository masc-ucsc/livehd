# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove directly generated banks against the unspecialized memory semantics."""

import json
import os
from pathlib import Path

from compare import run
from generator_fixture import base


def check(technology, lib, cases):
    root = Path(os.environ["TEST_TMPDIR"]) / technology
    root.mkdir()
    sdc = root / "clock.sdc"
    sdc.write_text("create_clock -name clk -period 10 [get_ports clk]\n")
    run(["lhd/lhd", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "library"])
    for name, banks in cases:
        module = {"mem_pending_reset_restore": "restore", "mem_init_tuple": "regi2"}.get(name, name)
        top = f"{name}.{module}"
        work = root / name
        log = run(["lhd/lhd", "synth", f"inou/prp/tests/equiv/{name}.prp", "--top", top, "--workdir", work,
                   "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", "synth.memory=flops",
                   "--set", "synth.mapper=bsyn", "--set", "synth.covers=false", "--set", "synth.backsynth.rounds=0",
                   "--set", "synth.ware.direct=smallest", "-d", "ware-direct,ware-decline"])
        emitted = [line for line in log.splitlines() if '"code":"ware-direct"' in line and "register-file" in line]
        assert len(emitted) == banks and all("input_fanout=1" in line for line in emitted), (name, emitted, log[-800:])
        report = work / "proof.json"
        run(["lhd/lhd", "lec", "--ref", f"lg:{work}/synth/lg", "--impl", f"lg:{work}/synth/net",
             "--lib", f"lg:{root}/cells", "--top", top, "--set", "formal.effort=proof",
             "--workdir", work / "proof", "--result-json", report])
        proof = json.loads(report.read_text())["lec"]
        assert proof["verdict"] == "proven-full" and not proof["bounded"], (name, proof)


# Exercise the same generator with only plain flip-flops available.
check("plain", base,
      [("mem_ordering_old", 1), ("mem_ordering_program", 1),
       ("mem_pending_reset_restore", 1), ("generic_mem_byte_lanes", 4)])

# The synthetic technology has an asynchronous clear cell. Require the
# generator to claim the active-low asynchronous reset as well as the
# synchronous uniform and per-row images.
check("synthetic", Path("tech/lhdfake2n/base/cells.lib"),
      [("async_mem_reset_demoted", 1), ("spec_memory_negreset", 1),
       ("mem_init_tuple", 1), ("mem_write_during_reset", 1)])
