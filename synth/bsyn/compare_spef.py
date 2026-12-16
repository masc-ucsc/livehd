#!/usr/bin/env python3
"""Compare LiveHD distributed SPEFs by unique driver + sink set, independent of net names."""
import argparse
import bisect
import collections
import csv
import heapq
import math
import re
import statistics as stats
from pathlib import Path


def logical(pin):
    # Cgen uses "/" and derives anonymous wrapper names from modules.
    # The flat physical graph uses dots and the original wrapper node id.
    pin = re.sub(r'__lhdmem_h([0-9a-f]+)_e/', lambda m: bytes.fromhex(m[1]).decode() + ".", pin)
    pin = re.sub(r'__flat___[^/]+/', '', pin)
    return re.sub(r'__flat___sub_[0-9]+\.', '', pin).replace('/', '.')


def resistance(edges, root, sinks):
    # Point-to-point path resistance. For loops use shortest resistance,
    # without counting an entire parallel branch in series.
    dist = {root: 0.0}
    queue = [(0.0, root)]
    while queue:
        d, pin = heapq.heappop(queue)
        if d > dist[pin]:
            continue
        for dest, r in edges[pin]:
            if d + r < dist.get(dest, math.inf):
                dist[dest] = d + r
                heapq.heappush(queue, (d + r, dest))
    return {s: dist[s] for s in sinks}


Net = collections.namedtuple("Net", "name driver sinks cap ground pairs rmax")


def read(path, *, paths=None):
    """Read LiveHD or OpenRCX SPEF. Optionally retain per-sink path resistances."""
    names = {}
    section = None
    units = set()
    def resolve(ref):
        key, sep, pin = ref.partition(':')
        return names.get(key, key) + sep + pin
    with open(path) as f:
        for line in f:
            fields = line.split()
            if not fields:
                continue
            tag = fields[0]
            if tag in ('*C_UNIT', '*R_UNIT'):
                units.add(tuple(fields[1:]))
            elif tag in ('*NAME_MAP', '*PORTS', '*CONN', '*CAP', '*RES'):
                section = tag
            elif tag == '*D_NET':
                pf = ('1', 'PF') in units
                if units != {('1', 'PF' if pf else 'FF'), ('1', 'OHM')}:
                    raise ValueError(f'{path}: expected fF or pF and ohms')
                scale = 1000 if pf else 1
                net = resolve(fields[1])
                cap = float(fields[2]) * scale
                ground = cc = 0.
                pairs = 0
                sinks = []
                driver = None
                edges = collections.defaultdict(list)
            elif tag == '*END':
                # OpenRCX prints six significant digits per component.
                if driver is None or not sinks or not math.isclose(cap, ground + cc, rel_tol=2e-5 if pf else 1e-8, abs_tol=1e-10):
                    raise ValueError(f'{path}: invalid net {net}: driver {driver}, sinks {len(sinks)}, C {cap} vs {ground + cc}')
                distances = resistance(edges, driver, sinks)
                if paths is not None:
                    paths[net] = {resolve(s): r for s, r in distances.items()}
                yield Net(net, resolve(driver), tuple(sorted(map(resolve, sinks))), cap, ground, pairs,
                          max(distances.values()))
                section = None
            elif section == '*NAME_MAP':
                names[tag] = fields[1].replace('\\', '')
            elif section == '*CONN':
                if (tag, fields[2]) in (('*P', 'I'), ('*I', 'O')):
                    driver = fields[1]
                else:
                    sinks.append(fields[1])
            elif section == '*CAP':
                if len(fields) == 4:
                    cc += float(fields[-1]) * scale
                    pairs += 1
                else:
                    ground += float(fields[-1]) * scale
            elif section == '*RES':
                _, a, b, r = fields
                edges[a].append((b, float(r)))
                edges[b].append((a, float(r)))


def index(nets, normalize):
    key = logical if normalize else str
    result = {}
    for n in nets:
        k = key(n.driver), tuple(sorted(map(key, n.sinks)))
        result[k] = None if k in result else n
    return {k: n for k, n in result.items() if n is not None}


def measure(a, b):
    errors = [abs(x - y) for x, y in zip(a, b)]
    corr = stats.correlation(a, b) if len(set(a)) > 1 and len(set(b)) > 1 else math.nan
    ratio = sum(a) / sum(b) if sum(b) else math.nan
    return (f'sum ratio {ratio:.3f}  MAE {stats.mean(errors):.4g}  '
            f'p90 abs {sorted(errors)[int(.9 * len(errors))]:.4g}  Pearson {corr:.3f}')


