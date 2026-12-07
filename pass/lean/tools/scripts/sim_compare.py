#!/usr/bin/env python3
"""A native run (`lhd sim`) and a Lean run (`cert_run`) of one design, cycle by cycle
(sim/formats/vcd.md, sim/formats/trace.md).

    sim_compare.py stim <native.vcd> <top>_io.json
        The inputs of an `lhd sim` VCD as `stim v1` for `cert_run stim:<file>`, on stdout:
        `at <k> in <ordinal> <width> <value>` for each input that is not 0 in cycle k (the line
        `cert_run trace:` writes in `inputs.stim`), ordinals and widths from the certificate's
        `_io.json` inputs, matched by name. Clocks (`_io.json` `clocks`) and `free_value` inputs
        are left out; an `_io.json` input the VCD lacks, or declares with another width, is
        refused. One VCD holds one instance (`lhd sim` writes one per instance).

    sim_compare.py diff <native> <lean> [--io <top>_io.json] [--signals a,b,...]
        <native>: an `lhd sim` VCD, or `TRACE <k> name=value ...` lines (`lnast_llvm_run`'s output,
        or `lhd sim`'s output with a testbench's `puts:TRACE` lines). <lean>: a `cert_run vcd:`
        VCD, or `STEP <k> <values>` lines (`steps.trace`; their names are the `_io.json` outputs,
        so `--io` is needed). Variables match by name: both VCDs name state by `lhd sim`'s names
        (vcd.md; the outer scope is dropped), and ports have one name in both flows. Values compare
        at their width. Records at the same instant compare cycle by cycle; a `STEP` trace is
        before the edge and the native records after it, so `STEP k+1` is compared with native
        cycle k, outputs only (trace.md: exact for an output that reads no input in the same
        cycle, or when the inputs did not change). `--signals` compares only the names given.

Prints `same: ...` (the cycles, the variables compared, the names on one side only) and exits 0,
or the first difference (`DIFFER: cycle <k> <name>: native <v> lean <v>`) and exits 1. Exits 2 on a
usage or format error, or when no cycle or variable is common to both.
"""
import json
import re
import sys


class Fail(Exception):
    pass


def vcd_header(path):
    """The variables of a VCD: [(name, width, id)] in declaration order, the outer scope dropped,
    a second variable of one name keyed `<name>@2`; and the lines after `$enddefinitions`."""
    try:
        lines = open(path, errors="replace").read().split("\n")
    except OSError as e:
        raise Fail(f"{path}: {e.strerror}")
    scope, out, seen = [], [], {}
    for i, line in enumerate(lines):
        f = line.split()
        if not f:
            continue
        if f[0] == "$enddefinitions":
            return out, lines[i + 1:]
        if f[0] == "$scope" and len(f) >= 3:
            scope.append(f[2])
        elif f[0] == "$upscope":
            if not scope:
                raise Fail(f"{path}:{i + 1}: $upscope with no open scope")
            scope.pop()
        elif f[0] == "$var":
            if len(f) < 6 or not f[2].isdigit():
                raise Fail(f"{path}:{i + 1}: malformed $var line")
            name = ".".join(scope[1:] + [f[4].split("[")[0]])
            seen[name] = seen.get(name, 0) + 1
            out.append((name if seen[name] == 1 else f"{name}@{seen[name]}", int(f[2]), f[3]))
    raise Fail(f"{path}: not a VCD (no $enddefinitions)")


def vcd_samples(path, body, ids):
    """(cycle, values) for each time `#10k`, the values after every change at that time; a value
    with an x or z bit is None."""
    cur, time = {}, None
    for n, line in enumerate(body):
        line = line.strip()
        if not line or line.startswith("$"):
            continue
        if line[0] == "#":
            if time is not None and time % 10 == 0:
                yield time // 10, cur
            try:
                time = int(line[1:])
            except ValueError:
                raise Fail(f"{path}: bad time {line!r}")
            continue
        if line[0] in "bB":
            parts = line[1:].split()
            if len(parts) != 2:
                raise Fail(f"{path}: bad value line {line!r}")
            bits, ident = parts
        elif line[0] in "01xXzZ":
            bits, ident = line[0], line[1:]
        else:
            continue  # real values and the like: no writer here emits them
        if ident not in ids:
            raise Fail(f"{path}: value for an undeclared id {ident!r}")
        val = None if re.search("[xXzZ]", bits) else int(bits, 2)
        for name in ids[ident]:
            cur[name] = val
    if time is not None and time % 10 == 0:
        yield time // 10, cur


