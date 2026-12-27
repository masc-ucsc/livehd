#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Clock-event model and state pairing of lgcheck stage 1e.

  event_model.py DESIGN.json STATE.il OUT.json

DESIGN.json holds the flat modules `gold` and `gate` after `memory; dffunmap`,
STATE.il the RTLIL of their flip-flops and latches (it tells which wire a
register was declared as; JSON only lists the aliases of a bit). OUT.json is
the pair with:

 * every (primary clock input, edge) that clocks some flip-flop turned into a
   free input `lgck_tick<N>` of both modules, and every flip-flop loading only
   in the steps where its tick is 1. A clock gate, a latch that is open while
   the clock is at the level before the active edge followed by an AND (OR), is
   the tick AND the latch's D. One solver step is then "the inputs settle, then
   any subset of the clock edges happens": every real run, in cycle semantics,
   is one of the modelled runs, so equal in the model is equal. The reverse
   does not hold (the model has runs no clock can make), hence a difference
   here is never a refutation. Anything else on a clock pin (another gate, a
   latch of the wrong polarity, a divided clock) has no model: exit 1.

 * a common name, `lgck_state<N>`, for the registers of the two sides that the
   mapper's spelling says are the same one. A wrong name match only costs the
   proof: every pair is still an $equiv obligation.

