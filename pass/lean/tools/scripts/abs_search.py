#!/usr/bin/env python3
"""abs_search.py -- the abstraction search's library: storage structures, streams, candidates,
the checkers' runs and their verdicts as data.

Used by a design's driver (which knows how to build a certificate from its Verilog); no command
line of its own beyond `structs` (print the storage structures a certificate's flops show).

- `structures(flops)`: the storage structures that a certificate's flop names show (one per
  instance path), each with its queue view as Verilog over hierarchical names:
  - `circ`: a circular buffer: a storage array (`mem_q`, or `*_q` with an array of entries), a read
    pointer (`read_pointer_q`, `*rd*_q`), a write pointer and a count (`status_cnt_q`, `*cnt*_q`):
    entry k is the array at read pointer + k below the count, 0 above it;
  - `spill`: two slots A and B with full bits (`a_full_q`, `b_full_q`; B the older, presented
    first): entry 0 is B if full, else A if full; entry 1 is A when both are full; its `slices`
    are the widths of the data register's flop slices (a candidate reads struct members only
    from a view whose slices are the stream's field widths);
  - `counter`: a counter register (`counter_q`).
  Each view also proposes its invariant candidates (a circular buffer: the write pointer is the
  read pointer plus the count, the count at most the depth).
- `pair_streams(chans)`: the streams of a buffer-like component: an `in` channel and an `out`
  channel that carry the same fields at the same widths.
- `buffer_candidates(...)`: candidate equalities "spec register = view expression" for the family
  `buffers`, one set per (stream, view) whose entries have the stream's width.
- `run_*`: `sym_verify` (a conj spec, Houdini, a bounded search) and `sym_refmap` runs, each
  returning a record (verdict, time, memory, obligations, clauses, the counterexample file).
"""
import json
import math
import os
import re
import subprocess
import sys
import time

# ---------------------------------------------------------------------------------------------
# storage structures from flop names


def flops_of(io_json):
    j = json.load(open(io_json))
    return [(f["name"], f["width"]) for f in j.get("flops", [])]


def _base(n):
    """`a.b.mem_q[9:8]` -> ('a.b', 'mem_q', (9, 8))."""
    m = re.fullmatch(r"(?:(.*)\.)?([A-Za-z_][A-Za-z0-9_]*)(\[(\d+)(:(\d+))?\])?", n)
    if not m:
        return None, n, None
    hi = int(m.group(4)) if m.group(4) else None
    lo = int(m.group(6)) if m.group(6) else hi
    return m.group(1) or "", m.group(2), (hi, lo) if hi is not None else None


def clog2(n):
    return max(1, math.ceil(math.log2(n))) if n > 1 else 1


def structures(flops, prefix=""):
    """The storage structures of a flop list. `prefix` is prepended to every path (the observed
    top's instance of the wrapper, e.g. `i_top.`)."""
    by_path, slices = {}, {}
    for n, w in flops:
        path, reg, rng = _base(n)
        if path is None:
            continue
        d = by_path.setdefault(path, {})
        e = d.setdefault(reg, 0)
        d[reg] = e + w
        slices.setdefault((path, reg), []).append(w)
    out = []
    for path, regs in sorted(by_path.items()):
        P = (prefix + path).rstrip(".")
        arr = next((r for r in ("mem_q", "awq_len_q") if r in regs), None)
        rp = next((r for r in ("read_pointer_q", "awq_rd_q") if r in regs), None)
        wp = next((r for r in ("write_pointer_q", "awq_wr_q") if r in regs), None)
        cnt = next((r for r in ("status_cnt_q", "awq_cnt_q") if r in regs), None)
        if arr and cnt:
            pw = regs[rp] if rp else 0
            depth = 2 ** pw if rp else 1
            sl = slices.get((path, arr), [])
            if not rp and len(sl) > 1 and len(set(sl)) == 1:
                # no read pointer (a stack, or a pointer the export folded to 0): one entry per slice
                depth = len(sl)
                pw = clog2(depth)
            ew = regs[arr] // depth
            out.append({"kind": "circ", "path": P, "arr": arr, "rp": rp, "wp": wp, "cnt": cnt, "depth": depth,
                        "ew": ew, "pw": pw, "cw": regs[cnt]})
        if "a_full_q" in regs and "b_full_q" in regs:
            out.append({"kind": "spill", "path": P, "depth": 2, "ew": regs.get("a_data_q", 0), "cw": 2,
                        "slices": sorted(slices.get((path, "a_data_q"), []))})
        if "counter_q" in regs:
            out.append({"kind": "counter", "path": P, "w": regs["counter_q"]})
    return out


def view_entry(v, k, field=None, single=True):
    """Entry k of a queue view (`field`: a struct member, for a view of packed structs)."""
    P = v["path"]
    sel = "" if (single or field is None) else f".{field}"
    if v["kind"] == "circ":
        if k >= v["depth"]:
            return None
        idx = f"{v['pw']}'({P}.{v['rp']} + {v['pw']}'d{k})" if v["rp"] else str(k)
        return (f"(({v['cw']}'d{k} < {P}.{v['cnt']}) ? {P}.{v['arr']}[{idx}]{sel} : '0)")
    if v["kind"] == "spill":
        a, b = f"{P}.a_data_q{sel}", f"{P}.b_data_q{sel}"
        if k == 0:
            return f"({P}.b_full_q ? {b} : ({P}.a_full_q ? {a} : '0))"
        if k == 1:
            return f"(({P}.a_full_q && {P}.b_full_q) ? {a} : '0)"
        return None
    return None


def view_count(v):
    P = v["path"]
    if v["kind"] == "circ":
        return f"{P}.{v['cnt']}"
    if v["kind"] == "spill":
        return f"(2'({P}.a_full_q) + 2'({P}.b_full_q))"
    return None


