"""Generate lhdfake2n test views. Integer geometry in nm, delays in ps and loads in fF."""

import argparse
import re
from dataclasses import dataclass, replace
from hashlib import sha256
from itertools import pairwise
from pathlib import Path

SITE, ROW = 48, 168


@dataclass(frozen=True)
class Cell:
    name: str
    inputs: str
    outputs: dict[str, str]
    sites: int
    delay: float = 5
    slope: float = 2
    cap: float = 0.5
    rows: int = 1
    site: str = "reed"
    ff: str = ""
    forbidden: bool = False
    power_on: int = -1
    pitch: int = ROW


def catalog(profile):
    if profile == "tracks":
        # Mix short gates and six-track logic on the same M2-pitch site.
        for cell in catalog("tall"):
            if cell.name in ("FD2", "T0F"):
                continue
            rows = {"T0": 1, "T1": 1, "B99": 2, "AND2": 2, "BANK4": 3, "XOR2": 4, "B06": 8}.get(cell.name, 6)
            # Leave one full M1 pin column clear of the two rail stubs, even for ties.
            yield replace(cell, sites=max(2, cell.sites), rows=rows, site="reed", pitch=METALS[1][0])
        return
    mixed = profile == "mixed"
    yield Cell("T0", "", {"Y": "0"}, 1)
    yield Cell("T1", "", {"Y": "1"}, 1)
    for name, size, delay, slope, cap in [
        ("I32", 2, 2.5, 2.6, 0.5),
        ("I09", 3, 4, 1, 0.95),
        ("I61", 5, 6, 0.5, 2),
    ]:
        yield Cell(name, "A", {"Y": "!A"}, size, delay, slope, cap)
    # Minima change at about 2, 9 and 27 fF. The last buffer needs a pair of rows in the mixed library.
    for name, size, delay, slope, cap in [
        ("B17", 3, 4, 3, 0.45),
        ("B03", 4, 7, 1.3, 0.8),
        ("B99", 6, 13, 0.6, 1.6),
        ("B06", 10, 21, 0.3, 2.8),
    ]:
        if profile == "single" and name != "B17":
            continue
        rows = 2 if mixed and name == "B06" else 1
        if profile == "tall" and name in ("B99", "B06"):
            height, width, site = (2, 8, "reed") if name == "B99" else (8, 16, "fern")
            yield Cell(name, "A", {"Y": "A"}, width, delay, slope, cap, height, site)
        else:
            yield Cell(name, "A", {"Y": "A"}, size // rows, delay, slope, cap, rows)
    yield Cell("B00", "A", {"Y": "A"}, 2, 1, 0.1, 0.25, forbidden=True)
    for op, symbol in [("AND", "&"), ("OR", "|"), ("XOR", "^")]:
        for n in [2, 3, 4] if op == "XOR" else [2, 3, 4, 6, 8]:
            pins = "ABCDEFGH"[:n]
            for inv in [False, True]:
                expr = symbol.join(pins)
                name = ("XNOR" if op == "XOR" else "N" + op) if inv else op
                yield Cell(
                    f"{name}{n}",
                    pins,
                    {"Y": f"!({expr})" if inv else expr},
                    n + (1 if inv else 2),
                    2 + n + (0 if inv else 2),
                )
    yield Cell("AOI21", "ABC", {"Y": "!((A&B)|C)"}, 4)
    yield Cell("OAI22", "ABCD", {"Y": "!((A|B)&(C|D))"}, 6)
    # Compound gates of eight and nine inputs, wider than a six-input truth table.
    for groups in ("2222", "332", "333"):
        letters = iter("ABCDEFGHI")
        terms = [[next(letters) for _ in range(int(n))] for n in groups]
        pins = "".join(sum(terms, []))
        n = len(pins)
        for first, then, name in [("&", "|", "AO"), ("|", "&", "OA")]:
            expr = then.join(f"({first.join(term)})" for term in terms)
            yield Cell(f"{name}I{groups}", pins, {"Y": f"!({expr})"}, n + 1, n + 1)
            yield Cell(f"{name}{groups}", pins, {"Y": expr}, n + 2, n + 3)
    yield Cell("MUX2", "ABS", {"Y": "(!S&A)|(S&B)"}, 5)
    yield Cell("MUX4", "ABCDST", {"Y": "(!T&!S&A)|(!T&S&B)|(T&!S&C)|(T&S&D)"}, 9)
    yield Cell("HA", "AB", {"S": "A^B", "CO": "A&B"}, 6)
    yield Cell("FA", "ABC", {"CO": "(A&B)|(B&C)|(A&C)", "S": "A^B^C"}, 9)
    yield Cell("PAIR", "ABCD", {"Y": "!(A&B)", "Z": "!(C&D)"}, 6)
    yield Cell("FORK", "A", {"Y": "A", "Z": "A"}, 5)
    yield Cell("BOTH", "AB", {"Y": "A&B", "Z": "!(A&B)"}, 5)
    for name, pins, ff in [
        ("FD", "DK", "K"),
        ("FDN", "DK", "!K"),
        ("FDR", "DKR", "K"),
        ("FDQ", "DK", "K"),
    ]:
        outputs = {"Q": "IQ", "QN": "IQN"} if name == "FDQ" else {"Q": "IQ"}
        yield Cell(name, pins, outputs, 8 if name == "FD" else 10, 12, ff=ff)
    if profile == "tall":
        for value in (0, 1):
            yield Cell(f"POR{value}", "DK", {"Q": "IQ"}, 11, 14, ff="K", power_on=value)
        yield Cell(
            "BANK4",
            "ABCDK",
            dict(zip("WXYZ", ["IA", "IB", "IC", "ID"])),
            14,
            13,
            rows=3,
            ff="K",
        )
    if mixed or profile == "tall":
        yield Cell("T0F", "", {"Y": "0"}, 1, site="fern")
        # A leaf of eight heavy clock sinks crosses the B99/B06 delay crossover.
        yield Cell(
            "FD2",
            "DK",
            {"Q": "IQ"},
            6,
            9,
            cap=5 if profile == "tall" else 0.5,
            rows=2,
            site="fern",
            ff="K",
        )


def table(kind, delay, slope):
    # Repeat the axes on each arc for readers that don't inherit template indices.
    data = []
    for slew in (2, 16, 80):
        row = ", ".join(
            f"{(delay + slope * load + 0.125 * slew) / 1000:.7f}"
            for load in (0.5, 4, 16, 64)
        )
        data.append(f'"{row}"')
    return f"""      {kind}(grid) {{
        index_1("0.002, 0.016, 0.080");
        index_2("0.0005, 0.004, 0.016, 0.064");
        values({", ".join(data)});
      }}"""


def arc(cell, pin, out, expr):
    delay = cell.delay
    if cell.name == "NAND2" and pin == "B":
        delay += 18
    if out in ("S", "Z", "QN"):
        delay += 12
    if pin in "ST":
        delay += 6
    if cell.ff and pin == "R":
        kind = "clear"
        sense = "positive_unate"
    elif cell.ff:
        kind = "falling_edge" if cell.ff == "!K" else "rising_edge"
        sense = "non_unate"
    else:
        kind = "combinational"
        sense = "negative_unate" if expr.startswith("!") else "positive_unate"
        if "^" in expr or pin in "ST":
            sense = "non_unate"
        elif cell.name.startswith("MUX"):
            sense = "positive_unate"
    return f'''    timing() {{
      related_pin : "{pin}";
      timing_type : {kind};
      timing_sense : {sense};
{table("cell_rise", delay, cell.slope)}
{table("cell_fall", delay * 0.85, cell.slope * 0.95)}
{table("rise_transition", 2, cell.slope * 1.25)}
{table("fall_transition", 1.5, cell.slope * 1.15)}
    }}'''


def liberty(cell):
    text = [
        f"cell({cell.name}) {{",
        f"  area : {cell.sites * SITE * cell.rows * cell.pitch / 1e6:.6f};",
    ]
    if cell.forbidden:
        text.append("  dont_use : true;")
    if cell.power_on >= 0:
        text.append(f"  livehd_power_on : {cell.power_on};")
    if cell.name == "BANK4":
        for pin in "ABCD":
            text.append(
                f'  ff(I{pin},I{pin}N) {{ next_state : "{pin}"; clocked_on : "K"; }}'
            )
    elif cell.ff:
        clear = ' clear : "!R";' if "R" in cell.inputs else ""
        text.append(
            f'  ff(IQ,IQN) {{ next_state : "D"; clocked_on : "{cell.ff}";{clear} }}'
        )
    for pin in cell.inputs:
        text += [
            f"  pin({pin}) {{",
            "    direction : input;",
            f"    capacitance : {cell.cap / 1000:.6f};",
        ]
        if pin == "K":
            text.append("    clock : true;")
        if cell.ff and pin != "K":
            edge = "falling" if cell.ff == "!K" else "rising"
            checks = (
                [("setup", "0.008"), ("hold", "0.002")]
                if pin != "R"
                else [("recovery", "0.010"), ("removal", "0.003")]
            )
            for check, value in checks:
                text.append(f'''    timing() {{
      related_pin : "K";
      timing_type : {check}_{edge};
      rise_constraint(scalar) {{ values("{value}"); }}
      fall_constraint(scalar) {{ values("{value}"); }}
    }}''')
        text.append("  }")
    for out, expr in cell.outputs.items():
        text += [
            f"  pin({out}) {{",
            "    direction : output;",
            f'    function : "{expr}";',
            f"    max_capacitance : {0.048 / cell.slope:.6f};",
        ]
        for pin in cell.inputs:
            if (cell.ff and pin in "KR") or (not cell.ff and pin in expr):
                text.append(arc(cell, pin, out, expr))
        text.append("  }")
    return "\n".join(text + ["}"])


HEADER = """library(lhdfake2n) {
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit(1,pf);
  nom_voltage : 0.72;
  nom_temperature : 25;
  default_input_pin_cap : 0.0005;
  default_output_pin_cap : 0;
  default_inout_pin_cap : 0;
  default_fanout_load : 1;
  default_max_transition : 0.120;
  wire_load("local") {
    capacitance : 0.0001;
    resistance : 0.4;
    slope : 0.25;
    fanout_length(1, 0.35);
    fanout_length(2, 0.60);
    fanout_length(4, 1.10);
  }
  default_wire_load : "local";
  lu_table_template(grid) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("0.002, 0.016, 0.080");
    index_2("0.0005, 0.004, 0.016, 0.064");
  }"""


def verilog(cell):
    ports = [f"input {p}" for p in cell.inputs] + [f"output {p}" for p in cell.outputs]
    lines = [f"module {cell.name}({', '.join(ports)});"]
    if cell.name == "BANK4":
        for pin in "ABCD":
            lines += [f"  reg I{pin};", f"  always @(posedge K) I{pin} <= {pin};"]
    elif cell.ff:
        edge = "negedge" if cell.ff == "!K" else "posedge"
        reset = " or negedge R" if "R" in cell.inputs else ""
        lines.append("  reg IQ;")
        if cell.power_on >= 0:
            lines.append(f"  initial IQ = 1'b{cell.power_on};")
        lines.append(f"  always @({edge} K{reset})")
        if reset:
            lines.append("    if (!R) IQ <= 1'b0; else IQ <= D;")
        else:
            lines.append("    IQ <= D;")
        if "QN" in cell.outputs:
            lines.append("  wire IQN = !IQ;")
    for out, expr in cell.outputs.items():
        lines.append(f"  assign {out} = {expr};")
    return "\n".join(lines + ["endmodule"])


LEF = """VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;"""
# Preferred pitch, wire width, sheet resistance (ohms per square).
METALS = [(24, 12, 6), (28, 12, 5), (32, 12, 5), (48, 24, 3), (48, 24, 3), (56, 24, 2)]
# Profile mixed: the M2 tracks of a cell row leave the space along its edges to the supplies.
ROW_TRACKS = range(42, ROW - 41, METALS[1][0])


def um(n):
    return f"{n / 1000:.3f}"


def rect(*coords):
    return "RECT " + " ".join(map(um, coords)) + " ;"


def technology(mixed, row, row_tracks=False, *, wireframe=False):
    lines = [
        LEF,
        """UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;""",
    ]
    if not wireframe:
        lines.append("""PROPERTYDEFINITIONS
  LAYER LEF58_CUTCLASS STRING ;
  LAYER LEF58_ENCLOSURE STRING ;
  LAYER LEF58_SPACINGTABLE STRING ;
  LAYER LEF58_BOUNDARYBLOCKAGE STRING ;
  LAYER LEF58_BOUNDARYEOLBLOCKAGE STRING ;
  LAYER LEF58_BOUNDARYOLDBLOCKAGE STRING ;
  LAYER LEF58_AREA STRING ;
  LAYER LEF58_EOLKEEPOUT STRING ;
  LAYER LEF58_MINLENGTHWITHCUT STRING ;
  LAYER LEF58_SPACING STRING ;
  LAYER LEF58_CORNERSPACING STRING ;
  LAYER LEF58_WIDTHTABLE STRING ;
  LAYER LEF58_MINWIDTH STRING ;
  LAYER LEF58_MINSTEP STRING ;
  LAYER LEF58_EOLENCLOSURE STRING ;
  LAYER LEF58_KEEPOUTZONE STRING ;
  LAYER LEF58_ENCLOSURETABLE STRING ;
  LAYER LEF58_ARRAYSPACING STRING ;
  LAYER LEF58_PITCH STRING ;
END PROPERTYDEFINITIONS""")
    for name in ["reed", "fern"] if mixed else ["reed"]:
        lines.append(f"""SITE {name}
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE {um(SITE)} BY {um(row)} ;
END {name}""")
    if mixed and not wireframe:
        lines.append("""SITE weave
  CLASS CORE ;
  SIZE 0.384 BY 0.168 ;
  ROWPATTERN reed N reed FN reed N reed FN fern N fern FN fern N fern FN ;
END weave""")

    def metal(i):
        return "AP" if wireframe and i == 1 else f"M{i}"

    for i, (pitch, width, resistance) in enumerate(METALS, 1):
        lines.append(f"""LAYER {metal(i)}
  TYPE ROUTING ;
  DIRECTION {"VERTICAL" if i % 2 else "HORIZONTAL"} ;
  PITCH {um(pitch)} ;
  OFFSET {um(pitch // 2)} ;
  WIDTH {um(width)} ;
  SPACING {um(width // 2 + 2)} ;
  RESISTANCE RPERSQ {resistance} ;
  CAPACITANCE CPERSQDIST 0.001 ;
  EDGECAPACITANCE 0.000045 ;""")
        if wireframe:
            lines.append(f"END {metal(i)}")
            if i < len(METALS):
                lines += [f"LAYER C{i}", "  TYPE CUT ;", "  WIDTH 0.010 ;", "  SPACING 0.010 ;", f"END C{i}"]
            continue
        if i == 2 and row_tracks:
            lines.append(
                f'  PROPERTY LEF58_PITCH "PITCH {um(pitch)} FIRSTLASTPITCH {um(ROW_TRACKS[0])} ;" ;'
            )
        if i == 3:
            # Wires of neighbouring tracks are on different masks. The reader takes both spellings of MINLENGTHWITHCUT.
            lines += [
                "  MASK 2 ;",
                '  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH SAMEMASK 0.000 WIDTH 0.000 0.022 ;" ;',
                '  PROPERTY LEF58_SPACING "SPACING 0.012 ENDOFLINE 0.014 WITHIN 0.004 ENDTOEND 0.016 ; SPACING 0.014 WRONGDIRECTION ;" ;',
                '  PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER CORNERTOCORNER WIDTH 0.000 SPACING 0.024 ;" ;',
                '  PROPERTY LEF58_MINLENGTHWITHCUT "MINLENGTHWITHCUT 0.036 WIDTH 0.010 0.016 CUTCLASSLIST dot FROMBELOW ;'
                ' MINLENGHTWITHCUT 0.048 WIDHT 0.018 0.030 CUTCLASSLIST dot bar FROMBELOW ;" ;',
            ]
        if i == 6:
            lines += [
                '  PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE 0.024 0.048 0.072 ;" ;',
                '  PROPERTY LEF58_MINWIDTH "MINWIDTH 0.032 WRONGDIRECTION ;" ;',
                '  PROPERTY LEF58_MINSTEP "MINSTEP 0.010 MAXEDGES 1 ;" ;',
                '  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH 0.000 0.120 WIDTH 0.000 0.014 0.014 WIDTH 0.048 0.018 0.028 ;" ;',
            ]
        if i == 4:
            lines.append("  MINIMUMCUT 2 WIDTH 0.020 FROMBELOW ;")
        if i == 5:
            lines.append("  SPACING 0.018 ENDOFLINE 0.030 WITHIN 0.024 ;")
        if i in (4, 5):
            end_rule = "BOUNDARYEOLBLOCKAGE" if i == 4 else "BOUNDARYOLDBLOCKAGE"
            lines += [
                "  AREA 0.000576 ;",
                '  PROPERTY LEF58_BOUNDARYBLOCKAGE "BOUNDARYBLOCKAGE 0.020 ;" ;',
                f'  PROPERTY LEF58_{end_rule} "{end_rule} 0.030 OFFSET 0.010 ;" ;',
                '  PROPERTY LEF58_AREA "AREA 0.0024 EXCEPTMINWIDTH 0.032 ; AREA 0.0036 EXCEPTRECTANGLE ;" ;',
                '  PROPERTY LEF58_EOLKEEPOUT "EOLKEEPOUT 0.020 0.028 EXTENSION 0.008 0.030 0.040 CORNERONLY ;'
                ' EOLKEEPOUT 0.020 EXTENSION 0.000 0.010 0.020 ;" ;',
            ]
        lines.append(f"END M{i}")
        if i == len(METALS):
            break
        lines += [
            f"LAYER C{i}",
            "  TYPE CUT ;",
            "  WIDTH 0.010 ;",
            "  SPACING 0.010 ;",
            '  PROPERTY LEF58_CUTCLASS "CUTCLASS dot WIDTH 0.010 ;" ;',
        ]
        if i == 1:
            # More metal toward the ends of cell pins and wires than the landings of hop12 have. The shortest pins just meet it.
            lines += [
                '  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PRL 0 MAXXY CUTCLASS dot dot 0.010 0.012 ;" ;',
                '  PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.014 CUTCLASS dot 0.005 ;" ;',
            ]
        elif i == 2:
            lines += [
                '  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS dot 0.001 0.001 ;" ;',
                '  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS dot ABOVE 0.003 0.003 PARALLEL 0 -0.006 WITHIN 0.012 0.028 BELOWENCLOSURE 0.012 ;" ;',
                '  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE LAYER C1 CUTCLASS dot dot 0.010 0.012 ;" ;',
            ]
        elif i == 3:
            lines += [
                '  PROPERTY LEF58_CUTCLASS "CUTCLASS bar WIDTH 0.010 LENGTH 0.020 CUTS 2 ORIENT VERTICAL ;" ;',
                '  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS bar BELOW END 0.002 SIDE 0.001 ;" ;',
                '  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS bar ABOVE 0.002 0.002 WIDTH 0.024 EXCEPTEXTRACUT 0.014 PRL ;" ;',
                # Two bars do not fit on neighbouring M3 tracks along one M4 wire.
                '  PROPERTY LEF58_KEEPOUTZONE "KEEPOUTZONE CUTCLASS bar EXTENSION 0.000 0.024 SPIRALEXTENSION 0.000 ;" ;',
            ]
        elif i == 4:
            lines += [
                '  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS dot EOL 0.026 0.006 0.004 ;" ;',
                '  PROPERTY LEF58_SPACING "SPACING 0.010 LAYER C3 STACK ;" ;',
            ]
        elif i == 5:
            lines += [
                '  PROPERTY LEF58_ENCLOSURETABLE "ENCLOSURETABLE CUTCLASS dot WIDTH 0.000 ABOVE 0.009 0.009 0.000 0.000'
                ' WIDTH 0.040 ABOVE 0.012 0.012 0.004 0.004 ;" ;',
                '  PROPERTY LEF58_ARRAYSPACING "ARRAYSPACING CUTCLASS dot CUTSPACING 0.010 ARRAYCUTS 3 SPACING 0.024 ;" ;',
                '  PROPERTY LEF58_SPACING "SPACING 0.012 LAYER C4 ;" ;',
            ]
        lines.append(f"END C{i}")
    if mixed and not wireframe:
        lines.append("MAXVIASTACK 1 RANGE M1 M3 ;")
    # Half-widths of landing, cut and landing. C2 prefers the wider landing near parallel wires.
    vias = [
        (1, "hop12", (6, 8), (5, 5), (8, 6)),
        (2, "hop23", (8, 6), (5, 5), (6, 8)),
        (2, "hop23_pad", (8, 6), (5, 5), (8, 8)),
        (3, "hop34", (6, 8), (5, 5), (8, 12)),
        (3, "hop34_bar", (6, 12), (5, 10), (8, 12)),
        (4, "hop45", (12, 12), (5, 5), (12, 12)),
        (5, "hop56", (12, 12), (5, 5), (12, 12)),
    ]
    if wireframe:
        # One square cut with a wire-width landing on each metal.
        vias = [
            (i, f"hop{i}{i + 1}", (lo[1] // 2,) * 2, (5, 5), (hi[1] // 2,) * 2)
            for i, (lo, hi) in enumerate(pairwise(METALS), 1)
        ]
    for i, via, lower, cut, upper in vias:
        # Synthetic via resistance in ohms, inversely proportional to cut area.
        lines += [f"VIA {via} DEFAULT", f"  RESISTANCE {12 * 25 / (cut[0] * cut[1]):g} ;"]
        for layer, (x, y) in [(metal(i), lower), (f"C{i}", cut), (metal(i + 1), upper)]:
            lines += [f"  LAYER {layer} ;", "    " + rect(-x, -y, x, y)]
        lines.append(f"END {via}")
    return "\n".join(lines + ["END LIBRARY", ""])


def wireframe_pin(cell, i):
    """Spread the pins across the footprint, snapping to the nearest access column."""
    count = len(cell.inputs) + len(cell.outputs)
    pitch, width, _ = METALS[0]
    columns = cell.sites * SITE // pitch
    # Leave the two outside columns to the supply stubs of track-height cells.
    margin = 0 if cell.pitch == ROW else 1
    usable = columns - 2 * margin
    if usable < count:
        raise ValueError(f"{cell.name} has {usable} access columns for {count} signals")
    column = margin + (2 * i + 1) * usable // (2 * count)
    x = column * pitch + pitch // 2
    height = cell.rows * cell.pitch
    if cell.pitch == ROW:
        # Four interior escape tracks for clocks and outputs. Alternate the
        # three-track input windows so neighbouring pins have different exits.
        low, high = ROW_TRACKS[0], ROW_TRACKS[-1]
        if i < len(cell.inputs) and cell.inputs[i] != "K":
            if i % 2:
                low += ROW_TRACKS.step
            else:
                high -= ROW_TRACKS.step
        spans = [(y + low - 10, y + high + 10) for y in range(0, height, ROW)]
    else:
        spans = [(4, height - 4)]
    return [rect(x - width // 2, lo, x + width // 2, hi) for lo, hi in spans]


def abstract(cell, *, wireframe=False):
    row = cell.pitch
    w, h = cell.sites * SITE, cell.rows * row
    lines = [
        f"MACRO {cell.name}",
        "  CLASS CORE ;",
        "  ORIGIN 0 0 ;",
        f"  SIZE {um(w)} BY {um(h)} ;",
        "  SYMMETRY X Y ;",
        f"  SITE {cell.site} ;",
    ]
    layer = "AP" if wireframe else "M1"
    for i, pin in enumerate([*cell.inputs, *cell.outputs]):
        direction = "INPUT" if pin in cell.inputs else "OUTPUT"
        lines += [
            f"  PIN {pin}",
            f"    DIRECTION {direction} ;",
            f"    USE {'CLOCK' if pin == 'K' else 'SIGNAL'} ;",
            "    PORT",
            f"      LAYER {layer} ;",
        ]
        if wireframe:
            shapes = wireframe_pin(cell, i)
        else:
            x = (
                36 + SITE * i
                if pin in cell.inputs
                else w - 36 - SITE * (len(cell.inputs) + len(cell.outputs) - 1 - i)
            )
            # In the track-height deck use a continuous
            # M1 landing so that the via enclosure can extend past one pitch.
            spans = (
                [(y + 32, y + row - 32) for y in range(0, h, row)]
                if row == ROW
                else [(4, h - 4)]
            )
            if row == ROW and cell.name == "FA" and pin == "S":
                spans = [(32, 53), (115, 136)]
            if row == ROW and cell.name == "HA" and pin == "A":
                spans = [(60, 80)]
            shapes = [rect(x - 6, lo, x + 6, hi) for lo, hi in spans]
            if row == ROW and cell.name == "I32" and pin == "Y":
                # Short pin on the M2 track next to the row edge, out of reach of any M3 track.
                lines[-1], shapes = "      LAYER M2 ;", [rect(57, 8, 87, 20)]
        lines += ["        " + shape for shape in shapes]
        lines += ["    END", f"  END {pin}"]
    for pin, use, positions in [
        ("VSS", "GROUND", range(0, h + 1, 2 * row)),
        ("VDD", "POWER", range(row, h + 1, 2 * row)),
    ]:
        lines += [
            f"  PIN {pin}",
            "    DIRECTION INOUT ;",
            f"    USE {use} ;",
            "    SHAPE ABUTMENT ;",
            "    PORT",
            f"      LAYER {layer} ;",
        ]
        # Edge stubs keep both M2 escape tracks usable on a two-row gate.
        edges = [(0, w)] if row == ROW else [(0, 12), (w - 12, w)]
        lines += [
            "        " + rect(left, y - 6, right, y + 6)
            for y in positions
            for left, right in edges
        ]
        lines += ["    END", f"  END {pin}"]
    if not wireframe and cell.name == "FA":
        lines += [
            "  OBS",
            "    LAYER M1 ;",
            "      " + rect(162, 32, 174, 136),
            "    LAYER C1 SPACING 0.012 ;",
            "      " + rect(162, 60, 174, 80),
            "  END",
        ]
    return "\n".join(lines + [f"END {cell.name}"])


# One connectivity description for the placed DEF and the mapped Verilog
# that exercises fresh floorplan generation without the placement hints.
def lane(mixed):
    return [
        ("a", "I32", 192, 168, "FS", {"A": "state", "Y": "inverted"}),
        (
            "b",
            "HA",
            2496,
            0,
            "N",
            {"A": "inverted", "B": "data", "S": "half", "CO": "carry"},
        ),
        ("c", "B06" if mixed else "B17", 480, 336, "N", {"A": "half", "Y": "sum"}),
        (
            "d",
            "FD2" if mixed else "FD",
            2880,
            672,
            "N",
            {"D": "carry", "K": "clock_net", "Q": "state"},
        ),
        ("e", "B17", 1440, 1176, "FS", {"A": "clk", "Y": "clock_net"}),
    ]


def mapped(mixed):
    lines = [
        "module lane(input clk, input data, output sum);",
        "  wire state, inverted, half, carry, clock_net;",
    ]
    for instance, master, _, _, _, pins in lane(mixed):
        ports = ", ".join(f".{pin}({net})" for pin, net in pins.items())
        lines.append(f"  {master} {instance}({ports});")
    return "\n".join(lines + ["endmodule", ""])


def floorplan(mixed, row):
    lines = [
        """VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN lane ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 3840 1344 ) ;"""
    ]
    for i in range(1344 // row):
        site = "fern" if mixed and i in (4, 5) else "reed"
        lines.append(
            f"ROW r{i} {site} 0 {i * row} {'FS' if i % 2 else 'N'} DO 80 BY 1 STEP {SITE} 0 ;"
        )
    for i, (pitch, _, _) in enumerate(METALS, 1):
        axis, length = ("X", 3840) if i % 2 else ("Y", 1344)
        starts, step = (
            (ROW_TRACKS, ROW) if i == 2 and mixed else ([pitch // 2], pitch)
        )
        lines += [
            f"TRACKS {axis} {start} DO {length // step} STEP {step} LAYER M{i} ;"
            for start in starts
        ]
    cells = lane(mixed)
    lines.append(f"COMPONENTS {len(cells)} ;")
    nets = {}
    for instance, master, x, y, orientation, pins in cells:
        orientation = "FS" if (y // row) % 2 else "N"
        lines.append(f"- {instance} {master} + PLACED ( {x} {y} ) {orientation} ;")
        for pin, net in pins.items():
            nets.setdefault(net, []).append(f"( {instance} {pin} )")
    lines += ["END COMPONENTS", "PINS 3 ;"]
    # A 24 nm M4 wire needs 100 nm of length for the narrow-wire AREA.
    # Keep the outer ends flush with the die, across the offset EOL band.
    for port, direction, x, y in [
        ("clk", "INPUT", 50, 1224),
        ("data", "INPUT", 50, 216),
        ("sum", "OUTPUT", 3790, 408),
    ]:
        lines.append(
            f"- {port} + NET {port} + DIRECTION {direction} + USE SIGNAL + LAYER M4 ( -50 -12 ) ( 50 12 ) + FIXED ( {x} {y} ) N ;"
        )
        nets[port].append(f"( PIN {port} )")
    lines += ["END PINS", f"NETS {len(nets)} ;"]
    lines += [f"- {net} {' '.join(connections)} ;" for net, connections in nets.items()]
    lines += ["END NETS", "END DESIGN"]
    return "\n".join(lines) + "\n"


def supply_grid():
    """Rails on M1, straps on M5 and M6 and one tap cell. Some M6 straps cross over the via stacks of the rails."""
    policy = [
        "NAME lane",
        "IO M4 M5",
        "ROUTE M1 M2 C1 M3 C2 M2 M3 M4 M5",
        "TAP WT 1.2 0",
        "GRID pg_lane M6 VDD VSS M1",
        "POWER VDD",
        "GROUND VSS",
        "STRIPE M5 0.072 0.120 0.960 0.240",
        "STRIPE M6 0.072 0.096 1.344 0.036",
        "CONNECT M1 M5",
        "CONNECT M5 M6",
    ]
    lines = [
        LEF,
        "PROPERTYDEFINITIONS",
        f'  LIBRARY LHD_POLICY STRING "{"; ".join(policy)};" ;',
        "END PROPERTYDEFINITIONS",
    ]
    # Enclosures on both metals, half the cut and the pitch of the cuts.
    for i, lower, upper, cut, pitch in [
        (1, (1, 1), (1, 1), (5, 5), (20, 20)),
        (2, (1, 1), (3, 3), (5, 5), (20, 20)),
        (3, (1, 1), (2, 2), (5, 10), (20, 30)),
        (4, (4, 6), (4, 6), (5, 5), (20, 20)),
        (5, (4, 6), (4, 6), (5, 5), (20, 20)),
    ]:
        x, y = cut
        lines += [
            f"VIARULE rung{i}{i + 1} GENERATE",
            f"  LAYER M{i} ;",
            f"    ENCLOSURE {um(lower[0])} {um(lower[1])} ;",
            f"  LAYER M{i + 1} ;",
            f"    ENCLOSURE {um(upper[0])} {um(upper[1])} ;",
            f"  LAYER C{i} ;",
            f"    {rect(-x, -y, x, y)}",
            f"    SPACING {um(pitch[0])} BY {um(pitch[1])} ;",
            f"END rung{i}{i + 1}",
        ]
    lines.append(f"""MACRO WT
  CLASS CORE WELLTAP ;
  ORIGIN 0 0 ;
  SIZE {um(SITE)} BY {um(ROW)} ;
  SYMMETRY X Y ;
  SITE reed ;""")
    for pin, use, y in [("VSS", "GROUND", 0), ("VDD", "POWER", ROW)]:
        lines.append(f"""  PIN {pin}
    DIRECTION INOUT ;
    USE {use} ;
    SHAPE ABUTMENT ;
    PORT
      LAYER M1 ;
        {rect(0, y - 6, SITE, y + 6)}
    END
  END {pin}""")
    return "\n".join([*lines, "END WT", "END LIBRARY", ""])


# A filler that no example uses. Its ground strips on M2 run along both of its edges.
STRIP2 = f"""MACRO STRIP2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE {um(4 * SITE)} BY {um(2 * ROW)} ;
  SYMMETRY X Y ;
  SITE reed ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M2 ;
        {rect(0, -6, 4 * SITE, 6)}
        {rect(0, 2 * ROW - 6, 4 * SITE, 2 * ROW + 6)}
    END
  END VSS
END STRIP2"""


def wireframe_lef(cells):
    return "\n".join([LEF, *(abstract(c, wireframe=True) for c in cells), "END LIBRARY", ""])


def generate(directory, profile, seed=None):
    cells = list(catalog(profile))
    mixed = profile == "mixed"
    names = {}
    if seed is not None:
        for name in [c.name for c in cells] + ["reed", "fern", "weave"]:
            names[name] = "u" + sha256(f"{seed}/{name}".encode()).hexdigest()[:12]
        cells.sort(key=lambda c: names[c.name])
    directory.mkdir(parents=True, exist_ok=True)
    for filename, body in [
        ("cells.lib", "\n".join([HEADER, *map(liberty, cells), "}", ""])),
        ("cells.v", "\n".join(map(verilog, cells)) + "\n"),
        ("tech.lef", technology(mixed or profile == "tall", cells[0].pitch, mixed)),
        ("cells.lef", "\n".join([LEF, *map(abstract, cells), STRIP2, "END LIBRARY", ""])),
        ("wireframe.tech.lef", technology(mixed or profile == "tall", cells[0].pitch, wireframe=True)),
        ("wireframe.lef", wireframe_lef(cells)),
        ("lane.def", floorplan(mixed, cells[0].pitch)),
        ("lane.v", mapped(mixed)),
        ("lane.sdc", "create_clock -period 0.5 [get_ports clk]\n"),
        *([("grid.lef", supply_grid())] if mixed else []),
    ]:
        if names:
            body = re.sub(r"\b\w+\b", lambda m: names.get(m[0], m[0]), body)
        (directory / filename).write_text(body)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument(
        "--profile",
        choices=["base", "mixed", "single", "tall", "tracks"],
        default="base",
    )
    parser.add_argument(
        "--seed", type=int, help="rename masters and sites and reorder cells"
    )
    args = parser.parse_args()
    generate(args.directory, args.profile, args.seed)