The proof may then use 0/1 values alone: a gate that can be x, or an operator
that tells an x from a 0 or 1, has no model either (exit 1), so whatever the
gold is when each x in it is read as one value is a value that x allows.
"""

from __future__ import annotations

import collections
import json
import re
import sys

FLOP = {"$dff", "$adff", "$aldff", "$dffsr"}
LATCH = {"$dlatch", "$adlatch", "$dlatchsr"}
BUFFER = {"$buf", "$pos", "$_BUF_"}
INVERTER = {"$not", "$_NOT_", "$logic_not"}
AND = {"$and", "$_AND_", "$logic_and"}
OR = {"$or", "$_OR_", "$logic_or"}
MAKES_X = {"$shiftx", "$div", "$mod", "$divfloor", "$modfloor", "$pmux"}
READS_X = {"$eqx", "$nex", "$bweqx"}
MAX_CHAINED_GATES = 8


class Unmodelled(Exception):
    pass


def polarity(cell: dict, name: str) -> bool:
    return str(cell["parameters"][name]).endswith("1")


class Side:
    def __init__(self, name: str, module: dict):
        self.name, self.module = name, module
        self.inputs = {bit: (port, i) for port, info in module["ports"].items() if info["direction"] == "input"
                       for i, bit in enumerate(info["bits"])}
        self.driver = {}  # bit -> (cell, bit position) of the cells a clock is traced through
        self.latches = {}  # id of a latch cell -> its name
        self.icg = set()  # latches that belong to a modelled clock gate
        self.flops = {}
        for cell_name, cell in module["cells"].items():
            kind, pins = cell["type"], cell["connections"]
            if kind in BUFFER | INVERTER | AND | OR:
                if len({len(bits) for bits in pins.values()}) == 1 and not (kind.startswith("$logic") and len(pins["Y"]) > 1):
                    self.driver.update({bit: (cell, i) for i, bit in enumerate(pins["Y"])})
            elif kind == "$mux":
                self.driver.update({bit: (cell, i) for i, bit in enumerate(pins["Y"])})
            elif kind in LATCH:
                self.latches[id(cell)] = cell_name
                self.driver.update({bit: (cell, i) for i, bit in enumerate(pins["Q"])})
            elif kind in FLOP:
                self.flops[cell_name] = cell
            elif re.search(r"ff|latch|^\$mem|^\$(_SR_|sr$|fsm|anyinit|initstate|past)", kind, re.I):
                raise Unmodelled(f"{name} cell {cell_name} is a {kind}")

    def through(self, bit, kinds):
        """`bit` traced back through buffers and inverters, whether it was inverted, and its driver of `kinds`."""
        inverted = False
        while bit in self.driver:
            cell, i = self.driver[bit]
            pins = cell["connections"]
            if cell["type"] in BUFFER | INVERTER:
                inverted ^= cell["type"] in INVERTER
                bit = pins["A"][i]
            elif cell["type"] == "$mux" and {pins["A"][i], pins["B"][i]} == {"0", "1"}:  # select ? 1 : 0
                inverted ^= pins["A"][i] == "1"
                bit = pins["S"][0]
            else:
                break
        cell, i = self.driver.get(bit, (None, 0))
        return bit, inverted, (cell, i) if cell and cell["type"] in kinds else None

    def edge(self, bit, rising: bool, depth: int = 0):
        """(primary input, rising, [(enable bit, inverted)]) of the `rising` edge of `bit`."""
        bit, inverted, gate = self.through(bit, AND if rising else OR)
        if inverted:
            rising = not rising
            gate = self.through(bit, AND if rising else OR)[2]
        if bit in self.inputs:
            return self.inputs[bit], rising, ()
        if gate and depth < MAX_CHAINED_GATES:
            pins, i = gate[0]["connections"], gate[1]
            for clock, enable in ((pins["A"][i], pins["B"][i]), (pins["B"][i], pins["A"][i])):
                _, inverted, latch = self.through(enable, {"$dlatch"})
                if latch is None:
                    continue
                latch, lane = latch
                open_bit, open_low, _ = self.through(latch["connections"]["EN"][0], set())
                open_level = polarity(latch, "EN_POLARITY") ^ open_low
                try:
                    root, active, enables = self.edge(clock, rising, depth + 1)
                except Unmodelled:
                    continue
                # Open while the clock is at the level BEFORE the edge: only then is D sampled by that very edge.
                if self.inputs.get(open_bit) == root and open_level != active:
                    self.icg.add(self.latches[id(latch)])
                    data = latch["connections"]["D"][lane]
                    # proc_dlatch writes D as `closed ? x : data`; the edge finds the latch open.
                    _, inverse, mux = self.through(data, {"$mux"})
                    if mux and not inverse:
                        select, select_low, _ = self.through(mux[0]["connections"]["S"][0], set())
                        if self.inputs.get(select) == root:
                            data = mux[0]["connections"]["A" if active != select_low else "B"][mux[1]]
                    # An AND lets the edge through on 1, an OR on 0.
                    return root, active, enables + ((data, inverted ^ (not rising)),)
        raise Unmodelled(f"a {self.name} clock is neither an input nor a latched gate of one")

    def refuse_x(self) -> None:
        """Nothing that the outputs or the state read may compare x or, in the gate, be x."""
        driver = {bit: cell for cell in self.module["cells"].values() for pin, bits in cell["connections"].items()
                  if cell.get("port_directions", {}).get(pin) == "output" for bit in bits}
        todo = [bit for port in self.module["ports"].values() if port["direction"] != "input" for bit in port["bits"]]
        for name, cell in self.module["cells"].items():
            if cell["type"] in FLOP | LATCH and name not in self.icg:
                todo += [bit for bits in cell["connections"].values() for bit in bits]
        seen = {"0", "1"} | {bit for port in self.module["ports"].values() if port["direction"] == "input" for bit in port["bits"]}
        while todo:
            bit = todo.pop()
            if bit in seen:
                continue
            seen.add(bit)
            cell = driver.get(bit)
            if self.name == "gate" and (cell is None or cell["type"] in MAKES_X):
                raise Unmodelled("the gate can be x")
            if cell and cell["type"] in READS_X:
                raise Unmodelled(f"the {self.name} compares x")
            if cell:
                todo += [b for bits in cell["connections"].values() for b in bits]


# --- register names -------------------------------------------------------------------------------------------------

MEMORY = re.compile(r"__lhdmem_h((?:[0-9a-f]{2})+)_e")
REFERENCE = re.compile(r"((?:\\|\$)\S+)(?: \[(\d+)(?::(\d+))?\])?|\d+'[01xzm-]+")


def json_name(name: str) -> str:
    """An RTLIL id as write_json spells it (RTLIL::unescape_id)."""
    return name[1:] if re.match(r"\\[^$\\0-9]", name) else name


def declared(path: str) -> dict:
    """side -> flip-flop or latch -> [(wire, hi, lo)], MSB first: what its Q is connected to."""
    out, module, cell = collections.defaultdict(dict), "", ""
    with open(path) as f:
        for line in f:
            word = line.split()
            if word[:1] == ["module"]:
                module = json_name(word[1])
            elif word[:1] == ["cell"]:
                cell = json_name(word[2])
            elif word[:2] == ["connect", "\\Q"]:
                out[module][cell] = [m.groups() for m in REFERENCE.finditer(line.split("\\Q", 1)[1])]
    return out


def words(path: str) -> list[str]:
    """The components of a hierarchical name, without what only LiveHD's netlist adds to it."""
    out, memory = [], False
    for raw in path.split("."):
        if raw.startswith("__flat_"):
            continue  # a region wrapper
        text = MEMORY.sub(lambda m: bytes.fromhex(m.group(1)).decode("utf-8", "replace"), raw)
        if memory:
            text = re.sub(r"^(_mem|data)(?=\[|$)", "", text)  # the storage inside a memory wrapper
        memory = text != raw
        text = re.sub(r"[^A-Za-z0-9]+", "_", re.sub(r"___q(?=\[|$)", "", text)).strip("_")
        if text:
            out.append(text)
    return out


