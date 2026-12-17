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


def run(label, profile, rtl, settings, *, reject="", checkpoint=False, lef=None):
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
        f"synth.liberty={lib}/cells.lib",
        "synth.rcx_rules=",
        f"synth.lef={lib}/tech.lef,{cells}",
        f"synth.sdc={lib}/lane.sdc",
        "synth.place=true",
        *settings,
    ]:
        cmd.extend(["--set", option])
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


def check_sites(profile, layout, expected):
    lef = (tech / profile / "cells.lef").read_text()
    rows = {
        int(y): (site, int(x), orient)
        for site, x, y, orient in re.findall(
            r"^ROW \S+ (\w+) (\d+) (\d+) (\w+)", layout, re.MULTILINE
        )
    }
    found = set()
    for name, master, x, y, orient in re.findall(
        r"^- (\S+) (\w+) \+ PLACED \( (\d+) (\d+) \) (\w+)", layout, re.MULTILINE
    ):
        body = lef.split(f"MACRO {master}\n")[1].split("  PIN ")[0]
        site = re.search(r"SITE (\w+)", body)[1]
        span = round(float(re.search(r"SIZE .* BY (\S+)", body)[1]) / 0.168)
        assert orient == rows[int(y)][2]
        for i in range(span):
            actual, origin, direction = rows[int(y) + i * 168]
            assert actual == site and (int(x) - origin) % 48 == 0, (name, rows)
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
    cts = mapped + legal + ["synth.clock.tree=true"]
    key = "synth.clock.tree.cells="
    for profile, name, choice, ff, height in [
        ("single", "B17", [], "FD", 1),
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
    err = run(
        "empty",
        "tall",
        tree(),
        cts + [key + "B06,B00"],
        reject="B06: incompatible rows",
    )
    assert "B00: dont_use" in err["message"]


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
        if mapper == "usyn":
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


def capacity():
    # Keep exactly one constant logical. The estimate must say what is missing.
    lef = re.sub(
        r"(?ms)^MACRO T0\n.*?^END T0\n", "", (tech / "base/cells.lef").read_text()
    )
    result, _ = run(
        "untied",
        "base",
        tree().replace(".D(a[0])", ".D(1'b0)"),
        mapped + ["synth.place.ignore_tie=true"],
        checkpoint=True,
        lef=lef,
    )
    route = result["qor"]["place"]["global_route"]
    assert route["untied_loads"] == 1 and route["timing_excludes_ties"]
    for label, share, fan in [
        ("edge", "0.06", False),
        ("blocked", "0.05", True),
        ("rechecked", "0.8", True),
    ]:
        options = [
            f"synth.place.legroute.{k}={share}"
            for k in ("capacity_share", "real_share")
        ]
        options += ["synth.place.utilization=0.30", "synth.place.legroute.plan.dense=false"]
        if fan:
            options += ["synth.fanout.max=4", "synth.place.growth=1"]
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
        if label == "rechecked":
            assert route["verdict"] == "passed" and not verdict["overflow_edges"]
            assert (
                route["rechecked_after_edits"]
                and route["inserted_buffers"] > 0
                and "wns_ps" in route
            )
            assert route["inserted_trees"] == route["planned_trees"] == ["a"]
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
                assert route["planned_trees"] == ["a"]
            else:
                assert verdict["overflow_edges"] == 1, route


{"rows": rows, "clocks": clocks, "startup": startup, "capacity": capacity}[
    sys.argv[1]
]()
