# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Run local placement and routing with one connected PCRS search."""
import argparse
from collections import Counter
from itertools import zip_longest
import csv
import json
import math
from pathlib import Path
import re
import shlex
import subprocess
import sys


def read(path):
    return json.loads(path.read_text())


def route_memory(plan, output, worker_peaks):
    # These processes run in sequence. Keep worker and connected peaks
    # separate so a large chip-wide search isn't attributed to a worker.
    # Reconstruct the stages from disk also on --from check.
    workers = plan['chunks']
    peaks = dict(worker_peaks)
    if len(workers) > 1:
        for i in range(len(workers)):
            path = output / str(i) / 'signals.json'
            invocation = read(path).get('synthesis_invocation', {}) if path.is_file() else {}
            peaks[f'{i}/signals'] = invocation.get('parent_peak_rss_bytes')
        for name in ('chip', 'check'):
            path = output / name / 'process_peak.json'
            peaks[name] = read(path)['peak_rss_bytes'] if path.is_file() else None
    measured = {k: v for k, v in peaks.items() if v}
    largest = max(measured, key=measured.get, default=None)
    return dict(unpartitioned_estimate_bytes=plan.get('memory_prediction', {}).get('whole_design_bytes'),
                largest_worker_estimate_bytes=max((c.get('estimated_bytes', 0) for c in workers), default=0),
                process_peak_rss_bytes=peaks, largest_measured_stage=largest,
                largest_measured_rss_bytes=measured.get(largest), all_stages_measured=len(measured) == len(peaks))


def same_crossings(a, b):
    # Older fixed-wire packets lack placement rows. Geometry, layers,
    # terminal identities and all other records still have to match.
    def records(stream):
        return (line for line in stream if not line.startswith(b'ROW '))
    with a.open('rb') as before, b.open('rb') as after:
        return all(x == y for x, y in zip_longest(records(before), records(after)))


def timing_summary(path):
    timing, = read(path)['designs']
    holds = [s['hold'] for s in timing.get('endpoint_slacks', []) if s.get('hold') is not None]
    return dict(cells=timing['cells'], area_um2=timing['area'], unclocked_flops=timing['unclocked_flops'],
                hold_endpoints=len(holds), hold_violations=sum(h < 0 for h in holds),
                clocks=timing['setup_summary']['clock_frequencies'])


def physical_areas(place, step):
    # Use the physical view at the selected stop. Placement cell area
    # predates the clock tree and Liberty area can differ from LEF.
    stage = place.get('route' if step == 'detail_router' else 'global_route', {})
    result = {k: place[k] for k in ('core_area_um2', 'macro_reserved_area_um2', 'cell_available_area_um2')
              if k in place}
    if 'cell_area_um2' in stage:
        result['cell_area_um2'] = stage['cell_area_um2']
    return result


def cell_density(report):
    if 'cell_area_um2' in report and report.get('cell_available_area_um2', 0) > 0:
        report['cell_density'] = report['cell_area_um2'] / report['cell_available_area_um2']


def clock_period(sdc):
    """Resolve the common single-period SDC shorthand without executing Tcl."""
    variables = dict(re.findall(r'(?m)^\s*set\s+(\w+)\s+([.\deE+-]+)\s*$', sdc))
    values = set()
    for line in sdc.replace('\\\n', ' ').splitlines():
        if not line.lstrip().startswith('create_clock '):
            continue
        period = re.search(r'-period\s+([^\s]+)', line)
        if not period:
            return None
        word = period[1].strip('{}')
        word = variables.get(word[1:], '') if word.startswith('$') else word
        try:
            values.add(float(word))
        except ValueError:
            return None
    if len(values) == 1:
        value = values.pop()
        if math.isfinite(value) and value > 0:
            return value
    return None


