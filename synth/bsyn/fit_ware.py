#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Fit dimensionless local wire lengths from an untuned synthesis SPEF and its routed counterpart."""
import argparse
from collections import defaultdict
import json
from math import isfinite
from pathlib import Path
import re
from statistics import median

from compare_spef import index, measure, read


def endpoint(pin):
    path, _, leaf = pin.rsplit(":", 1)[0].rpartition(".")
    if re.fullmatch(r"_mem\[\d+\]\[\d+\]", leaf):
        return path, "storage"
    m = re.fullmatch(r"_g_(rd\d+|input|dec|hold|cla|cpa|pp|csa)_r\d+_c\d+_\d+", leaf)
    if m:
        return path, "rd" if m[1].startswith("rd") else m[1]
    return path, None


def local(key):
    driver, sinks = key
    path, role = endpoint(driver)
    if not role:
        return None
    generated = role != "storage"
    for sink in sinks:
        owner, kind = endpoint(sink)
        if not kind or owner != path:
            return None
        generated |= kind != "storage"
    if generated:
        return role + ("_multi" if len(sinks) > 1 else "")
    return None


def samples(predicted, routed):
    # Require a unique full endpoint match on both sides. Buffers and
    # restructuring during placement can change a net under the same name.
    def generated(path):
        return (net for net in read(path) if "_g_" in net.driver or "_mem[" in net.driver)

    a, b = (index(generated(path), True) for path in (predicted, routed))
    groups = defaultdict(list)
    for key in sorted(a.keys() & b.keys()):
        role = local(key)
        if role:
            groups[role].append((a[key], b[key]))
    return groups


def fit(groups):
    factors = {}
    for role, nets in sorted(groups.items()):
        ratios = [(y.cap / x.cap, y.rmax / x.rmax) for x, y in nets
                  if min(x.cap, y.cap, x.rmax, y.rmax) > 0
                  and isfinite(y.cap / x.cap) and isfinite(y.rmax / x.rmax)]
        # A length change moves both C and R. Take the smaller correction
        # they agree on. Opposite directions leave the estimate untouched.
        if len(ratios) >= 32:
            cap, resistance = map(median, zip(*ratios))
            factor = median((cap, resistance, 1.))
            factors[role] = round(max(.5, min(3., factor)), 6)
    return factors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("synth", type=Path)
    parser.add_argument("routed", type=Path)
    parser.add_argument("--out", type=Path, help="write a partial synth.wire_fit JSON")
    args = parser.parse_args()
    groups = samples(args.synth, args.routed)
    factors = fit(groups)
    for role, nets in sorted(groups.items()):
        print(f"{role:16} {len(nets):7} nets  stretch {factors.get(role, 'unfitted')}")
    all_nets = [pair for nets in groups.values() for pair in nets]
    if not all_nets:
        parser.error("no matching local generated nets")
    for label, member in (("C (fF)", "cap"), ("max R (ohm)", "rmax")):
        print(label, measure([getattr(a, member) for a, _ in all_nets], [getattr(b, member) for _, b in all_nets]))
    if args.out:
        if not factors:
            parser.error("no role has 32 positive RC pairs")
        args.out.write_text(json.dumps({"ware_stretch": factors}, indent=2) + "\n")


if __name__ == "__main__":
    main()
