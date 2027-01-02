#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The margins of two fixed memories leave less room than the logic needs. So the global route opens them, and every later step has to know it:
the other plans, the legal sites for the detailed route, the detailed route itself, and a restart from there."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"]) / "open_margins"
root.mkdir()
data = Path("tech/lhdfake2n/base").absolute()
lhd = str(Path("lhd/lhd").absolute())

SITE, ROW, MARGIN = 48, 168, 1680  # in nm. The automatic margin is ten rows at most.
MEMORY = 24 * SITE, 8 * ROW
WIDTH, HEIGHT = 2 * (MEMORY[0] + MARGIN) + 50 * SITE, MEMORY[1] + 2 * MARGIN  # only 50 sites of each row are outside the margins
LANES, STAGES = 8, 22


def um(*nm):
    return " ".join(f"{v / 1000:.3f}" for v in nm)


def memory():
    """Its pins look at the logic, on tracks of M4. Wires pass over it on M4 and above."""
    pins = ("K", "E", "A", "D", "Q")

    def tables(**values):
        return " ".join(f'{k}(scalar) {{ values("{v}"); }}' for k, v in values.items())

    checks = " ".join(f'timing() {{ related_pin : "K"; timing_type : {kind}_rising; {tables(rise_constraint=v, fall_constraint=v)} }}'
                      for kind, v in (("setup", .008), ("hold", .002)))
    liberty = ['library(memories) { delay_model : table_lookup; time_unit : "1ns"; voltage_unit : "1V"; current_unit : "1mA"; capacitive_load_unit(1,pf);',
               "cell(memory) { memory() { type : ram; address_width : 1; word_width : 1; }"]
    liberty += [f"pin({p}) {{ direction : input; capacitance : 0.0005; {'clock : true;' if p == 'K' else checks} }}" for p in pins[:-1]]
    liberty.append('pin(Q) { direction : output; max_capacitance : 0.024; timing() { related_pin : "K"; timing_type : rising_edge; '
                   + tables(cell_rise=.03, cell_fall=.03, rise_transition=.01, fall_transition=.01) + " } } } }")
    w, h = MEMORY
    lef = ["MACRO memory", "CLASS BLOCK ;", f"SIZE {um(w)} BY {um(h)} ;", "SYMMETRY X Y ;"]
    for i, p in enumerate(pins):
        y = 24 + 48 * (3 + 5 * i)
        lef += [f"PIN {p}", f"DIRECTION {'OUTPUT' if p == 'Q' else 'INPUT'} ;", f"PORT LAYER M4 ; RECT {um(w - 96, y - 12, w, y + 12)} ; END", f"END {p}"]
    lef += ["OBS", *(f"LAYER {layer} ; RECT {um(0, 0, w, h)} ;" for layer in ("AP", "M2", "M3")), "END", "END memory", "END LIBRARY", ""]
    return "\n".join(liberty), "\n".join(lef)


def netlist(stages):
    lines = [f"module top(input clk, input [{LANES - 1}:0] a, output [{LANES - 1}:0] y);", "wire [1:0] s;",
             f"wire [{LANES - 1}:0] " + ", ".join(f"d{j}, q{j}" for j in range(stages)) + f";\nassign y = q{stages - 1};"]
    for j in range(stages):
        for i in range(LANES):
            pair = f".A(q{j - 1}[{i}]),.B(q{j - 1}[{(i + 1) % LANES}])" if j else f".A(a[{i}]),.B(s[{i % 2}])"
            lines += [f"XOR2 x{j}_{i}({pair},.Y(d{j}[{i}]));", f"FD r{j}_{i}(.D(d{j}[{i}]),.K(clk),.Q(q{j}[{i}]));"]
    middle = f"q{stages // 2}"
    lines += [f"memory m{k}(.K(clk),.E({middle}[{k}]),.A({middle}[{k + 2}]),.D({middle}[{k + 4}]),.Q(s[{k}]));" for k in range(2)]
    return "\n".join([*lines, "endmodule", ""])


