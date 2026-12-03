#!/usr/bin/env python3
"""Flow steps of the route group (todo/livehd/3f-flowsteps.html, C): a tiny placed and routed design runs once with
lhd.steps=light, then every step from pass.route on restarts on its workdir (--from, and --only through `lhd step`).
Each restart must give the files of the uninterrupted run byte for byte (routed.def, timing.json, place/qor.json, the
post-route reports; place/qor.json with its seconds masked) and the same QoR (statistics masked) and phase list. An option read before the step is refused
(exit 14); one read by the step is accepted."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps_route'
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
w = root / 'w'
full = [lhd, 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80', '--set', 'lhd.steps=light',
        '--workdir', str(w)]


def run(args, name, code=0):
    result = root / (name + '.json')
    p = subprocess.run(args + ['--result-json', str(result)], capture_output=True, text=True, timeout=200, cwd=root)
    value = json.loads(result.read_text()) if result.exists() else {}
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value


def qor(r):
    q = json.loads(re.sub(r'"([a-z_]*(seconds|_ms|ms|_s))": -?[0-9.e+-]+', r'"\1": "X"', json.dumps(r['qor'], sort_keys=True)))
    q['sta'].pop('incremental', None)
    return q


def names(r):
    return [p['name'] for p in r['phases']]


synth = w / 'synth'
FILES = ['route/routed.def', 'route/stats.json', 'route/post_hold.json', 'route/worst_path.txt', 'route/worst_path_timing.tsv',
         'place/qor.json', 'place/pcrs_clock.json']


STATS = re.compile(rb'"([A-Za-z_]*(seconds|_ms|ms|_s))":-?[0-9.e+-]+')


def files():
    out = {f: (synth / f).read_bytes() for f in FILES if (synth / f).exists()}
    out['place/qor.json'] = STATS.sub(rb'"\1":X', out['place/qor.json'])  # the route's timer seconds are re-measured
    stats = json.loads(out['route/stats.json'])  # the router's own times (statistics) are re-measured by a pass.route restart
    out['route/stats.json'] = {k: v for k, v in stats.items() if not re.search(r'(^ms_|_ms$|_s$)', k)}
    t = json.loads((synth / 'timing.json').read_text())
    t.pop('incremental', None)
    out['timing.json'] = json.dumps(t, sort_keys=True)
    return out


ref = run(full, 'full')
ref_files = files()
assert 'route/routed.def' in ref_files and 'route/post_hold.json' in ref_files, sorted(ref_files)
for e in ['200-pass.route', '210-pass.route.timing', '220-pass.route.post_size', '230-pass.route.hold_repair',
          '260-pass.place.save']:
    assert (w / 'steps' / e / 'entry/entry.json').exists(), e
listing = subprocess.run([lhd, 'synth', '--workdir', str(w), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert re.search(r'200\s+pass\.route\s+done\s+\S+\s+entry', listing.stdout), listing.stdout

# R3 on each step, latest first (a restart rewrites the entries after its step, never the one it starts from)
for step in ['pass.place.save', 'pass.route.hold_repair', 'pass.route.post_size', 'pass.route.timing', 'pass.route']:
    again = run([lhd, 'synth', '--workdir', str(w), '--from', step], 'from_' + step)
    got = files()
    for f in ref_files:
        assert got.get(f) == ref_files[f], (step, f)
    assert qor(again) == qor(ref), step
    assert names(again) == names(ref), (step, names(ref)[-6:], names(again)[-6:])
    assert any(f'restarted at {step}' in r for r in again['recipe']), again['recipe']

# --only through `lhd step`: the hold repair alone (the retired LHD_HOLD_PRE_DEF: its entry holds the routed DEF before it)
only = run([lhd, 'step', 'pass.route.hold_repair', '--workdir', str(w)], 'only_hold')
assert any('stopped after pass.route.hold_repair' in r for r in only['recipe']), only['recipe']
assert (synth / 'route/routed.def').read_bytes() == ref_files['route/routed.def']
assert (w / 'steps/210-pass.route.timing/entry/routed.def').exists()

# R5: synth.route.seed is read by pass.route: refused after it, accepted by it (not run here)
changed = run([lhd, 'step', 'pass.route.timing', '--workdir', str(w), '--set', 'synth.route.seed=7'], 'r5', code=14)
assert 'synth.route.seed=7' in changed['error']['message'] and 'pass.route' in changed['error']['message'], changed['error']
print('flow steps route smoke: ok')
