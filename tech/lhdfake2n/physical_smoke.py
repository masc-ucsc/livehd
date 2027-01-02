"""Exercise the synthesis-to-placement boundary with fresh, self-contained inputs."""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n")
mapped = ["synth.input_mapped=true", "compile.slang.liberty_cells=true"]
legal = ["synth.place.legalize=true", "synth.place.buffer_cleanup=false"]


def run(label, profile, rtl, settings, *, reject="", checkpoint=False, lef=None, grid=False, verilog=None, liberty=None):
    lib = tech / profile
    work = root / label
    report = root / (label + ".json")
    source = root / (label + ".v")
    source.write_text(rtl)
    top = re.search(r"module (\w+)", rtl)[1]
    cells = lib / "cells.lef"
    if lef:
        cells = root / (label + ".lef")
        cells.write_text(lef)
    cmd = [
        "lhd/lhd",
        "synth",
        source,
        "--top",
        top,
        "--workdir",
        work,
        "--result-json",
        report,
        "--emit",
        f"diagnostics:{work}.diag",
        "-q",
    ]
    for option in [
        f"synth.liberty={liberty or lib / 'cells.lib'}",
        "synth.rcx_rules=",
        f"synth.lef={lib}/tech.lef,{cells}" + (f",{lib}/grid.lef" if grid else ""),
        f"synth.sdc={tech / 'base' if profile == 'sized' else lib}/lane.sdc",
        "synth.place=true",
        *settings,
    ]:
        cmd.extend(["--set", option])
    if verilog:
        cmd.extend(["--emit", f"verilog:{verilog}"])
    if checkpoint:
        cmd.extend(
            [
                "--set",
                "synth.route=true",
                "--until",
                "global_router",
                "--set",
                "synth.place.legroute.area_restarts=0",
                "--set",
                "synth.place.legroute.plan.tile_rounds=1",
            ]
        )
    p = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert report.exists(), (label, p.stderr[-1200:])
    result = json.loads(report.read_text())
    if reject:
        assert p.returncode and reject in result["error"]["message"], (
            label,
            result.get("error"),
        )
        return result["error"]
    assert not p.returncode, (label, result.get("error"), p.stderr[-1200:])
    return result, (work / "synth/place/out.def").read_text()


def check_sites(profile, layout, expected, *, lef=None, include_fixed=False):
    lef = lef or (tech / profile / "cells.lef").read_text()
    pitch = 28 if profile == "tracks" else 168
    rows = {
        int(y): (site, int(x), orient, int(count))
        for site, x, y, orient, count in re.findall(
            r"^ROW \S+ (\w+) (\d+) (\d+) (\w+) DO (\d+) BY 1 STEP 48 ", layout, re.MULTILINE
        )
    }
    occupied = {}
    found = set()
    status = "(?:PLACED|FIXED)" if include_fixed else "PLACED"
    for name, master, x, y, orient in re.findall(
        rf"^- (\S+) (\w+) \+ {status} \( (\d+) (\d+) \) (\w+)", layout, re.MULTILINE
    ):
        body = lef.split(f"MACRO {master}\n")[1].split("  PIN ")[0]
        site = re.search(r"SITE (\w+)", body)[1]
        width, height = (round(float(v) * 1000) for v in re.search(r"SIZE (\S+) BY (\S+)", body).groups())
        assert height % pitch == 0 and width % 48 == 0
        span = height // pitch
        assert orient == rows[int(y)][2]
        for i in range(span):
            row = int(y) + i * pitch
            actual, origin, direction, count = rows[row]
            assert actual == site and (int(x) - origin) % 48 == 0, (name, rows)
            assert origin <= int(x) and int(x) + width <= origin + 48 * count
            for col in range(int(x), int(x) + width, 48):
                assert (row, col) not in occupied, (name, occupied[row, col])
                occupied[row, col] = name
            if span % 2 == 0:
                assert direction == ("FS" if i % 2 else "N")
        found.add((name, span))
    assert expected <= found, found


def tree(ff="FD", fan=False):
    return (
        "module tree(input clk, input "
        + ("" if fan else "[31:0] ")
        + "a, output [31:0] q);\n"
        + "".join(
            f"{ff} d{i}(.D({'a' if fan else f'a[{i}]'}),.K(clk),.Q(q[{i}]));\n"
            for i in range(32)
        )
        + "endmodule\n"
    )


