#!/usr/bin/env python3
"""Compare per-sink R and per-net C by synthesis color on a frozen flat design."""
import argparse
import collections
import csv
import json
import statistics
from pathlib import Path

from compare_spef import histogram, index, measure, read


def colors(owners, flat):
    def records(path):
        with path.open() as f:
            for line in f:
                r = json.loads(line)
                if r.get('code') == 'rcx-color':
                    yield r['message'], r['attrs']

    by_region = collections.defaultdict(set)
    for _, attrs in records(owners):
        if attrs['region'] != '0':
            by_region[attrs['region']].add(attrs['color'])
    unique = {k: next(iter(v)) for k, v in by_region.items() if len(v) == 1 and '0' not in v}
    return {name: unique.get(a['region']) for name, a in records(flat)}


def compare(labels, reference, models, excluded, writer=None):
    nets, paths = reference
    dr = index([n for n in nets if n.name not in excluded], False)
    stages = [(name, index(items, False), rs) for name, (items, rs) in models.items()]
    matched = set(dr).intersection(*(set(m) for _, m, _ in stages))
    if not matched:
        raise ValueError('no common endpoint sets, check that all SPEFs use the same flat graph')
    if not any(labels.values()):
        raise ValueError('no unique nonzero color owners, check both rcx-color diagnostics files')
    groups = collections.defaultdict(list)
    print('colors', len(set(labels.values()) - {None}), 'routed', len(dr), 'matched', len(matched))

    def add(metric, group, fanout, values, sink=''):
        for bucket in ('all', '1' if fanout == 1 else '2-4' if fanout <= 4 else '5-16' if fanout <= 16 else '17+'):
            groups[metric, group, bucket].append(values)
        if writer:
            writer.writerow([net.name, net.driver, sink, metric, group, fanout, *values])

    def color(pin):
        return labels.get(pin.rpartition(':')[0])

    for k in sorted(matched):
        net = dr[k]
        n = len(net.sinks)
        src = color(net.driver)
        kinds = set()
        for sink in net.sinks:
            dst = color(sink)
            kind = 'unknown' if not src or not dst else 'same' if src == dst else 'cross'
            kinds.add(kind)
            add('R', kind, n, [paths[net.name][sink]] + [rs[m[k].name][sink] for _, m, rs in stages], sink)
        # Never count a shared load once for every sink.
        kind = 'cross' if 'cross' in kinds else 'unknown' if 'unknown' in kinds else 'same'
        add('C', kind, n, [net.cap] + [m[k].cap for _, m, _ in stages])
    for key, rows in sorted(groups.items()):
        actual, *predictions = zip(*rows)
        for (stage, _, _), pred in zip(stages, predictions):
            ratios = [p / d for p, d in zip(pred, actual) if d]
            median = statistics.median(ratios) if ratios else float('nan')
            print(*key, stage, len(rows), f'DR median {statistics.median(actual):.4g} ratio {median:.3f}',
                  measure(pred, actual), histogram(pred, actual))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('owners', 'flat', 'dr'):
        parser.add_argument(name, type=Path)
    parser.add_argument('models', nargs='+', type=Path)
    parser.add_argument('--findings', type=Path)
    parser.add_argument('--csv', type=Path)
    args = parser.parse_args()
    excluded = set()
    if args.findings:
        with args.findings.open() as f:
            excluded = {r['nets'] for r in csv.DictReader(f, delimiter='\t') if r['kind'] == 'no-wires'}

    def load(path):
        paths = {}
        return list(read(path, paths=paths)), paths

    labels = colors(args.owners, args.flat)
    if len(set(args.models)) != len(args.models):
        parser.error('pass each model once')
    dr = load(args.dr)
    models = {str(path): load(path) for path in args.models}
    if args.csv:
        with args.csv.open('w', newline='') as out:
            writer = csv.writer(out)
            writer.writerow(['net', 'driver', 'sink', 'metric', 'color', 'fanout', 'dr', *models])
            compare(labels, dr, models, excluded, writer)
    else:
        compare(labels, dr, models, excluded)


if __name__ == '__main__':
    main()
