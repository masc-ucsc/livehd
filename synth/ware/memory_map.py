#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Build a standalone, zoomable map of generated memories from a LiveHD DEF."""
import argparse
from array import array
import base64
from collections import defaultdict
import csv
import json
from pathlib import Path
import re
import sys
import zlib

from wire_fit import IDENTITY, read_lef

STORAGE = re.compile(r"(?:^|[./])_mem\[\d+\]\[\d+\]$")
COMPONENT = re.compile(r"- (\S+) (\S+).*?\+ (?:PLACED|FIXED|COVER) \( (-?\d+) (-?\d+) \) (\w+)")
ROLES = ("Other cells", "Storage", "Read logic", "Write / hold", "Decode / input", "SRAM macros")


def components(path):
    """Stream just the LiveHD component section. Keep coordinates in DEF units."""
    active = False
    with path.open() as f:
        for line in f:
            if line.startswith("UNITS DISTANCE MICRONS "):
                units = int(line.split()[3])
            elif line.startswith("DIEAREA "):
                die = list(map(int, re.findall(r"-?\d+", line)))
                if len(die) != 4:
                    raise ValueError("expected rectangular DIEAREA")
            elif line.startswith("COMPONENTS "):
                active = True
                count = int(line.split()[1])
                yield units, die
            elif line.startswith("END COMPONENTS"):
                if count:
                    raise ValueError("component count mismatch")
                return
            elif active and line.strip():
                m = COMPONENT.match(line.strip())
                if not m:
                    raise ValueError(f"expected a placed LiveHD component: {line[:120]}")
                name, master, x, y, orient = m.groups()
                yield name.replace("\\", ""), master, int(x), int(y), orient
                count -= 1
    raise ValueError("missing END COMPONENTS")


def memory(name):
    if m := STORAGE.search(name):
        return name[:m.start()], 1
    if m := IDENTITY.search(name):
        role = m[1]
        if re.fullmatch("rd[0-9]+", role):
            return name[:m.start()], 2
        if role in ("hold", "dec", "input"):
            return name[:m.start()], 3 if role == "hold" else 4
    return None, 0


def collect(path, masters):
    # Arithmetic also has input buffers. Require memory-specific logic in
    # the very same occurrence before attributing any buffers or state.
    source = components(path)
    units, die = next(source)
    banks = set()
    for name, *_ in source:
        owner, role = memory(name)
        if role in (2, 3) or (role == 4 and IDENTITY.search(name)[1] == "dec"):
            banks.add(owner)
    grouped = defaultdict(lambda: array("i"))
    source = components(path)
    next(source)
    for name, master, x, y, orient in source:
        w, h, _ = masters[master]
        if orient in ("W", "E", "FW", "FE"):
            w, h = h, w
        owner, role = memory(name)
        if master.startswith("cgen_memory_"):
            owner, role = name, 5
        elif not role or owner not in banks:
            owner, role = "", 0
        grouped[(role, owner)].extend((x, y, round(w * units), round(h * units)))
    return units, die, grouped


def report(path, lefs, target, title, stage):
    units, die, grouped = collect(path, read_lef(lefs))
    cells = array("i")
    groups = []
    banks = defaultdict(lambda: [0] * 4 + [0.])
    bounds = {}
    for (role, name), data in sorted(grouped.items()):
        area = sum(w*h for w, h in zip(data[2::4], data[3::4])) / units**2
        count = len(data) // 4
        groups.append(dict(role=role, name=name, start=len(cells), count=count, area=area))
        if 0 < role < 5:
            banks[name][role-1] = count
            banks[name][4] += area
            box = bounds.setdefault(name, [die[2], die[3], die[0], die[1]])
            for i in range(0, len(data), 4):
                x, y, w, h = data[i:i + 4]
                box[0], box[1] = min(box[0], x), min(box[1], y)
                box[2], box[3] = max(box[2], x+w), max(box[3], y+h)
        cells.extend(data)
    if cells.itemsize != 4:
        raise ValueError("expected 32-bit ints")
    if sys.byteorder != "little":
        cells.byteswap()
    data = dict(units=units, die=die, groups=groups, roles=ROLES, title=title, stage=stage,
                packed=base64.b64encode(zlib.compress(cells, 5)).decode("ascii"))
    template = Path(__file__).with_name("memory_map.html").read_text()
    target.write_text(template.replace("/*DATA*/", json.dumps(data).replace("<", r"\u003c")))
    with target.with_suffix(".csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["instance", "storage", "read", "write_hold", "decode_input", "cell_area_um2",
                         "left_um", "bottom_um", "right_um", "top_um"])
        for name, counts in sorted(banks.items(), key=lambda pair: -pair[1][-1]):
            writer.writerow([name, *counts[:4], round(counts[4], 6), *(v/units for v in bounds[name])])
    print(len(banks), "generated memories")
    for i, role in enumerate(ROLES):
        group = [g for g in groups if g["role"] == i]
        print(role, sum(g["count"] for g in group), round(sum(g["area"] for g in group), 2), "µm²")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("placement", type=Path)
    parser.add_argument("--lef", nargs="+", required=True, help="cell and generated SRAM LEFs")
    parser.add_argument("--title", default="Memory placement")
    parser.add_argument("--stage", default="LiveHD placement")
    parser.add_argument("--out", type=Path, required=True, help="output HTML, with a CSV beside it")
    args = parser.parse_args()
    report(args.placement, args.lef, args.out, args.title, args.stage)
