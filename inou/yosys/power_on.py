#!/usr/bin/env python3
"""Power-on soundness of lgcheck's induction and bounded stages.

equiv_simple and equiv_induct have no base case: they prove that every $equiv
holds once the state they relate has been equal, never that it starts equal.
A stage that uses them (lgcheck 1, 1n, 1r, 1p, 1m, 1e, 1c, 1cs, 4) is a proof
only when the power-on state agrees too. One rule holds for every state bit: a
bit of the reference without a power-on value is a don't-care, a defined one
must be the same in the implementation. An implementation bit without one is x,
which may be anything.

  power_on.py PAIRS.json LEFT.json SCRIPT.ys
      Two dumps of the stage's equiv module: PAIRS.json after the pairs that
      hold in every state were proved (their $equiv then has one net twice),
      with the registers, the logic next to the pairs, and the power-on values; LEFT.json after one earlier
      cycle was allowed too. Prints `settled` when the power-on values settle
      every pair, `base` when they do not (SCRIPT.ys then has the `sat` command
      that must prove the pairs from power-on), else why there is no proof.

  power_on.py bmc-init MODULES.json
      MODULES.json holds gold and gate before the bounded miter. Print gate
      output names when defined gate initialization refines unspecified gold
      initialization; those outputs must be defined in a bounded counterexample.
"""

from __future__ import annotations

import json
import sys


def bit_compatible(gold: str, gate: str) -> bool:
    """One state bit: a gold x is a don't-care, a defined gold bit must match."""
    return gold == "x" or gold == gate


def compatible(gold: str | None, gate: str | None) -> bool:
    """Two whole init strings (MSB first; None = no init, all x)."""
    if gold is None or set(gold) <= {"x"}:
        return True
    if gate is None or len(gold) != len(gate):
        return False
    return all(bit_compatible(g, t) for g, t in zip(gold, gate))


def bmc_init(path: str) -> int:
    """Preserve a defined implementation's refinement of unspecified gold init.

    Print gate output names when zero-filling the gold's unspecified state
    would manufacture a different power-on state. BMC then keeps that state
    undefined and searches only for differences with defined gate outputs;
    an X-pessimistic gate expression is not a concrete counterexample.
    """
    try:
        with open(path) as f:
            modules = json.load(f)["modules"]
        gold, gate = modules["gold"], modules["gate"]
    except (OSError, ValueError, KeyError):
        return 1

    def defined_init(module):
        values = [
            net.get("attributes", {}).get("init", "")
            for net in module.get("netnames", {}).values()
        ]
        values += [
            cell.get("parameters", {}).get("INIT", "")
            for cell in module.get("cells", {}).values()
            if str(cell.get("type", "")).startswith("$mem")
        ]
        # Before memory_collect, initialization lives in $meminit DATA/EN
        # connections rather than a $mem_v2 INIT parameter.
        for cell in module.get("cells", {}).values():
            if cell.get("type") not in ("$meminit", "$meminit_v2"):
                continue
            connections = cell.get("connections", {})
            enable = connections.get("EN", ["1"])
            if enable:
                values.append("".join(
                    bit for index, bit in enumerate(connections.get("DATA", []))
                    if bit in ("0", "1") and enable[index % len(enable)] == "1"
                ))
        return any(c in "01" for value in values for c in str(value))

    if not defined_init(gold) and defined_init(gate):
        for name, port in gate.get("ports", {}).items():
            if port.get("direction") == "output":
                print("\\gate_" + name)
    return 0


# Cells without a state, and those of them whose output bit reads only that bit of the inputs (and the select).
BITWISE = {"$mux", "$and", "$or", "$xor", "$xnor", "$not"}
LOGIC = BITWISE | {"$eq", "$ne", "$eqx", "$nex", "$logic_not", "$logic_and", "$logic_or", "$reduce_and", "$reduce_or", "$reduce_bool"}
LOGIC |= {f"$_{gate}_" for gate in ("MUX", "NMUX", "NOT", "AND", "NAND", "OR", "NOR", "XOR", "XNOR", "ANDNOT", "ORNOT")}