def mixed_tracks():
    # Every height belongs to the same circuit. Only the tie is a single row.
    rtl = """module blend(input clk, input [3:0] a,b, output [3:0] q, output f);
    wire ck,t,z;
    wire [3:0] x,y;
    B06 clock_driver(.A(clk),.Y(ck));
    T1 tie1(.Y(t));
    """
    for i in range(4):
        rtl += f"AND2 a{i}(.A(a[{i}]),.B(b[{i}]),.Y(x[{i}]));\n"
        rtl += f"XOR2 b{i}(.A(x[{i}]),.B(b[{(i+1)%4}]),.Y(y[{i}]));\n"
    rtl += """BANK4 storage(.A(y[0]),.B(y[1]),.C(y[2]),.D(y[3]),.K(ck),.W(q[0]),.X(q[1]),.Y(q[2]),.Z(q[3]));
    OR2 o(.A(t),.B(y[1]),.Y(z));
    FD reg0(.D(z),.K(ck),.Q(f));
    endmodule
    """
    expected = {("tie1", 1), ("storage", 3), ("o", 6), ("reg0", 6), ("clock_driver", 8)}
    expected.update((f"a{i}", 2) for i in range(4))
    expected.update((f"b{i}", 4) for i in range(4))
    result, layout = run("blend", "tracks", rtl, mapped + legal)
    assert result["qor"]["place"]["cells_legalized"]
    check_sites("tracks", layout, expected)
    # The clock tree of the route leaves the clock driver where it is: the only cell of eight rows.
    routed = mapped + legal + ["synth.route=true", "synth.clock.tree.bypass_buffers=false"]
    result, _ = run("blend_route", "tracks", rtl, routed)
    route = result["qor"]["place"]["global_route"]
    assert route["checkpoint_completed"] and route["verdict"] == "passed", route
    assert not route["capacity"]["overflow_tracks"] and not route["capacity"]["unrouted"]
    detailed = result["qor"]["place"]["route"]
    assert detailed["complete"] and not detailed["findings"] and not detailed["unrouted"], detailed
    layout = Path(detailed["routed_def"]).read_text()
    # The routed tree fixes both the newly sited tall buffers and the clocked cells.
    assert re.search(r"^- __pcrs_clk_\S+ B99 \+ FIXED ", layout, re.MULTILINE)
    check_sites("tracks", layout, expected, include_fixed=True)
    for i in range(4):
        assert f"( a{i} Y ) ( b{i} A )" in layout
        assert f"( b{i} Y ) ( storage {'ABCD'[i]} )" in layout

    # Identical geometry, with each tall master declaring its own full-height
    # site. The timing seed, anchor pass and router must still use reed rows.
    lef = (tech / "tracks/cells.lef").read_text()
    for span in (2, 3, 4, 6, 8):
        height = f"{span * 0.028:.3f}"
        name = f"stack{span}"
        site = f"SITE {name}\n  CLASS CORE ;\n  SYMMETRY Y ;\n  SIZE 0.048 BY {height} ;\nEND {name}\n"
        lef = lef.replace("MACRO ", site + "MACRO ", 1)
        key = f"BY {height} ;\n  SYMMETRY X Y ;\n  SITE reed ;"
        assert key in lef
        lef = lef.replace(key, key.replace("SITE reed", f"SITE {name}"))
    result, _ = run("stacked", "tracks", rtl, routed + ["synth.place.utilization=0.30"], lef=lef)
    assert "fp_plan.net_weights" in result["recipe"]
    assert "pass.place.skip_busorder.multirow" in result["recipe"]
    detailed = result["qor"]["place"]["route"]
    assert detailed["complete"] and not detailed["findings"] and not detailed["unrouted"], detailed
    check_sites("tracks", Path(detailed["routed_def"]).read_text(), expected, include_fixed=True)


def row_tracks():
    # The LEF of this profile asks for the same four M2 tracks in every cell row. They reach all pins and carry all M2 wires.
    rtl = (tech / "mixed/lane.v").read_text()
    result, layout = run("row_tracks", "mixed", rtl, mapped + legal + ["synth.route=true"])
    detailed = result["qor"]["place"]["route"]
    assert detailed["complete"] and not detailed["findings"] and not detailed["unrouted"], detailed
    low = min(int(y) for y in re.findall(r"^ROW \S+ \w+ \d+ (\d+) ", layout, re.MULTILINE))
    wires = re.findall(r" M2 \( \S+ (\d+)[^)]*\) \( \S+ (\S+)", Path(detailed["routed_def"]).read_text())
    along = {(int(y) - low) % 168 for y, to in wires if to in ("*", y)}
    assert along and along <= {42, 70, 98, 126}, along
    assert "pin-off-tracks" not in (root / "row_tracks.diag").read_text()


