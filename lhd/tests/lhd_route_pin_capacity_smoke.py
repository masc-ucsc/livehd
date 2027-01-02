#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A block limited by pin access needs a wider perimeter when the core search backs off."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
data = Path("tech/lhdfake2n/sized").absolute()
lhd = Path("lhd/lhd").absolute()
source = root / "pins.v"
bits = 192
lines = [f"module pins(input [{bits - 1}:0] a, output [{bits - 1}:0] q);"]
for i in range(bits):
    lines.append(f"  NAND2_X1 r{i}(.A(a[{i}]), .B(a[{(i + 1) % bits}]), .Y(q[{i}]));")
source.write_text("\n".join([*lines, "endmodule\n"]))


def trial(utilization):
    report = root / f"{utilization}.json"
    settings = [
        f"synth.liberty={data}/cells.lib", f"synth.lef={data}/wireframe.tech.lef,{data}/wireframe.lef",
        "synth.rcx_rules=", "synth.input_mapped=true", "synth.place=true", "synth.route=true",
        "synth.place.iterations=45", "lhd.jobs=1",
        *(f"synth.place.area_search.{key}={utilization}" for key in ("start", "min", "max")),
    ]
    subprocess.run([lhd, "synth", source, "--top", "pins", "--workdir", root / f"work{utilization}",
                    "--result-json", report, *(word for option in settings for word in ("--set", option))],
                   check=True, cwd=root)
    place = json.loads(report.read_text())["qor"]["place"]
    route = place["route"]
    assert route["complete"] and route["unrouted"] == route["open_nets"] == 0, route
    return place


dense = trial(0.7)
sparse = trial(0.25)
assert sparse["core_area_um2"] > dense["core_area_um2"]
assert sparse["gp_target_density"] < dense["gp_target_density"]
assert sparse["gp_target_density"] <= sparse["cell_density"] + 0.05 + 1e-6
