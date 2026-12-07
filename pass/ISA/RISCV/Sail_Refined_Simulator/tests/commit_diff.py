#!/usr/bin/env python3
"""commit_diff.py: compare commit logs of lift_run, Spike and sail_riscv_sim on one program.

    commit_diff.py --lift LIFT.log [--spike SPIKE.log] [--sail SAIL.trace] [--name NAME] [--prefix]

LIFT.log is `lift_run <elf> log:commits:LIFT.log` (formats/commit_log.md). SPIKE.log is Spike's
`--log-commits` output (its stderr). SAIL.trace is sail_riscv_sim's trace
(`--trace-instr --trace-reg --trace-mem`), converted here to the same commit lines: the
instructions that retired (an instruction followed by "trapping from" did not), each with its
register write, its CSR writes, and its memory access.

Each log becomes a list of commits: (privilege, pc, instruction word, set of items), an item being
('x', reg, value), ('c', csr number, value), ('ld', addr) or ('st', addr, value). The lists are
compared position by position, after these normalizations, each a known and explained difference:

- spike_bootrom: Spike starts in its boot ROM at 0x1000 (5 instructions, then a jump to the ELF's
  entry); its commits before the first one at the entry are dropped.
- spike_htif_tail: Spike's HTIF answers `tohost` later than Sail's, so the program loops on its
  exit sequence; Spike's commits after LIFT's last one are dropped, when they repeat LIFT's last
  commits (the exit loop).
- spike_tcontrol: Spike implements the debug trigger CSR tcontrol (0x7a5), which MRET writes; this
  configuration has no tcontrol. The item is dropped from Spike's commits.
- counter: an instruction that reads a counter CSR (cycle, time, instret, mcycle, minstret and the
  high halves) gets a different value: Spike counts cycles as instructions and runs its own timer;
  Sail and LIFT tick mcycle and mtime once every two instructions. Its register value is not
  compared; the register is then marked, and a later register value computed from a marked
  register (an instruction whose source registers include a marked one) is not compared either.
- id_csr: the same for a read of a machine information CSR (mvendorid, marchid, mimpid, mhartid,
  mconfigptr): the configuration sets them all to 0 (`platform.*id`), Spike's marchid is 5.

- spike_tselect: a read of tselect (0x7a0) after a write gives the complement of the value written
  in Sail and LIFT, the debug spec's answer for "no such trigger"; Spike, even with --triggers=0,
  gives the value written. A program that probes for triggers this way (rv32mi-p-breakpoint) then
  takes another path on Spike, so the comparison with Spike ends at that read.
- spike_misa_refused: a CSR instruction on misa whose write leaves misa unchanged (in
  rv32mi-p-ma_fetch: clearing C while the next instruction's address is not 4-aligned, which all
  three refuse) is logged by Sail and LIFT as a write of the unchanged value, and not at all by
  Spike. Dropped only when it is the one difference and its value is misa's last logged value.
- lift_stops_at_C (with --prefix): LIFT stopped early, so its log is compared with the first commits
  of the others only. Retired: before milestone M4's C slice LIFT stopped at a compressed
  instruction; it runs them since, and fast_diff_test.sh no longer passes --prefix.

A compressed instruction's line has its 16-bit word; its source registers (for the counter taint
below) are read from the compressed encoding.

Every other difference is reported. Prints one line per difference (at most 20 per pair), then
`SAME <name> lift~spike (...)` or `DIFF <name> lift~spike (...)`, and the same for lift~sail. Exit 0
when no unexplained difference remains.
"""
import argparse
import re
import sys

COUNTERS = {0xC00, 0xC01, 0xC02, 0xC80, 0xC81, 0xC82, 0xB00, 0xB02, 0xB80, 0xB82}
# the machine information CSRs: mvendorid, marchid, mimpid, mhartid, mconfigptr
ID_CSRS = {0xF11, 0xF12, 0xF13, 0xF14, 0xF15}

SPIKE_RE = re.compile(r"^core\s+\d+:\s+(\d)\s+0x([0-9a-fA-F]+)\s+\(0x([0-9a-fA-F]+)\)(.*)$")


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
        else:
            raise ValueError(f"cannot parse item {t!r} in {rest!r}")
    return items


