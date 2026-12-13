#!/usr/bin/env python3
"""commit_diff64.py: compare lift_run64's commit log with sail_riscv_sim's trace on one RV64 program (LIFT G5c).

    commit_diff64.py --lift LIFT.log --sail SAIL.trace [--name NAME]

LIFT.log is `lift_run64 <elf> log:commits:LIFT.log` (formats/commit_log.md, "RV64"). SAIL.trace is sail_riscv_sim's
trace (`--config Sail/intake/configs/rv64imac_lift.json --trace-instr --trace-reg --trace-mem`), turned here into
the same commits: the instructions that retired (an instruction followed by "trapping from" did not), each with its
register write, its CSR writes and its memory accesses. A fetch access fault is a step with no instruction line, so
its "trapping from" does not drop the instruction before it.

Each log becomes a list of commits (privilege, pc, instruction word, set of items), an item being ('x', reg, value),
('c', csr, value), ('ld', addr) or ('st', addr, value, bytes). LIFT's exception and interrupt lines are dropped
(Sail's trace shows a trapped instruction and then "trapping from", which is dropped too). The lists are compared
position by position; no normalization applies (Sail's C emulator and LIFT tick the same clock and hold the same
CSRs). Prints each difference (at most 20), then `SAME <name> lift~sail (<n> commits)` or `DIFF <name> ...`.
Exit 0 when the logs are the same.
"""
import argparse
import re
import sys

LIFT_RE = re.compile(r"^core\s+\d+:\s+(\d)\s+0x([0-9a-fA-F]+)\s+\(0x([0-9a-fA-F]+)\)(.*)$")
SAIL_INSN = re.compile(r"^\[\d+\]\s+\[(\w)\]:\s+0x([0-9A-Fa-f]+)\s+\(0x([0-9A-Fa-f]+)\)")
SAIL_X = re.compile(r"^x(\d+) <- 0x([0-9A-Fa-f]+)")
SAIL_CSR_W = re.compile(r"^CSR \S+ \(0x([0-9A-Fa-f]+)\) <- 0x([0-9A-Fa-f]+)")
SAIL_MEM_W = re.compile(r"^mem\[W,0x([0-9A-Fa-f]+)\] <- 0x([0-9A-Fa-f]+)")
SAIL_MEM_R = re.compile(r"^mem\[R,0x([0-9A-Fa-f]+)\] -> 0x([0-9A-Fa-f]+)")
SAIL_MEM_RW = re.compile(r"^mem\[RW,0x([0-9A-Fa-f]+)\] -> 0x([0-9A-Fa-f]+)")
PRIV = {"M": 3, "S": 1, "U": 0}


def parse_items(rest):
    toks = rest.split()
    items = set()
    i = 0
    while i < len(toks):
        t = toks[i]
        if t == "mem":
            addr = int(toks[i + 1], 16)
            if i + 2 < len(toks) and toks[i + 2].startswith("0x"):
                v = toks[i + 2]
                items.add(("st", addr, int(v, 16), (len(v) - 2) // 2))
                i += 3
            else:
                items.add(("ld", addr))
                i += 2
        elif re.match(r"^x\d+$", t):
            items.add(("x", int(t[1:]), int(toks[i + 1], 16)))
            i += 2
        elif re.match(r"^c\d+_", t):
            items.add(("c", int(t[1:].split("_")[0]), int(toks[i + 1], 16)))
            i += 2
        elif t in ("exception", "interrupt"):
            return None
        else:
            raise ValueError(f"cannot parse item {t!r} in {rest!r}")
    return items


def parse_lift(path):
    out = []
    for line in open(path, errors="replace"):
        m = LIFT_RE.match(line.rstrip("\n"))
        if not m:
            continue  # an interrupt line has no instruction word
        items = parse_items(m.group(4))
        if items is None:
            continue
        out.append((int(m.group(1)), int(m.group(2), 16), int(m.group(3), 16), items))
    return out


def parse_sail(path):
    out = []
    cur = None
    trapped = False
    fetch_trap = False

    def flush():
        if cur is not None and not trapped:
            out.append(cur)
    for line in open(path, errors="replace"):
        line = line.rstrip("\n")
        m = SAIL_INSN.match(line)
        if m:
            flush()
            cur = (PRIV[m.group(1)], int(m.group(2), 16), int(m.group(3), 16), set())
            trapped = False
            fetch_trap = False
            continue
        if cur is None:
            continue
        if line.startswith("trapping from"):
            # a fetch access fault is a step of its own (no instruction line): the instruction before it retired
            if not line.endswith("fetch-access-fault"):
                trapped = True
            else:
                fetch_trap = True  # the CSR writes that follow are the trap's
            continue
        if trapped or fetch_trap:
            continue
        if (m := SAIL_X.match(line)):
            if int(m.group(1)) != 0:
                cur[3].add(("x", int(m.group(1)), int(m.group(2), 16)))
        elif (m := SAIL_CSR_W.match(line)):
            cur[3].add(("c", int(m.group(1), 16), int(m.group(2), 16)))
        elif (m := SAIL_MEM_W.match(line)):
            v = m.group(2)
            cur[3].add(("st", int(m.group(1), 16), int(v, 16), len(v) // 2))
        elif (m := SAIL_MEM_R.match(line)) or (m := SAIL_MEM_RW.match(line)):
            cur[3].add(("ld", int(m.group(1), 16)))
    flush()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lift", required=True)
    ap.add_argument("--sail", required=True)
    ap.add_argument("--name", default="")
    a = ap.parse_args()
    lift = parse_lift(a.lift)
    sail = parse_sail(a.sail)
    diffs = []
    for k in range(max(len(lift), len(sail))):
        x = lift[k] if k < len(lift) else None
        y = sail[k] if k < len(sail) else None
        if x != y:
            diffs.append((k, x, y))
    for k, x, y in diffs[:20]:
        def show(c):
            if c is None:
                return "(none)"
            p, pc, w, items = c
            return f"priv={p} pc={pc:#x} insn={w:#x} {sorted(items)}"
        print(f"  commit {k}: lift {show(x)}\n             sail {show(y)}")
    tag = "SAME" if not diffs else "DIFF"
    print(f"{tag} {a.name} lift~sail ({len(lift)} lift commits, {len(sail)} sail commits, {len(diffs)} differences)")
    return 0 if not diffs else 1


if __name__ == "__main__":
    sys.exit(main())
