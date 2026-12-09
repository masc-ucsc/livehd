#!/usr/bin/env python3
"""Offline path-delay screen for a seed experiment's driver-first placement dump. Requires NumPy and SciPy."""

import argparse
import gzip
import json
import re
from collections import deque
from pathlib import Path

import numpy as np
from scipy import sparse


def sequential_catalog(path, pattern):
    """Read instance/master identities only. A single mapped catalog is shared by all candidates."""
    opener = gzip.open if path.suffix == ".gz" else open
    names = set()
    with opener(path, "rt") as stream:
        components = False
        for line in stream:
            if line.startswith("COMPONENTS "):
                components = True
            elif line.startswith("END COMPONENTS"):
                break
            elif components and line.startswith("- "):
                _, instance, master, *_ = line.split(maxsplit=3)
                if pattern.search(master):
                    names.add(instance)
    if not names:
        raise ValueError("no sequential masters matched the catalog")
    return names


def score(path, registers, poses=None, dbu=1000):
    with path.open() as f:
        xl, yl, xh, yh, *_ = map(float, next(f).split()[1:])
        n, nc, terminal = map(int, next(f).split()[1:])
        xy = np.zeros((n, 2))
        fixed = np.zeros(n, dtype=bool)
        cut = np.zeros(n, dtype=bool)
        hits = set()
        for i in range(n):
            xs, ys, ws, hs, macro, _, name = next(f).split()
            # Movable cell coordinates in the archive are deliberately discarded.
            if i >= nc or macro == "1":
                x, y = float(xs), float(ys)
                if poses and name in poses:
                    hits.add(name)
                    x, y = poses[name]
                    x, y = x * dbu, y * dbu
                xy[i] = [x + 0.5 * float(ws), y + 0.5 * float(hs)]
                fixed[i] = True
            cut[i] = fixed[i] or name in registers
        if poses and hits != poses.keys():
            raise ValueError("macro names in supplied state do not match the seed dump")
        drivers, loads, fanouts = [], [], []
        for _ in range(int(next(f).split()[1])):
            pins = list(dict.fromkeys(map(int, next(f).split())))
            # High-fanout control trees have no pin roles in this archive.
            if not 2 <= len(pins) <= 64:
                continue
            degree = len(pins) - 1
            drivers.extend([pins[0]] * degree)
            loads.extend(pins[1:])
            fanouts.extend([degree] * degree)
    a, b = np.array(drivers), np.array(loads)
    degree = np.array(fanouts)
    weights = 1.0 / degree
    graph = sparse.csr_matrix((weights, (a, b)), shape=(n, n))
    springs = graph + graph.T
    norm = np.asarray(springs.sum(axis=1)).ravel()
    xy[~fixed] = [(xl + xh) / 2, (yl + yh) / 2]
    # Harmonic relaxation against macro centers and IOs. Each axis starts at the core center.
    movable = (~fixed) & (norm > 0)
    for _ in range(120):
        xy[movable] = (
            0.5 * xy[movable] + 0.5 * (springs @ xy)[movable] / norm[movable, None]
        )
    # First-order delay per arc in gate-delay units. A core-side wire contributes five units.
    # The same coefficients and endpoint aggregation apply to every tested design and pin plan.
    wire = np.abs(xy[a] - xy[b]).sum(axis=1) / np.sqrt((xh - xl) * (yh - yl))
    delay = 1 + np.log2(1 + degree) / 2 + 5 * wire
    order = np.argsort(a, kind="stable")
    dst = b[order]
    delay = delay[order]
    starts = np.r_[0, np.cumsum(np.bincount(a, minlength=n))]
    remaining = np.bincount(b, minlength=n)
    queue = deque(np.flatnonzero(cut | (remaining == 0)).tolist())
    arrivals = np.zeros(n)
    processed = 0
    while queue:
        i = queue.popleft()
        processed += 1
        launch = 0 if cut[i] else arrivals[i]
        for j in range(starts[i], starts[i + 1]):
            end = dst[j]
            arrivals[end] = max(arrivals[end], launch + delay[j])
            remaining[end] -= 1
            if not remaining[end] and not cut[end]:
                queue.append(end)
    endpoints = cut & (arrivals > 0)
    return {
        "worst_delay": float(np.max(arrivals[endpoints])),
        "endpoints": int(endpoints.sum()),
        "sequential_matches": int((cut & ~fixed).sum()),
        "unresolved_nodes": n - processed,
        "primary_ports": n - terminal,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--catalog",
        type=Path,
        required=True,
        help="mapped DEF used for sequential instance identities",
    )
    p.add_argument(
        "--sequential-master",
        required=True,
        help="regex for register/latch master names in the technology",
    )
    p.add_argument(
        "--state",
        type=Path,
        help="override macro coordinates with a candidate placement state",
    )
    p.add_argument(
        "--dbu", type=float, default=1000, help="dump DBU per micron when using --state"
    )
    p.add_argument("dumps", type=Path, nargs="+")
    args = p.parse_args()
    registers = sequential_catalog(args.catalog, re.compile(args.sequential_master))
    poses = None
    if args.state:
        (record,) = json.loads(args.state.read_text())
        poses = {
            h["id"]: (h["x_um"], h["y_um"])
            for t in record["templates"]
            for h in t["hints"]
        }
    for path in args.dumps:
        print(
            json.dumps(dict(dump=str(path), **score(path, registers, poses, args.dbu))),
            flush=True,
        )


if __name__ == "__main__":
    main()