def constraints(packet, sdc, design, explicit):
    """Keep branches of the same source in one clock domain on a cut."""
    with (packet / 'ports.tsv').open() as stream:
        clocks = {r['terminal']: r['net_index'] for r in csv.DictReader(stream, delimiter='\t')
                  if r['clock'] == '1' and r['direction'] == 'INPUT'}
    roots = {}
    root_file = packet.parent / 'clock_roots.tsv'
    if root_file.is_file():
        with root_file.open() as stream:
            for row in csv.DictReader(stream, delimiter='\t'):
                roots.setdefault(row['net_index'], set()).add(row['port'])
    incoming = [p for p in clocks if re.fullmatch(r'port_\d+(?:_\d+)?_*', p) and p not in roots.get(clocks[p], ())]
    if not incoming:
        return sdc
    # Rewrite only literal clock-port selectors, including common scalar
    # Tcl variables. Preserve waveform, units, exceptions and IO delays.
    scalar = dict(re.findall(r'(?m)^\s*set\s+(\w+)\s+\{?([\w.]+)\}?\s*$', sdc))
    groups = {}
    unresolved = set(incoming)
    for pin in incoming:
        owners = roots.get(clocks[pin], ())
        if len(owners) == 1:
            groups.setdefault(next(iter(owners)), []).append(pin)

    def expand(match):
        word = match[1]
        name = scalar.get(word[1:]) if word.startswith('$') else word
        if name not in groups:
            return match[0]
        pins = groups[name]
        unresolved.difference_update(pins)
        return '[get_ports {' + ' '.join(([name] if name in clocks else []) + pins) + '}]'

    sdc = re.sub(r'\[get_ports\s+\{?(\$?[\w.]+)\}?\s*\]', expand, sdc)
    if not unresolved:
        return sdc
    # Old frame packets have no source table. Only use a common clock
    # when the design specifies one period or the caller supplies it.
    period = explicit if explicit is not None else clock_period(sdc)
    if not period or not math.isfinite(period) or period <= 0:
        raise ValueError('ambiguous clock period on a cut, supply --cut-period in SDC time units')
    if len(unresolved) == len(clocks):
        units = [line for line in sdc.splitlines() if line.lstrip().startswith('set_units ')]
        sdc = '\n'.join([f'current_design {design}', *units])
    ports = ' '.join(sorted(unresolved))
    return sdc + f'\ncreate_clock [get_ports {{{ports}}}] -name chunk_inputs -period {period}\n'


def split_schedule(plan, report):
    schedule = report['worker_schedule']
    schedules = [dict(balance=schedule['balance'], sinks={}) for _ in plan['chunks']]
    for name, decision in schedule['sinks'].items():
        match = re.fullmatch(r'worker(\d+)\.(.+)', name)
        if not match or int(match[1]) >= len(schedules):
            raise ValueError(f'no worker owns scheduled pin {name}')
        schedules[int(match[1])]['sinks'][match[2]] = decision
    return schedules


def settings(argv):
    result = {}
    for i, arg in enumerate(argv):
        if arg == '--':
            break
        if arg == '--set' or arg.startswith('--set='):
            pair = argv[i+1] if arg == '--set' else arg[6:]
            key, _, value = pair.partition('=')
            result[key] = value
    return result


def recipe_settings(argv, cwd):
    """Read the parent run's --config file (lhd's TOML subset); its --set values win."""
    path = None
    for i, arg in enumerate(argv):
        if arg == '--':
            break
        if arg == '--config':
            path = argv[i+1]
        elif arg.startswith('--config='):
            path = arg[9:]
    result, table = {}, ''
    if path:
        for line in (cwd / path).read_text().splitlines():
            line = re.sub(r'("[^"]*")|#.*', lambda m: m[1] or '', line).strip()
            if line.startswith('['):
                table = line[1:-1].strip()
            elif '=' in line:
                key, _, value = line.partition('=')
                value = value.strip()
                result[f'{table}.{key.strip()}'] = value[1:-1] if value.startswith('"') else value
    return result


def arguments(values):
    return [arg for key, val in values.items() for arg in ('--set', f'{key}={val}')]


