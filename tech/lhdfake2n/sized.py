# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Generate the `sized` library of lhdfake2n: every function in a ladder of strengths, with clock gates and uneven quality.

Delays in ps, loads in fF, widths in sites. A cell NAME_X4 drives four times the load of NAME_X1 at about the same delay.
The numbers start from a stage model (intrinsic delay plus drive resistance times load, and a share of the input slew) and
then every function, strength, pin and edge is moved by a fixed pseudo random factor, so neither the best strength nor the
best gate follows from the name. About one logic cell in eight is a poor choice: slow, heavy on its inputs or too wide.
"""

import argparse
import sys
from dataclasses import dataclass, field
from hashlib import sha256
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from generate import HEADER, LEF, ROW, SITE, Cell, abstract, technology, wireframe_lef  # noqa: E402

FULL = (1, 2, 3, 4, 6, 8, 10, 12)
SHORT = (1, 2, 4, 6, 8)
CAP = 0.46  # an input of a strength 1 gate
DRIVE = 3.4  # ps/fF of a strength 1 output
SLEWS = (2, 8, 25, 60, 120)
LOADS = (0.5, 2, 6, 14, 27, 40)  # times the strength


def noise(low, high, *key):
    """The same factor in [low, high] for the same key, on every host."""
    digest = sha256("/".join(map(str, key)).encode()).digest()
    return low + (high - low) * int.from_bytes(digest[:6], "big") / (2**48 - 1)


@dataclass(frozen=True)
class Function:
    name: str
    pins: str
    outputs: dict[str, str]
    delay: float  # intrinsic, strength 1
    strengths: tuple[int, ...] = FULL
    stages: int = 1  # 1: the inputs drive the output stage. More: a small input stage and an output stage
    width: int = 0  # sites at strength 1 with an input and an output stage
    rise: float = 1
    fall: float = 0.93
    cap: float = 1  # input capacitance over a plain gate input
    heavy: str = ""  # pins with twice the capacitance
    late: dict[str, float] = field(default_factory=dict)  # more delay from a pin or to an output
    state: str = ""  # ff, latch or gate
    clock: str = "K"  # active edge or level
    data: str = "D"
    gate: str = ""  # clock_gating_integrated_cell


def groups(sizes, first, then):
    letters = iter("ABCDEFGHI")
    return then.join("(" + first.join(next(letters) for _ in range(int(n))) + ")" if n != "1" else next(letters) for n in sizes)


def functions():
    yield Function("INV", "A", {"Y": "!A"}, 1.8)
    yield Function("BUF", "A", {"Y": "A"}, 5.6, stages=2, width=3)
    # Inputs: delay of the inverting AND and OR form, of the other form, width of the latter.
    for n, nand, nor, both, width in [(2, 3.2, 4.0, 7.4, 4), (3, 5.0, 7.0, 9.6, 5), (4, 7.4, 10.5, 12.2, 6)]:
        pins = "ABCD"[:n]
        yield Function(f"NAND{n}", pins, {"Y": f"!({'&'.join(pins)})"}, nand, rise=0.95 - 0.12 * n)
        yield Function(f"NOR{n}", pins, {"Y": f"!({'|'.join(pins)})"}, nor, rise=1.02, fall=0.9 - 0.12 * n)
        yield Function(f"AND{n}", pins, {"Y": "&".join(pins)}, both, stages=2, width=width)
        yield Function(f"OR{n}", pins, {"Y": "|".join(pins)}, both + 0.4, stages=2, width=width)
    for n, delay, width in [(6, 13.5, 9), (8, 16.0, 12)]:
        pins = "ABCDEFGH"[:n]
        for name, op, more in [("AND", "&", 0), ("OR", "|", 1)]:
            yield Function(f"{name}{n}", pins, {"Y": op.join(pins)}, delay + more, SHORT, 2, width)
            yield Function(f"N{name}{n}", pins, {"Y": f"!({op.join(pins)})"}, delay + more + 2.6, SHORT, 3, width + 1)
    for n, delay, width in [(2, 9.5, 7), (3, 19.0, 13), (4, 25.0, 19)]:
        pins = "ABCD"[:n]
        for name, inv in [("XOR", ""), ("XNOR", "!")]:
            expr = "^".join(pins)
            yield Function(f"{name}{n}", pins, {"Y": f"!({expr})" if inv else expr}, delay, FULL if n == 2 else SHORT, 2, width, cap=1.75)
    # AND-OR and OR-AND gates: delay of the inverting form with one stage. The other form adds an output stage.
    for sizes, delay in [("21", 5.4), ("22", 6.6), ("211", 8.0), ("31", 7.2), ("32", 8.8), ("33", 10.4), ("221", 9.8), ("222", 12.0)]:
        pins = "ABCDEFGHI"[: sum(map(int, sizes))]
        strengths = FULL if len(pins) <= 4 else SHORT
        for name, first, then, more in [("AO", "&", "|", 0), ("OA", "|", "&", 0.5)]:
            expr = groups(sizes, first, then)
            yield Function(f"{name}I{sizes}", pins, {"Y": f"!({expr})"}, delay + more, strengths, rise=0.9, fall=0.88)
            yield Function(f"{name}{sizes}", pins, {"Y": expr}, delay + more + 4.6, strengths, 2, len(pins) + 3)
    # Eight and nine inputs need two levels inside the cell. The inverting form adds a stage. The same gates as separate
    # cells are slower and take more room: the cell saves the gaps and the wires between them.
    for sizes, delay in [("2222", 10.0), ("332", 12.5), ("333", 13.5)]:
        pins = "ABCDEFGHI"[: sum(map(int, sizes))]
        for name, first, then, more in [("AO", "&", "|", 0), ("OA", "|", "&", 2.5)]:
            expr = groups(sizes, first, then)
            yield Function(f"{name}{sizes}", pins, {"Y": expr}, delay + more, SHORT, 2, len(pins) + 3)
            yield Function(f"{name}I{sizes}", pins, {"Y": f"!({expr})"}, delay + more + 0.6, SHORT, 3, len(pins) + 4)
    yield Function("MUX2", "ABS", {"Y": "(!S&A)|(S&B)"}, 9.8, FULL, 2, 9, heavy="S", late={"S": 2})
    yield Function("MUX4", "ABCDST", {"Y": "(!T&!S&A)|(!T&S&B)|(T&!S&C)|(T&S&D)"}, 17.0, SHORT, 2, 18, heavy="ST", late={"S": 5, "T": 1})
    yield Function("HA", "AB", {"S": "A^B", "CO": "A&B"}, 8.0, SHORT, 2, 11, cap=1.9, late={"S": 3})
    yield Function("FA", "ABC", {"CO": "(A&B)|(B&C)|(A&C)", "S": "A^B^C"}, 14.0, SHORT, 2, 20, cap=2.1, late={"S": 7, "C": -4})

    def state(name, pins, delay, width, outputs=None, **more):
        return Function(name, pins, outputs or {"Q": "IQ"}, delay, SHORT, 2, width, heavy="K", **more)

    yield state("FD", "DK", 19, 20, state="ff")
    yield state("FDB", "DK", 17, 19, {"QN": "IQN"}, state="ff")
    yield state("FDN", "DK", 20, 21, state="ff", clock="!K")
    yield state("FDR", "DKR", 21, 24, state="ff")
    yield state("FDS", "DKS", 21, 24, state="ff")
    yield state("FDQ", "DK", 21, 24, {"Q": "IQ", "QN": "IQN"}, state="ff", late={"QN": 5})
    yield state("LH", "DK", 14, 13, state="latch")
    yield state("LL", "DK", 14, 13, state="latch", clock="!K")

    # Clock gates that hold the enable while the clock is active. `T` forces the clock on, before or after the latch.
    # The falling edge gate parks its clock high.
    def gate(name, pins, delay, width, out, kind, strengths=SHORT, **more):
        return Function(name, pins, {"Y": out}, delay, strengths, 2, width, state="gate", gate=kind, heavy="K", **more)

    yield gate("CG", "EK", 8.5, 15, "K&IQ", "latch_posedge", FULL, clock="!K", data="E")
    yield gate("CGT", "ETK", 8.8, 17, "K&IQ", "latch_posedge_precontrol", clock="!K", data="E|T")
    yield gate("CGP", "ETK", 10.5, 18, "K&(IQ|T)", "latch_posedge_postcontrol", clock="!K", data="E")
    yield gate("CGN", "EK", 9.0, 16, "K|IQN", "latch_negedge", clock="K", data="E")


@dataclass(frozen=True)
class Sized:
    function: Function
    strength: int
    sites: int
    delay: float
    drive: float
    cap: float

    @property
    def name(self):
        return f"{self.function.name}_X{self.strength}"

    def view(self, *, dual=False):
        """What the shared LEF writer reads."""
        # Fold wide cells only when two full rows preserve area and leave
        # at least one site per signal. The Liberty ladder stays identical.
        pins, outputs = self.function.pins, self.function.outputs
        fold = dual and self.sites >= 16 and self.sites % 2 == 0 and self.sites // 2 >= len(pins) + len(outputs)
        rows = 2 if fold else 1
        return Cell(self.name, pins, outputs, self.sites // rows, rows=rows)


def ladder(f):
    """The strengths of one function. Width grows with strength, whatever the noise."""
    last = 0
    n = len(f.pins)
    for k in f.strengths:
        delay, cap = f.delay, 1.0
        if f.stages == 1 and n > 1 and n * k > 12:
            # Too wide for one stage: a strength 2 gate and an output buffer.
            sites, delay, cap = 2 * n + 2 + k + k // 4, delay + 6.5, 2.0
        elif f.stages == 1:
            sites, cap = 1 + n * k, k
        else:
            cap = max(1.0, k / 4)
            sites = f.width + k - 1 + k // 4 + round((cap - 1) * min(n, 4) / 1.5)
            delay *= 1 + 0.03 * (k - 1) / cap
        plain = f.name in ("INV", "BUF")
        name = f"{f.name}_X{k}"
        # An unlucky factor on a wide cell would cancel what it saves over separate gates at every strength.
        delay *= noise(0.85, 1.05 if len(f.pins) >= 8 else 1.2, f.name, "delay") * noise(0.92, 1.14, name, "delay")
        drive = DRIVE / k * noise(0.93, 1.08, f.name, "drive") * noise(0.95, 1.08, name, "drive")
        cap *= CAP * f.cap * noise(0.92, 1.1, f.name, "cap") * noise(0.96, 1.05, name, "cap")
        draw = noise(0, 1, name, "sites")
        sites += (draw > 0.7) + (draw > 0.9)
        poor = noise(0, 8, name, "poor")
        if not plain and not f.state and poor < 1:
            if poor < 0.45:
                delay, drive = delay * 1.35, drive * 1.18
            elif poor < 0.75:
                cap *= 1.4
            else:
                sites += max(2, sites // 4)
        last = sites = max(sites, last + 1)
        yield Sized(f, k, sites, delay, drive, cap)


def catalog():
    for f in functions():
        yield from ladder(f)


def value(expr, pins):
    return eval(expr.replace("!", "~"), {"__builtins__": {}}, pins) & 1  # noqa: S307 -- only the expressions above


def sense(f, pin, expr):
    names = [*f.pins, *(["IQ"] if f.state else [])]
    up = down = False
    for row in range(1 << len(names)):
        pins = {name: row >> i & 1 for i, name in enumerate(names)}
        if pins[pin]:
            continue
        pins["IQN"] = 1 - pins.get("IQ", 0)
        before, after = value(expr, pins), value(expr, {**pins, pin: 1})
        up, down = up or after > before, down or after < before
    return "non_unate" if up and down else "negative_unate" if down else "positive_unate"


def table(kind, entry, strength):
    loads = [k * strength for k in LOADS]
    rows = ", ".join('"' + ", ".join(f"{entry(slew, load) / 1000:.6f}" for load in loads) + '"' for slew in SLEWS)
    return f"""      {kind}(ladder) {{
        index_1("{", ".join(f"{s / 1000:g}" for s in SLEWS)}");
        index_2("{", ".join(f"{c / 1000:g}" for c in loads)}");
        values({rows});
      }}"""


def arc(cell, pin, out, kind, unate):
    f = cell.function
    key = (cell.name, pin, out)
    place = f.pins.index(pin) / len(f.pins)
    base = cell.delay * (1.04 - 0.12 * place) * noise(0.92, 1.1, *key) + f.late.get(pin, 0) + f.late.get(out, 0)
    # A gate with one stage passes on more of its input slew.
    share = (0.5 if f.stages == 1 else 0.24) * noise(0.88, 1.12, *key, "slew")
    text = [
        "    timing() {",
        f'      related_pin : "{pin}";',
        f"      timing_type : {kind};",
        f"      timing_sense : {unate};",
    ]
    slews = []
    for edge, stack in [("rise", f.rise), ("fall", f.fall)]:
        drive = cell.drive * stack * noise(0.95, 1.06, *key, edge)
        own = base * noise(0.92, 1.08, *key, edge, "own")

        def delay(slew, load):
            # Slow inputs cost less when the output is fast.
            wire = drive * load
            return own + wire + share * slew * (0.55 + 0.45 * wire / (wire + slew))

        def transition(slew, load):
            return 1.2 + 0.12 * own + 0.88 * drive * load + 0.06 * slew

        text.append(table(f"cell_{edge}", delay, cell.strength))
        slews.append(table(f"{edge}_transition", transition, cell.strength))
    return "\n".join([*text, *slews, "    }"])


def checks(cell, pin):
    f = cell.function
    opens = "falling" if f.clock == "!K" else "rising"
    closes = "rising" if f.clock == "!K" else "falling"
    if f.state != "ff":
        kinds = [("setup", 7, closes), ("hold", 1.5, closes)]  # a latch closes on the other edge
    elif pin in "RS":
        kinds = [("recovery", 9, opens), ("removal", 3, opens)]
    else:
        kinds = [("setup", 8, opens), ("hold", 1.5, opens)]
    out = []
    for kind, ps, edge in kinds:
        ps *= noise(0.75, 1.35, f.name, pin, kind) * noise(0.93, 1.07, cell.name, pin, kind)
        out.append(f"""    timing() {{
      related_pin : "K";
      timing_type : {kind}_{edge};
      rise_constraint(scalar) {{ values("{ps / 1000:.6f}"); }}
      fall_constraint(scalar) {{ values("{ps * noise(0.85, 1.15, cell.name, pin, kind, "fall") / 1000:.6f}"); }}
    }}""")
    return out


def liberty(cell):
    f = cell.function
    text = [f"cell({cell.name}) {{", f"  area : {cell.sites * SITE * ROW / 1e6:.6f};"]
    if f.gate:
        text.append(f"  clock_gating_integrated_cell : {f.gate};")
    if f.state == "ff":
        extra = "".join(f' {what} : "!{pin}";' for pin, what in [("R", "clear"), ("S", "preset")] if pin in f.pins)
        text.append(f'  ff(IQ,IQN) {{ next_state : "{f.data}"; clocked_on : "{f.clock}";{extra} }}')
    elif f.state:
        text.append(f'  latch(IQ,IQN) {{ data_in : "{f.data}"; enable : "{f.clock}"; }}')
    for pin in f.pins:
        cap = cell.cap * (2 if pin in f.heavy else 1) * noise(0.96, 1.06, cell.name, pin, "cap")
        text += [f"  pin({pin}) {{", "    direction : input;", f"    capacitance : {cap / 1000:.7f};"]
        if f.state and pin == "K":
            text.append("    clock : true;")
            for level, ps in [("high", 11), ("low", 13)]:
                text.append(f"    min_pulse_width_{level} : {ps * noise(0.9, 1.1, cell.name, level, 'pulse') / 1000:.6f};")
        if f.gate:
            text.append(f"    clock_gate_{ {'K': 'clock', 'E': 'enable', 'T': 'test'}[pin] }_pin : true;")
        if f.state and pin != "K":
            text += checks(cell, pin)
        text.append("  }")
    for out, expr in f.outputs.items():
        text += [
            f"  pin({out}) {{",
            "    direction : output;",
            f'    function : "{expr}";',
            f"    max_capacitance : {0.120 / cell.drive:.6f};",
        ]
        if f.gate:
            text.append("    clock_gate_out_pin : true;")
        for pin in f.pins:
            if f.state in ("ff", "latch"):
                if pin == "K":
                    text.append(arc(cell, pin, out, "falling_edge" if f.clock == "!K" else "rising_edge", "non_unate"))
                elif pin in "RS":
                    text.append(arc(cell, pin, out, "clear" if pin == "R" else "preset", "positive_unate" if pin == "R" else "negative_unate"))
                elif f.state == "latch":
                    text.append(arc(cell, pin, out, "combinational", "positive_unate"))
            elif pin in expr:
                text.append(arc(cell, pin, out, "combinational", sense(f, pin, expr)))
        text.append("  }")
    return "\n".join(text + ["}"])


def verilog(cell):
    f = cell.function
    ports = [f"input {p}" for p in f.pins] + [f"output {p}" for p in f.outputs]
    lines = [f"module {cell.name}({', '.join(ports)});"]
    if f.state == "ff":
        low = next((p for p in "RS" if p in f.pins), "")
        lines += [
            "  reg IQ;",
            f"  always @({'negedge' if f.clock == '!K' else 'posedge'} K{f' or negedge {low}' if low else ''})",
            f"    {f'if (!{low}) IQ <= 1' + chr(39) + 'b' + ('0' if low == 'R' else '1') + '; else ' if low else ''}IQ <= {f.data};",
        ]
    elif f.state:
        lines += ["  reg IQ;", f"  always @* if ({f.clock}) IQ = {f.data};"]
    if any("IQN" in expr for expr in f.outputs.values()):
        lines.append("  wire IQN = !IQ;")
    lines += [f"  assign {out} = {expr};" for out, expr in f.outputs.items()]
    return "\n".join(lines + ["endmodule"])


TIES = [Cell("TIE0", "", {"Y": "0"}, 1), Cell("TIE1", "", {"Y": "1"}, 1)]


def tie(cell):
    return f"""cell({cell.name}) {{
  area : {cell.sites * SITE * ROW / 1e6:.6f};
  pin(Y) {{
    direction : output;
    function : "{cell.outputs["Y"]}";
    max_capacitance : 0.024;
  }}
}}"""


def generate(directory):
    cells = list(catalog())
    template = """
  lu_table_template(ladder) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("0.002, 0.008, 0.025, 0.060, 0.120");
    index_2("0.0005, 0.002, 0.006, 0.014, 0.027, 0.040");
  }"""
    ties = [f"module {c.name}(output Y);\n  assign Y = 1'b{c.outputs['Y']};\nendmodule" for c in TIES]
    directory.mkdir(parents=True, exist_ok=True)
    for filename, body in [
        ("cells.lib", "\n".join([HEADER + template, *map(tie, TIES), *map(liberty, cells), "}", ""])),
        ("cells.v", "\n".join([*ties, *map(verilog, cells)]) + "\n"),
        ("tech.lef", technology(False, ROW)),
        ("wireframe.tech.lef", technology(False, ROW, wireframe=True)),
        ("wireframe.lef", wireframe_lef([*TIES, *(c.view() for c in cells)])),
        ("wireframe_dual.lef", wireframe_lef([*TIES, *(c.view(dual=True) for c in cells)])),
        ("cells.lef", "\n".join([LEF, *map(abstract, TIES), *(abstract(c.view()) for c in cells), "END LIBRARY", ""])),
    ]:
        (directory / filename).write_text(body)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    generate(parser.parse_args().directory)
