# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A direct broadcast survives publication and a change to its sending color."""

import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("tech/lhdfake2n/base/cells.lib")
work = root / "work"
rtl = root / "fork.prp"
sdc = root / "fork.sdc"
sdc.write_text("""create_clock -name v -period 10
set_input_delay -clock v 0 [all_inputs]
set_output_delay -clock v 0 [all_outputs]
""")


def run(*args):
    result = subprocess.run(
        ["lhd/lhd", *args], check=False, capture_output=True, text=True
    )
    assert result.returncode == 0, (args, result.stdout[-1000:], result.stderr[-1000:])
    return result.stdout


run(
    "pass",
    "liberty",
    "gensim",
    lib,
    "--emit-dir",
    f"lg:{root}/cells",
    "--workdir",
    root / "lib",
)
for label, op in [("cold", "&"), ("warm", "&"), ("edit", "^"), ("restore", "&")]:
    rtl.write_text(f"""mod fork(a:U1,b:U1,c:U1,d:U1,e:U1)->(y:U1@[0],z:U1@[0],q:U1@[0]) {{
  mut t:U1 = 0
  {{::[color=1]
    t = a {op} b
  }}
  {{::[color=2]
    y = t ^ c
    z = t | d
  }}
  {{::[color=3]
    q = t & e
  }}
}}
""")
    # Keep the Boolean cover fixed so only final sizing can remove the driver buffer.
    log = run(
        "synth",
        rtl,
        "--top",
        "fork",
        "--workdir",
        work,
        "--stats",
        "--result-json",
        root / f"{label}.json",
        "--set",
        "synth.mapper=bsyn",
        "--set",
        "synth.backsynth.virtual_buffers=true",
        "--set",
        "synth.fanout.deadline=false",  # an entry stage in every color, so that there is one to take away
        "--set",
        "synth.backsynth.rounds=0",
        "--set",
        "synth.timing.window_percent=0",
        "--set",
        "synth.covers=false",
        "--set",
        "synth.flat_sweep=false",
        "--set",
        "synth.fanout.audit=true",
        "--set",
        f"synth.liberty={lib}",
        "--set",
        f"synth.sdc={sdc}",
        "--emit-dir",
        f"verilog:{root / label}",
    )
    assert "removed=1 " in log, log
    audit = json.loads((work / "synth/fanout.json").read_text())
    assert audit["buffers"] == 0 and audit["checked"]["over"] == 0, audit
    (net,) = [n for n in audit["nets"] if n["kind"] == "logic" and n.get("remote") == 3]
    assert (
        net["boundary"] == "direct"
        and len(net["levels"]) == 1
        and net["levels"][0]["loads"] == 3
    ), net
    reuse = json.loads((work / "synth/qor.json").read_text())["incremental"]
    if label == "warm":
        assert reuse["hits"] == 3 and reuse["misses"] == 0, reuse
    if label == "edit":
        assert reuse["hits"] == 2 and reuse["misses"] == 1, reuse
    if label in ("warm", "restore"):
        cold = {path.name: path.read_bytes() for path in (root / "cold").glob("*.v")}
        assert cold and cold == {
            path.name: path.read_bytes() for path in (root / label).glob("*.v")
        }
    run(
        "lec",
        "--impl",
        f"lg:{work}/synth/net",
        "--ref",
        f"lg:{work}/synth/lg",
        "--lib",
        f"lg:{root}/cells",
        "--top",
        "fork.fork",
        "--set",
        "formal.effort=proof",
        "--workdir",
        root / f"proof-{label}",
        "--result-json",
        root / "lec.json",
    )
    lec = json.loads((root / "lec.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