def histogram(predicted, actual):
    """Multiplicative error. Larger than one means an underestimated load."""
    cuts = [0.5, 0.8, 1.25, 1.5, 2, 4]
    buckets = [0] * (len(cuts) + 1)
    for p, d in zip(predicted, actual, strict=True):
        ratio = d / p if p else (math.inf if d else 1.)
        buckets[bisect.bisect_right(cuts, ratio)] += 1
    return buckets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ('synth', 'place', 'gr', 'dr'):
        parser.add_argument(label, type=Path)
    parser.add_argument('--findings', type=Path, help='exclude no-wires nets in detailed route findings.tsv from errors')
    parser.add_argument('--flat', action='store_true', help='use exact pin names for a frozen flat mapped design')
    parser.add_argument('--pin-loads', type=Path, help='CSV with name,pin_ff for DR nets, using the same cells at all stages')
    parser.add_argument('--csv', type=Path, help='write per-net values and signed errors (DR minus prediction)')
    args = parser.parse_args()
    loads = {}
    if args.pin_loads:
        if not args.flat:
            parser.error('pin loads require --flat with the same cells and Liberty corner')
        with args.pin_loads.open() as f:
            loads = {r['name']: float(r['pin_ff']) for r in csv.DictReader(f)}
    stages = {label: list(read(getattr(args, label))) for label in ('synth', 'place', 'gr', 'dr')}
    failed = set()
    if args.findings:
        with args.findings.open() as f:
            failed = {r['nets'] for r in csv.DictReader(f, delimiter='\t') if r['kind'] == 'no-wires'}
    for label, nets in stages.items():
        g = sum(n.ground for n in nets)
        c = sum(n.cap for n in nets)
        print(f'{label:6} {len(nets):6} nets  ground {g:.2f} fF  unique coupling {max(0., c-g)/2:.2f} fF  '
              f'incident total {c:.2f} fF  pairs {sum(n.pairs for n in nets)//2}  '
              f'median C {stats.median(n.cap for n in nets):.4f} fF  median Rmax {stats.median(n.rmax for n in nets):.2f} ohm')
    routed = [n for n in stages['dr'] if n.name not in failed]
    print(f'Excluded {len(stages["dr"]) - len(routed)} no-wires nets from comparisons')
    print('Histograms count DR/prediction in [0,.5), [.5,.8), [.8,1.25), [1.25,1.5), [1.5,2), [2,4), [4,inf]. Both zero count as 1.')
    rows = []
    for label in ('synth', 'place', 'gr'):
        normalize = label == 'synth' and not args.flat
        a = index(stages[label], normalize)
        b = index(routed, normalize)
        keys = sorted(a.keys() & b.keys())
        print(f'{label} vs dr: {len(keys)} unique endpoint matches')
        if not keys:
            continue
        pins = [loads[b[k].name] if args.pin_loads else 0 for k in keys]
        for attr in (['cap', 'rmax', 'load'] if args.pin_loads else ['cap', 'rmax']):
            def samples(nets):
                return [nets[k].cap + p if attr == 'load' else getattr(nets[k], attr) for k, p in zip(keys, pins)]
            pred, ref = samples(a), samples(b)
            print(attr, measure(pred, ref), histogram(pred, ref))
        if args.csv:
            for k, p in zip(keys, pins):
                x, y = a[k], b[k]
                rows.append((label, y.name, y.driver, len(y.sinks), p if args.pin_loads else '',
                             x.cap, y.cap, y.cap - x.cap, x.rmax, y.rmax, y.rmax - x.rmax))
        for low, high in [(1, 1), (2, 2), (3, 4), (5, 8), (9, 16), (17, math.inf)]:
            part = [k for k in keys if low <= len(k[1]) <= high]
            if part:
                print(f'  fanout {low:2}-{high:3}  {len(part):5} nets  C: ',
                      measure([a[k].cap for k in part], [b[k].cap for k in part]))
    if args.csv:
        with args.csv.open('w', newline='') as f:
            writer = csv.writer(f)
            writer.writerow(['stage', 'net', 'driver', 'fanout', 'pin_ff', 'pred_ff', 'dr_ff', 'error_ff',
                             'pred_ohm', 'dr_ohm', 'error_ohm'])
            writer.writerows(rows)


if __name__ == '__main__':
    main()
