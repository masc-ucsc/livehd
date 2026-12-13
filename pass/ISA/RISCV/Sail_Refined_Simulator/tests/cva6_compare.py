#!/usr/bin/env python3
"""cva6_compare.py: compare a core's RVFI commit trace (CVA6) with lift_run64's commit log, commit by commit (LIFT G5c).

    cva6_compare.py --lift LIFT.log --rvfi RVFI.txt [--name NAME] [--json OUT.json]

LIFT.log is `lift_run64 <elf> log:commits:LIFT.log` (formats/commit_log.md, "RV64": a line per retired instruction,
per exception and per interrupt). RVFI.txt is the trace of `tests/cva6/` (one line per RVFI commit port with `valid`
or `trap` set: `order=… valid=… trap=… cause=… mode=… pc=… insn=… rd=… rd_wdata=… mem_addr=… mem_rmask=…
mem_wmask=… mem_wdata=…`), ordered here by `order` (CVA6 commits up to two instructions per cycle; its tracer
writes port 0 first).

Each side becomes a list of events: a retired instruction (privilege, pc, instruction, register write, load address,
store address and data), an exception (pc, cause) or an interrupt (cause). The core's events before the program's
entry (its boot ROM) are dropped. The lists are compared in order. A difference is put in a class:

- `counter`: a read of a counter CSR (cycle, time, instret, mcycle, minstret): the core counts its own cycles and
  time; LIFT, as Sail's model, ticks `mcycle` and `mtime` once every two instructions. Not compared; the register is
  tainted, and a later value computed from a tainted register is not compared either.
- `profile_misa`, `profile_id_csr`: a read of `misa` or of the machine information CSRs (the core's configuration,
  RV64IMAFDC with S and U, and its ids, against the stage-1 configuration's); tainted as above.
- `profile_csr`: a CSR instruction that LIFT finds illegal (exception 2) and the core commits, or the converse: a
  CSR that one configuration has and the other has not (the core's S-mode CSRs such as `satp` and `medeleg`, its PMP
  CSRs; LIFT's `tselect`, which a core without triggers lacks). riscv-tests probe such CSRs with a trap handler that
  goes on at the next instruction, so the runs meet again there. The register the instruction writes is tainted.
- `profile_csr_value`: a CSR read whose value differs (a field the core's configuration has, such as `mstatus`'s
  S and U fields); tainted as above.
- `profile_priv`: the event's privilege differs (the core runs the program in User mode, which stage 1's
  configuration does not have: there MRET with `mstatus.MPP` = 0 stays in Machine mode), and so an ECALL's cause
  (8 against 11). Counted once per event.
- `profile_priv_path`: after such an ECALL, the handler tests the cause and reaches the same code by a path of
  another length; the comparison goes on at the first pc both runs reach (within 16 events).
- `end_of_test`: the core's harness ends a run at the first write of `tohost` (bit 0 set), Sail's HTIF and so LIFT
  at the write of its high half: LIFT's last one or two events have no counterpart.
- `rvfi_lrsc`: CVA6's RVFI reports LR and SC as stores (`mem_wmask` set, no `mem_rmask`), a failed SC too; their
  memory items are not compared (the register results are).
- `rvfi_amo_load`: CVA6's RVFI reports no load for an AMO; the AMO's store and register result are compared.

Any other difference ends the comparison of the program (the two runs may follow other paths after it) and is
reported as `first_divergence` with both events; the caller classifies it (a LIFT bug, a core deviation, or out of
stage 1's scope). Prints one summary line: `SAME <name> events=<n> …` or `DIFF <name> compared=<k>/<n> …`, with
the class counts; with --json, writes the details. Exit 0 on SAME.
"""
import argparse
import json
import re
import sys

COUNTERS = {0xC00, 0xC01, 0xC02, 0xB00, 0xB02}
ID_CSRS = {0xF11, 0xF12, 0xF13, 0xF14, 0xF15}
MISA = 0x301

LIFT_RE = re.compile(r"^core\s+\d+:\s+(\d)\s+0x([0-9a-fA-F]+)\s+(?:\(0x([0-9a-fA-F]+)\))?(.*)$")