def missed_pins():
    # M2 tracks on the row boundaries miss the short pins of two cells. The LEF puts them right, a wrong track file does not.
    rtl = (
        "module adders(input clk, input [2:0] a, output [3:0] q);\nwire [3:0] d;\n"
        "FA u0(.A(a[0]),.B(a[1]),.C(a[2]),.S(d[0]),.CO(d[1]));\nHA u1(.A(a[0]),.B(a[1]),.S(d[2]),.CO(d[3]));\n"
        + "".join(f"FD r{i}(.D(d[{i}]),.K(clk),.Q(q[{i}]));\n" for i in range(4))
        + "endmodule\n"
    )
    tracks = root / "tracks.tcl"
    tracks.write_text(
        "".join(
            f"make_tracks {layer} -x_offset {pitch / 2:.3f} -x_pitch {pitch} -y_offset {pitch if layer == 'M2' else pitch / 2:.3f} -y_pitch {pitch}\n"
            for layer, pitch in [("M1", 0.024), ("M2", 0.028), ("M3", 0.032), ("M4", 0.048), ("M5", 0.048), ("M6", 0.056)]
        )
    )
    for label, settings, missed in [
        ("on_tracks", [], []),
        ("off_tracks", [f"synth.place.tracks={tracks}"], ["2 of 12 nets", "FA on 1 nets, pin S: ", "HA on 1 nets, pin A: no M2 track"]),
    ]:
        run(label, "base", rtl, mapped + settings, checkpoint=True)
        messages = [
            d["message"]
            for d in map(json.loads, (root / f"{label}.diag").read_text().splitlines())
            if d["code"] == "pin-off-tracks"
        ]
        assert len(messages) == bool(missed), (label, messages)
        assert all(text in m for text in missed for m in messages), messages


def late_buffers():
    from dataclasses import replace
    from tech.lhdfake2n.generate import LEF, abstract, catalog

    # The mapped data path starts with no buffers. Several branches of the same tree share a gcell.
    cells = [replace(c, rows=3) if c.outputs == {"Y": "A"} else c for c in catalog("base")]
    lef = "\n".join([LEF, *map(abstract, cells), "END LIBRARY", ""])
    result, _ = run(
        "three_row_buffers", "base", tree(fan=True),
        mapped + [
            "synth.place.utilization=0.30", "synth.place.legroute.plan.dense=false",
            "synth.fanout.max=4", "synth.place.growth=1", "synth.route=true",
            "synth.place.legroute.plan.tile_rounds=1",
        ],
        lef=lef,
    )
    place = result["qor"]["place"]
    route = place["global_route"]
    assert route["verdict"] == "passed" and route["rechecked_after_edits"], route
    detailed = place["route"]
    assert detailed["complete"] and not detailed["findings"] and not detailed["unrouted"], detailed
    layout = Path(detailed["routed_def"]).read_text()
    buffers = set(re.findall(r"^- (__gr_buffer_\S+) \w+ \+ PLACED", layout, re.MULTILINE))
    assert len(buffers) == route["inserted_buffers"] > 1, route
    check_sites("base", layout, {(name, 3) for name in buffers}, lef=lef, include_fixed=True)


def row_access():
    mixed_tracks()
    row_tracks()
    missed_pins()
    late_buffers()