def view_tag(v):
    """A view's name in candidate names: its instance path below the observed top, one `_` between
    words (no `__`, which Verilator renames)."""
    p = v["path"][len("i_top."):] if v["path"].startswith("i_top.") else v["path"]
    return re.sub(r"[^A-Za-z0-9]+", "_", p).strip("_") or "top"


def view_invariants(v):
    """Template invariant candidates of a view: (name, Verilog Boolean). A circular buffer: its count
    at most its depth; the write pointer is the read pointer plus the count; with no read pointer
    (a stack), the write pointer is the count."""
    P = v["path"]
    tag = view_tag(v)
    out = []
    if v["kind"] == "circ" and v["cnt"]:
        out.append((f"cnt_{tag}", f"{P}.{v['cnt']} <= {v['cw']}'d{v['depth']}"))
        if v["rp"] and v["wp"]:
            out.append((f"ptr_{tag}", f"{P}.{v['cnt']} <= {v['cw']}'d{v['depth']} && "
                        f"{P}.{v['wp']} == {v['pw']}'({P}.{v['rp']} + {P}.{v['cnt']}[{v['pw'] - 1}:0])"))
        elif v["wp"]:
            out.append((f"sp_{tag}", f"{P}.{v['wp']} == {v['pw']}'({P}.{v['cnt']})"))
    return out


# ---------------------------------------------------------------------------------------------
# streams and the family `buffers`


def pair_streams(chans):
    """[(in channel, out channel)] with the same field names and widths (each channel used once)."""
    used, out = set(), []
    for ci in chans:
        if ci["dir"] != "in" or ci["name"] in used:
            continue
        sig = [(f, w) for f, _, w in ci["fields"]]
        for co in chans:
            if co["dir"] == "out" and co["name"] not in used and [(f, w) for f, _, w in co["fields"]] == sig:
                used |= {ci["name"], co["name"]}
                out.append((ci, co))
                break
    return out


def stream_name(ci, co):
    """A stream's name: the channels' common field-group name (`aw` for s_aw/m_aw), else `f`."""
    a, b = ci["name"].split("_")[-1], co["name"].split("_")[-1]
    return a if a == b and a not in ("in", "out", "push", "pop") else "f"


def buffer_candidates(sname, fields, cap, views):
    """Candidate equalities for stream `sname` (fields [(f, w)], `cap` entries) from every queue
    view whose entry width is the stream's total width: per view, entry k field f, and the count."""
    total = sum(w for _, w in fields)
    single = len(fields) == 1
    out = []
    for v in views:
        if v["kind"] not in ("circ", "spill") or v["ew"] != total:
            continue
        # a view of packed structs: its flop slices (lhd splits a register where its fields are
        # read apart) must be the stream's field widths, so that the members exist
        if not single and v.get("slices") and sorted(w for _, w in fields) != v["slices"]:
            continue
        vt = view_tag(v)
        for k in range(cap):
            for f, w in fields:
                e = view_entry(v, k, f, single)
                out.append({"name": f"a_{sname}_{f}_{k}_at_{vt}", "reg": f"{sname}_{f}_{k}",
                            "expr": e if e is not None else f"{w}'d0", "view": v["path"]})
        out.append({"name": f"a_{sname}_cnt_at_{vt}", "reg": f"{sname}_cnt", "expr": view_count(v), "view": v["path"]})
    return out


# ---------------------------------------------------------------------------------------------
# runs: every checker call under memcap, timed, as a record


def run(cmd, log, mem="16G", memcap=None, timeout=None):
    t0 = time.time()
    tfile = log + ".time"
    pre = [sys.executable, "-I", memcap, "--mem", mem, "--"] if memcap else []
    full = pre + ["/usr/bin/time", "-f", "%e %M", "-o", tfile, "nice", "-n", "10"] + cmd
    with open(log, "w") as f:
        try:
            rc = subprocess.run(full, stdout=f, stderr=subprocess.STDOUT, timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            rc = 124
    wall, rss = time.time() - t0, 0
    try:
        a, b = open(tfile).read().split()[-2:]
        wall, rss = float(a), int(b)
    except Exception:
        pass
    text = open(log).read()
    res = re.findall(r"RESULT: ([^\n]*)", text)
    rec = {"rc": rc, "wall_s": round(wall, 2), "maxrss_mb": rss // 1024, "result": res[-1].strip() if res else "",
           "log": log}
    m = re.search(r"(\d+) obligations, (\d+) clauses", text)
    if m:
        rec["obligations"], rec["clauses"] = int(m.group(1)), int(m.group(2))
    return rec, text


def houdini_table(work):
    p = os.path.join(work, "houdini.tsv")
    if not os.path.exists(p):
        return {}
    rows = [l.rstrip("\n").split("\t") for l in open(p)][1:]
    return {r[0]: {"verdict": r[1], "round": int(r[2]), "reason": r[3]} for r in rows if r}


def refmap_stats(work):
    """Obligations, total and largest clause counts from sym_refmap's refmap_table.tsv."""
    p = os.path.join(work, "refmap_table.tsv")
    if not os.path.exists(p):
        return {}
    rows = [l.rstrip("\n").split("\t") for l in open(p)]
    hdr, rows = rows[0], rows[1:]
    try:
        ci = hdr.index("clauses")
    except ValueError:
        return {"obligations": len(rows)}
    cl = [int(r[ci]) for r in rows if len(r) > ci and r[ci].isdigit()]
    return {"obligations": len(rows), "clauses": sum(cl), "largest": max(cl) if cl else 0}


def main(argv):
    if len(argv) >= 3 and argv[1] == "structs":
        for v in structures(flops_of(argv[2]), argv[3] if len(argv) > 3 else ""):
            print(json.dumps(v))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