def frame_libraries(frames, output, config):
    """Carry the parent synthesis's generated SRAM views into mapped-DEF runs."""
    root = frames.parent
    table = root / 'sram.txt'
    if not table.is_file():
        return []
    with table.open() as stream:
        macros = {row['macro'] for row in csv.DictReader(stream, delimiter='\t')}
    # The workdir can outlive the design. Only use masters instantiated in
    # this frame, never all the files left over in the SRAM directory.
    used = set()
    with (frames / 'out.def').open() as stream:
        for line in stream:
            if line.startswith('COMPONENTS '):
                break
        for line in stream:
            if line.startswith('END COMPONENTS'):
                break
            fields = line.split(None, 3)
            if len(fields) >= 3 and fields[0] == '-' and fields[2] in macros:
                used.add(fields[2])
    if not used:
        return []
    lef = root / 'sram.lef'
    libraries = [root / 'sram' / (master + '.lib') for master in sorted(used)]
    for path in [lef, *libraries]:
        if not path.is_file():
            raise ValueError(f'missing generated SRAM view {path}, rebuild the parent frame')
    config['synth.lef'] += ',' + str(lef)
    # One Liberty per master can exceed the system's argument length limit.
    # Use the same list for local routing, connected PCRS and final timing.
    paths = [str(path) for path in libraries]
    if supplied := config.pop('synth.macro_liberty', ''):
        paths.append(supplied)
    views = output / 'frame_libraries.toml'
    views.write_text('[synth]\nmacro_liberty = "' + ','.join(paths) + '"\n')
    return ['--config', str(views)]


def verify_contacts(table, interfaces):
    """Check both endpoints against the reserved chip tracks, including feedthroughs."""
    expected = set()
    pairs = Counter()
    with table.open() as stream:
        for row in csv.DictReader(stream, delimiter='\t'):
            a, b = row['driver'], row['receiver']
            pairs[tuple(sorted((int(a), int(b))))] += 1
            for home, direction in ((a, 'OUTPUT'), (b, 'INPUT')):
                key = (row['terminal'], home, direction, row['layer'], row['x_dbu'], row['y_dbu'])
                if key in expected:
                    raise ValueError(f'duplicate crossing in {table}: {key}')
                expected.add(key)
    with interfaces.open() as stream:
        for row in csv.DictReader(stream, delimiter='\t'):
            key = tuple(row[k] for k in ('terminal', 'worker', 'direction', 'layer', 'x_dbu', 'y_dbu'))
            if row['paired'] != '1' or key not in expected:
                raise ValueError(f'unplanned crossing in {interfaces}: {key}')
            expected.remove(key)
    if expected:
        raise ValueError(f'missing crossing in {interfaces}: {min(expected)}')
    return [dict(workers=list(pair), crossings=count) for pair, count in sorted(pairs.items())]


