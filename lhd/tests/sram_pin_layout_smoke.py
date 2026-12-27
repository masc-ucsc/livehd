"""Exercise the analytical SRAM interface through synthesis and warm reuse."""
from decimal import Decimal
from pathlib import Path
import json
import os
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
views = Path("tech/lhdfake2n/base")
source = root / "rf.v"
source.write_text("""module rf(input clk, input [4:0] ra, rb, wa, input [31:0] wd, input we, output [31:0] qa, qb);
  reg [31:0] mem [0:31];
  always @(posedge clk) if (we) mem[wa] <= wd;
  assign qa = mem[ra];
  assign qb = mem[rb];
endmodule
""")
tech = root / "tech.lef"
cells = root / "cells.lef"
work = root / "work"
report = root / "result.json"
cmd = ["lhd/lhd", "synth", str(source), "--top", "rf", "--workdir", str(work), "--result-json", str(report)]
for option in [f"synth.liberty={views}/cells.lib", f"synth.lef={tech},{cells}", "synth.memory=sram",
               "synth.memory.max_bits=256", "synth.timing=false", "synth.place=false", "synth.rcx_rules="]:
    cmd.extend(["--set", option])


def synth(reject=False):
    run = subprocess.run(cmd, capture_output=True, text=True)
    if reject:
        error = json.loads(report.read_text())["error"]
        assert run.returncode and error["class"] == "config" and "grid" in error["message"], error
        return
    assert run.returncode == 0, (run.stderr[-2000:], json.loads(report.read_text()).get("error"))
    return (work / "synth/sram.lef").read_text()


def dense_fixture(lef, technology):
    """Recreate the old corner-packed register file in test data only."""
    ranks = [0, 0]

    def pack(match):
        header, pin, layer, coordinates = match.groups()
        axis = int(pin != "clk" and not pin.startswith("rd_dout_"))
        rules = technology.split(f"LAYER {layer}\n")[1].split(f"END {layer}")[0]
        pitch = Decimal(re.search(r"PITCH (\S+) ;", rules)[1])
        box = list(map(Decimal, coordinates.split()))
        offset = (6 + ranks[axis] // 2) * pitch - box[axis]
        ranks[axis] += 1
        box[axis] += offset
        box[axis + 2] += offset
        return header + " ".join(map(str, box)) + " ;"

    pattern = r"(^  PIN (\S+)\n    DIRECTION [^\n]+\n    USE (?:SIGNAL|CLOCK) ;\n.*?LAYER (\S+) ;\n      RECT )([^;]+) ;"
    dense = re.sub(pattern, pack, lef, flags=re.M | re.S)
    assert ranks == [65, 50] and dense != lef
    return dense


def check(lef, layers):
    def coords(text):
        return [Decimal(x) for x in text.split()]

    width, height = map(Decimal, re.search(r"SIZE (\S+) BY (\S+)", lef).groups())
    queues = [[], []]
    for pin, body in re.findall(r"^  PIN (\S+)\n(.*?)^  END \1$", lef, re.M | re.S):
        use = re.search(r"USE (\S+) ;", body)[1]
        if use not in ("SIGNAL", "CLOCK"):
            continue
        assert (use == "CLOCK") == (pin == "clk"), (pin, use)  # placement times the memory at its clock pin
        axis = int(pin != "clk" and not pin.startswith("rd_dout_"))
        assert f"LAYER {layers[axis]} ;" in body
        box = coords(re.search(r"RECT ([^;]+) ;", body)[1])
        high = (len(queues[axis]) % 2 == 0) == (axis == 0)
        assert box[1 - axis + 2 * high] == ((height, width)[axis] if high else 0)
        queues[axis].append((pin, box[axis], box[axis + 2] - box[axis]))

    assert queues[0][0][0] == "clk"
    assert [p for p, _, _ in queues[0][1:]] == [f"rd_dout_{port}[{bit}]" for port in range(2) for bit in range(32)]
    assert len(queues[1]) == 50
    for axis, queue in enumerate(queues):
        layer = layers[axis]
        rules = tech.read_text().split(f"LAYER {layer}\n")[1].split(f"END {layer}")[0]
        pitches = coords(re.search(r"PITCH (.+) ;", rules)[1])
        pitch = pitches[axis if len(pitches) == 2 else 0]
        expected_width = Decimal(re.search(r"\bWIDTH (\S+) ;", rules)[1])
        length = (width, height)[axis]
        for side in (0, 1):
            group = queue[side::2]
            for i, (pin, low, size) in enumerate(group):
                assert size == expected_width and low % pitch == 0, (pin, low, size)
                # Nearest center, breaking exact half-track ties downward.
                delta = (2 * low + size) * len(group) - (2 * i + 1) * length
                assert -pitch * len(group) <= delta < pitch * len(group), (pin, delta)


base = (views / "tech.lef").read_text()
stdcells = (views / "cells.lef").read_text()
cells.write_text(stdcells)
tech.write_text(base)
initial = synth()
check(initial, ("M3", "M4"))
# Even if the workdir holds a dense master with the same name, regeneration
# must deliver the adaptive interface. Keep the fixture out of production.
(work / "synth/sram.lef").write_text(dense_fixture(initial, base))
assert synth() == initial

# Change both directional pitches in place. The other axis is deliberately larger.
changed = base.replace("PITCH 0.032 ;", "PITCH 0.040 0.080 ;").replace("PITCH 0.048 ;", "PITCH 0.096 0.052 ;")
tech.write_text(changed)
updated = synth()
assert updated != initial
check(updated, ("M3", "M4"))
assert synth() == updated


def rename(text):
    return re.sub(r"\bM([0-9]+)\b", r"plane\1", text)


tech.write_text(rename(changed))
cells.write_text(rename(stdcells))
renamed = synth()
check(renamed, ("plane3", "plane4"))
assert renamed == rename(updated)

# Preserve fractional nanometers through LEF serialization.
fine = changed.replace("MICRONS 1000", "MICRONS 2000").replace("MANUFACTURINGGRID 0.001", "MANUFACTURINGGRID 0.0005")
tech.write_text(rename(fine.replace("PITCH 0.040 0.080", "PITCH 0.0405 0.080")))
check(synth(), ("plane3", "plane4"))
tech.write_text(rename(changed.replace("MANUFACTURINGGRID 0.001", "MANUFACTURINGGRID 0.003")))
synth(reject=True)
