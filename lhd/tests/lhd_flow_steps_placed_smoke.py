#!/usr/bin/env python3
"""Flow steps, the placement boundaries: the entries of final_plan.clock_tree
and global_router carry the placed graph, the frame DEF, the RC and the in-memory state the later steps
continue (the retained placement session, IO resynthesis, the area-retry carry; pass/place/placed_checkpoint.hpp).
R1: the graph saved in an entry iterates as the live one (LHD_STEPS_DEBUG). R2: each entry's frame DEF round-trips.
R3: a full run with lhd.steps=light, then --from global_router and --from final_plan.clock_tree on its
workdir, and a fresh --until final_plan.optimize followed by --from final_plan.clock_tree, all give the same placement
DEF, routed DEF, timing.json and placement QoR as the uninterrupted run. The same for the restarts of a run that misses
its clock: only there the placement pulls the pins of slow paths together, and every entry has to keep these pulls."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps_placed'
root.mkdir()
data = Path('tech/lhdfake2n/base').absolute()
lhd = str(Path('lhd/lhd').absolute())
source = root / 'dut.v'
source.write_text('''module dut(input clk, input [15:0] a, input [15:0] b, output reg [16:0] y);
  reg [15:0] ra, rb;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    y <= ra + rb;
  end
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n')
fast = root / 'fast.sdc'
fast.write_text('create_clock -name clk -period 0.06 [get_ports clk]\n')


def flow(w, sdc=sdc):
    return [lhd, 'synth', str(source), '--top', 'dut', '-q',
            '--set', f'synth.liberty={data}/cells.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/tech.lef,{data}/cells.lef',
            '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
            '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80', '--set', 'lhd.steps=light',
            '--workdir', str(w)]


def run(args, name, code=0, env=None):
    result = root / (name + '.json')
    p = subprocess.run(args + ['--result-json', str(result)], capture_output=True, text=True, timeout=200, cwd=root,
                       env=env)
    value = json.loads(result.read_text()) if result.exists() else {}
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value, p


def outputs(w):
    s = w / 'synth'
    t = json.loads((s / 'timing.json').read_text())
    t.pop('incremental', None)
    return {'place/out.def': (s / 'place/out.def').read_text(), 'route/routed.def': (s / 'route/routed.def').read_text(),
            'timing.json': t, 'place/qor.json': results(json.loads((s / 'place/qor.json').read_text()))}


def results(q):
    # statistics (seconds) and the run's own paths are not results
    if isinstance(q, dict):
        return {k: results(v) for k, v in q.items()
                if not re.search(r'(seconds|_ms|ms|_s|_def)$', k)}
    if isinstance(q, list):
        return [results(v) for v in q]
    return q


def without_counters(out):
    # A restart after the timing of the placement seed evaluates the timer once less than the whole run.
    timing = {k: v for k, v in out['place/qor.json']['physical_timing'].items() if not k.endswith(('builds', 'evaluations'))}
    return {**out, 'place/qor.json': {**out['place/qor.json'], 'physical_timing': timing}}


def same(a, b, what):
    for k in a:
        assert a[k] == b[k], f'{what}: {k} differs from the uninterrupted run'


w = root / 'w'
env = dict(os.environ, LHD_STEPS_DEBUG='1')
_, p = run(flow(w), 'full', env=env)
assert p.stderr.count('steps: R1 graph order same') >= 2 and 'R1 graph order DIFFERS' not in p.stderr, p.stderr[-3000:]  # R1
ref = outputs(w)
for step in ('170-final_plan.clock_tree', '180-global_router'):
    entry = w / 'steps' / step / 'entry'
    state = json.loads((entry / 'state.json').read_text())
    assert state['frame_exact'] == 'true', (step, state['frame_exact'])  # R2
    assert state['session'] and (entry / 'session.bin').stat().st_size > 0, step
    files = {f['path'] for f in json.loads((entry / 'entry.json').read_text())['files']}
    assert {'graph', 'frame.def', 'session.bin'} <= files, (step, files)

# R3 on the full run's workdir: the later boundary first (the earlier restart writes a new entry of the later one)
run([lhd, 'synth', '--workdir', str(w), '--from', 'global_router'], 'r180')
same(ref, outputs(w), '--from global_router')
run([lhd, 'synth', '--workdir', str(w), '--from', 'final_plan.clock_tree'], 'r170')
same(ref, outputs(w), '--from final_plan.clock_tree')

# R3 from a partial run: --until final_plan.optimize writes the clock entry and stops
w2 = root / 'w2'
part, _ = run(flow(w2) + ['--until', 'final_plan.optimize'], 'until160')
assert part['steps']['partial'], part['steps']
run([lhd, 'synth', '--workdir', str(w2), '--from', 'final_plan.clock_tree'], 'w2_r170')
same(ref, outputs(w2), '--until final_plan.optimize, then --from final_plan.clock_tree')

# R3 where the clock is missed: the pulls of an entry are fractions, and the next entry has them unchanged
w4 = root / 'w4'
run(flow(w4, fast), 'fast')
ref = outputs(w4)
pulls = [(w4 / 'steps' / step / 'entry/option_pulls.extra.tsv').read_text() for step in ('140-fp_plan.frame', '180-global_router')]
assert pulls[0] == pulls[1] and any(0 < float(line.split('\t')[1]) < 1 for line in pulls[0].splitlines()), pulls[0][:500]
run([lhd, 'synth', '--workdir', str(w4), '--from', 'global_router'], 'fast_r180')
same(ref, outputs(w4), '--from global_router, missed clock')
run([lhd, 'synth', '--workdir', str(w4), '--from', 'fp_plan.frame'], 'fast_r140')
same(without_counters(ref), without_counters(outputs(w4)), '--from fp_plan.frame, missed clock')
assert (w4 / 'steps/180-global_router/entry/option_pulls.extra.tsv').read_text() == pulls[0]

# Stop at the handoff to inspect realized branches without running detail.
w3 = root / 'w3'
partial, _ = run(flow(w3) + ['--set', 'synth.fanout.audit=true', '--until', 'global_router'], 'until180')
assert partial['steps']['partial'], partial['steps']
audit = json.loads((w3 / 'synth/place/fanout.json').read_text())
assert audit['stage'] == 'placed' and audit['nets'] and not audit['unresolved']
assert not (w3 / 'synth/place/fanout_routed.json').exists()
print('ok')
