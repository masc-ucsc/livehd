#!/usr/bin/env python3
"""Flow steps, the placement boundaries (todo/livehd/3f-flowsteps.html, group 2): the entries of pass.pcrs.clock.final
and pass.place.final_legalize carry the placed graph, the frame DEF, the RC and the in-memory state the later steps
continue (the retained placement session, IO resynthesis, the area-retry carry; pass/place/placed_checkpoint.hpp).
R1: the graph saved in an entry iterates as the live one (LHD_STEPS_DEBUG). R2: each entry's frame DEF round-trips.
R3: a full run with lhd.steps=light, then --from pass.place.final_legalize and --from pass.pcrs.clock.final on its
workdir, and a fresh --until pass.place.optimize followed by --from pass.pcrs.clock.final, all give the same placement
DEF, routed DEF, timing.json and placement QoR as the uninterrupted run."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps_placed'
root.mkdir()
data = Path('inou/lefdef/tests/data').absolute()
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


def flow(w):
    return [lhd, 'synth', str(source), '--top', 'dut', '-q',
            '--set', f'synth.liberty={data}/sky130hd.lib', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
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


def same(a, b, what):
    for k in a:
        assert a[k] == b[k], f'{what}: {k} differs from the uninterrupted run'


w = root / 'w'
env = dict(os.environ, LHD_STEPS_DEBUG='1')
_, p = run(flow(w), 'full', env=env)
assert p.stderr.count('steps: R1 graph order same') >= 2 and 'R1 graph order DIFFERS' not in p.stderr, p.stderr[-3000:]  # R1
ref = outputs(w)
for step in ('170-pass.pcrs.clock.final', '180-pass.place.final_legalize'):
    entry = w / 'steps' / step / 'entry'
    state = json.loads((entry / 'state.json').read_text())
    assert state['frame_exact'] == 'true', (step, state['frame_exact'])  # R2
    assert state['session'] and (entry / 'session.bin').stat().st_size > 0, step
    files = {f['path'] for f in json.loads((entry / 'entry.json').read_text())['files']}
    assert {'graph', 'frame.def', 'session.bin'} <= files, (step, files)

# R3 on the full run's workdir: the later boundary first (the earlier restart writes a new entry of the later one)
run([lhd, 'synth', '--workdir', str(w), '--from', 'pass.place.final_legalize'], 'r180')
same(ref, outputs(w), '--from pass.place.final_legalize')
run([lhd, 'synth', '--workdir', str(w), '--from', 'pass.pcrs.clock.final'], 'r170')
same(ref, outputs(w), '--from pass.pcrs.clock.final')

# R3 from a partial run: --until pass.place.optimize writes the clock entry and stops
w2 = root / 'w2'
part, _ = run(flow(w2) + ['--until', 'pass.place.optimize'], 'until160')
assert part['steps']['partial'], part['steps']
run([lhd, 'synth', '--workdir', str(w2), '--from', 'pass.pcrs.clock.final'], 'w2_r170')
same(ref, outputs(w2), '--until pass.place.optimize, then --from pass.pcrs.clock.final')
print('ok')