def parse_spike_format(path):
    out = []
    for line in open(path, errors="replace"):
        m = SPIKE_RE.match(line.rstrip("\n"))
        if not m:
            continue
        out.append((int(m.group(1)), int(m.group(2), 16), int(m.group(3), 16), parse_items(m.group(4))))
    return out


SAIL_INSN = re.compile(r"^\[\d+\]\s+\[(\w)\]:\s+0x([0-9A-Fa-f]+)\s+\(0x([0-9A-Fa-f]+)\)")
SAIL_X = re.compile(r"^x(\d+) <- 0x([0-9A-Fa-f]+)")
SAIL_CSR_W = re.compile(r"^CSR \S+ \(0x([0-9A-Fa-f]+)\) <- 0x([0-9A-Fa-f]+)")
SAIL_MEM_W = re.compile(r"^mem\[W,0x([0-9A-Fa-f]+)\] <- 0x([0-9A-Fa-f]+)")
SAIL_MEM_R = re.compile(r"^mem\[R,0x([0-9A-Fa-f]+)\] -> 0x([0-9A-Fa-f]+)")
PRIV = {"M": 3, "S": 1, "U": 0}


def parse_sail(path):
    out = []
    cur = None
    trapped = False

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
            continue
        if cur is None:
            continue
        if line.startswith("trapping from"):
            trapped = True
            continue
        if trapped:
            continue
        if (m := SAIL_X.match(line)):
            if int(m.group(1)) != 0:
                cur[3].add(("x", int(m.group(1)), int(m.group(2), 16)))
        elif (m := SAIL_CSR_W.match(line)):
            cur[3].add(("c", int(m.group(1), 16), int(m.group(2), 16)))
        elif (m := SAIL_MEM_W.match(line)):
            v = m.group(2)
            cur[3].add(("st", int(m.group(1), 16), int(v, 16), (len(v)) // 2))
        elif (m := SAIL_MEM_R.match(line)):
            cur[3].add(("ld", int(m.group(1), 16)))
    flush()
    return out


def sources_c(h):
    """The source registers a compressed instruction (RV32 C) reads (for the counter taint)."""
    op, f3 = h & 3, (h >> 13) & 7
    rd, rs2 = (h >> 7) & 31, (h >> 2) & 31
    rc1, rc2 = 8 + ((h >> 7) & 7), 8 + ((h >> 2) & 7)
    if op == 0:
        return {2} if f3 == 0 else {rc1} if f3 == 2 else {rc1, rc2} if f3 == 6 else set()
    if op == 1:
        if f3 == 0:
            return {rd}
        if f3 == 3 and rd == 2:
            return {2}
        if f3 == 4:
            return {rc1, rc2} if (h >> 10) & 3 == 3 else {rc1}
        return {rc1} if f3 in (6, 7) else set()
    if op == 2:
        if f3 == 0:
            return {rd}
        if f3 == 2:
            return {2}
        if f3 == 4:
            return {rd} if rs2 == 0 else {rs2} if (h >> 12) & 1 == 0 else {rd, rs2}
        return {2, rs2} if f3 == 6 else set()
    return set()


def sources(insn):
    """The source registers an instruction word reads (for the counter taint)."""
    if insn < 0x10000 and insn & 3 != 3:
        return sources_c(insn)
    op = insn & 0x7F
    rs1 = (insn >> 15) & 31
    rs2 = (insn >> 20) & 31
    if op in (0x33, 0x23, 0x63):
        return {rs1, rs2}
    if op in (0x13, 0x03, 0x67):
        return {rs1}
    if op == 0x73 and ((insn >> 12) & 7) in (1, 2, 3):
        return {rs1}
    return set()


def csr_read_of(insn, csrs):
    op = insn & 0x7F
    f3 = (insn >> 12) & 7
    return op == 0x73 and f3 != 0 and (insn >> 20) in csrs


def counter_read(insn):
    return csr_read_of(insn, COUNTERS) or csr_read_of(insn, ID_CSRS)


def compare(name, a, b, an, bn, normalize_spike, prefix=False):
    notes = {}
    lines = []

    def note(k, n=1):
        notes[k] = notes.get(k, 0) + n
    if normalize_spike:
        # the boot ROM
        entry = a[0][1] if a else None
        k = 0
        while k < len(b) and b[k][1] != entry:
            k += 1
        if k:
            note("spike_bootrom", k)
        b = b[k:]
        # tcontrol
        b2 = []
        for (p, pc, w, items) in b:
            t = {i for i in items if not (i[0] == "c" and i[1] == 0x7A5)}
            if t != items:
                note("spike_tcontrol")
            b2.append((p, pc, w, t))
        b = b2
        # the HTIF exit loop
        if len(b) > len(a):
            tail = b[len(a):]
            loop_pcs = {c[1] for c in a[-6:]} | {c[1] for c in b[len(a) - 6:len(a) + 6]}
            if all(c[1] in loop_pcs for c in tail):
                note("spike_htif_tail", len(tail))
                b = b[:len(a)]
    if prefix and len(b) > len(a):
        note("lift_stops_at_C", len(b) - len(a))
        b = b[:len(a)]
    bad = 0
    taint = set()
    misa = None  # misa's last value in a's log
    for i in range(max(len(a), len(b))):
        if i >= len(a) or i >= len(b):
            bad += 1
            lines.append(f"  {name} {an}~{bn}: {an} has {len(a)} commits, {bn} has {len(b)}")
            break
        x, y = a[i], b[i]
        if x[:3] != y[:3]:
            bad += 1
            lines.append(f"  {name} {an}~{bn} #{i}: {an} priv={x[0]} pc={x[1]:#x} insn={x[2]:#x}; "
                         f"{bn} priv={y[0]} pc={y[1]:#x} insn={y[2]:#x}")
            break
        w = x[2]
        rd = (w >> 7) & 31
        tainted_src = bool(sources(w) & taint)
        xi, yi = set(x[3]), set(y[3])
        if xi != yi:
            # register values from a counter read, or computed from one
            xr = {i for i in xi if i[0] == "x"}
            yr = {i for i in yi if i[0] == "x"}
            rest_same = (xi - xr) == (yi - yr) and {i[1] for i in xr} == {i[1] for i in yr}
            if rest_same and (counter_read(w) or tainted_src):
                note("id_csr" if csr_read_of(w, ID_CSRS) else "counter")
            elif normalize_spike and rest_same and csr_read_of(w, {0x7A0}) and \
                    {(i[1], i[2] ^ 0xFFFFFFFF) for i in xr} == {(i[1], i[2]) for i in yr}:
                note("spike_tselect", len(a) - i)
                break
            elif normalize_spike and misa is not None and csr_read_of(w, {0x301}) and \
                    xi - yi == {("c", 0x301, misa)} and not (yi - xi):
                note("spike_misa_refused")
            else:
                bad += 1
                if len(lines) < 20:
                    lines.append(f"  {name} {an}~{bn} #{i} pc={x[1]:#x} insn={w:#010x}: "
                                 f"{an} {sorted(xi - yi)} {bn} {sorted(yi - xi)}")
        # the taint: a counter read, or a value computed from a tainted register
        if counter_read(w) or tainted_src:
            if rd:
                taint.add(rd)
        elif rd in taint and any(i[0] == "x" and i[1] == rd for i in xi):
            taint.discard(rd)
        for it in xi:
            if it[0] == "c" and it[1] == 0x301:
                misa = it[2]
    summary = ", ".join(f"{k} {v}" for k, v in sorted(notes.items())) or "no normalization"
    verdict = "SAME" if bad == 0 else "DIFF"
    return bad, lines, f"{verdict} {name} {an}~{bn} ({len(a)} commits; {summary})"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lift", required=True)
    ap.add_argument("--spike")
    ap.add_argument("--sail")
    ap.add_argument("--name", default="program")
    ap.add_argument("--prefix", action="store_true", help="LIFT stopped early: compare its commits only")
    a = ap.parse_args()
    lift = parse_spike_format(a.lift)
    total = 0
    if a.spike:
        bad, lines, summ = compare(a.name, lift, parse_spike_format(a.spike), "lift", "spike", True, a.prefix)
        total += bad
        print("\n".join(lines + [summ]))
    if a.sail:
        bad, lines, summ = compare(a.name, lift, parse_sail(a.sail), "lift", "sail", False, a.prefix)
        total += bad
        print("\n".join(lines + [summ]))
    sys.exit(0 if total == 0 else 1)


if __name__ == "__main__":
    main()
