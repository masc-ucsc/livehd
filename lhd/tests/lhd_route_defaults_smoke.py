#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""What a run does by default with its clock tree and, after the global route, with the strengths of its cells: with each of these
defaults changed alone, and where the run has nothing for them."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"]) / "route_defaults"
root.mkdir()
data = Path("tech/lhdfake2n/sized").absolute()
lhd = str(Path("lhd/lhd").absolute())
source, sdc, cells = root / "top.v", root / "top.sdc", root / "cells.lib"

# The library marks one buffer for clocks, a weak one.
marked = "BUF_X1"
cells.write_text(re.sub(rf"(cell\({marked}\) {{\n)", r'\1  cell_footprint : "clkbuf";\n', (data / "cells.lib").read_text()))

# A mapped netlist with buffers of its synthesis on the clock: one for every bank of the first registers. One path in eight is long.
banks, width = 8, 16
bits = banks * width
lines = [f"module top(input clk, input [{bits - 1}:0] a, output [{bits - 1}:0] p);", f"  wire [{bits - 1}:0] q, d;", f"  wire [{banks - 1}:0] ck;"]
lines += [f"  BUF_X2 bank{b}(.A(clk), .Y(ck[{b}]));" for b in range(banks)]
for i in range(bits):
    depth = 2 if i % 8 else 10
    path = [f"q[{i}]", *(f"n{i}_{s}" for s in range(1, depth)), f"d[{i}]"]
    lines += [f"  wire {net};" for net in path[1:-1]]
    lines += [f"  NAND2_X{4 if i % 8 == 3 else 1} g{i}_{s}(.A({path[s]}), .B(q[{(i + s + 1) % bits}]), .Y({path[s + 1]}));" for s in range(depth)]
    lines += [f"  FD_X1 first{i}(.D(a[{i}]), .K(ck[{i // width}]), .Q(q[{i}]));", f"  FD_X1 second{i}(.D(d[{i}]), .K(clk), .Q(p[{i}]));"]
source.write_text("\n".join([*lines, "endmodule\n"]))
sdc.write_text("create_clock -name clk -period 0.12 [get_ports clk]\nset_load 0.02 [get_ports p*]\n")


def run(name, *options, timed=True, routed=True):
    """The steps of the run, the report of its clock tree, the options that its last step depends on and the warnings."""
    work, result, diagnostics = root / name, root / f"{name}.json", root / f"{name}.jsonl"
    settings = (f"synth.liberty={cells}", f"synth.lef={data}/wireframe.tech.lef,{data}/wireframe.lef", "synth.rcx_rules=", "synth.input_mapped=true",
                "synth.place=true", "synth.place.iterations=60", "synth.place.grid.density=8", "lhd.steps=light", "lhd.jobs=1",
                *((f"synth.sdc={sdc}",) if timed else ()), *(("synth.route=true",) if routed else ()), *options)
    p = subprocess.run([lhd, "synth", source, "--top", "top", "-q", "--until", "global_router", "--workdir", work, "--result-json", result,
                        "--emit", f"diagnostics:{diagnostics}", *(word for option in settings for word in ("--set", option))],
                       capture_output=True, text=True, timeout=250, cwd=root)
    value = json.loads(result.read_text())
    assert p.returncode == 0, (name, value.get("error"), p.stderr[-3000:])
    report = work / "synth/place/pcrs_clock.json"
    return {"steps": value["recipe"], "clock": json.loads(report.read_text()) if report.exists() else {},
            "options": dict(json.loads((work / "steps/180-global_router/manifest.json").read_text())["options"]),
            "warnings": [d["code"] for d in map(json.loads, filter(None, diagnostics.read_text().splitlines())) if d["severity"] == "warning"]}


def windows(run, key):
    return key in run["clock"]["useful_skew"]


def masters(run):
    return {branch["master"] for net in run["clock"]["networks"] for branch in net["branches"]}


def arrival(run):
    """The mean arrival of the clock at the pins of the main tree."""
    times = [time for net in run["clock"]["networks"] if net["source_net"] == "clk" for branch in net["branches"] if branch["leaf"]
             for time in branch["estimated_sink_arrivals_ps"]]
    return sum(times) / len(times)


def sized(run, step):
    return any(s.startswith(f"global_router.{step}.") for s in run["steps"])


# Of each option: its default, a value that turns it on, the one that turns it off, and what tells the two runs apart.
options = {
    "synth.clock.tree.bypass_buffers": (
        "true",
        "true", "false", lambda on, off: on["clock"]["bypassed_buffers"] == [f"bank{b}" for b in range(banks)] and "bypassed_buffers" not in off["clock"]),
    "synth.clock.tree.window_split": (
        "true",
        "true", "false", lambda on, off: windows(on, "window_splits") and not windows(off, "window_splits")),
    "synth.clock.tree.fast_trunk": (
        "true",
        "true", "false", lambda on, off: arrival(on) < arrival(off)),
    "synth.clock.tree.cells": (
        "all",
        "all", "marked", lambda on, off: masters(on) - {marked} and masters(off) == {marked}),
    "synth.place.meet_limits": (
        "20",
        "20", "off", lambda on, off: sized(on, "meet_limits") and not sized(off, "meet_limits")),
    "synth.place.recover_area": (
        "2",
        "2", "off", lambda on, off: sized(on, "recover_area") and not sized(off, "recover_area")),
}


def recorded(run):
    return {key: value for key, value in run["options"].items() if key in options}


def in_effect(changed={}):
    """What a record of the run names: a value that is off is left out."""
    return {key: value for key, (default, _, off, _) in options.items() if (value := changed.get(key, default)) != off}


def changed(key):
    default, on, off, differ = options[key]
    other = on if default == off else off
    alone = run(key.split(".", 2)[2], f"{key}={other}")
    assert differ(*((alone, plain.result()) if other == on else (plain.result(), alone))), key
    assert recorded(alone) == in_effect({key: other}), (key, recorded(alone))


def silent(name, off, **kind):
    """A run that has nothing for some of the defaults leaves these off, and no message says so."""
    other = run(name, **kind)
    assert recorded(other) == {key: value for key, value in in_effect().items() if not key.startswith(off)}, (name, recorded(other))
    assert "sizing-step-skipped" not in other["warnings"], (name, other["warnings"])


with ThreadPoolExecutor() as pool:
    plain = pool.submit(run, "plain")
    cases = [pool.submit(changed, key) for key in options]
    cases += [pool.submit(silent, "no_sdc", "synth.place.", timed=False), pool.submit(silent, "no_route", "synth.clock.tree.", routed=False)]
    # A checkpoint without a hold budget predates the default or had no clock windows to spend it on.
    loss = "synth.clock.tree.window_hold_loss"
    protected = pool.submit(run, "protected", f"{loss}=0")
    no_windows = pool.submit(run, "no_windows", "synth.clock.tree.windows=false")
    assert plain.result()["options"][loss] == "0.2"
    assert loss not in protected.result()["options"]
    assert loss not in no_windows.result()["options"]
    assert recorded(plain.result()) == in_effect(), recorded(plain.result())
    assert "sizing-step-skipped" not in plain.result()["warnings"], plain.result()["warnings"]
    for case in cases:
        case.result()

print("ok")
