#!/usr/bin/env python3
"""Flow steps: a tiny placed and routed design runs once with lhd.steps=light, then
restarts on its workdir. R3 on the two wired steps: --from signoff.timing (cold STA) gives the same timing.json, placement
QoR and result phases as the full run; --only final_plan.clock_tree (`lhd step`) gives the same pcrs_clock.json. R5: an
option read before the step is refused (exit 14, the key named); unknown or not restartable steps are usage errors."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'flow_steps'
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
    return value, p


def strip_stats(q):
    return re.sub(r'"([a-z_]*(seconds|_ms|ms|_s))": -?[0-9.e+-]+', r'"\1": "X"', json.dumps(q, sort_keys=True))


def timing_without_reuse(path):
    t = json.loads(path.read_text())
    t.pop('incremental', None)
    return t


ref, _ = run(full, 'full')
# Result rows must be additive even when the trace nests route, timing and repair.
assert sum(p['ms'] for p in ref['phases']) <= ref['synthesis_invocation']['wall_ms'] + len(ref['phases']) * 0.0005 + 1e-6
# result.json "steps": a complete run, every step recorded (done or skipped, none missing)
st = ref['steps']
assert st['mode'] == 'light' and not st['partial'] and st['stopped_after'] == '', st
assert {s['status'] for s in st['steps']} <= {'done', 'skipped'}, st['steps']
assert [s['status'] for s in st['steps'] if s['step'] == 'detail_router.route'] == ['done'], st['steps']
synth = w / 'synth'
ref_timing = timing_without_reuse(synth / 'timing.json')
ref_place_qor = (synth / 'place/qor.json').read_text()
clock_out = w / 'steps/170-final_plan.clock_tree/out/pcrs_clock.json'  # the step's output as it left the step
ref_clock = clock_out.read_text()
manifests = sorted(p.name for p in (w / 'steps').iterdir())
assert '240-signoff.timing' in manifests and '170-final_plan.clock_tree' in manifests, manifests
assert (w / 'steps/240-signoff.timing/entry/entry.json').exists()
assert (w / 'steps/170-final_plan.clock_tree/entry/entry.json').exists()

listing = subprocess.run([lhd, 'synth', '--workdir', str(w), '--list-steps', '-q'], capture_output=True, text=True, cwd=root)
assert listing.returncode == 0 and re.search(r'240\s+signoff\.timing\s+done', listing.stdout), listing.stdout

# R3, signoff.timing: the arguments come from the recorded invocation; a cold STA (lhd.incremental is nonsemantic)
trace = root / 'signoff.trace.json'
again, _ = run([lhd, 'synth', '--workdir', str(w), '--from', 'signoff.timing', '--set', 'lhd.incremental=false', f'--bench={trace}'], 'r240')
starts = [e['name'] for e in json.loads(trace.read_text()) if e['ph'] == 'B']
assert starts.count('signoff') == starts.count('signoff.timing') == 1, starts
assert timing_without_reuse(synth / 'timing.json') == ref_timing
assert (synth / 'place/qor.json').read_text() == ref_place_qor
q_ref, q_new = json.loads(strip_stats(ref['qor'])), json.loads(strip_stats(again['qor']))
q_ref['sta'].pop('incremental'), q_new['sta'].pop('incremental')
assert q_ref == q_new
# lhd.incremental=false also turns the physical cache off: no physical_cache.store phase in the cold restart
names = lambda r: [p['name'] for p in r['phases'] if p['name'] != 'physical_cache.store']
assert names(ref) == names(again), (names(ref)[-5:], names(again)[-5:])
assert any('restarted at signoff.timing' in r for r in again['recipe']), again['recipe']

# R3, the clock step alone (the replacement of lhd pcrs-replay)
trace = root / 'clock.trace.json'
clock, _ = run([lhd, 'step', 'final_plan.clock_tree', '--workdir', str(w), f'--bench={trace}'], 'r170')
starts = [e['name'] for e in json.loads(trace.read_text()) if e['ph'] == 'B']
assert 'fp_plan' not in starts and starts.count('final_plan') == 1, starts
assert clock_out.read_text() == ref_clock
assert (synth / 'place/pcrs_clock.json').read_text() == ref_clock
assert any('stopped after final_plan.clock_tree' in r for r in clock['recipe']), clock['recipe']
assert clock['steps']['partial'] and clock['steps']['stopped_after'] == 'final_plan.clock_tree', clock['steps']
assert clock['steps']['from'] == clock['steps']['until'] == 'final_plan.clock_tree', clock['steps']

# the clock step ran again: the signoff.timing entry is stale now (exit 14)
stale, _ = run([lhd, 'synth', '--workdir', str(w), '--from', 'signoff.timing'], 'stale', code=14)
assert 'final_plan.clock_tree ran again' in stale['error']['message'], stale['error']

# R5: an option read before the step (exit 14, naming the key and its first reader)
changed, _ = run([lhd, 'step', 'final_plan.clock_tree', '--workdir', str(w), '--set', 'synth.place.density=0.61'], 'r5',
                 code=14)
assert 'synth.place.density=0.61' in changed['error']['message'], changed['error']
assert 'fp_plan.boundary_resynth' in changed['error']['message'], changed['error']

# usage errors: an unknown step, --until before --from
for name, extra in [('unknown', ['--only', 'pass.nope']), ('order', ['--from', 'signoff.timing', '--until', 'fp_plan.frame'])]:
    bad, _ = run([lhd, 'synth', '--workdir', str(w)] + extra, name, code=2)
    assert bad['error']['class'] == 'usage', bad['error']
# OpenTimer and the native engine finish the same signoff step.
ot_args = [arg.replace('synth.route=true', 'synth.route=false') for arg in full[:-2]]
ot, _ = run(ot_args + ['--workdir', str(root / 'ot'), '--set', 'synth.timing.engine=opentimer'], 'ot')
assert [s['status'] for s in ot['steps']['steps'] if s['step'] == 'signoff.timing'] == ['done'], ot['steps']
assert all(p['name'] != 'detail_router' for p in ot['phases']), ot['phases']
print('flow steps smoke: ok')
