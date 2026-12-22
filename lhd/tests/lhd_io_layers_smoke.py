"""A port-limited core should use extra edge metals before growing the die."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
rtl = root / "wide.v"
rtl.write_text("""module wide(input clk, input [255:0] a, output reg [7:0] y);
  always @(posedge clk) y <= a[7:0] ^ a[15:8];
endmodule
""")
sdc = root / "wide.sdc"
sdc.write_text("create_clock -name clk -period 5 [get_ports clk]\n")


def run(name, *settings, reject=False):
    work = root / name
    report = root / (name + ".json")
    cmd = ["lhd/lhd", "synth", str(rtl), "--top", "wide", "--workdir", str(work), "--result-json", str(report)]
    for setting in (f"synth.liberty={tech}/cells.lib", f"synth.lef={tech}/tech.lef,{tech}/cells.lef", "synth.rcx_rules=",
                    f"synth.sdc={sdc}", "synth.place=true", "synth.place.iterations=40", "synth.place.grid.density=8", *settings):
        cmd.extend(["--set", setting])
    proc = subprocess.run(cmd, capture_output=True, text=True)
    result = json.loads(report.read_text())
    if reject:
        assert proc.returncode > 0 and result["error"]["class"] == "usage", result.get("error")
        assert "synth.route.io_layers" in result["error"]["message"], result["error"]
        return
    assert proc.returncode == 0, (result.get("error"), proc.stderr[-1500:])
    return work / "synth", result["qor"]


def routed(name, layers, *settings):
    folder, qor = run(name, "synth.route=true", *settings)
    route = qor["place"]["route"]
    assert route["complete"] and route["unrouted"] == route["findings"] == 0, route
    data = (folder / "route/routed.def").read_text()
    tracks = {(layer, axis): range(int(start), int(start) + int(count) * int(step), int(step))
              for axis, start, count, step, layer in re.findall(r"^TRACKS (.) (\d+) DO (\d+) STEP (\d+) LAYER (\w+)", data, re.M)}
    pins = re.findall(r"^- \S+ \+ NET .*?\+ LAYER (\w+) .*?\+ PLACED \( (\d+) (\d+) \)", data, re.M)
    assert len(pins) == len(set(pins)) == 265
    assert {layer for layer, _, _ in pins} == layers
    for layer, x, y in pins:
        if layer in ("M2", "M4"):
            assert int(y) in tracks[layer, "Y"]
        else:
            assert int(x) in tracks[layer, "X"]
    return qor["place"]["die_area_um2"]


default = routed("default", {"M2", "M3"})
expanded = routed("expanded", {"M2", "M3", "M4", "M5"}, "synth.route.io_layers=M2:M5")
assert expanded < default, (default, expanded)
folder, _ = run("chunks", "synth.place.chunk.run=export", "synth.place.chunk.require_fit=false",
                "synth.route.io_layers=M3:M6", "synth.place.chunk.route_layers=M2:M5")
grid = json.loads((folder / "place/chunks.json").read_text())[0]["coarse_routing"]
assert {t["layer"] for t in grid["track_patterns"]} == {"M3", "M4", "M5"}
for bad in ("M4:M2", "missing:M4", "M2", "M2:M6"):
    run("bad_" + bad.replace(":", "_"), "synth.route.layers=M2:M5", f"synth.route.io_layers={bad}", reject=True)