def run(exe, argv):
    parser = argparse.ArgumentParser(prog='lhd synth chunk route', description=__doc__, allow_abbrev=False)
    parser.add_argument('--workdir', required=True, type=Path, help='parent synth workdir produced with place.chunk.run=frames')
    parser.add_argument('--output', type=Path, help='worker and clock results, default WORKDIR/chunk_route')
    parser.add_argument('--cut-period', type=float, help='period for local cut inputs if the SDC has no single numeric period')
    parser.add_argument('--until', choices=['signals', 'pcrs', 'global_router', 'detail_router'], default='detail_router')
    parser.add_argument('--from', dest='start', choices=['signals', 'pcrs', 'global_router', 'check'], default='signals')
    parser.add_argument('--set', action='append', default=[], metavar='KEY=VALUE')
    args = parser.parse_args(argv)
    work = args.workdir.resolve()
    frames = work / 'synth/place'
    output = args.output.resolve() if args.output else work / 'chunk_route'
    inv = read(work / 'synth/manifest.json')['invocation']
    plan, = read(frames / 'fp_chunks.json')
    parents = plan['chunks']
    if not parents:
        raise ValueError('the frame plan has no workers')
    cwd = Path(inv['cwd'])
    overrides = settings([word for s in args.set for word in ('--set', s)])
    base = recipe_settings(inv['argv'], cwd) | settings(inv['argv']) | overrides
    keep = ('synth.liberty', 'synth.lef', 'synth.sdc', 'synth.macro_liberty', 'synth.wire_rc', 'synth.rcx_rules',
            'synth.place.pg', 'synth.place.handoff.taps', 'synth.place.grid.route', 'synth.route.layers', 'synth.tech_node_nm',
            'lhd.jobs', 'lhd.ram_budget_gb')
    config = {k:v for k, v in base.items() if k in keep or k.startswith(('synth.clock.', 'synth.dr.', 'synth.timing.'))}
    config.update(overrides)
    config.update({'synth.place': 'true', 'synth.clock.tree': 'true', 'synth.clock.tree.after_gr': 'true',
                   'synth.place.virtual_buffers.after_gr': 'true'})
    if not config.get('synth.sdc') or not config.get('synth.lef') or not config.get('synth.liberty'):
        raise ValueError('supply synth.lef, synth.liberty and synth.sdc in the frame recipe or with --set')
    sdc = (cwd / config['synth.sdc']).read_text()
    design = plan['design']
    if not re.fullmatch(r'[a-zA-Z_][a-zA-Z_0-9$]*', design):
        raise ValueError(f'unsupported worker module name {design!r}')
    output.mkdir(parents=True, exist_ok=True)
    library_args = frame_libraries(frames, output, config)
    if args.start == 'check' and args.until not in ('global_router', 'detail_router'):
        raise ValueError('--from check needs routed workers')
    top = output / 'worker.v'
    top.write_text(f'module {design}(input a,output z); assign z=a; endmodule\n')
    # Worker inputs are mapped DEFs. The HDL stub carries only the top
    # declaration required by the synth command, never any chip modules.
    indices = range(len(parents))
    worker_peaks = {}
    def worker(i):
        return output / str(i)

    def invoke(folder, step, cmd):
        cmd = cmd + library_args
        folder.mkdir(parents=True, exist_ok=True)
        log = folder / (step + '.log')
        print(f'{folder.name} {step}', file=sys.stderr, flush=True)
        with log.open('w') as stream:
            stream.write(shlex.join([str(exe), *cmd])+'\n')
            stream.flush()
            proc = subprocess.run([exe, *cmd], cwd=cwd, stdout=stream, stderr=subprocess.STDOUT)
        if proc.returncode:
            result = folder / (step + '.json')
            message = read(result).get('error', {}) if result.exists() else log.read_text()[-640:]
            raise ValueError(f'{step} failed at {folder}, see {log}\n{message}')

    def local(i, collect=False):
        path = worker(i)
        path.mkdir(parents=True, exist_ok=True)
        packet = frames / 'workers' / str(i)
        local = path / 'local.sdc'
        if collect or len(parents) == 1:
            local.write_text(constraints(packet, sdc, design, args.cut_period))
        elif not local.is_file():
            raise ValueError(f'missing signal constraints at {local}, restart from signals')
        values = config | {'synth.sdc': local, 'synth.route': 'true', 'synth.place.learn': 'off', 'synth.place.fp': 'false',
                           'synth.place.macro': 'none', 'synth.place.chunk.run': 'local', 'synth.input_mapped_def': packet / 'out.def',
                           'synth.place.floorplan': packet / 'fixed.def', 'synth.place.start_map': packet / 'seed.tsv'}
        step = 'signals' if collect else args.until
        cmd = ['synth', str(top), '--top', design, '--workdir', str(path / 'work'), '--stats', '--result-json', str(path / (step+'.json'))]
        if collect or step == 'global_router':
            cmd += ['--until', 'global_router']
        if collect:
            values['synth.place.chunk.clock'] = 'collect'
        elif len(parents) > 1:
            values['synth.place.chunk.clock'] = path / 'schedule.json'
        if not collect and (len(parents) > 1 or args.start == 'global_router'):
            cmd += ['--from', 'global_router']
        if args.start != 'check':
            invoke(path, step, cmd + arguments(values))
        place = path / 'work/synth/place'
        if collect:
            if not (place / 'signals.def').is_file():
                raise ValueError(f'no stable signal frame at {place}')
            return
        failure = read(place / 'qor.json').get('legroute', {}).get('failure', {})
        if failure.get('failed'):
            raise ValueError(f'worker {i} failed global routing, see {place}/qor.json')
        report = read(path / (step+'.json'))
        worker_peaks[f'{i}/{step}'] = report.get('synthesis_invocation', {}).get('parent_peak_rss_bytes')
        q = report.get('qor', {}).get('place', {})
        del report
        route = q.get('route', {})
        if step == 'detail_router' and 'complete' not in route:
            raise ValueError(f'worker {i} did not reach detailed routing')
        # Placement counts precede the clock tree, buffer realization and
        # routed repairs. Use the final timed cells and include macro area.
        timed = timing_summary(path / 'work/synth/timing.json')
        state = {key: route[key] for key in ('complete', 'open_nets', 'unrouted', 'findings', 'wns_ps') if key in route}
        result = dict(worker=i, **timed, **state, **physical_areas(q, step))
        cell_density(result)
        return result

    def connected(check):
        folder = output / ('check' if check else 'chip')
        cmd = ['pcrs-replay', str(frames / 'out.def'), str(folder)]
        if check:
            cmd.append('--check-metal' if args.until == 'detail_router' else '--check')
        snapshots = []
        for i in indices:
            directory = worker(i) / 'work/synth'
            if not check:
                frame = directory / 'place/signals.def'
                rc = directory / 'place/signals.rc'
            elif args.until == 'detail_router':
                frame = directory / 'route/routed.def'
                rc = directory / 'route/worker.rc'
            else:
                frame = directory / 'place/worker.def'
                rc = directory / 'place/worker.rc'
            if not frame.is_file():
                raise ValueError(f'missing worker frame {frame}')
            cmd += ['--worker-def', str(frame)]
            snapshots.append(rc)
        if check or any(rc.is_file() for rc in snapshots):
            for rc in snapshots:
                if not rc.is_file():
                    raise ValueError(f'missing worker parasitics {rc}')
                cmd += ['--worker-rc', str(rc)]
        cmd += ['synth', str(top), '--top', design, '--workdir', str(folder / 'work')]
        invoke(folder, 'check' if check else 'pcrs', cmd + arguments(config | {'synth.route': 'true'}))
        table = frames / 'workers/connections.tsv'
        pairs = verify_contacts(table, folder / 'interfaces.tsv') if table.is_file() else []
        if check:
            fixed = output / 'chip/crossings.def'
            if table.is_file() and fixed.is_file() and not same_crossings(fixed, folder / 'crossings.def'):
                raise ValueError('the routed worker contacts differ from the unified clock plan')
            coverage = read(folder / 'coverage.json')
            return coverage | timing_summary(folder / 'timing.json') | dict(crossings_by_pair=pairs)
        return read(folder / 'pcrs_clock.json')

    if len(parents) > 1:
        # A barrier separates the signal GR from the single useful-skew
        # solve. Reopen only a single routing grid at any time.
        if args.start == 'signals':
            for i in indices:
                local(i, True)
        if args.until == 'signals':
            return
        if args.start in ('signals', 'pcrs'):
            report = connected(False)
            for i, schedule in enumerate(split_schedule(plan, report)):
                (worker(i) / 'schedule.json').write_text(json.dumps(schedule))
        if args.until == 'pcrs':
            return
    elif args.until in ('signals','pcrs'):
        raise ValueError('a single worker uses the integrated PCRS stage, use --until global_router or detail_router')
    results = [local(i) for i in indices]
    summary = dict(design=design, stage=args.until, scope='workers', chunks=results)
    if len(parents) > 1:
        summary['connected_timing'] = connected(True)
        coverage = summary['connected_timing']
        if args.until == 'detail_router' and 'crossings' in coverage:
            summary['unverified_crossings'] = coverage['crossings'] - coverage['metal_verified']
            checked = coverage.get('crossing_nets_checked', 0)
            summary['connections_complete'] = (checked > 0 or not coverage['crossings']) and not (
                summary['unverified_crossings'] or coverage.get('crossing_open_nets') or coverage['disconnected_supplies']) and all(
                c.get('complete') and not c.get('open_nets') and not c.get('unrouted') for c in results)
            summary['boundary_clean'] = coverage['boundary_findings'] == coverage['supply_shorts'] == 0
            summary['complete'] = summary['connections_complete'] and summary['boundary_clean']
    else:
        keys = ('cells', 'area_um2', 'unclocked_flops', 'hold_endpoints', 'hold_violations', 'clocks')
        summary['connected_timing'] = {k: results[0][k] for k in keys}
        if args.until == 'detail_router':
            summary['complete'] = results[0]['complete']

    # The chip density is weighted by usable area. In a macro-heavy
    # plan, a mean of the worker densities can be very misleading.
    for key in ('core_area_um2', 'macro_reserved_area_um2', 'cell_available_area_um2', 'cell_area_um2'):
        if all(key in r for r in results):
            summary[key] = sum(r[key] for r in results)
    cell_density(summary)
    summary['routing_memory'] = route_memory(plan, output, worker_peaks)
    (output / 'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    print(json.dumps(summary, indent=2))