class Register:
    def __init__(self, path: str, bits: dict, raw: dict, parts: tuple = ()):
        self.path, self.words, self.bits, self.raw = path, words(path), bits, raw  # raw: numbered from 0 at the LSB
        self.parts = parts or (self,)

    def order(self):
        return [[int(x) if x.isdigit() else x for x in re.split(r"(\d+)", word)] for word in self.words]


def registers(side: Side, connected: dict) -> list[Register]:
    mapped = side.name == "gate"
    nets, found = side.module["netnames"], collections.defaultdict(lambda: ({}, {}))
    for name, cell in side.module["cells"].items():
        if (cell["type"] not in FLOP | LATCH) or name in side.icg:
            continue
        wires = []
        for wire, high, low in connected.get(name, []):
            if wire is None:
                wires.append(None)  # a constant: no register bit
                continue
            net = nets.get(json_name(wire))
            if net is None:
                return []
            first, last = (len(net["bits"]) - 1, 0) if high is None else (int(high), int(low or high))
            wires += [(json_name(wire), i) for i in range(first, last - 1, -1)]
        q = cell["connections"]["Q"]
        if len(wires) != len(q):
            continue
        for ref, bit in zip(reversed(wires), q):
            if ref is None or ref[0].startswith("$") or not isinstance(bit, int):
                continue
            path, i = ref
            net = nets[path]
            width = len(net["bits"])
            index = net.get("offset", 0) + (width - 1 - i if net.get("upto") else i)
            if mapped:
                path = path[4:] if path.startswith("dut.") else path  # rtlil_split_port_adapter.py
            if width == 1:
                # reg[3], or reg[3].QN: a mapped bit, possibly through the cell model's own state variable
                m = re.fullmatch(r"(.*)\[(-?\d+)\]" + (r"(?:\.[^.\[\]]+)?" if mapped else ""), path)
                if m:
                    path, index, i = m[1], int(m[2]), int(m[2])
                elif mapped and "." in path:
                    path = path.rsplit(".", 1)[0]
            found[path][0][index] = bit
            found[path][1][i] = bit
    return [Register(path, *bits) for path, bits in found.items()]


def as_vectors(free: list[Register]) -> list[Register]:
    """`mem[0]`, `mem[1]`... of one width as the single vector `mem`, the way a flattened memory is declared."""
    groups, out = collections.defaultdict(dict), []
    for reg in free:
        m = re.fullmatch(r"(.*)\[(\d+)\]", reg.path)
        if m:
            groups[m[1]][int(m[2])] = reg
        else:
            out.append(reg)
    for path, entries in groups.items():
        widths = {len(reg.raw) for reg in entries.values()}
        if len(widths) != 1 or any(sorted(reg.raw) != list(range(len(reg.raw))) for reg in entries.values()):
            out += entries.values()
            continue
        width = widths.pop()
        bits = {n * width + i: bit for n, reg in entries.items() for i, bit in reg.raw.items()}
        out.append(Register(path, bits, bits, tuple(entries.values())))
    return out