def rows():
    for profile in ("mixed", "renamed"):
        # Put the tall buffer on the clock, where data buffer removal cannot bypass it.
        rtl = (tech / profile / "lane.v").read_text()
        wide, small = [re.search(rf"  (\w+) {inst}\(", rtl)[1] for inst in ("c", "e")]
        rtl = rtl.replace(small + " e(", wide + " e(").replace(
            wide + " c(", small + " c("
        )
        result, layout = run(profile, profile, rtl, mapped + legal)
        assert result["qor"]["place"]["cells_legalized"]
        assert "pass.place.skip_busorder.multirow" in result["recipe"]
        check_sites(profile, layout, {("a", 1), ("d", 2), ("e", 2)})
    broken = (
        (tech / "mixed/cells.lef")
        .read_text()
        .replace("0.288 BY 0.336", "0.288 BY 0.350")
    )
    run(
        "bad",
        "mixed",
        (tech / "mixed/lane.v").read_text(),
        mapped + legal,
        reject="FD2 requires",
        lef=broken,
    )
    bank = """module bank(input clk, input [3:0] a, output [3:0] q);
    BANK4 bank0(.A(a[0]),.B(a[1]),.C(a[2]),.D(a[3]),.K(clk),.W(q[0]),.X(q[1]),.Y(q[2]),.Z(q[3]));
    endmodule"""
    _, layout = run(
        "bank", "tall", bank, mapped + legal + ["synth.place.row_patterns=BANK4=HVH"]
    )
    run(
        "bad_access",
        "tall",
        bank,
        mapped + legal + ["synth.place.row_patterns=BANK4=HHH"],
        reject="BANK4 requires",
    )
    check_sites("tall", layout, {("bank0", 3)})
    _, compact = run("tracks", "tracks", bank, mapped + legal)
    assert "bank0 BANK4 + PLACED" in compact
    result, _ = run(
        "mixed_bus",
        "mixed",
        tree("FD2").replace("FD2 d0(", "FD d0("),
        mapped,
        checkpoint=True,
    )
    assert "pass.place.skip_busorder.multirow" in result["recipe"]
    assert result["qor"]["place"]["global_route"]["checkpoint_completed"]


def clocks():
    # Exercise the multirow driver choices before trunk shortcuts or buffer bypass can replace them.
    cts = mapped + legal + ["synth.clock.tree=true", "synth.clock.tree.fast_trunk=false",
                            "synth.clock.tree.bypass_buffers=false", "synth.clock.tree.window_split=false"]
    key = "synth.clock.tree.cells="
    for profile, name, choice, ff, height in [
        ("single", "B17", [key], "FD", 1),  # the cells the library marks for clocks, without cells=all
        ("tall", "B99", [key + "B99,B06"], "FD", 2),
        (
            "tall",
            "B06",
            [
                key + "B99,B06",
                "synth.place.growth=2",
                "synth.place.utilization=0.12",
                "synth.clock.tree.leaf_drive_steps=1",
            ],
            "FD2",
            8,
        ),
        ("tall", "I32", [key + "I32"], "FD", 1),
    ]:
        # Keep a light sink in the heavy tree so both sites are available.
        rtl = tree(ff).replace("FD2 d0(", "FD d0(")
        _, layout = run(name, profile, rtl, cts + choice)
        branches = dict(re.findall(r"^- (__pcrs_clk_\w+) (\w+) ", layout, re.MULTILINE))
        assert set(branches.values()) == (
            {"B99", "B06"} if name == "B06" else {name}
        ), branches
        check_sites(
            profile,
            layout,
            {(b, 2 if driver == "B99" else height) for b, driver in branches.items()},
        )
        if name == "I32":
            parent = {}
            for line in layout.splitlines():
                if line.endswith("+ USE CLOCK ;"):
                    driver, *sinks = re.findall(r"\( (\S+) \S+ \)", line)
                    parent.update(dict.fromkeys(sinks, driver))
            for i in range(32):
                node, count = f"d{i}", 0
                while node != "PIN":
                    node = parent[node]
                    count += node in branches
                    assert count <= len(branches)
                assert count > 0 and count % 2 == 0
    # B00 is dont_use in Liberty. A named clock driver must survive through detail route.
    result, _ = run("restricted", "tall", tree(), cts + [key + "B00", "synth.route=true"])
    route = result["qor"]["place"]["route"]
    assert route["complete"] and not route["findings"] and not route["unrouted"], route
    layout = Path(route["routed_def"]).read_text()
    assert set(re.findall(r"^- __pcrs_clk_\S+ (\w+) ", layout, re.MULTILINE)) == {"B00"}

    lef = re.sub(r"(?ms)^MACRO B00$.*?^END B00$", "", (tech / "tall/cells.lef").read_text())
    _, layout = run("alternate", "tall", tree(), cts + [key + "B00,B17"], lef=lef)
    assert set(re.findall(r"^- __pcrs_clk_\S+ (\w+) ", layout, re.MULTILINE)) == {"B17"}
    assert any(
        d["severity"] == "warning" and d["code"] == "clock-buffer-lef" and "B00" in d["message"]
        for d in map(json.loads, (root / "alternate.diag").read_text().splitlines())
    )
    err = run("empty", "tall", tree(), cts + [key + "B06,B00"], lef=lef, reject="B06: incompatible rows")
    assert "B00: missing LEF CORE master" in err["message"]