def floorplan():
    ports = ["clk", *(f"{bus}[{i}]" for i in range(LANES) for bus in "ay")]
    step = (WIDTH - 2 * MEMORY[0]) // (len(ports) + 1) // 48 * 48
    lines = ["VERSION 5.8 ;", 'DIVIDERCHAR "/" ;', 'BUSBITCHARS "[]" ;', "DESIGN top ;", "UNITS DISTANCE MICRONS 1000 ;",
             f"DIEAREA ( 0 0 ) ( {WIDTH} {HEIGHT} ) ;"]
    lines += [f"ROW r{r} reed 0 {r * ROW} {'FS' if r % 2 else 'N'} DO {WIDTH // SITE} BY 1 STEP {SITE} 0 ;" for r in range(HEIGHT // ROW)]
    for layer, axis, start, pitch in (("M2", "Y", 14, 28), ("M3", "X", 16, 32), ("M4", "Y", 24, 48), ("M5", "X", 24, 48), ("M6", "Y", 28, 56)):
        lines.append(f"TRACKS {axis} {start} DO {((WIDTH if axis == 'X' else HEIGHT) - start) // pitch + 1} STEP {pitch} LAYER {layer} ;")
    lines += ["COMPONENTS 2 ;", f"- m0 memory + FIXED ( 0 {MARGIN} ) N ;", f"- m1 memory + FIXED ( {WIDTH - MEMORY[0]} {MARGIN} ) FN ;", "END COMPONENTS",
              f"PINS {len(ports)} ;"]
    lines += [f"- {p} + NET {p} + DIRECTION {'OUTPUT' if p[0] == 'y' else 'INPUT'} + USE SIGNAL + LAYER M5 ( -12 -50 ) ( 12 50 ) "
              f"+ FIXED ( {MEMORY[0] + step * (i + 1) + 24} {50 if i % 2 else HEIGHT - 50} ) N ;" for i, p in enumerate(ports)]
    return "\n".join([*lines, "END PINS", "END DESIGN", ""])


liberty, lef = memory()
for name, text in {"cells.lib": (data / "cells.lib").read_text() + liberty, "memory.lef": lef, "top.v": netlist(STAGES), "small.v": netlist(STAGES // 3), "floor.def": floorplan(),
                   "top.sdc": "create_clock -period 1 [get_ports clk]\n"}.items():
    (root / name).write_text(text)
size = {name: (round(float(w) * 1000), round(float(h) * 1000))
        for name, w, h in re.findall(r"^MACRO (\w+)\n.*?SIZE (\S+) BY (\S+)", (data / "wireframe.lef").read_text() + lef, re.M | re.S)}


def cells_of(layout):
    """The memories, and the other cells as name, corner and width."""
    placed = re.findall(r"^- (\S+) (\w+) \+ (?:SOURCE \w+ \+ )?(?:PLACED|FIXED) \( (-?\d+) (-?\d+) \) (\w+)",
                        layout.split("\nCOMPONENTS ")[1].split("END COMPONENTS")[0], re.M)
    memories = {name: (int(x), int(y), int(x) + MEMORY[0], int(y) + MEMORY[1]) for name, master, x, y, _ in placed if master == "memory"}
    assert memories == {"m0": (0, MARGIN, MEMORY[0], MARGIN + MEMORY[1]), "m1": (WIDTH - MEMORY[0], MARGIN, WIDTH, MARGIN + MEMORY[1])}, memories
    return memories, [(name, int(x), int(y), size[master][0], way) for name, master, x, y, way in placed if master != "memory"]


def touches(x, y, w, box):
    return x < box[2] and x + w > box[0] and y < box[3] and y + ROW > box[1]


def check_sites(name, layout, margins, opened=True):
    """Every cell on sites of its own and off the memories. In the large design the ordinary cells need more than the sites outside the margins, so
    some are in one. In the small one none is."""
    memories, cells = cells_of(layout)
    grown = [(xl - margins[m][0], yl - margins[m][1], xh + margins[m][2], yh + margins[m][3]) for m, (xl, yl, xh, yh) in memories.items()]
    owner = {}
    for cell, x, y, w, way in cells:
        assert x % SITE == 0 and y % ROW == 0 and 0 <= x and x + w <= WIDTH and 0 <= y < HEIGHT and way in (("FS", "S") if y // ROW % 2 else ("N", "FN")), \
            (name, cell, x, y, way)
        assert not any(touches(x, y, w, m) for m in memories.values()), (name, cell, x, y)
        for at in range(x, x + w, SITE):
            assert owner.setdefault((at, y), cell) == cell, (name, cell, owner[at, y])
    ordinary = [c for c in cells if not c[0].startswith(("__pcrs_", "__gr_buffer_"))]  # those of the clock tree and the repeaters may use any margin
    outside = sum(not any(touches(x, y, SITE, m) for m in grown) for x in range(0, WIDTH, SITE) for y in range(0, HEIGHT, ROW))
    assert (sum(w for _, _, _, w, _ in ordinary) > outside * SITE) == opened, (name, outside)
    assert any(touches(x, y, w, m) for _, x, y, w, _ in ordinary for m in grown) == opened, name


def run(name, *command):
    result = root / f"{name}.json"
    p = subprocess.run([lhd, "synth", *command, "-q", "--result-json", result], capture_output=True, text=True, timeout=250, cwd=root)
    value = json.loads(result.read_text())
    assert p.returncode == 0, (name, p.returncode, value.get("error"), p.stderr[-3000:])
    route = value["qor"]["place"]["route"]
    assert route["complete"] and not route["findings"] and not route["unrouted"], (name, route)
    # Without the margins some cells find no site here. The router still takes one for them later, so only this line shows it.
    assert re.findall(r"(\d+) cells without a site", p.stderr) == ["0"], (name, re.findall(r".* without a site", p.stderr))
    return value["qor"]["place"], p.stderr, Path(route["routed_def"]).read_text()


def flow(name, *options, source="top.v", opens=True):
    settings = ("synth.input_mapped=true", "compile.slang.liberty_cells=true", f"synth.liberty={root}/cells.lib", "synth.rcx_rules=",
                f"synth.lef={data}/wireframe.tech.lef,{data}/wireframe.lef,{root}/memory.lef", f"synth.sdc={root}/top.sdc", "synth.place=true",
                "synth.place.macro=none", f"synth.place.floorplan={root}/floor.def", "synth.route=true", "lhd.steps=light", *options)
    placed, log, layout = run(name, root / source, "--top", "top", "--workdir", root / name, *(x for s in settings for x in ("--set", s)))
    # The plan inside the margins leaves gcells too full. It opens the margins, and the plans after it have them open. The quick solve that
    # learning measures before that opens them for itself only.
    opened = re.findall(r"(\d+) overflow tracks and (\d+) full gcells: from here on the macro margins are room for every cell", log)
    assert len(opened) == 2 * opens and all(int(full) > 0 for _, full in opened), (name, opened)
    assert placed["global_route"]["verdict"] == "passed", (name, placed["global_route"])
    if "synth.clock.tree.after_gr=true" in options:
        clock = json.loads((root / name / "synth/route/clock_stats.json").read_text())
        assert clock["clock_stage_cells_unsited"] == 0 and clock["nets_failed"] == 0, (name, clock)
    memories, cells = cells_of((root / name / "synth/place/out.def").read_text())
    stuck = [cell for cell, x, y, w, _ in cells if any(touches(x, y, w, m) for m in memories.values())]
    assert not stuck, (name, stuck)  # the placer moves such cells into the margins once these are open
    return layout


def again(name):
    """The checkpoint before the detailed route keeps the margins, and whether they are open."""
    return run(f"{name}_again", "--workdir", root / name, "--from", "detail_router.route")[2]


def given():
    """Margins of a given size."""
    layout = flow("given", f"synth.place.halo_tracks={MARGIN / 24}", f"synth.place.cell_halo_tracks={MARGIN / 24}")
    check_sites("given", layout, {m: (MARGIN,) * 4 for m in ("m0", "m1")})
    assert again("given") == layout


def closed():
    """With room for all cells beside them the margins stay closed, also for the legal sites of the detailed route."""
    layout = flow("closed", f"synth.place.halo_tracks={MARGIN / 24}", source="small.v", opens=False)
    check_sites("closed", layout, {m: (MARGIN,) * 4 for m in ("m0", "m1")}, opened=False)


def clock_clearance():
    """Clock buffers become fixed before signal routing. Keep closed pin channels clear at that handoff."""
    flow("clock_clearance", f"synth.place.halo_tracks={MARGIN / 24}", "synth.clock.tree=true",
         "synth.clock.tree.after_gr=true", source="small.v", opens=False)
    layout = (root / "clock_clearance/synth/route/clock.def").read_text()
    _, cells = cells_of(layout)
    clocks = [c for c in cells if c[0].startswith("__pcrs_")]
    assert clocks
    edge = MEMORY[0] + MARGIN
    for name, x, _, w, _ in clocks:
        assert edge <= x and x + w <= WIDTH - edge, (name, x, w)


def automatic(name, *options):
    layout = flow(name, *options)
    margins = json.loads((root / name / "synth/place/flow.json").read_text())["macro_halos"]
    check_sites(name, layout, {m: margin["halo_dbu"] for m, margin in margins.items()})
    return layout


def restarted():
    layout = automatic("automatic")
    assert again("automatic") == layout


# A clock tree that comes after the global route leads to one more plan, and the registers get their sites before the other cells.
with ThreadPoolExecutor() as pool:
    for case in [pool.submit(given), pool.submit(closed), pool.submit(restarted), pool.submit(clock_clearance),
                 pool.submit(automatic, "late_clock", "synth.clock.tree=true", "synth.clock.tree.after_gr=true")]:
        case.result()

print("ok")
