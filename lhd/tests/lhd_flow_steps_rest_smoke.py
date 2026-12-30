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
  - a fresh --until pass.abc, then --from fp_plan.boundary_resynth, gives the full run's out.def;
  - a restart writes the recorded outputs again, but the netlist of a mapping only when it maps again."""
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
early_net, early_v = root / 'export', root / 'early.v'
r = run(flow(w2) + ['--until', 'pass.bsyn', '--emit-dir', f'lg:{early_net}', '--emit', f'verilog:{early_v}'], 'until030')
assert early_v.stat().st_size and any(early_net.iterdir()) and any((w2 / 'synth/net').iterdir())
assert sum(x.startswith('synth.export.trials=') for x in r['recipe']) == 1, r['recipe']
delivered = early_v.read_bytes()


def contents(directory):
    return {p.relative_to(directory): p.read_bytes() for p in directory.rglob('*') if p.is_file()}


delivered_lg = contents(early_net)
assert any('stopped after pass.abc' in x for x in r['recipe']), r['recipe']
assert not (w2 / 'synth/place/out.def').exists()
# Keep the mapped checkpoint virtual even with an SDC. Disabling the
# virtual model for mapping requires a new checkpoint.
assert not any(x.startswith('synth.fanout.realized') for x in r['recipe']), r['recipe']
r = run([lhd, 'synth', '--workdir', str(w2), '--only', 'fp_plan.boundary_resynth',
         '--set', 'synth.place.virtual_buffers.repeaters=false'], 'changed_buffers', code=14)
assert r['error']['class'] == 'checkpoint' and 'synth.backsynth.virtual_buffers' in r['error']['message'], r['error']
run([lhd, 'synth', '--workdir', str(w2), '--from', 'fp_plan.boundary_resynth'], 'w2r110')
assert outputs(w2) == ref
assert early_v.read_bytes() == delivered
assert contents(early_net) == delivered_lg


def restart(w, name, *args):
    p = subprocess.run([lhd, 'synth', '--workdir', str(w), *args], capture_output=True, text=True, timeout=200, cwd=root)
    assert p.returncode == 0, (name, p.returncode, p.stderr[-3000:])
    return p.stderr


def netlist(directory, name):
    text = root / f'{name}.v'
    subprocess.run([lhd, 'compile', f'lg:{directory}', '--top', 'dut', '--workdir', str(root / f'{name}_read'), '--emit', f'verilog:{text}', '-q'],
                   check=True, cwd=root)
    return text.read_text()


def mapped(w, *options):
    """A run that stops at the mapping with three outputs: the last one is the long spelling of lg:."""
    out = root / f'{w.name}.v', root / f'{w.name}_synth', root / f'{w.name}_lg'
    run(flow(w) + ['--until', 'pass.abc', '--emit', f'verilog:{out[0]}', '--emit-dir', f'synth-lg:{out[1]}', '--emit-dir', f'lgraph:{out[2]}', *options],
        w.name)
    return out


def written(out, name):
    return out[0].read_text(), netlist(out[1], f'{name}_synth'), netlist(out[2], f'{name}_lg')


# All three hold the synthesis netlist. A restart after the mapping leaves them alone, one that maps again writes them.
w3 = root / 'w3'
out = mapped(w3)
first = written(out, 'first')
restart(w3, 'kept', '--from', 'fp_plan.boundary_resynth')
assert written(out, 'kept') == first
source.write_text(source.read_text().replace('ra + rb', 'ra - rb'))
restart(w3, 'again', '--from', 'compile', '--until', 'pass.abc', '--set', 'synth.fanout.max=2')
again = written(out, 'again')
assert all(a != b for a, b in zip(again, first))
assert again == written(mapped(root / 'w4', '--set', 'synth.fanout.max=2'), 'fresh')
# One that maps again and goes on has another netlist for lg: and verilog: in the end. It leaves those of the stop, and says so.
source.write_text(source.read_text().replace('ra - rb', 'ra ^ rb'))
notes = restart(w3, 'on', '--from', 'pass.color', '--until', 'fp_plan.frame')
last = written(out, 'last')
assert last[1] != again[1] and (last[0], last[2]) == (again[0], again[2])
assert sorted(re.findall(r'lhd synth: (\S+) keeps the netlist of an earlier mapping', notes)) == sorted(map(str, (out[0], out[2]))), notes

# Without virtual trees the stop has no netlist to export. The output is that of the whole run, and the rest of the flow writes it.
abc = ['--set', 'synth.mapper=abc', '--emit', f'verilog:{root}/abc.v']
run(flow(root / 'w5') + abc + ['--until', 'pass.abc'], 'abc_stop')
assert not (root / 'abc.v').exists()
restart(root / 'w5', 'abc_rest', '--from', 'fp_plan.boundary_resynth')
rest = (root / 'abc.v').read_text()
run(flow(root / 'w6') + abc, 'abc_full')
assert rest == (root / 'abc.v').read_text()

listing = subprocess.run([lhd, 'synth', '--workdir', str(w2), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert re.search(r'110\s+fp_plan\.boundary_resynth\s+\S+\s+\S*\s*entry', listing.stdout), listing.stdout
assert re.search(r'30\s+pass\.abc\s+done.*rerun', listing.stdout), listing.stdout
shutil.rmtree(root)
print('flow steps rest smoke: ok')