def icg():
    rtl = """module gated(input clk, input en, input [3:0] a, output reg [3:0] q);
    reg held;
    always @* if (!clk) held = en;
    wire gated_clk = clk & held;
    always @(posedge gated_clk) q <= a;
    endmodule"""
    # Leave only a restricted strength with usable geometry. The ordinary
    # minimum-size gate has its clock pin declaration but no metal.
    lib = tech / "sized"
    restricted = root / "restricted.lib"
    restricted.write_text((lib / "cells.lib").read_text().replace("cell(CG_X2) {", "cell(CG_X2) { dont_use : true;"))
    pattern = r"(?ms)^MACRO (CGT?_X\d+)\n.*?^END \1$"
    lef = (lib / "cells.lef").read_text()
    alt = re.sub(pattern, lambda m: m[0] if m[1] in ("CG_X1", "CG_X2") else "", lef)
    alt = re.sub(r"(?ms)(^MACRO CG_X1\n.*?^  PIN K\n.*?USE CLOCK ;\n).*?(^  END K)", r"\1\2", alt)
    missing = re.sub(pattern, "", lef)
    for mapper in sys.argv[2:]:
        settings = [f"synth.mapper={mapper}", "synth.place.utilization=0.40", "synth.place.area_restarts=0"]
        result, _ = run(mapper, "sized", rtl, settings + ["synth.route=true"], lef=alt, liberty=restricted)
        route = result["qor"]["place"]["route"]
        assert route["complete"] and not route["findings"] and not route["unrouted"], route
        assert " CG_X2 " in Path(route["routed_def"]).read_text()
        assert any(
            d["severity"] == "warning" and d["code"] == "icg-lef" and "CG_X1: missing LEF geometry for K" in d["message"]
            for d in map(json.loads, (root / f"{mapper}.diag").read_text().splitlines())
        )
        run(mapper + "_missing", "sized", rtl, settings, lef=missing, reject="no integrated clock gate has a usable LEF master")
    run("ungated", "sized", rtl.replace("posedge gated_clk", "posedge clk"), [], lef=missing)


def startup():
    rtl = """module power(input clk, input [3:0] a, output reg [3:0] q);
    initial q = 4'b1010;
    always @(posedge clk) q <= a;
    endmodule"""
    for mapper in sys.argv[2:]:
        settings = [f"synth.mapper={mapper}"]
        _, layout = run(mapper, "tall", rtl, settings)
        assert len(re.findall(r"^- q\[\d\] POR[01] ", layout, re.MULTILINE)) == 4, (
            layout
        )
        if mapper == "bsyn":
            for i in range(4):
                assert f"- q[{i}] POR{i % 2} " in layout
        err = run(
            mapper + "bad", "base", rtl, settings, reject="power-on initialization"
        )
        assert "q" in err["message"] and "synth.drop_init" in err["hint"]
        _, layout = run(
            mapper + "drop", "base", rtl, settings + ["synth.drop_init=true"]
        )
        assert " FD " in layout
        assert "dff-init-dropped" in (root / (mapper + "drop.diag")).read_text()
    memory = """module mem(input clk, input [4:0] wa, ra, input [7:0] data, input en, output [7:0] q);
    reg [7:0] arr [0:31];
    initial arr[0] = 8'h5a;
    always @(posedge clk) if(en) arr[wa] <= data;
    assign q = arr[ra];
    endmodule"""
    for case, image in [
        ("memory", "arr[0] = 8'h5a"),
        ("zero_image", "arr[0] = 8'h00"),
        ("wide_image", "arr[31] = 8'h80"),
    ]:
        run(
            case,
            "base",
            memory.replace("arr[0] = 8'h5a", image),
            ["synth.memory=macro"],
            reject="mem.arr has no physical implementation for power-on contents",
        )
    lef = (
        (tech / "base/cells.lef")
        .read_text()
        .replace("  PIN K\n", "  PIN BAD\n")
        .replace("  END K\n", "  END BAD\n")
    )
    run(
        "noclock",
        "base",
        tree(),
        mapped,
        reject="missing LEF clock input",
        lef=lef.replace("USE CLOCK", "USE SIGNAL"),
    )
    run(
        "wrong_clock",
        "base",
        tree(),
        mapped,
        reject="missing characterized Liberty clock pin BAD",
        lef=lef,
    )


