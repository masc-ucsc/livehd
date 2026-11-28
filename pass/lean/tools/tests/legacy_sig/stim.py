#!/usr/bin/env python3
"""Stimulus files for legacy_sig_test.sh, from a design's _io.json (inputs, widths, ordinals, clocks).

  stim.py gen <io.json> <cycles> <seed> <outdir> [--reset NAME] [--rare NAME,NAME..]
      stim.txt (`stim v1`) and edges.txt (`edges v1`): every input that is not a clock gets a
      seeded random value on every cycle; NAME (--reset) is 1 on cycles 0-1 and on two cycles
      mid-run, else 0; each --rare input is 1 on one cycle in six. Every clock fires on cycles
      0-1; from cycle 2 each clock fires on its own with probability 3/4, so the clocks fire
      apart.
  stim.py extend <io.json> <stim> <cycles> <seed> <out> [--hold NAME=V,..]
      the stimulus <stim> for its own cycles, then seeded random values on the later cycles up
      to <cycles> (every input that is not a clock; a --hold input keeps V).
  stim.py invert <io.json> <stim> <cycle> <out>
      the negative control: <stim> with every input that is not a clock inverted (all its bits)
      at <cycle>.
"""
import json
import random
import sys


def ports(io_path):
    io = json.load(open(io_path))
    clocks = {c["name"] for c in io.get("clocks", [])}
    ins = sorted(io["inputs"], key=lambda p: p["ordinal"])
    return [p for p in ins if p["name"] not in clocks], len(io.get("clocks", []))


def read_stim(path):
    """{cycle: {ordinal: (width, value)}}; `in` lines (every cycle) are refused: none here writes them."""
    lines = open(path).read().split("\n")
    if lines[0].strip() != "stim v1":
        sys.exit(f"{path}: not a `stim v1` file")
    rows = {}
    for ln in lines[1:]:
        f = ln.split()
        if not f:
            continue
        if f[0] != "at" or f[2] != "in":
            sys.exit(f"{path}: unexpected line {ln!r}")
        rows.setdefault(int(f[1]), {})[int(f[3])] = (int(f[4]), int(f[5]))
    return rows


def write_stim(path, rows):
    with open(path, "w") as f:
        f.write("stim v1\n")
        for k in sorted(rows):
            for o in sorted(rows[k]):
                w, v = rows[k][o]
                if v:
                    f.write(f"at {k} in {o} {w} {v}\n")


def opt(args, name, default=""):
    return args[args.index(name) + 1] if name in args else default


def main():
    verb, args = sys.argv[1], sys.argv[2:]
    if verb == "gen":
        io, n, seed, out = args[0], int(args[1]), int(args[2]), args[3]
        reset = opt(args, "--reset")
        rare = set(filter(None, opt(args, "--rare").split(",")))
        ins, nclk = ports(io)
        rng = random.Random(seed)
        resets = {0, 1, n // 2, n // 2 + 7}
        rows = {}
        for k in range(n):
            row = {}
            for p in ins:
                name, w = p["name"], p["width"]
                if name == reset:
                    v = int(k in resets)
                elif name in rare:
                    v = int(rng.random() < 1 / 6)
                else:
                    v = rng.getrandbits(w)
                row[p["ordinal"]] = (w, v)
            rows[k] = row
        write_stim(f"{out}/stim.txt", rows)
        with open(f"{out}/edges.txt", "w") as f:
            f.write("edges v1\n")
            for k in range(n):
                b = [True] * nclk if k < 2 else [rng.random() < 0.75 for _ in range(nclk)]
                f.write(f"at {k} {' '.join('1' if x else '0' for x in b)}\n")
        print(f"{len(ins)} inputs, {nclk} clocks, {n} cycles")
    elif verb == "extend":
        io, src, n, seed, out = args[0], args[1], int(args[2]), int(args[3]), args[4]
        hold = dict(h.split("=") for h in filter(None, opt(args, "--hold").split(",")))
        ins, _ = ports(io)
        rows = read_stim(src)
        have = max(rows) + 1 if rows else 0
        rng = random.Random(seed)
        for k in range(have, n):
            rows[k] = {p["ordinal"]: (p["width"], int(hold[p["name"]]) if p["name"] in hold
                                      else rng.getrandbits(p["width"])) for p in ins}
        write_stim(out, rows)
        print(f"{have} cycles kept, {max(0, n - have)} added")
    elif verb == "invert":
        io, src, k, out = args[0], args[1], int(args[2]), args[3]
        ins, _ = ports(io)
        rows = read_stim(src)
        row = rows.setdefault(k, {})
        for p in ins:
            w = p["width"]
            v = row.get(p["ordinal"], (w, 0))[1]
            row[p["ordinal"]] = (w, v ^ ((1 << w) - 1))
        write_stim(out, rows)
        print(f"{len(ins)} inputs inverted at cycle {k}")
    else:
        sys.exit(f"unknown verb {verb}")


if __name__ == "__main__":
    main()
