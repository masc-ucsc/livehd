# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare wire length estimates of generated blocks against their placement.

Each block sits between registers, twice, in one design. After placement every net with two or more cells in exactly
one occurrence is measured (rectilinear tree over pin centers) against two estimates made before placement:
  packed   synth.wire_spread=none: 2/3 sqrt(fanout x endpoint footprint / utilization)
  color    synth.wire_spread=color, with each occurrence as one color
"""

import argparse
import collections
import csv
import math
from pathlib import Path
import re
import subprocess
import sys

IDENTITY = re.compile(r"(?:^|[./])_g_([^./]+)_r(\d+)_c(\d+)_(\d+)$")
STORAGE = re.compile(r"_mem\[(\d+)\]\[(\d+)\]$")


def block(kind, width):
    """A block between registers, instantiated twice with different neighbors."""
    if kind == "rf":
        body = f"""module blk(input clk, input [2:0] a,b,c, input [{width-1}:0] d, input we, output [{width-1}:0] y,z);
  reg [{width-1}:0] data [0:7];
  always @(posedge clk) if(we) data[a]<=d;
  assign y=data[b];
  assign z=data[c];
endmodule
"""
        ins, outs = [("a", 3), ("b", 3), ("c", 3), ("d", width), ("we", 1)], [("y", width), ("z", width)]
    elif kind == "logic":
        body = f"""module blk(input clk, input [{width-1}:0] a,b, input select, output [{width-1}:0] y);
  wire [{width-1}:0] rotated = {{a[{width-2}:0], a[{width-1}]}};
  assign y = select ? (a ^ b) : (rotated & b);
endmodule
"""
        ins, outs = [("a", width), ("b", width), ("select", 1)], [("y", width)]
    else:
        out = width+1 if kind == "add" else 2*width
        body = f"""module blk(input clk, input [{width-1}:0] a,b, output [{out-1}:0] y);
  assign y=a{'+' if kind == 'add' else '*'}b;