class Record:
    """One run: its kind (`vcd`, `TRACE`, `STEP`), its instant (`after` or `before` the edge),
    each name's width when known, and its samples."""

    def __init__(self, kind, instant, widths, samples):
        self.kind, self.instant, self.widths, self.samples = kind, instant, widths, samples


def read_vcd(path):
    decl, body = vcd_header(path)
    ids = {}
    for name, _, ident in decl:
        ids.setdefault(ident, []).append(name)
    return Record("vcd", "after", {n: w for n, w, _ in decl}, vcd_samples(path, body, ids))


def trace_lines(path, word):
    try:
        text = open(path, errors="replace").read()
    except OSError as e:
        raise Fail(f"{path}: {e.strerror}")
    for line in text.split("\n"):
        at = line.find(word + " ")
        if at < 0 or (at > 0 and line[at - 1] not in " \t:"):
            continue
        f = line[at:].split()
        if len(f) >= 2 and f[1].isdigit():
            yield int(f[1]), f[2:]


def read_native_trace(path):
    def samples():
        last = -1
        for k, fields in trace_lines(path, "TRACE"):
            if k <= last:
                raise Fail(f"{path}: TRACE {k} after TRACE {last}")
            last = k
            vals = {}
            for fv in fields:
                name, eq, v = fv.partition("=")
                if not eq or not re.fullmatch(r"-?\d+", v):
                    raise Fail(f"{path}: TRACE {k}: bad field {fv!r}")
                vals[name] = int(v)
            yield k, vals
    return Record("TRACE", "after", {}, samples())


def read_steps(path, io):
    if io is None:
        raise Fail("a STEP trace needs --io <top>_io.json (its values are by output ordinal)")
    outs = sorted(io.get("outputs", []), key=lambda o: o["ordinal"])
    names = [o["name"] for o in outs]

    def samples():
        last = -1
        for k, fields in trace_lines(path, "STEP"):
            if k <= last:
                raise Fail(f"{path}: STEP {k} after STEP {last}")
            last = k
            if len(fields) != len(names) or not all(v.isdigit() for v in fields):
                raise Fail(f"{path}: STEP {k}: {len(fields)} values, the _io.json has {len(names)} outputs")
            yield k, dict(zip(names, map(int, fields)))
    return Record("STEP", "before", {o["name"]: o["width"] for o in outs}, samples())


def read_any(path, io, side):
    try:
        with open(path, errors="replace") as fh:
            head = fh.read(4096)
    except OSError as e:
        raise Fail(f"{path}: {e.strerror}")
    if head.lstrip().startswith("$"):
        return read_vcd(path)
    if side == "native":
        return read_native_trace(path)
    return read_steps(path, io)


def load_io(path):
    try:
        return json.load(open(path))
    except (OSError, ValueError) as e:
        raise Fail(f"{path}: {e}")


def show(v):
    return "x" if v is None else str(v)


