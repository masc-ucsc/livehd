#!/usr/bin/env python3
"""Flow steps of the route group: a tiny placed and routed design runs once with
lhd.steps=light, then every step from detail_router.route on restarts on its workdir (--from, and --only through `lhd step`).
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
w = root / 'w'
full = [lhd, 'synth', str(source), '--top', 'dut', '-q',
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


def qor(r):
    q = json.loads(re.sub(r'"([a-z_]*(seconds|_ms|ms|_s))": -?[0-9.e+-]+', r'"\1": "X"', json.dumps(r['qor'], sort_keys=True)))
    q['sta'].pop('incremental', None)
    return q


def names(r):
    return [p['name'] for p in r['phases']]


def measurements(r):
    return [s for s in r['recipe'] if s.startswith('pass.tmap.record.')]


synth = w / 'synth'
FILES = ['route/routed.def', 'route/stats.json', 'route/post_hold.json', 'route/worst_path.txt', 'route/worst_path_timing.tsv',
         'place/qor.json', 'place/pcrs_clock.json', 'place/tree_shapes_routed.tsv']


STATS = re.compile(rb'"([A-Za-z_]*(seconds|_ms|ms|_s))":-?[0-9.e+-]+')


def files():
    out = {f: (synth / f).read_bytes() for f in FILES if (synth / f).exists()}
    out['place/qor.json'] = STATS.sub(rb'"\1":X', out['place/qor.json'])  # the route's timer seconds are re-measured
    stats = json.loads(out['route/stats.json'])  # the router's own times (statistics) are re-measured by a detail_router.route restart
    out['route/stats.json'] = {k: v for k, v in stats.items() if not re.search(r'(^ms_|_ms$|_s$)', k)}
    t = json.loads((synth / 'timing.json').read_text())
    t.pop('incremental', None)
    out['timing.json'] = json.dumps(t, sort_keys=True)
    return out


ref = run(full, 'full')
ref_files = files()
assert len(measurements(ref)) == 1 and re.search(r'\.ports=[1-9]', measurements(ref)[0]), measurements(ref)
assert 'route/routed.def' in ref_files and 'route/post_hold.json' in ref_files, sorted(ref_files)
for e in ['200-detail_router.route', '210-detail_router.timing', '220-detail_router.post_size', '230-detail_router.hold_repair',
          '260-physical_cache.store']:
    assert (w / 'steps' / e / 'entry/entry.json').exists(), e
listing = subprocess.run([lhd, 'synth', '--workdir', str(w), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert re.search(r'200\s+detail_router\.route\s+done\s+\S+\s+entry', listing.stdout), listing.stdout

# R3 on each step, latest first (a restart rewrites the entries after its step, never the one it starts from)
for step in ['physical_cache.store', 'detail_router.hold_repair', 'detail_router.post_size', 'detail_router.timing', 'detail_router.route']:
    again = run([lhd, 'synth', '--workdir', str(w), '--from', step], 'from_' + step)
    got = files()
    for f in ref_files:
        assert got.get(f) == ref_files[f], (step, f)
    assert qor(again) == qor(ref), step
    assert names(again) == names(ref), (step, names(ref)[-6:], names(again)[-6:])
    assert measurements(again) == measurements(ref), (step, measurements(ref), measurements(again))
    assert any(f'restarted at {step}' in r for r in again['recipe']), again['recipe']

# --only through `lhd step`: the hold repair alone (the retired LHD_HOLD_PRE_DEF: its entry holds the routed DEF before it)
only = run([lhd, 'step', 'detail_router.hold_repair', '--workdir', str(w)], 'only_hold')
assert any('stopped after detail_router.hold_repair' in r for r in only['recipe']), only['recipe']
assert (synth / 'route/routed.def').read_bytes() == ref_files['route/routed.def']
assert (w / 'steps/210-detail_router.timing/entry/routed.def').exists()

# R5: synth.dr.seed is read by detail_router.route: refused after it, accepted by it (not run here)
changed = run([lhd, 'step', 'detail_router.timing', '--workdir', str(w), '--set', 'synth.dr.seed=7'], 'r5', code=14)
assert 'synth.dr.seed=7' in changed['error']['message'] and 'detail_router.route' in changed['error']['message'], changed['error']

# Every cell has a site before the guides and the first wire. With sites_first=false each takes one when a net first needs it.
assert ref_files['route/stats.json'].get('settle_cells', 0) == 0, ref_files['route/stats.json']
run([lhd, 'synth', '--workdir', str(w), '--from', 'detail_router.route', '--until', 'detail_router.route', '--set', 'synth.dr.sites_first=false'], 'late')
assert files()['route/stats.json']['settle_cells'] > 0
print('flow steps route smoke: ok')