endmodule
"""
        ins, outs = [("a", width), ("b", width)], [("y", out)]
    ports, decl, sample, inst = [], [], [], []
    for u in "lr":
        conn = [".clk(clk)"]
        for name, bits in ins + outs:
            ports.append(f"{'input' if (name, bits) in ins else 'output reg'} [{bits-1}:0] {u}_{name}")
            decl.append(f"  {'reg' if (name, bits) in ins else 'wire'} [{bits-1}:0] {u}{name};")
            conn.append(f".{name}({u}{name})")
            left, right = (f"{u}{name}", f"{u}_{name}") if (name, bits) in ins else (f"{u}_{name}", f"{u}{name}")
            sample.append(f"    {left}<={right};")
        inst.append(f"  blk {u}({', '.join(conn)});")
    return "\n".join([body, f"module m(input clk, {', '.join(ports)});", *decl, "  always @(posedge clk) begin", *sample, "  end", *inst, "endmodule", ""])


def read_lef(files):
    """{master: (width, height, {pin: center})} in microns."""
    masters, name, pin = {}, None, None
    for path in files:
        for line in open(path):
            t = line.split()
            if not t:
                continue
            if t[0] == "MACRO":
                name, pin = t[1], None
                masters[name] = [0, 0, {}]
            elif name and t[0] == "SIZE":
                masters[name][0], masters[name][1] = float(t[1]), float(t[3])
            elif name and t[0] == "PIN":
                pin = t[1]
            elif name and t[0] == "OBS":
                pin = None
            elif name and pin and t[0] == "RECT" and pin not in masters[name][2]:
                x0, y0, x1, y1 = map(float, t[-5:-1])
                masters[name][2][pin] = ((x0+x1)/2, (y0+y1)/2)
            elif t[0] == "END" and len(t) > 1 and t[1] == name:
                name = None
    return masters


def read_def(path):
    """Component masters with origin, and the pins of every net."""
    text = path.read_text()
    dbu = float(re.search(r"UNITS DISTANCE MICRONS (\d+)", text).group(1))
    cells, nets = {}, {}
    body = text.split("\nCOMPONENTS", 1)[1].split("END COMPONENTS")[0]
    for name, master, x, y, orient in re.findall(r"- (\S+) (\S+)[^;]*?(?:PLACED|FIXED) \( (-?\d+) (-?\d+) \) (\w+)", body):
        cells[name.replace("\\", "")] = (master, float(x)/dbu, float(y)/dbu, orient)
    body = text.split("\nNETS", 1)[1].split("END NETS")[0]
    for item in body.split(";\n"):
        head = re.search(r"- (\S+)", item)
        if head:
            pins = re.findall(r"\( (\S+) (\S+) \)", item.split("+")[0])
            nets[head.group(1)] = [(a.replace("\\", ""), b) for a, b in pins]
    return cells, nets


def slot(name):
    leaf = re.split(r"[./](?=[^./]*$)", name)[-1]
    if found := IDENTITY.search(leaf):
        return int(found[2]), int(found[3])
    if found := STORAGE.search(name):
        return int(found[1]), int(found[2])+1
    return None


def occurrence(name):
    """The instance path that encloses a generated cell."""
    name = STORAGE.sub("", name)
    name = IDENTITY.sub("", name)
    return name.rstrip("./")


def tree(points):
    """Rectilinear Steiner length: exact to three pins, then the spanning tree less its usual 11% excess."""
    xs, ys = zip(*points)
    box = max(xs)-min(xs) + max(ys)-min(ys)
    if len(points) <= 3:
        return box
    far = [math.inf]*len(points)
    at, left, total = 0, set(range(1, len(points))), 0
    while left:
        for i in left:
            far[i] = min(far[i], abs(xs[i]-xs[at]) + abs(ys[i]-ys[at]))
        at = min(left, key=far.__getitem__)
        left.remove(at)
        total += far[at]
    return max(box, .89*total)


def color_length(fanout, cells, cell, utilization, inside):
    """color_wire_length of core/wire_estimate.hpp for a net without ports: in one color, or in two of this area together."""
    near = 2.6*fanout*math.sqrt(cell/utilization)
    spread = .045*fanout*(min(1, (fanout-1)/12) if inside else 1)*math.sqrt(cells/utilization)
    return min(near+spread, .75*math.sqrt(fanout*cells/utilization))


def measure(def_file, masters, utilization):
    cells, nets = read_def(def_file)
    area = {n: masters[cells[n][0]][0]*masters[cells[n][0]][1] for n in cells}
    design_area = sum(area.values())
    groups = collections.defaultdict(list)
    for name in cells:
        if slot(name):
            groups[occurrence(name)].append(name)
    owner = {n: g for g, members in groups.items() for n in members}
    sizes = {g: sum(area[n] for n in members) for g, members in groups.items()}
    rows = []
    for net, pins in nets.items():
        names = {a for a, _ in pins}
        if not names <= cells.keys() or any(p in ("CLK", "CK") for _, p in pins):
            continue
        inside = [n for n in names if n in owner]
        if len(inside) < 2 or len({owner[n] for n in inside}) != 1:
            continue
        placed = []
        for name, pin in pins:
            master, x, y, orient = cells[name]
            w, h, at = masters[master]
            px, py = at[pin]
            placed.append((x+(w-px if orient in ("S", "FN") else px), y+(h-py if orient in ("S", "FS") else py)))
        ends = sum(area[n] for n in names)
        fanout = len(pins)-1
        length = lambda a: 2/3*math.sqrt(fanout*a/utilization)
        roles = {IDENTITY.search(n)[1] if IDENTITY.search(n) else "mem" for n in inside}
        inner = len(inside) == len(names)
        size = sizes[owner[inside[0]]]
        color = color_length(fanout, size if inner else min(design_area, 2*size), design_area/len(cells), utilization, inner)
        rows.append(dict(net=net, fanout=fanout, actual=tree(placed), packed=length(ends), color=max(length(ends), color),
                         side=math.sqrt(ends/len(names)), inner=inner, roles="+".join(sorted(roles))))
    return rows


def quantiles(values):
    values = sorted(values)
    at = lambda q: values[min(len(values)-1, int(q*len(values)))]
    return at(.5), at(.9)/at(.1)


def report(label, rows, key):
    """Median ratio, p90/p10 spread and share within a factor of two, lengths offset by a tenth of a cell."""
    ratios = [(r[key]+.1*r["side"])/(r["actual"]+.1*r["side"]) for r in rows]
    median, wide = quantiles(ratios)
    near = sum(.5 <= v <= 2 for v in ratios)/len(ratios)
    log = [math.log(v) for v in ratios]
    sigma = math.sqrt(sum(v*v for v in log)/len(log) - (sum(log)/len(log))**2)
    total = sum(r[key] for r in rows)/sum(r["actual"] for r in rows)
    print(f"{label},{key},{len(rows)},{median:.2f},{wide:.2f},{100*near:.0f},{sigma:.2f},{total:.2f}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("liberty")
    parser.add_argument("lefs", help="technology and cell LEF files, comma separated")
    parser.add_argument("work", type=Path)
    parser.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    parser.add_argument("--node", default="auto")
    parser.add_argument("--blocks", nargs="+", default=["add8", "add16", "add32", "mul8", "mul16", "rf8", "rf32"])
    parser.add_argument("--utilization", type=float, default=.30)
    parser.add_argument("--wire-rc", help="layer RC file, for a LEF without characterized wires")
    parser.add_argument("--free", action="store_true", help="start from the ordinary placement seed")
    parser.add_argument("--set", action="append", default=[])
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    masters, pooled = read_lef(args.lefs.split(",")), []
    print("block,estimate,nets,median_ratio,p90_p10,within_x2_pct,sigma_log,total_ratio")
    for name in args.blocks:
        kind, width = re.fullmatch(r"([a-z]+)(\d+)", name).groups()
        work = args.work/name
        rtl, sdc = args.work/f"{name}.v", args.work/f"{name}.sdc"
        rtl.write_text(block(kind, int(width)))
        sdc.write_text("create_clock -name clk -period 1 [get_ports clk]\n")
        sets = {"synth.liberty": args.liberty, "synth.rcx_rules": "", "synth.lef": args.lefs, "synth.sdc": sdc, "synth.tech_node_nm": args.node,
                "synth.mapper": "bsyn", "synth.memory": "flops", "synth.covers": "false", "synth.backsynth.rounds": "0",
                "synth.ware.direct": "smallest", "synth.ware.seed": "false" if args.free else "true",
                "synth.place": "true", "synth.place.legalize": "true", "synth.place.utilization": args.utilization}
        if args.wire_rc:
            sets["synth.wire_rc"] = args.wire_rc
        sets.update(value.split("=", 1) for value in args.set)
        command = [args.lhd, "synth", str(rtl), "--top", "m", "--workdir", str(work), "--result-json", str(args.work/f"{name}.json")]
        for key, value in sets.items():
            command += ["--set", f"{key}={value}"]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            print(name, (result.stdout+result.stderr)[-1500:], file=sys.stderr)
            continue
        rows = measure(work/"synth/place/out.def", masters, args.utilization)
        for row in rows:
            row["block"] = name
        pooled += rows
        for key in ("packed", "color"):
            if rows:
                report(name, rows, key)
    if not pooled:
        sys.exit("no block was placed with nets inside it")
    for key in ("packed", "color"):
        report("all", pooled, key)
    for low, high in ((1, 1), (2, 3), (4, 7), (8, 15), (16, 31), (32, math.inf)):
        bucket = [r for r in pooled if low <= r["fanout"] <= high]
        for key in ("packed", "color"):
            if len(bucket) > 3:
                report(f"fanout{low}+", bucket, key)
    with open(args.work/"nets.csv", "w", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=list(pooled[0]))
        writer.writeheader()
        writer.writerows(pooled)


if __name__ == "__main__":
    main()