def align(gold: Register, gate: Register) -> list[tuple[int, int]]:
    """[(gold bit, gate bit)]. The mapper may have dropped constant or unread bits, never the index of a kept one."""
    if len(gold.bits) == 1 == len(gate.bits):
        return list(zip(gold.bits.values(), gate.bits.values()))
    for index in (gold.bits, gold.raw):
        if gate.bits.keys() <= index.keys():
            return [(index[i], gate.bits[i]) for i in sorted(gate.bits)]
    if len(gold.bits) == len(gate.bits):
        return list(zip((gold.bits[i] for i in sorted(gold.bits)), (gate.bits[i] for i in sorted(gate.bits))))
    return []


def pair_registers(gold: list[Register], gate: list[Register]) -> list[list[tuple[int, int]]]:
    """Exact names first, then looser spellings of what is left. A key that both sides use equally often pairs its
    registers in natural name order (generate instances and their `_sN` copies)."""
    pairs = []

    def match(gold_key, gate_key):
        nonlocal gold, gate
        groups = collections.defaultdict(lambda: ([], []))
        for reg in gold:
            groups[gold_key(reg)][0].append(reg)
        for reg in gate:
            groups[gate_key(reg)][1].append(reg)
        done = set()
        for key, (ours, theirs) in groups.items():
            if key is None or len(ours) != len(theirs):
                continue
            for a, b in zip(sorted(ours, key=Register.order), sorted(theirs, key=Register.order)):
                bits = align(a, b)
                if bits:
                    pairs.append(bits)
                    done |= {id(a), id(b)}
        gold, gate = [r for r in gold if id(r) not in done], [r for r in gate if id(r) not in done]

    def full(reg):
        return "_".join(reg.words)

    def own_name(reg):
        return (*reg.words[-1:], len(reg.bits))

    def only_width(reg):
        return len(reg.bits) if gold_widths[len(reg.bits)] == 1 == gate_widths[len(reg.bits)] else None

    def by_name():
        match(full, lambda reg: re.sub(r"(_q)?((_cgen|_dup)\d+|_0)?$", "", full(reg)))
        for dropped in range(1, 5):  # generate scopes that the netlist name leaves out
            match(lambda reg: "_".join(reg.words[: -1 - dropped] + reg.words[-1:]) if len(reg.words) > dropped else None,
                  lambda reg: re.sub(r"(_q)?(_(s|cgen|dup)\d+)?$", "", full(reg)))

    match(full, full)
    gold, gate = as_vectors(gold), as_vectors(gate)
    match(full, full)
    by_name()
    gold, gate = ([part for reg in regs for part in reg.parts] for regs in (gold, gate))
    by_name()
    # A netlist of another source language keeps the variable's own name at most.
    match(own_name, own_name)
    gold_widths, gate_widths = (collections.Counter(len(reg.bits) for reg in regs) for regs in (gold, gate))
    match(only_width, only_width)
    return pairs


# --- the model ------------------------------------------------------------------------------------------------------