def diff(args):
    io, signals, pos = None, None, []
    it = iter(args)
    for a in it:
        if a == "--io":
            io = load_io(next(it, ""))
        elif a == "--signals":
            signals = [s for s in next(it, "").split(",") if s]
        else:
            pos.append(a)
    if len(pos) != 2:
        raise Fail("usage: sim_compare.py diff <native> <lean> [--io <top>_io.json] [--signals a,b]")
    nat, lean = read_any(pos[0], io, "native"), read_any(pos[1], io, "lean")
    if nat.instant != "after":
        raise Fail("the native record must be after the edge")
    shift = 1 if lean.instant == "before" else 0
    inputs = {p["name"] for p in (io or {}).get("inputs", [])}
    width = dict(nat.widths)
    for n, w in lean.widths.items():
        if n in width and width[n] != w:
            print(f"DIFFER: {n} is declared {width[n]} bits wide in the native {nat.kind} and {w} in the lean {lean.kind}")
            return 1
        width[n] = w

    def norm(v, n):
        return v if v is None or n not in width else v % (1 << max(width[n], 1))

    ns, ls = iter(nat.samples), iter(lean.samples)
    a, b = next(ns, None), next(ls, None)
    common = None
    cycles = []
    while a is not None and b is not None:
        ka, kb = a[0], b[0] - shift
        if ka < kb:
            a = next(ns, None)
            continue
        if kb < ka:
            b = next(ls, None)
            continue
        if common is None:
            # names are fixed by the first samples (a VCD's first sample holds every variable)
            na, nb = set(a[1]), set(b[1])
            common = sorted(na & nb)
            if signals is not None:
                missing = [s for s in signals if s not in common]
                if missing:
                    raise Fail(f"--signals: not on both sides: {', '.join(missing)}")
                common = [s for s in common if s in signals]
            only_n, only_l = sorted(na - nb), sorted(nb - na)
            if not common:
                raise Fail(f"no variable is in both records (native {len(na)}, lean {len(nb)})")
        for n in common:
            va, vb = norm(a[1].get(n), n), norm(b[1].get(n), n)
            if va != vb:
                print(f"DIFFER: cycle {ka} {n}: native {show(va)} lean {show(vb)}"
                      + (f" (STEP {kb + shift})" if shift else ""))
                print(f"agreed before it: {len(cycles)} cycles")
                if shift:
                    note = ("note: STEP lines are before the edge and the native record after it, so STEP k+1 is "
                            "compared with native cycle k: exact for an output that reads no input in the same "
                            "cycle, or when the inputs did not change (sim/formats/trace.md); compare cert_run's "
                            "VCD (after the edge) for the others")
                    if nat.kind == "vcd" and inputs:
                        now = {i: a[1].get(i) for i in inputs}
                        nxt = next(ns, None)
                        if nxt is not None and nxt[0] == ka + 1:
                            moved = sorted(i for i in inputs if nxt[1].get(i) != now[i])
                            note += (f"; inputs that changed between cycles {ka} and {ka + 1}: {', '.join(moved)}"
                                     if moved else f"; no input changed between cycles {ka} and {ka + 1}")
                    print(note)
                return 1
        cycles.append(ka)
        a, b = next(ns, None), next(ls, None)
    if not cycles:
        raise Fail("no cycle is in both records")
    when = (f"native {cycles[0]}..{cycles[-1]} against STEP {cycles[0] + 1}..{cycles[-1] + 1}, STEP k+1 "
            "against native k" if shift else f"{cycles[0]}..{cycles[-1]}, after the edge")
    print(f"same: {len(cycles)} cycles ({when}), {len(common)} variables: {' '.join(common)}")
    for side, names in (("native", only_n), ("lean", only_l)):
        if names:
            print(f"only {side}: {len(names)}: {' '.join(names[:20])}{' ...' if len(names) > 20 else ''}")
    return 0


def stim(args):
    if len(args) != 2:
        raise Fail("usage: sim_compare.py stim <native.vcd> <top>_io.json")
    path, io = args[0], load_io(args[1])
    clocks = {c["name"] for c in io.get("clocks", [])}
    want = [p for p in sorted(io.get("inputs", []), key=lambda p: p["ordinal"])
            if p["name"] not in clocks and not p.get("free_value", False)]
    rec = read_vcd(path)
    for p in want:
        if p["name"] not in rec.widths:
            raise Fail(f"{path}: no input {p['name']} (the _io.json's input ordinal {p['ordinal']})")
        if rec.widths[p["name"]] != p["width"]:
            raise Fail(f"{path}: input {p['name']} is {rec.widths[p['name']]} bits wide, the _io.json says {p['width']}")
    out = ["stim v1", f"# the inputs of {path.rsplit('/', 1)[-1]} (sim_compare.py stim)"]
    cycles = 0
    for k, vals in rec.samples:
        cycles += 1
        for p in want:
            v = vals.get(p["name"])
            if v is None:
                raise Fail(f"{path}: cycle {k}: input {p['name']} is unknown")
            if v != 0:
                out.append(f"at {k} in {p['ordinal']} {p['width']} {v}")
    if cycles == 0:
        raise Fail(f"{path}: no cycle")
    sys.stdout.write("\n".join(out) + "\n")
    print(f"stim: {cycles} cycles, {len(want)} inputs", file=sys.stderr)
    return 0


def main(argv):
    try:
        if len(argv) >= 1 and argv[0] == "stim":
            return stim(argv[1:])
        if len(argv) >= 1 and argv[0] == "diff":
            return diff(argv[1:])
        raise Fail(__doc__.strip().split("\n\n")[0] + "\nusage: sim_compare.py stim|diff ... (see the header)")
    except Fail as e:
        print(f"sim_compare: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
