#!/usr/bin/env python3
"""synth.place.legroute.verdict_frame=legal: the stop judges the frame the router gets.

Right before the detailed route every cell of the handed-over frame gets its site (in memory, no
wire) and one plan at real capacity on that legal placement decides. A tiny design: with the real share at 80% the
legal frame passes and the flow routes (route/legal_verdict.json reports both frames); with 5% of the tracks the legal
frame fails, the gate's verdict is only reported, and the flow stops before pass 0 with error class unroutable."""
import json
import math
import os
import re
from pathlib import Path
import subprocess
import sys

root = Path(os.environ['TEST_TMPDIR']) / 'route_legal_verdict'
root.mkdir()
data = Path('inou/lefdef/tests/data')
source = root / 'dut.v'
source.write_text('''module dut(input clk, input [7:0] a, input [7:0] b, output reg [8:0] y);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    y <= ra + rb;
  end
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n')
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80',
        '--set', 'synth.place.legroute.area_restarts=0', '--set', 'synth.place.legroute.plan.tile_rounds=1',
        '--set', 'synth.place.legroute.verdict_frame=legal',
        # The verdicts below depend on the netlist: keep it apart from the default caps.
        '--set', 'synth.fanout.max=24', '--set', 'synth.fanout.clock_max=12']


def run(name, extra=(), code=0):
    result = root / (name + '.json')
    command = base + list(extra) + ['--workdir', str(root / name), '--result-json', str(result),
                                    '--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    (root / (name + '.log')).write_text(p.stderr)
    return value


fixed = ['--set', 'synth.place.utilization=0.30']
# The GR-only endpoint must refine a passing start, save the selected
# point and stop before detailed routing, even with area growth disabled.
search = ['--until', 'global_router', '--set', 'synth.place.legroute.plan.dense=true',
          '--set', 'synth.place.utilization=0',
          '--set', 'synth.place.area_search.max=0.7', '--set', 'synth.place.area_search.tolerance=0.03']
start = ['--set', 'synth.place.area_search.start=0.6']
hint = '--set synth.place.learn=on --until global_router'
tries = 'The next full run of this command tries '  # instead of a learning run, when the record has something to try
group = sys.argv[1] if len(sys.argv) > 1 else 'all'
if group in ('capacity', 'all'):
    passes = run('passes', fixed + ['--set', 'synth.place.legroute.real_share=0.8'])
    assert 'detail_router.route' in passes['recipe'], passes.get('error')
    verdict = json.loads((root / 'passes/synth/route/legal_verdict.json').read_text())
    assert not verdict['legal_frame']['failure']['failed'], verdict['legal_frame']['failure']
    assert verdict['legal_frame']['failure']['model'] == 'real, legal frame', verdict['legal_frame']['failure']
    assert verdict['gate_frame']['failure']['model'] == 'real, gate frame', verdict['gate_frame']['failure']
    assert verdict['settled'] > 0 and verdict['unsettled'] == 0, verdict
    assert (root / 'passes/synth/route/routed.def').is_file()

    # 5% of the tracks at real capacity: the gate frame fails too, but with verdict_frame=legal only the legal frame stops.
    stopped = run('stopped', fixed + ['--set', 'synth.place.legroute.real_share=0.05'], code=13)
    assert stopped['status'] == 'fail' and stopped['error']['class'] == 'unroutable', stopped.get('error')
    message = stopped['error']['message']
    assert 'legal frame' in message and 'legal_verdict.json' in message, message
    assert 'continue_on_failure=true' in stopped['error']['hint'], stopped['error']
    assert 'detail_router.route' not in stopped['recipe'], stopped['recipe']
    work = root / 'stopped/synth'
    verdict = json.loads((work / 'route/legal_verdict.json').read_text())
    assert verdict['legal_frame']['failure']['failed'], verdict['legal_frame']['failure']
    assert json.loads((work / 'route/unroutable.json').read_text())['failed']
    assert not (work / 'route/routed.def').exists(), 'nothing is routed'
    place_qor = json.loads((work / 'place/qor.json').read_text())
    assert place_qor['route']['stopped'] == 'unroutable' and place_qor['route']['verdict_frame'] == 'legal', place_qor['route']

    log = (root / 'stopped.log').read_text()
    assert log.count(tries) == 1 and hint not in log, log[-1500:]
    # The record has the places of the frame that failed.
    record = json.loads((root / 'stopped/place_difficulties.json').read_text())
    assert record['runs'][0]['verdict'] == 'failed' and record['difficulties'] and record['adjustments'], record
    assert record['runs'][0]['result']['overflow_tracks'] == verdict['legal_frame']['failure']['overflow_tracks'], record['runs']
    assert hint not in (root / 'passes.log').read_text()

    # Force pressure in the conservative plan. A previous fit can save rounds, but
    # the router must always check the real capacity, even on a hit.
    history = root / 'history'
    # A learned start can need the last round, which leaves none to save.
    history_base = [arg.replace('plan.tile_rounds=1', 'plan.tile_rounds=8') for arg in base] + fixed + ['--set', 'synth.place.learn=off']
    for attempt, share in enumerate(['0.8', '0.8', '0.9']):
        command = history_base + ['--workdir', str(history), '--until', 'global_router',
                                  '--set', 'synth.place.legroute.capacity_share=0.05',
                                  '--set', 'synth.place.legroute.plan.learn=on', '--set', 'synth.place.legroute.plan.dense=false',
                                  '--set', f'synth.place.legroute.real_share={share}']
        if attempt == 1:
            # Restart at the same placement. Repeating GP may change the seed.
            command[command.index('synth.place.legroute.plan.learn=on')] = 'synth.place.legroute.plan.learn=auto'
            command.extend(['--from', 'global_router'])
        p = subprocess.run(command, capture_output=True, text=True, timeout=180)
        assert p.returncode == 0, p.stderr[-1500:]
        plan = json.loads((history / 'synth/place/final/legroute_plan_selection.json').read_text())
        assert plan['history_hit'] == (attempt == 1), plan['gate']
        assert plan['failure']['model'] == 'real' and not plan['failure']['failed'], plan['failure']
        if attempt == 0:
            cold = plan
        elif attempt == 1:
            assert plan['rounds_run'] < cold['rounds_run'], plan['gate']
            assert plan['selected_round'] == cold['selected_round'], plan['gate']

    # Even under a very tight comfort budget, a dense solve should stop
    # immediately on a fit. An impossible cut gets bounded feedback and a
    # fresh full route, which still reports the capacity failure.
    for name, share in [('dense_fit', '0.8'), ('dense_cut', '0.05')]:
        work = root / name
        command = history_base + ['--workdir', str(work), '--until', 'global_router',
                                  '--set', 'synth.place.legroute.capacity_share=0.05',
                                  '--set', f'synth.place.legroute.real_share={share}']
        p = subprocess.run(command, capture_output=True, text=True, timeout=180)
        assert p.returncode == 0, p.stderr[-1500:]
        plan = json.loads((work / 'synth/place/final/legroute_plan_selection.json').read_text())
        assert plan['verdict']['model'] == 'real'
        assert plan['dense']['net_pops'] == 2000 and plan['dense']['global_rounds'] == 2
        assert ('--set synth.place.learn=on --until global_router' in p.stderr) == (name == 'dense_cut'), p.stderr[-1200:]
        if name == 'dense_fit':
            assert not plan['failure']['failed'] and plan['outcome'] == 'fits', plan['failure']
            assert plan['rounds_run'] == 1 and plan['gate']['resumes'] == 0, plan['gate']
            assert plan['gate']['final_residual'] == 0
        else:
            assert plan['failure']['failed'] and plan['dense']['minimum_cut_overflow'] > 0
            assert 2 < plan['rounds_run'] < 9 and plan['gate']['stop'] == 'no reduction in unavoidable cut overflow', plan['gate']
            # Spreading a few tiles goes on from the placement there is. With a new density weight all cells would move.
            spread = [e for e in json.loads((work / 'synth/place/final/placement_session.json').read_text())['events'] if e['phase'] == 'plan_rebalance']
            assert len(spread) == plan['gate']['resumes'] > 0, spread
            assert not any(e['density_reset'] or e['wirelength_restart'] for e in spread), spread

    # Exercise both defaults on a generated core without specifying either option.
    # Run past the GR checkpoint so the area search can publish its winner.
    # An over-ambitious start is bounded, and an explicit maximum is honored.
    for name, maximum in [('bounded', 0.80), ('manual', 0.65)]:
        options = ['--set', 'synth.place.legroute.real_share=0.8', '--set', 'synth.place.area_search.start=0.9']
        if name == 'manual':
            options.extend(['--set', f'synth.place.area_search.max={maximum}'])
        selected = run(name, options)
        # The manual case has three upper edge pins that need more than a
        # single track stub to reach a via landing and meet minimum area.
        assert selected['qor']['place']['route']['complete']
        point = (root / name / 'place_search.txt').read_text().split()
        assert point[0] == 'utilization' and float(point[1]) == maximum, point

if group in ('search', 'all'):
    trial = run('gr_search', search + start + ['--set', 'synth.place.legroute.real_share=0.8'])
    assert 'detail_router.route' not in trial['recipe']
    assert trial['qor']['place']['global_route']['verdict'] == 'passed'
    point = (root / 'gr_search/place_search.txt').read_text().split()
    assert float(point[1]) == 0.675, point
    # Both forced retuning and disabled reuse skip a saved start. Only retuning updates it.
    (root / 'retune').mkdir()
    memo = root / 'retune/place_search.txt'
    for mode in ('off', 'on'):
        memo.write_text('utilization 0.4000\ndensity 0.4500\n')
        run('retune', search + ['--set', 'synth.place.legroute.real_share=0.8', '--set', f'synth.place.tune={mode}'])
        assert 'starts from the remembered' not in (root / 'retune.log').read_text()
        assert float(memo.read_text().split()[1]) == (0.4 if mode == 'off' else 0.7)

    # Explicit cell density seeds the first trial, including the literal 0.5. With
    # the same workdir, changing the seed must override the previous winner.
    for target in (0.5, 0.6):
        opts = ['--until', 'global_router', '--set', 'synth.place.legroute.real_share=0.8',
                '--set', 'synth.place.area_restarts=1', '--set', f'synth.place.density={target}',
                '--set', 'synth.place.aspect=1.4']
        placed = run('seed', opts)['qor']['place']
        gp = json.loads((root / 'seed/synth/place/gp_history.json').read_text())
        assert gp['target_density'] == target, gp['target_density']
        assert placed['global_route']['verdict'] == 'passed'
        point_seed = (root / 'seed/place_search.txt').read_text().split()
        assert float(point_seed[3]) == target and float(point_seed[5]) == target, point_seed
        rows = [line.split() for line in (root / 'seed/synth/place/out.def').read_text().splitlines() if line.startswith('ROW ')]
        width = int(rows[0][7]) * int(rows[0][11])
        height = len(rows) * (int(rows[1][4]) - int(rows[0][4]))
        assert abs(width - 1.4 * height) <= 1.4 * (int(rows[1][4]) - int(rows[0][4])), (width, height)

    # An explicit outline owns its geometry even with the explicit automatic default.
    frame = run('frame', ['--until', 'global_router', '--set', 'synth.place.utilization=0',
                           '--set', 'synth.place.density=0.6', '--set', 'synth.place.die=0,0,90,70'])
    assert frame['qor']['place']['gp_target_density'] == 0.6
    assert not (root / 'frame/place_search.txt').exists()

    # Without a forced start, the previous point is rechecked. An impossible
    # search on a fresh workdir must never publish a successful utilization.
    retry = run('gr_search', search + ['--set', 'synth.place.legroute.real_share=0.8'])
    assert retry['qor']['place']['global_route']['verdict'] == 'passed'
    assert (root / 'gr_search/place_search.txt').read_text().split()[1] == point[1]
    # After an edit the design keeps the core it still routes in: one placement, not another search.
    original = source.read_text()
    source.write_text(original.replace('ra + rb', 'ra - rb'))
    edited = run('gr_search', search + ['--set', 'synth.place.legroute.real_share=0.8'])
    source.write_text(original)
    assert edited['qor']['place']['global_route']['verdict'] == 'passed'
    points = re.findall(r'core search: utilization ([0-9.]+) (\w+)', (root / 'gr_search.log').read_text())
    assert points == [(point[1], 'routable')], points
    assert (root / 'gr_search/place_search.txt').read_text().split()[1] == point[1]
    fail = run('gr_fail', search + start + ['--set', 'synth.place.legroute.real_share=0.05', '--set', 'synth.place.area_restarts=2'], code=7)
    assert 'not routable' in fail['error']['message'], fail['error']
    assert not (root / 'gr_fail/place_search.txt').exists()
    log = (root / 'gr_fail.log').read_text()
    assert log.count(tries) == 1 and hint not in log, log[-1500:]

if group not in ('detail', 'all'):
    raise SystemExit(0)

# With no guide margin and no second try for a net on two layers, GR fits at 79% but DR leaves an open.
# A full search must try a larger frame before saving a successful point.
# The crossed operands make the wiring dense enough for that, in the placement without a learned start and with the
# repairs that do not cut other nets.
source.write_text(source.read_text().replace(
    'y <= ra + rb;', 'y <= (ra & {rb[3:0], rb[7:4]}) + (rb | {ra[0], ra[1], ra[2], ra[3], ra[4], ra[5], ra[6], ra[7]});'))
# Seed 3 still needs a larger frame with two-priority track spacing.
feedback = ['--set', 'synth.place.core_margin_tracks=3', '--set', 'synth.place.legroute.real_share=0.95', '--set', 'synth.place.gp_seed=3',
            '--set', 'synth.place.area_search.start=0.79', '--set', 'synth.place.area_search.min=0.05',
            '--set', 'synth.dr.gcell_margin=0', '--set', 'synth.dr.gcell_cell_margin=0',
            '--set', 'synth.dr.gcell_repair=false', '--set', 'synth.dr.retry_frac=0',
            '--set', 'synth.place.area_restarts=2', '--set', 'synth.route.layers=met1:met2', '--set', 'synth.place.learn=off',
            '--set', 'synth.dr.partial_ripup=false',
            # The shorter search and the smaller retry budget close this open.
            '--set', 'synth.dr.short_search=false', '--set', 'synth.dr.budget_retry_mult=10']
trial = run('dr_feedback', feedback)
trace = (root / 'dr_feedback.log').read_text()
first, failure, retry = trace.partition('core search: utilization 0.7900 not routable')
assert failure and 'global route passes' in first, trace[-1400:]
assert 'core search: utilization 0.4200 routable' in retry, trace[-1400:]
assert trial['qor']['place']['route']['complete']
assert (root / 'dr_feedback/place_search.txt').read_text().split()[1] == '0.4200'

assert hint not in trace
floor = search + ['--set', 'synth.place.area_search.start=0.26', '--set', 'synth.place.legroute.real_share=0.05',
                  '--set', 'synth.place.area_restarts=2']
run('floor', floor, code=7)
floor_log = (root / 'floor.log').read_text()
assert 'utilization 0.2600 not routable' in floor_log and 'utilization 0.2500 not routable' in floor_log, floor_log[-1200:]
run('calibrated_fail', floor + ['--set', 'synth.place.learn=on'], code=7)
assert hint not in (root / 'calibrated_fail.log').read_text()
# Pin a single attempt just below the hard bin cap, as in the first trial.
single = feedback + ['--set', 'synth.place.utilization=0.79', '--set', f'synth.place.density={math.nextafter(0.8, 0.0)}']
incomplete = run('dr_open', single)
assert not incomplete['qor']['place']['route']['complete']
stats = json.loads((root / 'dr_open/synth/route/stats.json').read_text())
assert incomplete['qor']['place']['route']['open_nets'] == stats['verify_nets_without_wires'] + stats['verify_open_nets'] > 0
assert (root / 'dr_open.log').read_text().count(hint) == 1
run('dr_checkpoint', single + ['--until', 'detail_router.route'])
assert (root / 'dr_checkpoint.log').read_text().count(hint) == 1

# Missing setup on every point is not a routing failure. Restore the least
# negative measured WNS and keep its target in the restart memo.
sdc.write_text('create_clock -name clk -period 0.25 [get_ports clk]\n')
trial = run('timing', ['--until', 'global_router', '--set', 'synth.place.legroute.real_share=0.8',
                       '--set', 'synth.place.density=0.55', '--set', 'synth.place.area_restarts=3'])
sweep = (root / 'timing.log').read_text()
points = [(float(wns), float(d)) for d, wns in re.findall(r'core search: density ([0-9.]+) routable; WNS (-?[0-9.]+) ps', sweep)]
assert len(points) >= 2 and max(points)[0] < 0, (points, sweep[-800:])
selected = float((root / 'timing/place_search.txt').read_text().split()[3])
actual = trial['qor']['place']['global_route']['wns_ps']
assert abs(actual - max(points)[0]) < 0.01, (actual, points)
assert any(abs(d - selected) < 0.0001 and abs(wns - actual) < 0.01 for wns, d in points), (selected, actual, points)
print('ok')
