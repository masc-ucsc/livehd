# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The partial wire fit applies to internal generated nets and survives JSON export."""
import json
import math
import os
from pathlib import Path
import subprocess

from compare_spef import index, read
from fit_ware import fit, local, samples

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
source = root / "bank.v"
source.write_text("""
module m(input clk, we, input [2:0] a, b, input [7:0] d, output [7:0] y);
  reg [7:0] data [0:7];
  always @(posedge clk) if (we) data[a]<=d;
  assign y=data[b];
endmodule
""")
sdc = root / "bank.sdc"
sdc.write_text("create_clock -name clk -period 5 [get_ports clk]\n")
factors = {"rd": 1.75, "storage_multi": 1.4, "hold": .75}
override = root / "override.json"
override.write_text(json.dumps({"ware_stretch": factors}))


def predict(name, *args):
    spef = root / (name + ".spef")
    work = root / name
    cmd = ["lhd/lhd", "synth", str(source), "--top", "m", "-q", "--workdir", str(work)]
    for flag in ("synth.mapper=bsyn", "synth.memory=flops", "synth.covers=false", "synth.ware.direct=smallest",
                 f"synth.sdc={sdc}", "synth.rcx_rules=", f"synth.lef={tech}/tech.lef,{tech}/cells.lef",
                 f"synth.liberty={tech}/cells.lib", f"synth.map.spef={spef}", *args):
        cmd.extend(["--set", flag])
    subprocess.run(cmd, check=True)
    if args:
        assert json.loads((work / "synth/wire_fit.json").read_text())["ware_stretch"] == factors
    return spef


old = predict("base")
new = predict("scaled", f"synth.wire_fit={override}")
a, b = (index(read(file), True) for file in (old, new))
assert a.keys() == b.keys()
changed = set()
for key, n in a.items():
    role = local(key)
    ratio = factors.get(role, 1.)
    assert math.isclose(n.cap * ratio, b[key].cap, rel_tol=1e-8), (key, role, n.cap, b[key].cap)
    if ratio != 1 and n.cap:
        changed.add(role)
        assert (b[key].rmax - n.rmax) * (ratio - 1) > 0
assert set(factors) == changed, changed
groups = samples(old, new)
assert factors["hold"] <= fit(groups)["hold"] < 1.
before, after = groups["hold"][0]
assert fit({"hold": [(before, after._replace(rmax=2*before.rmax))]*32}) == {"hold": 1.}
assert fit({"hold": groups["hold"][:4]}) == {}
assert local(("a._g_rd1_r0_c1_1:Y", ("b._mem[0][1]:D",))) is None
assert local(("a._g_rd1_r0_c1_1:Y", ("a.buffer:A",))) is None
