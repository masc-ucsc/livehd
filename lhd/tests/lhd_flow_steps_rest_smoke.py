#!/usr/bin/env python3
"""Checkpoint restart for the front end and early placement steps. A tiny placed and
routed design runs once with lhd.steps=light, then restarts on its workdir:
  - --from fp_plan.boundary_resynth (the mapped netlist, the IO store and the mapper options come from the entry) and
    --from fp_plan.frame (the timing seed's graph and weights, the IO flow) run to the end and give the same out.def,
    routed.def and timing.json;
  - --only final_plan.optimize and --from final_plan.virtual_buffers --until final_plan.optimize write the same entry of
    final_plan.clock_tree (frame, RC) as the full run;
  - --from fp_plan.buffer_cleanup starts at the nearest restart point (fp_plan.boundary_resynth);
  - --from pass.abc reruns from the start (the IO store as the recorded run started) and gives the same out.def;
  - a fresh --until pass.abc, then --from fp_plan.boundary_resynth, gives the full run's out.def."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps_rest'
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


def flow(w):
    return [lhd, 'synth', str(source), '--top', 'dut', '-q',
            '--set', f'synth.liberty={data}/cells.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/tech.lef,{data}/cells.lef',
            '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
            '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80', '--set', 'lhd.steps=light',
            '--workdir', str(w)]


def run(args, name, code=0):
    result = root / (name + '.json')
    p = subprocess.run(args + ['--result-json', str(result)], capture_output=True, text=True, timeout=200, cwd=root)
    value = json.loads(result.read_text()) if result.exists() else {}
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value


def outputs(w):
    s = w / 'synth'
    t = json.loads((s / 'timing.json').read_text())
    t.pop('incremental', None)
    return (s / 'place/out.def').read_text(), (s / 'route/routed.def').read_text(), t


def clock_entry(w):
    e = json.loads((w / 'steps/170-final_plan.clock_tree/entry/entry.json').read_text())
    return {f['path']: f['hash'] for f in e['files'] if f['path'] in ('frame.def', 'rc.json', 'net_weights.f64')}


w = root / 'w'
run(flow(w), 'full')
ref = outputs(w)
ref_clock = clock_entry(w)
resynth_report = w / 'synth/place/resynth.json'
ref_trials = json.loads(resynth_report.read_text())['attempts']
for step in ('110-fp_plan.boundary_resynth', '140-fp_plan.frame', '150-final_plan.virtual_buffers', '160-final_plan.optimize'):
    assert (w / 'steps' / step / 'entry/entry.json').exists(), step
assert (w / 'steps/010-compile/entry/entry.json').exists()

# the steps between two restart points: --only final_plan.optimize, and from virtual_buffers up to optimize
for name, extra in [('r160', ['--only', 'final_plan.optimize']),
                    ('r150', ['--from', 'final_plan.virtual_buffers', '--until', 'final_plan.optimize'])]:
    r = run([lhd, 'synth', '--workdir', str(w)] + extra, name)
    assert json.loads(resynth_report.read_text())['attempts'] == ref_trials, name
    assert clock_entry(w) == ref_clock, (name, clock_entry(w), ref_clock)
    assert any('stopped after final_plan.optimize' in x for x in r['recipe']), r['recipe']

# the mapped netlist onwards, to the end
r = run([lhd, 'synth', '--workdir', str(w), '--from', 'fp_plan.boundary_resynth'], 'r110')
assert outputs(w) == ref
assert any('restarted at fp_plan.boundary_resynth' in x for x in r['recipe']), r['recipe']

# global placement onwards (the timing seed's graph, weights and the IO flow come from the entry)
r = run([lhd, 'synth', '--workdir', str(w), '--from', 'fp_plan.frame'], 'r140')
assert outputs(w) == ref
assert any('restarted at fp_plan.frame from' in x for x in r['recipe']), r['recipe']

# a step without its own entry starts at the restart point before it
r = run([lhd, 'synth', '--workdir', str(w), '--from', 'fp_plan.buffer_cleanup', '--until', 'fp_plan.frame'], 'r120')
assert any('restarted at fp_plan.boundary_resynth' in x for x in r['recipe']), r['recipe']

# a rerun of the front end (the caches make compile and coloring cheap)
run([lhd, 'synth', '--workdir', str(w), '--from', 'pass.abc'], 'r030')
assert outputs(w)[0] == ref[0]

# a partial fresh run, then the rest of the flow from its checkpoint
w2 = root / 'w2'
r = run(flow(w2) + ['--until', 'pass.bsyn'], 'until030')
assert any('stopped after pass.abc' in x for x in r['recipe']), r['recipe']
assert not (w2 / 'synth/place/out.def').exists()
run([lhd, 'synth', '--workdir', str(w2), '--from', 'fp_plan.boundary_resynth'], 'w2r110')
assert outputs(w2) == ref
listing = subprocess.run([lhd, 'synth', '--workdir', str(w2), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert re.search(r'110\s+fp_plan\.boundary_resynth\s+\S+\s+\S*\s*entry', listing.stdout), listing.stdout
assert re.search(r'30\s+pass\.abc\s+done.*rerun', listing.stdout), listing.stdout
shutil.rmtree(root)
print('flow steps rest smoke: ok')
