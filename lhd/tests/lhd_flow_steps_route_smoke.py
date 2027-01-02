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
import shutil
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps_route'
root.mkdir()
data = Path('tech/lhdfake2n/base').absolute()
lhd = str(Path('lhd/lhd').absolute())
source = root / 'dut.v'
# The timing leaves the paths of the reset distribution out, and the net of many loads has its buffers since the global router: a restart has
# to know both.
source.write_text('''module dut(input clk, input rst, input en, input [15:0] a, input [15:0] b, output reg [16:0] y, output reg [79:0] h);
  reg [15:0] ra, rb;
  reg go;
  always @(posedge clk) begin
    go <= en ^ a[0];
    if (rst) begin ra <= 0; rb <= 0; y <= 0; end
    else begin ra <= a; rb <= b; y <= ra + rb; end
    h <= {80{go}} & {5{ra}};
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


def critical_slack(r):
    return [float(s.split('=')[1]) for s in r['recipe'] if s.startswith('detail_router.detour-slack-ps=')]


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
sized = json.loads((synth / 'route/post_size.json').read_text())['rounds']
assert len(critical_slack(ref)) == 1 and 1 < critical_slack(ref)[0] < 50, critical_slack(ref)  # 1% of the delay, about that of the 3.6 ns
for e in ['200-detail_router.route', '210-detail_router.timing', '220-detail_router.post_size', '230-detail_router.hold_repair',
          '260-physical_cache.store']:
    assert (w / 'steps' / e / 'entry/entry.json').exists(), e
entry = w / 'steps/200-detail_router.route/entry'
state = json.loads((entry / 'state.json').read_text())
assert Path(state['clock_landings']) == entry / 'clock_access.bin' and (entry / 'clock_access.bin').stat().st_size > 0
listing = subprocess.run([lhd, 'synth', '--workdir', str(w), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert re.search(r'200\s+detail_router\.route\s+done\s+\S+\s+entry', listing.stdout), listing.stdout

# A parallel experiment may copy a checkpoint while the original workdir
# starts a new placement. Only the copy's validated frame belongs to it.
copy = root / 'experiment'
shutil.copytree(w, copy)
frame = w / 'steps/200-detail_router.route/entry/frame.def'
saved_frame = frame.read_bytes()
try:
    frame.write_text('A different placement attempt\n')
    run([lhd, 'synth', '--workdir', str(copy), '--from', 'detail_router.route', '--until', 'detail_router.route'], 'copy_route')
    assert (copy / 'synth/route/routed.def').read_bytes() == (w / 'steps/210-detail_router.timing/entry/routed.def').read_bytes()
finally:
    frame.write_bytes(saved_frame)

# R3 on each step, latest first (a restart rewrites the entries after its step, never the one it starts from)
priorities = synth / 'route/route_timing.tsv'
priorities.write_text('prior route priorities\n')
for step in ['physical_cache.store', 'detail_router.hold_repair', 'detail_router.post_size', 'detail_router.timing', 'detail_router.route']:
    again = run([lhd, 'synth', '--workdir', str(w), '--from', step], 'from_' + step)
    assert priorities.exists() == (step != 'detail_router.route'), step
    got = files()
    for f in ref_files:
        assert got.get(f) == ref_files[f], (step, f)
    assert qor(again) == qor(ref), step
    assert names(again) == names(ref), (step, names(ref)[-6:], names(again)[-6:])
    assert measurements(again) == measurements(ref), (step, measurements(ref), measurements(again))
    assert critical_slack(again) == critical_slack(ref), step
    assert any(f'restarted at {step}' in r for r in again['recipe']), again['recipe']

# --only through `lhd step`: the hold repair alone (the retired LHD_HOLD_PRE_DEF: its entry holds the routed DEF before it)
only = run([lhd, 'step', 'detail_router.hold_repair', '--workdir', str(w)], 'only_hold')
assert any('stopped after detail_router.hold_repair' in r for r in only['recipe']), only['recipe']
assert (synth / 'route/routed.def').read_bytes() == ref_files['route/routed.def']
assert (w / 'steps/210-detail_router.timing/entry/routed.def').exists()

# R5: synth.dr.seed is read by detail_router.route: refused after it, accepted by it (not run here)
changed = run([lhd, 'step', 'detail_router.timing', '--workdir', str(w), '--set', 'synth.dr.seed=7'], 'r5', code=14)
assert 'synth.dr.seed=7' in changed['error']['message'] and 'detail_router.route' in changed['error']['message'], changed['error']

# The hold repair with a tolerance in proportion to the clock, and chains that share the setup slack of a path.
run([lhd, 'synth', '--workdir', str(w), '--from', 'detail_router.hold_repair', '--set', 'synth.dr.hold_setup_tolerance_percent=0.25',
     '--set', 'synth.dr.hold_path_setup=true'], 'hold')
assert any(r.get('kept') for r in json.loads((synth / 'route/post_hold.json').read_text())['rounds'])

# The sizing after it by trials on the timer: no change helps a path with time to spare, whatever the estimates say.
run([lhd, 'synth', '--workdir', str(w), '--from', 'detail_router.post_size', '--set', 'synth.dr.post_size_trials=1000'], 'trials')
trials = json.loads((synth / 'route/post_size.json').read_text())['rounds']
assert sized[0]['cells'] > 0 and trials[0]['cells'] == 0, (sized, trials)


# The shorter search is on by default. Prices remain independent of it.
def routed(option):
    run([lhd, 'synth', '--workdir', str(w), '--from', 'detail_router.route', '--until', 'detail_router.route', '--set', f'synth.dr.{option}'],
        option.split('=')[0])
    stats = json.loads((synth / 'route/stats.json').read_text())
    assert stats['nets_failed'] == 0, (option, stats)
    return stats


plain = ref_files['route/stats.json']
assert 'fill_price_updates' not in plain and 'nets_with_drive' not in plain, plain
assert routed('fill_cost=1')['fill_price_updates'] > 0
assert routed('drive_cost=true')['nets_with_drive'] > 0
assert routed('short_search=true')['expansions'] == plain['expansions']
assert plain['expansions'] < routed('short_search=false')['expansions'] / 2
routed('space_frac=0.02')

# `lhd route` takes the same settings for the placed frame and its global route.
alone = root / 'alone'
settings = {'gcell_hints': synth / 'route/gcell.hints', 'gcell_bind': 'true', 'gcell_repair': 'true', 'fill_cost': 1, 'space_frac': 0.02, 'short_search': 'true'}
run([lhd, 'route', f'def:{synth}/place/out.def', f'lef:{data}/tech.lef', f'lef:{data}/cells.lef', '--workdir', str(alone)]
    + [arg for key, value in settings.items() for arg in ('--set', f'route.{key}={value}')], 'alone')
stats = json.loads((alone / 'route/stats.json').read_text())
assert stats['fill_price_updates'] > 0 and stats['nets_failed'] == 0, stats

# Every cell has a site before the guides and the first wire. With sites_first=false each takes one when a net first needs it.
assert ref_files['route/stats.json'].get('settle_cells', 0) == 0, ref_files['route/stats.json']
run([lhd, 'synth', '--workdir', str(w), '--from', 'detail_router.route', '--until', 'detail_router.route', '--set', 'synth.dr.sites_first=false'], 'late')
assert files()['route/stats.json']['settle_cells'] > 0

# Under a missed setup target, one slot must reach a legal drive even
# when the first estimated gain would lose a pin on a long routed net.
# Keep electrical repairs in contention even after collapsing buffers at global route.
tight = root / 'tight'
lib = root / 'tight.lib'
lib.write_text(re.sub(r'(max_capacitance : )([.0-9]+);', lambda m: m[1] + str(round(float(m[2]) / 6, 7)) + ';',
                      (data / 'cells.lib').read_text()))
clock = root / 'tight.sdc'
clock.write_text('create_clock -name clk -period 0.060 [get_ports clk]\n')
replace = {str(w): str(tight), f'synth.liberty={data}/cells.lib': f'synth.liberty={lib}', f'synth.sdc={sdc}': f'synth.sdc={clock}'}
run([replace.get(a, a) for a in full] + [
    '--set', 'synth.dr.post_size_cells=1', '--set', 'synth.dr.hold_repair=false',
    '--set', 'synth.place.utilization=0.25', '--set', 'synth.place.allow_increase_area=false',
    '--set', 'synth.dr.short_search=true'], 'tight')
route = tight / 'synth/route'
# A missed target should protect both the clock frame and critical data.
# The same route needs both priorities to connect the design.
spacing = json.loads((route / 'stats.json').read_text())
assert spacing['soft_clock_runs'] > 0 and spacing['soft_signal_runs'] > 0, spacing
assert spacing['soft_spacing_clear'] > 0 and spacing['soft_spacing_fallbacks'] > 0, spacing
trial = json.loads((route / 'post_size.json').read_text())['rounds'][0]
assert trial['wns_before'] < 0, trial
assert trial['cells'] == trial['setup'] == 1 and trial.get('route_calls', 0) > 0, trial
assert trial['new_findings'] == 0 and trial['unrouted_after'] == 0, trial

# An asynchronous reset creates real reset pipeline stages. A routed
# restart must check those stages and exclude them from functional timing
# in the same way as an uninterrupted run.
reset = root / 'reset'
reset_rtl = root / 'reset.v'
reset_rtl.write_text('''module dut(input clk, rst, input [63:0] d, output reg [63:0] q);
  always @(posedge clk or posedge rst)
    if (rst) q <= 0;
    else q <= d ^ {q[62:0], q[63]};
endmodule
''')
replace = {str(w): str(reset), str(source): str(reset_rtl)}
original = run([replace.get(a, a) for a in full] + [
    '--set', 'synth.place.pcrs.reset_after_gr=true', '--set', 'synth.fanout.reset_max=16'], 'reset_full')
checks = original['qor']['place']['route']['reset_hold_checks']
assert checks > 0
resumed = run([lhd, 'synth', '--workdir', str(reset), '--from', 'detail_router.hold_repair'], 'reset_resume')
assert resumed['qor']['place']['route']['reset_hold_checks'] == checks
assert qor(resumed) == qor(original)
print('flow steps route smoke: ok')