class PowerOn:
    """Which nets of the two designs are equal in the first cycle, whatever the unknown power-on values are.

    Nothing but a value that the reference leaves open is chosen: a register bit of the reference without a power-on
    value gets the one of its register bit in the implementation, always the same bit.
    """

    def __init__(self, cells: dict, value) -> None:
        self.value = value  # register bit -> its power-on value
        self.registers = {bit for cell in cells.values() if cell["type"] not in LOGIC | {"$equiv"} for bit in cell["connections"].get("Q", [])}
        self.driver = {bit: (cell, i) for cell in cells.values() if cell["type"] in LOGIC for i, bit in enumerate(cell["connections"]["Y"])}
        self.paired: dict[int, int] = {}  # gold register bit -> gate register bit
        self.known: dict[tuple, bool] = {}

    def registers_agree(self, gold, gate) -> bool:
        if not bit_compatible(self.value(gold), self.value(gate)):
            return False
        first = self.paired.setdefault(gold, gate)
        return first == gate or self.value(gate) == self.value(first) != "x"

    def agree(self, gold, gate, depth: int = 8) -> bool:
        """The same net, two registers that agree, or the same logic of nets that agree."""
        if gold == gate:
            return gold not in ("x", "z")
        if gold in self.registers and gate in self.registers:
            return self.registers_agree(gold, gate)
        if depth == 0 or gold not in self.driver or gate not in self.driver:
            return False
        if (gold, gate) not in self.known:
            (a, i), (b, j) = self.driver[gold], self.driver[gate]
            self.known[gold, gate] = a["type"] == b["type"] and (i == j or a["type"] in BITWISE) and all(
                self.agree(*bits, depth - 1) for bits in self.inputs(a, i, b, j))
        return self.known[gold, gate]

    @staticmethod
    def inputs(a: dict, i: int, b: dict, j: int):
        """The input bits that an output bit of each of two cells of one type reads; a pair without a match if they differ."""
        width = len(a["connections"]["Y"]), len(b["connections"]["Y"])
        for port, bits in a["connections"].items():
            other = b["connections"][port]
            if port == "Y":
                continue
            if a["type"] in BITWISE and port != "S":
                if (len(bits), len(other)) != width:
                    yield None, 0
                    return
                yield bits[i], other[j]
            elif len(bits) != len(other) or a["parameters"] != b["parameters"] and a["type"] not in BITWISE:
                yield None, 0
                return
            else:
                yield from zip(bits, other)


def merged_agree(name: str, cell: dict, init: dict) -> bool:
    """equiv_struct keeps one register for all that it merged, whatever their power-on values are."""
    gates = sum(reg.endswith("_gate") for reg in (name, *cell["attributes"]["equiv_merged"].split("|")))
    for bit in cell["connections"]["Q"]:
        gold, gate = ([v for net, v in init.get(bit, {}).items() if net.endswith(side)] for side in ("_gold", "_gate"))
        if len(set(gold + gate)) > 1 or (len(gate) < gates and (gates > 1 or gold)):
            return False
    return True


def check(pairs_path: str, left_path: str, script_path: str) -> str:
    def load(path):
        with open(path) as f:
            return json.load(f)["modules"]["equiv"]

    refused = "a paired state starts at a different power-on value"
    try:
        module, left = load(pairs_path), load(left_path)["cells"]
    except (OSError, ValueError, KeyError):
        return f"no readable {pairs_path} or {left_path}"
    init: dict[int, dict[str, str]] = {}  # bit -> net name -> defined power-on value
    names = {bit: f"1'b{bit}" for bit in "01x"}  # bit -> how `sat` spells it
    for name, net in module["netnames"].items():
        value = str(net["attributes"].get("init", ""))[::-1]  # LSB first, like `bits`
        for i, bit in enumerate(net["bits"]):
            names.setdefault(bit, f"{name}[{i}]" if len(net["bits"]) > 1 else name)
            if value[i:i + 1] in ("0", "1"):
                init.setdefault(bit, {})[name] = value[i]

    def power_on(bit) -> str:
        return next(iter(init.get(bit, {}).values()), "x")

    start = PowerOn(module["cells"], power_on)
    for name, cell in module["cells"].items():
        if "equiv_merged" in cell["attributes"] and "Q" in cell["connections"] and not merged_agree(name, cell, init):
            return refused

    pairs = []  # those that need an earlier cycle
    first = []  # of these, those that need the first cycle from power-on
    always = False  # that cycle is not enough: prove all pairs from power-on
    for name, cell in module["cells"].items():
        if cell["type"] != "$equiv" or cell["connections"]["A"] == cell["connections"]["B"]:
            continue  # the latter holds in every state
        gold, gate = pair = cell["connections"]["A"][0], cell["connections"]["B"][0]
        pairs.append(pair)
        if {gold, gate} <= start.registers and not bit_compatible(power_on(gold), power_on(gate)):
            return refused
        if name not in left:
            return f"{left_path} is not of the same pairs as {pairs_path}"
        if left[name]["connections"]["A"] != left[name]["connections"]["B"]:
            always = True  # left to equiv_induct: more than one earlier cycle
        elif not start.agree(gold, gate):
            first.append(pair)
            always |= "lgcheck_read" in cell["attributes"]  # the other proofs used it
    if not first and not always:
        return "settled"
    gold, gate = zip(*(pairs if always else first))
    with open(script_path, "w") as f:
        f.write(f"sat {'-tempinduct -maxsteps 4' if always else '-seq 1'} -set-init-undef -enable_undef -set-def-inputs"
                f" -prove-x {','.join(names[bit] for bit in gold)} {','.join(names[bit] for bit in gate)} equiv\n")
    return "base"


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[1] == "bmc-init":
        return bmc_init(argv[2])
    if len(argv) == 4:
        print(check(*argv[1:]))
        return 0
    print(__doc__, file=sys.stderr)
    return 64


if __name__ == "__main__":
    sys.exit(main(sys.argv))