class Editor:
    """Adds logic to one module of the JSON netlist."""

    def __init__(self, module: dict):
        self.module = module
        groups = [port["bits"] for port in module["ports"].values()] + [net["bits"] for net in module["netnames"].values()]
        groups += [bits for cell in module["cells"].values() for bits in cell["connections"].values()]
        self.last = max((bit for bits in groups for bit in bits if isinstance(bit, int)), default=1)
        self.enables = {}

    def bits(self, width: int = 1) -> list[int]:
        self.last += width
        return list(range(self.last - width + 1, self.last + 1))

    def port(self, name: str) -> list[int]:
        if name in self.module["netnames"]:
            raise Unmodelled(f"the design has a net named {name}")
        self.module["ports"][name] = {"direction": "input", "bits": self.bits()}
        return self.module["ports"][name]["bits"]

    def cell(self, kind: str, output: str, parameters: dict, **pins) -> dict:
        pins[output] = pins.get(output) or self.bits(len(pins["A"]))
        cell = self.module["cells"][f"$lgck${len(self.module['cells'])}"] = {
            "type": kind, "parameters": parameters, "attributes": {}, "connections": pins,
            "port_directions": {pin: "output" if pin == output else "input" for pin in pins}}
        return cell

    def enable(self, tick: list[int], enables) -> list[int]:
        """tick & every enable, shared by the flip-flops of one gated clock"""
        for bit, inverted in enables:
            key = (tick[0], bit, inverted)
            if key not in self.enables:
                wire = [bit]
                if inverted:
                    wire = self.cell("$not", "Y", {"A_SIGNED": 0, "A_WIDTH": 1, "Y_WIDTH": 1}, A=wire)["connections"]["Y"]
                self.enables[key] = self.cell("$and", "Y", {"A_SIGNED": 0, "B_SIGNED": 0, "A_WIDTH": 1, "B_WIDTH": 1, "Y_WIDTH": 1},
                                              A=tick, B=wire)["connections"]["Y"]
            tick = self.enables[key]
        return tick

    def isolate_outputs(self) -> None:
        """A buffer that yosys keeps in front of every output port. equiv_make cuts at a net, so an output on the same
        net as a register, or as another output, would merge two comparison points into one."""
        nets = self.module["netnames"]
        for name, port in self.module["ports"].items():
            if port["direction"] != "output":
                continue
            old, new = port["bits"], self.bits(len(port["bits"]))
            self.cell("$buf", "Y", {"WIDTH": len(old)}, A=old, Y=new)["attributes"]["keep"] = 1
            port["bits"] = new
            if name in nets:
                init = nets[name]["attributes"].pop("init", None)
                if init is not None:  # it belongs to the register, not to the port
                    nets[f"$lgck$init${name}"] = {"bits": old, "attributes": {"init": init}}
                nets[name]["bits"] = new


def rewrite(modules: dict, connected: dict) -> None:
    """Put the clock-event model and the common register names in `gold` and `gate`."""
    sides = [Side(name, modules[name]) for name in ("gold", "gate")]
    edges = [{name: side.edge(flop["connections"]["CLK"][0], polarity(flop, "CLK_POLARITY")) for name, flop in side.flops.items()}
             for side in sides]
    ticks = {}
    for clocked in edges:
        for root, rising, _ in clocked.values():
            ticks.setdefault((root, rising), len(ticks))
    state = [registers(side, connected[side.name]) for side in sides]
    pairs = pair_registers(*state)
    for lane, (side, clocked) in enumerate(zip(sides, edges)):
        editor = Editor(side.module)
        clock, tick = editor.port("lgck_clk"), [editor.port(f"lgck_tick{n}") for n in range(len(ticks))]
        for name, flop in side.flops.items():
            root, rising, enables = clocked[name]
            pins = flop["connections"]
            flop["parameters"]["CLK_POLARITY"] = 1
            pins["CLK"] = clock
            pins["D"] = editor.cell("$mux", "Y", {"WIDTH": len(pins["D"])}, A=pins["Q"], B=pins["D"],
                                    S=editor.enable(tick[ticks[root, rising]], enables))["connections"]["Y"]
        for n, bits in enumerate(pairs):
            side.module["netnames"][f"lgck_state{n}"] = {"bits": [pair[lane] for pair in bits], "attributes": {}}
        editor.isolate_outputs()
        side.refuse_x()
    print(f"INFO: clock-event model: {len(ticks)} clock edge(s), {sum(map(len, pairs))} state bits paired by name"
          f" (gold has {sum(len(r.bits) for r in state[0])}, gate {sum(len(r.bits) for r in state[1])})")


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 64
    with open(argv[1]) as f:
        modules = json.load(f)["modules"]
    try:
        rewrite(modules, declared(argv[2]))
    except Unmodelled as e:
        print(f"INFO: no clock-event model: {e}")
        return 1
    with open(argv[3], "w") as f:
        json.dump({"modules": {side: modules[side] for side in ("gold", "gate")}}, f)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
