#!/usr/bin/env python3
"""Which operators of a prepared lgcheck design can make an x of defined values?

  x_operators.py DESIGN.rtlil

Prints `defined` when no operator of the implementation (module gate) does, else
`x`. A division gives x when the divisor is zero, a $shiftx when it selects a bit
outside its word. In the reference such an x is a don't-care, so any value that
an engine reads for it is one that the implementation may have.

`===` and `!==` are rewritten to `==` and `!=` in DESIGN.rtlil unless they compare
with a constant x or z: for 0 and 1 they are the same, and an x operand then
gives x, a don't-care in the reference and no value in the implementation.
"""

from __future__ import annotations

import re
import sys

CELL = re.compile(r"\s*cell (\$div|\$mod|\$shiftx|\$eqx|\$nex|\$mul|\$add) ")
CONST = re.compile(r"[0-9]+'([01xzm-]+)$")


def const_bits(token: str) -> str | None:
    """The bits of a constant (MSB first), None for a signal."""
    match = CONST.match(token)
    if match:
        return match.group(1)
    return format(int(token), "032b") if token.isdigit() else None


class Cell:
    def __init__(self, module: str, ctype: str, body: list[str]) -> None:
        self.module, self.type = module, ctype
        self.params: dict[str, int] = {}
        self.pins: dict[str, list[str]] = {}
        for line in body:
            words = line.split()
            if words[0] == "parameter" and words[-1].isdigit():
                self.params[words[-2].lstrip("\\")] = int(words[-1])
            elif words[0] == "connect":
                self.pins[words[1].lstrip("\\")] = [word for word in words[2:] if word not in "{}"]


def largest(cell: Cell, pin: str, drivers: dict[tuple, Cell], depth: int = 8) -> int:
    """The largest value of an input: every bit of a signal is 1, unless it is the sum or product of smaller values."""
    select, width = list(cell.pins[pin]), cell.params[f"{pin}_WIDTH"]
    driver = drivers.get((cell.module, select[0])) if len(select) == 1 else None
    if driver and depth and not driver.params["A_SIGNED"] and driver.params["Y_WIDTH"] == width:
        a, b = (largest(driver, port, drivers, depth - 1) for port in "AB")
        return min(a * b if driver.type == "$mul" else a + b, (1 << width) - 1)
    low, high = "", ""
    while select and const_bits(select[-1]) is not None:
        low = const_bits(select.pop()) + low
    while select and const_bits(select[0]) is not None:
        high += const_bits(select.pop(0))
    bits = (high + "1" * (width - len(high) - len(low)) + low)[-width:]
    return int(re.sub("[^0]", "1", bits), 2)


def makes_x(cell: Cell, drivers: dict[tuple, Cell]) -> bool:
    if cell.type != "$shiftx":
        divisor = "".join(const_bits(token) or "x" for token in cell.pins["B"])
        return "1" not in divisor
    index = largest(cell, "B", drivers)
    if cell.params.get("B_SIGNED") and index >> (cell.params["B_WIDTH"] - 1):
        return True
    return index + cell.params["Y_WIDTH"] > cell.params["A_WIDTH"]


def main(path: str) -> int:
    with open(path, encoding="utf-8") as f:
        lines = f.readlines()
    module, cells, changed = "", [], False
    for i, line in enumerate(lines):
        if line.startswith("module "):
            module = line.split()[1]
        match = CELL.match(line)
        if not match:
            continue
        end = next(j for j in range(i, len(lines)) if lines[j].strip() == "end")
        cell = Cell(module, match.group(1), lines[i + 1:end])
        cells.append(cell)
        if cell.type in ("$eqx", "$nex") and not any(
                set(const_bits(token) or "") - set("01") for token in cell.pins["A"] + cell.pins["B"]):
            lines[i] = line.replace(cell.type, "$eq" if cell.type == "$eqx" else "$ne", 1)
            changed = True
    if changed:
        with open(path, "w", encoding="utf-8") as f:
            f.writelines(lines)
    drivers = {(cell.module, *cell.pins["Y"]): cell for cell in cells if cell.type in ("$mul", "$add")}
    risky = (cell for cell in cells if cell.module == "\\gate" and cell.type in ("$div", "$mod", "$shiftx"))
    print("x" if any(makes_x(cell, drivers) for cell in risky) else "defined")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