def supplies():
    # The rails on M1 reach the M5 straps through four cuts, and some M6 straps cross M5 right beside such a stack.
    settings = [
        "synth.route=true",
        "synth.fanout.max=4",
        "synth.place.growth=1",
        "synth.place.utilization=0.30",
        "synth.place.legroute.plan.dense=false",
        "synth.place.legroute.plan.tile_rounds=1",
    ]
    result, _ = run("supplies", "mixed", tree(fan=True), mapped + legal + settings, grid=True)
    detailed = result["qor"]["place"]["route"]
    assert detailed["complete"] and not detailed["findings"] and not detailed["unrouted"], detailed
    layout = Path(detailed["routed_def"]).read_text()
    arrays = {}
    for via, width, height, cut, dx, dy, rows, columns in re.findall(
        r"^- (\S+) \+ VIARULE \S+ \+ CUTSIZE (\d+) (\d+) \+ LAYERS \S+ (\S+) \S+ \+ CUTSPACING (\d+) (\d+) [^;]*\+ ROWCOL (\d+) (\d+)",
        layout,
        re.MULTILINE,
    ):
        size = int(width), int(height)
        counts = int(columns), int(rows)
        pitch = size[0] + int(dx), size[1] + int(dy)
        low = [-((n - 1) * p + s) // 2 for n, p, s in zip(counts, pitch, size)]
        arrays[via] = cut, size, [(low[0] + i * pitch[0], low[1] + j * pitch[1]) for i in range(counts[0]) for j in range(counts[1])]
    # A cut of C4 lies on one of C3 or 10 nm from it. A cut of C5 keeps 12 nm to those of C4.
    for upper, lower, space, stacks in [("C4", "C3", 10, True), ("C5", "C4", 12, False)]:
        on = near = 0
        for net in layout.split("\nSPECIALNETS")[1].split("END SPECIALNETS")[0].split("\n- ")[1:]:
            boxes = {upper: [], lower: []}
            for x, y, via in re.findall(r"\( (\d+) (\d+) \) (\S+)", net):
                cut, (width, height), corners = arrays.get(via, ("", (0, 0), []))
                if cut in boxes:
                    boxes[cut] += [(int(x) + a, int(y) + b, int(x) + a + width, int(y) + b + height) for a, b in corners]
            for a in boxes[upper]:
                for b in boxes[lower]:
                    apart = sum(max(0, a[i] - b[i + 2], b[i] - a[i + 2]) ** 2 for i in (0, 1)) ** 0.5
                    if apart >= space:
                        near += apart < 2 * space
                        continue
                    assert stacks and all(a[i] >= b[i] and a[i + 2] <= b[i + 2] for i in (0, 1)), (upper, a, b)
                    on += 1
        assert near and (on or not stacks), (upper, on, near)


def capacity():
    # Keep exactly one constant logical. The estimate must say what is missing.
    lef = re.sub(
        r"(?ms)^MACRO T0\n.*?^END T0\n", "", (tech / "base/cells.lef").read_text()
    )
    rtl = tree().replace(".D(a[0])", ".D(1'b0)").replace(".D(a[1])", ".D(1'b1)")
    run("strict_ties", "base", rtl, mapped, reject="synth.place.debug_allow_no_tie_cell", lef=lef)
    result, layout = run(
        "untied",
        "base",
        rtl,
        mapped + ["synth.place.debug_allow_no_tie_cell=true"],
        checkpoint=True,
        lef=lef,
    )
    assert " T0 " not in layout and " T1 " in layout
    assert "( d0 D ) + PROPERTY LHD_TIE 0 ;" in layout
    assert "( d1 D ) + PROPERTY LHD_TIE" not in layout
    warnings = [
        d["message"]
        for d in map(json.loads, (root / "untied.diag").read_text().splitlines())
        if d["severity"] == "warning" and d["code"] == "missing-tie-cell"
    ]
    assert warnings and all("constant-0" in w and "cannot be fabricated" in w for w in warnings), warnings
    route = result["qor"]["place"]["global_route"]
    assert route["untied_loads"] == 1 and route["timing_excludes_ties"]
    # A platform can name tie cells even when the supplied views omit both.
    no_ties = re.sub(r"(?ms)^MACRO T1\n.*?^END T1\n", "", lef)
    named = mapped + ["synth.place.tie_low=T0", "synth.place.tie_high=T1"]
    run("strict_named", "base", rtl, named, reject="requested tie-0 master T0", lef=no_ties)
    # The placed graph and a netlist reconstructed from its DEF must agree,
    # including a don't-care explicitly resolved to zero.
    rtl = rtl.replace(".D(a[2])", ".D(1'bx)")
    settings = named + [
        "synth.place.debug_allow_no_tie_cell=true",
        "synth.place.unknown_const=zero",
        "synth.place.iterations=80",
        "synth.place.grid.density=8",
    ]
    placed_def = root / "untied_named/synth/place/out.def"
    for label, extra in [("untied_named", []), ("untied_rebuilt", [f"synth.input_mapped_def={placed_def}"])]:
        verilog = root / f"{label}_netlist.v"
        _, layout = run(label, "base", rtl, settings + extra, lef=no_ties, verilog=verilog)
        assert " T0 " not in layout and " T1 " not in layout
        netlist = verilog.read_text()
        for index, value in enumerate((0, 1, 0)):
            assert f"( d{index} D ) + PROPERTY LHD_TIE {value} ;" in layout
            assert re.search(rf"\bd{index}\s*\([^;]*\.D\(\s*1'[bh]{value}\s*\)", netlist), netlist
    diagnostics = (root / "untied_named.diag").read_text()
    assert all(f"constant-{v} tie cell" in diagnostics for v in (0, 1))
    late_trees = None
    for label, share, fan, late in [
        ("edge", "0.05", False, False),
        ("blocked", "0.05", True, False),
        ("rechecked", "0.8", True, False),
        ("late_blocked", "0.05", True, True),
        ("late_rechecked", "0.8", True, True),
    ]:
        options = [
            f"synth.place.legroute.{k}={share}"
            for k in ("capacity_share", "real_share")
        ]
        # The original edge and fanout cases include the clock in placement.
        # With the late clock some output wires also need repeaters.
        if not late:
            options.append("synth.clock.tree.after_gr=false")
        # Another start moves the overfull edges and the nets that need a tree.
        options += ["synth.place.utilization=0.30", "synth.place.legroute.plan.dense=false", "synth.place.learn=off"]
        if fan:
            options += ["synth.fanout.max=4", "synth.place.growth=1"]
        else:  # one edge is over only while the cells spread as they do with these
            options += ["synth.place.cell_repulsion.weight=1", "synth.place.cell_repulsion.start=1"]
        result, layout = run(
            label,
            "base" if fan else "tall",
            tree(fan=fan),
            mapped + options,
            checkpoint=True,
        )
        assert result["steps"]["stopped_after"] == "global_router"
        route = result["qor"]["place"]["global_route"]
        assert (
            route["checkpoint_completed"]
            and not route["power_grid_budget"]
            and route["congestion_is_estimate"]
        )
        verdict = route["capacity"]
        assert verdict["model"] == "real" and not verdict["unrouted"], route
        assert (
            layout.split("END COMPONENTS")[0].count("- __gr_buffer_")
            == route["inserted_buffers"]
        )
        if late:
            if late_trees is None:
                late_trees = route["planned_trees"]
                assert "a" in late_trees and len(late_trees) > 1, route
                assert all(t == "a" or re.fullmatch(r"d\d+:Q", t) for t in late_trees)
            assert route["planned_trees"] == late_trees
        if label.endswith("rechecked"):
            assert route["verdict"] == "passed" and not verdict["overflow_edges"]
            assert (
                route["rechecked_after_edits"]
                and route["inserted_buffers"] > 0
                and "wns_ps" in route
            )
            assert route["inserted_trees"] == route["planned_trees"] == (late_trees if late else ["a"])
        else:
            assert (
                route["verdict"] == "failed"
                and verdict["overflow_tracks"] > 0
                and verdict["overflow_edges"] > 0
            ), route
            assert (
                route["buffer_realization"] == "blocked" and not route["inserted_trees"]
            )
            if fan:
                assert route["planned_trees"] == (late_trees if late else ["a"])
            else:
                assert verdict["overflow_edges"] == 1, route


{"rows": rows, "row_access": row_access, "clocks": clocks, "icg": icg, "startup": startup, "supplies": supplies, "capacity": capacity}[
    sys.argv[1]
]()
