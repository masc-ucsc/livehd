# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Attribute difficult routes to their global guides and unresolved pins to their physical tiles."""

import argparse
import csv
import json
from collections import Counter, defaultdict
from pathlib import Path


def rows(path):
    with path.open() as stream:
        yield from csv.DictReader(stream, delimiter="\t", quoting=csv.QUOTE_NONE)


def measure(route, hints):
    with hints.open() as stream:
        name, *grid = stream.readline().split()
    x0, y0, width, height, cols, nrows = map(int, grid)
    if name != "grid" or min(width, height, cols, nrows) <= 0:
        raise ValueError("expected a positive routing grid")

    tiles = defaultdict(Counter)
    summary = Counter()

    def locate(x, y, kind):
        col, row = (x - x0) // width, (y - y0) // height
        if 0 <= col < cols and 0 <= row < nrows:
            tiles[row * cols + col][kind] += 1
        else:
            summary["outside_" + kind] += 1

    # Keep independent observations for geometry findings and open nets.
    # A no-wires marker has no physical coordinate, even on a grid starting at zero.
    disconnected = set()
    for r in rows(route / "findings.tsv"):
        summary["findings"] += 1
        if r["kind"] in {"open", "no-wires"}:
            disconnected.add(r["nets"].split()[0])
        elif all(r[k] for k in ("xl", "xh", "yl", "yh")):
            locate((int(r["xl"]) + int(r["xh"])) // 2, (int(r["yl"]) + int(r["yh"])) // 2, "markers")

    # Only keep one small tuple per net. The full guides can be many gigabytes.
    nets = {}
    for r in rows(route / "feedback.tsv"):
        status = r["status"]
        if status != "routed" or r["net"] in disconnected:
            outcome = ("unresolved",)
            if status != "routed" and r["fail_x_dbu"] and r["fail_y_dbu"]:
                locate(int(r["fail_x_dbu"]), int(r["fail_y_dbu"]), "failed_pins")
            else:
                summary["missing_pin"] += 1
        else:
            retry = r["routed_by"] in {"pass0_retry", "retry", "txn", "ripup"} or int(r["calls"]) > 1
            # Multi-terminal nets can need a long tree even in an empty channel.
            # Demand a material absolute excess too, to ignore short access stubs.
            box, wire = int(r["hpwl"]), int(r["wire_dbu"])
            detour = int(r["pins"]) == 2 and wire * 2 > box * 3 and wire - box >= min(width, height)
            outcome = ("difficult" if retry or detour else "ordinary",)
            if retry:
                outcome += ("retry",)
            if detour:
                outcome += ("detour",)
        summary.update(outcome)
        nets[r["net"]] = outcome

    utilization = {}
    with hints.open() as stream:
        for line in stream:
            if line.startswith(("util_h ", "util_v ")):
                key, *values = line.split()
                if len(values) != cols * nrows:
                    raise ValueError("utilization does not match the grid")
                utilization[key] = list(map(float, values))
            elif line.startswith("net "):
                _, net, _, _, _, count, rest = line.split(maxsplit=6)
                outcome = nets.get(net)
                if not outcome:
                    summary["unmatched_guides"] += 1
                    continue
                path = rest.split(maxsplit=int(count))[:int(count)]
                if path:
                    summary["guided"] += 1
                for cell in set(map(int, path)):
                    if not 0 <= cell < cols * nrows:
                        raise ValueError("guide outside routing grid")
                    tiles[cell].update(outcome)
            elif line.startswith("cell "):
                cell = int(line.split()[2])
                if 0 <= cell < cols * nrows:
                    tiles[cell]["cells"] += 1

    def records():
        for cell in sorted(tiles):
            counts = tiles[cell]
            seen = counts["ordinary"] + counts["difficult"] + counts["unresolved"]
            result = dict(col=cell % cols, row=cell // cols, gcell=cell, nets=seen)
            for key in ("cells", "ordinary", "difficult", "retry", "detour", "unresolved", "failed_pins", "markers"):
                result[key] = counts[key]
            result["difficult_fraction"] = round(counts["difficult"] / seen, 6) if seen else None
            for key in ("util_h", "util_v"):
                result[key] = utilization[key][cell] if key in utilization else None
            yield result

    return summary, records()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("route", type=Path, help="directory with feedback.tsv and findings.tsv")
    parser.add_argument("--hints", type=Path, help="global guides, defaults to gcell.hints in the route directory")
    parser.add_argument("--output", required=True, type=Path, help="per-tile TSV")
    args = parser.parse_args()
    summary, records = measure(args.route, args.hints or args.route / "gcell.hints")
    with args.output.open("w") as out:
        writer = None
        for record in records:
            if writer is None:
                writer = csv.DictWriter(out, record.keys(), delimiter="\t", lineterminator="\n")
                writer.writeheader()
            writer.writerow(record)
    print(json.dumps(summary, sort_keys=True))


if __name__ == "__main__":
    main()
