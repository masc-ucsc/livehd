# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare small mapped blocks under one Liberty, one RC model and one SDC."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time


def source(kind, width):
    if kind == "rf":
        return f"""module m(input clk, input [2:0] a,b,c, input [{width-1}:0] d, input we, output [{width-1}:0] y,z);
  reg [{width-1}:0] data [0:7];
  always @(posedge clk) if(we) data[a]<=d;
  assign y=data[b];
  assign z=data[c];
endmodule
"""
    op, high = ("+", width) if kind == "add" else ("*", 2*width-1)
    return f"""module m(input clk, input [{width-1}:0] a,b, output [{high}:0] y);
  assign y=a{op}b;
endmodule
"""


def run(args):
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f"{args}\n{result.stdout[-1400:]}\n{result.stderr[-2000:]}")
    return result.stdout + result.stderr


def prove(lhd, root, lib, rtl, work):
    # A sweep may switch libraries, including variants with the same cell names.
    models = root / "models" / hashlib.sha256(Path(lib).read_bytes()).hexdigest()
    cells = models / "cells"
    if not cells.exists():
        run([lhd, "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{cells}", "--workdir", models])
    report = work / "proof.json"
    run([lhd, "lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{cells}",
         "--top", "m", "--set", "formal.effort=proof", "--workdir", work / "proof", "--result-json", report])
    result = json.loads(report.read_text())["lec"]
    if result["verdict"] != "proven-full" or result["bounded"]:
        raise RuntimeError(result)


def measure(lhd, root, lib, mapper, kind, width, direct, node="auto", verify=False, extra=(), text=None, period=1, search=False, ports=None):
    stem = f"{mapper}_{kind}{width}_{int(direct)}"
    work = root / stem
    rtl = root / (stem + ".v")
    rtl.write_text(text or source(kind, width))
    sdc = root / (stem + ".sdc")
    ports = ports or ("a* b* c* d* we" if kind == "rf" else "a* b*")
    sdc.write_text(f"""create_clock -name clk -period {period} [get_ports clk]
set_input_delay -clock clk 0 [get_ports {{{ports}}}]
set_output_delay -clock clk 0 [all_outputs]
""")
    report = root / (stem + ".json")
    args = [lhd, "synth", rtl, "--top", "m", "--workdir", work, "--result-json", report,
            "--stats", "-d", "ware-direct,ware-seed", "--emit", f"verilog:{root}/{stem}.mapped.v"]
    settings = [f"synth.liberty={lib}", f"synth.sdc={sdc}", f"synth.tech_node_nm={node}", f"synth.mapper={mapper}",
                "pass.usyn.tmap=native", "synth.memory=flops", f"synth.ware.direct={'smallest' if direct else 'false'}"]
    if not search:
        settings.append("synth.covers=false")
        if mapper == "bsyn":
            settings.append("synth.backsynth.rounds=0")
    # An extra setting replaces the default of the same key.
    pinned = {setting.split("=", 1)[0] for setting in extra}
    for setting in [*(s for s in settings if s.split("=", 1)[0] not in pinned), *extra]:
        args += ["--set", setting]
    start = time.monotonic()
    log = run(args)
    seconds = time.monotonic() - start
    result = json.loads(report.read_text())
    data = result["qor"]["sta"]["designs"][0]
    if not data["timing_cells_complete"] or not data["constraints_complete"]:
        raise RuntimeError(f"Incomplete STA for {stem}")
    recipes = [json.loads(line)["message"].split()[1] for line in log.splitlines() if '"code":"ware-direct"' in line]
    recipe = "+".join(recipes) or ("fallback" if direct else "generic")
    # Diagnostics include discarded trials. Report the published choice.
    if search and direct:
        for step in result["recipe"]:
            if step.startswith(("synth.ware.fastest kept=", "synth.ware.smallest kept=", "synth.ware.auto kept=")):
                if "kept=bsyn" in step:
                    recipe = "bsyn"
            elif step.startswith("synth.covers.tried="):
                recipe = step.split(".kept=")[1]
    if verify and direct:
        prove(lhd, root, lib, rtl, work)
    summary = data["setup_summary"]
    return (recipe, data["cells"], data["area"], 1e6/summary["frequency_mhz"], seconds, log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("liberty", type=Path)
    parser.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    parser.add_argument("--period", type=float, default=1, help="clock period in the Liberty time unit")
    parser.add_argument("--node", default="auto", help="process node in nm")
    parser.add_argument("--mapper", choices=["bsyn", "usyn"], default="bsyn")
    parser.add_argument("--blocks", nargs="+", choices=["add", "mul", "rf"], default=["add", "mul", "rf"])
    parser.add_argument("--widths", type=int, nargs="+", default=[4, 8])
    parser.add_argument("--recipes", nargs="+", default=[""], help="direct recipes, e.g. smallest auto fastest or explicit prefix families")
    parser.add_argument("--set", action="append", default=[], help="extra option for every run, as key=value")
    parser.add_argument("--search", action="store_true", help="use normal BSYN optimization and compare the published ware objectives")
    parser.add_argument("--prove", action="store_true", help="require full RTL equivalence on the direct arm")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        header = "block,bits,recipe,cells,area,period_ps,wall_s,delta_period_pct"
        print(header + (",objective,delta_area_pct" if args.search else ""))
        for kind in args.blocks:
            for width in args.widths:
                for index, choice in enumerate((None, *args.recipes)):
                    # Each arm owns its compile, mapping, timing and proof caches.
                    root = Path(tmp) / f"{kind}_{width}_{index}"
                    root.mkdir()
                    plan = [f"pass.usyn.ware_plan=*={choice}"] if choice else []
                    if args.search and choice in ("smallest", "fastest", "auto"):
                        plan = [f"synth.ware.direct={choice}"]
                    recipe, cells, area, period, elapsed, _ = measure(args.lhd, root, args.liberty, args.mapper, kind, width,
                                                                     choice is not None, args.node, args.prove, [*plan, *args.set], period=args.period, search=args.search)
                    if choice is None:
                        base, base_area = period, area
                    row = f"{kind},{width},{recipe},{cells},{area:.3f},{period:.2f},{elapsed:.3f},{100*(period/base-1):+.1f}"
                    if args.search:
                        objective = "false" if choice is None else choice or "smallest"
                        row += f",{objective},{100*(area/base_area-1):+.1f}"
                    print(row, flush=True)


if __name__ == "__main__":
    main()