def parse_lift(path):
    out = []
    for line in open(path, errors="replace"):
        m = LIFT_RE.match(line.rstrip("\n"))
        if not m:
            continue
        priv, pc, insn, rest = int(m.group(1)), int(m.group(2), 16), m.group(3), m.group(4).split()
        if rest and rest[0] == "interrupt":
            out.append(dict(kind="interrupt", priv=priv, pc=pc, cause=int(rest[1])))
            continue
        if rest and rest[0] == "exception":
            out.append(dict(kind="exception", priv=priv, pc=pc, insn=int(insn, 16) if insn else None,
                            cause=int(rest[1])))
            continue
        ev = dict(kind="commit", priv=priv, pc=pc, insn=int(insn, 16), rd=None, ld=None, st=None)
        i = 0
        while i < len(rest):
            t = rest[i]
            if t == "mem":
                addr = int(rest[i + 1], 16)
                if i + 2 < len(rest) and rest[i + 2].startswith("0x"):
                    v = rest[i + 2]
                    ev["st"] = (addr, int(v, 16), (len(v) - 2) // 2)
                    i += 3
                else:
                    ev["ld"] = addr
                    i += 2
            elif re.match(r"^x\d+$", t):
                ev["rd"] = (int(t[1:]), int(rest[i + 1], 16))
                i += 2
            elif re.match(r"^c\d+_", t):
                i += 2  # CSR writes: the core's trace does not report them
            else:
                raise ValueError(f"cannot parse {t!r} in {line!r}")
        out.append(ev)
    return out


def parse_rvfi(path):
    rows = []
    for line in open(path, errors="replace"):
        if not line.startswith("order="):
            continue
        f = dict(kv.split("=", 1) for kv in line.split())
        rows.append(f)
    rows.sort(key=lambda f: int(f["order"]))
    out = []
    for f in rows:
        valid, trap = f["valid"] == "1", f["trap"] == "1"
        cause = int(f["cause"], 16)
        pc = int(f["pc"], 16)
        insn = int(f["insn"], 16)
        if insn & 3 != 3:
            insn &= 0xFFFF
        priv = int(f["mode"])
        if trap and (cause >> 63 or cause >> 31 & 1):
            out.append(dict(kind="interrupt", priv=priv, pc=pc, cause=cause & 0x7FFFFFFF))
            continue
        if trap:
            out.append(dict(kind="exception", priv=priv, pc=pc, insn=insn, cause=cause))
            continue
        if not valid:
            continue
        rd = int(f["rd"])
        ev = dict(kind="commit", priv=priv, pc=pc, insn=insn, rd=(rd, int(f["rd_wdata"], 16)) if rd else None,
                  ld=None, st=None)
        addr = int(f["mem_addr"], 16)
        rmask, wmask = int(f["mem_rmask"], 16), int(f["mem_wmask"], 16)
        if wmask:
            n = bin(wmask).count("1")
            ev["st"] = (addr, int(f["mem_wdata"], 16) % (1 << (8 * n)), n)
        elif rmask:
            ev["ld"] = addr
        out.append(ev)
    return out


def csr_read(insn):
    """The CSR an instruction reads (a CSR instruction with a destination), or None."""
    if insn & 0x7F == 0x73 and (insn >> 12) & 7 != 0 and (insn >> 7) & 31 != 0:
        return insn >> 20
    return None


def sources(insn):
    """The source registers an RV64 instruction word reads (for the taint), conservatively."""
    if insn & 3 != 3:
        h = insn
        rd, rs2 = (h >> 7) & 31, (h >> 2) & 31
        rc1, rc2 = 8 + ((h >> 7) & 7), 8 + ((h >> 2) & 7)
        return {rd, rs2, rc1, rc2, 2}
    op = insn & 0x7F
    rs1, rs2 = (insn >> 15) & 31, (insn >> 20) & 31
    if op in (0x33, 0x3B, 0x23, 0x63, 0x2F):
        return {rs1, rs2}
    if op in (0x13, 0x1B, 0x03, 0x67):
        return {rs1}
    if op == 0x73 and ((insn >> 12) & 7) in (1, 2, 3):
        return {rs1}
    return set()


def is_lrsc(insn):
    return insn & 0x7F == 0x2F and (insn >> 27) in (0b00010, 0b00011)


def is_amo(insn):
    return insn & 0x7F == 0x2F and (insn >> 27) not in (0b00010, 0b00011)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lift", required=True)
    ap.add_argument("--rvfi", required=True)
    ap.add_argument("--name", default="")
    ap.add_argument("--json")
    a = ap.parse_args()
    lift = parse_lift(a.lift)
    core = parse_rvfi(a.rvfi)
    if lift:
        entry = lift[0]["pc"]
        k = next((i for i, e in enumerate(core) if e["pc"] == entry), 0)
        boot = k
        core = core[k:]
    else:
        boot = 0
    classes = {}
    tainted = set()
    first = None
    n = 0

    def note(c):
        classes[c] = classes.get(c, 0) + 1
    i = j = 0
    resync = 0
    while i < len(lift) and j < len(core):
        x, y = lift[i], core[j]
        resync = max(0, resync - 1)
        # a CSR one configuration has and the other has not (illegal on one side, committed on the other): the side
        # that trapped goes on at its handler's target; the other runs the probe's block up to that pc
        if {x["kind"], y["kind"]} == {"exception", "commit"} and x["pc"] == y["pc"] and x.get("insn") == y.get("insn") \
                and x["insn"] is not None and x["insn"] & 0x7F == 0x73 and (x["insn"] >> 12) & 3 != 0 \
                and (x if x["kind"] == "exception" else y)["cause"] == 2:
            note("profile_csr")
            tainted.add((x["insn"] >> 7) & 31)
            i, j, n = i + 1, j + 1, n + 1
            trap_side, run_side = (lift, core) if x["kind"] == "exception" else (core, lift)
            ti, ri = (i, j) if x["kind"] == "exception" else (j, i)
            if ti < len(trap_side):
                target = trap_side[ti]["pc"]
                k = ri
                while k < len(run_side) and k - ri < 32 and run_side[k]["pc"] != target:
                    ev = run_side[k]
                    if ev["kind"] == "commit" and ev["rd"]:
                        tainted.add(ev["rd"][0])
                    k += 1
                if k < len(run_side) and run_side[k]["pc"] == target:
                    if k > ri:
                        note("profile_csr_block")
                    ri = k
            i, j = (ti, ri) if x["kind"] == "exception" else (ri, ti)
            continue
        # the privilege: the core runs a program in User mode where stage 1's configuration (no U) stays in Machine
        # mode (an MRET with mstatus.MPP = 0 enters User mode on the core; LIFT's MPP is legalized to Machine)
        if x["priv"] != y["priv"] and (x["kind"], x["pc"]) == (y["kind"], y["pc"]):
            note("profile_priv")
        ecalls = {8, 9, 11}
        if x["kind"] == y["kind"] == "exception" and x["pc"] == y["pc"] and x["cause"] != y["cause"] \
                and {x["cause"], y["cause"]} <= ecalls:
            # an ECALL from User mode on the core, from Machine mode in LIFT: the handler tests the cause and
            # reaches the same code by another path; skip to the first pc both reach (within 16 events)
            note("profile_priv")
            i, j, n = i + 1, j + 1, n + 1
            resync = 16
            continue
        if x["pc"] != y["pc"] and resync > 0:
            best = None
            for di in range(17):
                for dj in range(17):
                    if i + di < len(lift) and j + dj < len(core) and lift[i + di]["pc"] == core[j + dj]["pc"] \
                            and (best is None or di + dj < best[0] + best[1]):
                        best = (di, dj)
            if best:
                note("profile_priv_path")
                i, j = i + best[0], j + best[1]
                resync = 0
                continue
        if (x["kind"], x["pc"]) != (y["kind"], y["pc"]) or \
                (x["kind"] != "interrupt" and x.get("insn") != y.get("insn") and x.get("insn") is not None) or \
                (x["kind"] != "commit" and x["cause"] != y["cause"] and not {x["cause"], y["cause"]} <= ecalls):
            first = (n, x, y)
            break
        if x["kind"] == "commit":
            insn = x["insn"]
            ok = True
            # the register write
            if x["rd"] != y["rd"]:
                c = csr_read(insn)
                if c in COUNTERS:
                    note("counter")
                    tainted.add(x["rd"][0] if x["rd"] else 0)
                elif c == MISA:
                    note("profile_misa")
                    tainted.add(x["rd"][0] if x["rd"] else 0)
                elif c in ID_CSRS:
                    note("profile_id_csr")
                    tainted.add(x["rd"][0] if x["rd"] else 0)
                elif sources(insn) & tainted or (c is not None):
                    note("tainted" if sources(insn) & tainted else "profile_csr_value")
                    if x["rd"]:
                        tainted.add(x["rd"][0])
                else:
                    ok = False
            elif x["rd"] and not (sources(insn) & tainted):
                tainted.discard(x["rd"][0])
            # the memory items
            if is_lrsc(insn):
                if (x["ld"], x["st"]) != (y["ld"], y["st"]):
                    note("rvfi_lrsc")
            elif is_amo(insn):
                if x["st"] != y["st"]:
                    ok = ok and bool(sources(insn) & tainted)
                if x["ld"] != y["ld"]:
                    note("rvfi_amo_load")
            elif (x["ld"], x["st"]) != (y["ld"], y["st"]):
                if sources(insn) & tainted:
                    note("tainted")
                else:
                    ok = False
            if not ok:
                first = (n, x, y)
                break
        i, j, n = i + 1, j + 1, n + 1
    if first is None and j == len(core) and 0 < len(lift) - i <= 2:
        # the core's harness ends the run at the first write of `tohost`; Sail's HTIF, and so LIFT, at the write of
        # its high half, one or two instructions later
        note("end_of_test")
        i = len(lift)
    if first is None and (i < len(lift) or j < len(core)):
        first = (n, lift[i] if i < len(lift) else None, core[j] if j < len(core) else None)
    same = first is None
    cls = " ".join(f"{c}={v}" for c, v in sorted(classes.items()))
    if same:
        print(f"SAME {a.name} events={n} boot={boot} {cls}".rstrip())
    else:
        k, x, y = first
        print(f"DIFF {a.name} compared={k} lift_events={len(lift)} core_events={len(core)} boot={boot} {cls}".rstrip())
        print(f"  first_divergence at event {k}:\n    lift {x}\n    core {y}")
    if a.json:
        json.dump(dict(name=a.name, same=same, compared=n, lift_events=len(lift), core_events=len(core), boot=boot,
                       classes=classes, first_divergence=None if same else dict(event=first[0], lift=first[1],
                                                                                   core=first[2])),
                  open(a.json, "w"), indent=1)
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
