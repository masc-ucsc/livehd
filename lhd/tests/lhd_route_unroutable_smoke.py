#!/usr/bin/env python3
"""synth.route stops when the global router fails (owner rule 2026-12-02).

A tiny design with an impossible global-route demand (the plan may use 5% of each gcell edge's tracks, and no core
growth is allowed) fails the global route: by default the flow stops before the detailed route with error class
unroutable (exit 13), still writing the placement DEF, the gate report and route/unroutable.json; with
synth.place.legroute.continue_on_failure=true (debugging) the same placement is routed anyway. The retired flags are
refused with a hint naming the new one."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'route_unroutable'
root.mkdir()
data = Path('inou/lefdef/tests/data')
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
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80',
        '--set', 'synth.place.utilization=0.30', '--set', 'synth.place.legroute.plan.dense=false',
        # the impossible demand for the steering route: 5% of the tracks, no core growth, one gate round
        '--set', 'synth.place.legroute.capacity_share=0.05', '--set', 'synth.place.legroute.area_restarts=0',
        '--set', 'synth.place.legroute.plan.tile_rounds=1']


def run(name, extra=(), code=0, *, options=base):
    result = root / (name + '.json')
    command = options + list(extra) + ['--workdir', str(root / name), '--result-json', str(result),
                                    '--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value, p.stderr


# The steering route fails but the real capacity verdict (80% of the tracks; this test library has no ORFS layer
# adjustment, so the real share would default to the steering share) passes: the flow routes, and the comfort plan's
# failure is still reported.
real_passes, _ = run('real_passes', ['--set', 'synth.place.legroute.real_share=0.8'])
assert 'detail_router.route' in real_passes['recipe'], real_passes.get('error')
legroute = real_passes['qor']['place']['legroute']
assert not legroute['failure']['failed'] and legroute['failure']['model'] == 'real', legroute['failure']
assert legroute['comfort_failure']['failed'] and legroute['verdict_seconds'] > 0, legroute['comfort_failure']

# One restart is available. The real plan fits on the original core despite the steering overflow.
grow = ['synth.place.legroute.area_restarts=1' if arg == 'synth.place.legroute.area_restarts=0' else arg for arg in base]
# Keep the adder in the native mapper's cone for both pre-growth remap trials.
grow += ['--set', 'synth.ware.direct=false']
kept, _ = run('kept', ['--set', 'synth.mapper=bsyn', '--set', 'synth.place.io_resynth=0',
                       '--set', 'synth.place.legroute.real_share=0.8', '--set', 'synth.place.legroute.pre_growth=true',
                       '--set', 'synth.fanout.audit=true'], options=grow)
selection = json.loads((root / 'kept/synth/place/final/legroute_plan_selection.json').read_text())
assert selection['outcome'] == 'growth_avoided' and selection['overflow_left'], selection
assert selection['pre_growth']['avoided'] and not selection['failure']['failed'], selection['pre_growth']
assert kept['qor']['place']['route']['complete'], kept['qor']['place']['route']

routed = json.loads((root / 'kept/synth/place/fanout_routed.json').read_text())
assert routed['stage'] == 'routed' and routed['unresolved'] == 0 and routed['nets'], routed

# 5% of the tracks for the verdict too: the global router fails, so the flow stops before the detailed route.
IMPOSSIBLE = ['--set', 'synth.place.legroute.real_share=0.05']
# A failing real plan reaches the native callback during final placement.
# No safe remap can fit this core. Suppress the outer area retry to inspect the original request.
run('rejected', IMPOSSIBLE + ['--set', 'synth.mapper=bsyn',
                              '--set', 'synth.place.io_resynth=0', '--set', 'synth.place.legroute.pre_growth=true',
                              '--set', 'synth.place.handoff.taps=false', '--set', 'synth.place.area_restarts=0'],
    code=7, options=grow)
rejected = json.loads((root / 'rejected/pre_growth_trial0.json').read_text())
probe = rejected['pre_growth']
assert rejected['outcome'] == 'area_restart' and probe['tried'] and not probe['avoided'], probe
assert probe['remap']['pressure_cells'] == probe['pressure_cells'] > 0 and not probe['remap']['accepted'], probe

stopped, log = run('stopped', IMPOSSIBLE, code=13)
assert stopped['status'] == 'fail' and stopped['error']['class'] == 'unroutable', stopped.get('error')
message = stopped['error']['message']
assert 'global router failed' in message and 'legroute_plan_selection.json' in message, message
assert 'worst gcells: route_' in message, message  # where, which term, value
assert 'continue_on_failure=true' in stopped['error']['hint'], stopped['error']
assert 'detail_router.route' not in stopped['recipe'], stopped['recipe']
work = root / 'stopped/synth'
gate = json.loads((work / 'place/final/legroute_plan_selection.json').read_text())
assert gate['failure']['failed'] and 'global_route_overflow' in gate['failure']['reasons'], gate['failure']
assert gate['failure']['worst_gcells'], gate['failure']
# the verdict is the real capacity plan; the comfort (steering) plan is reported beside it
assert gate['failure']['model'] == 'real' and gate['verdict']['model'] == 'real', gate['verdict']
assert gate['verdict']['plan']['overflow_tracks'] == gate['failure']['overflow_tracks'], gate['verdict']
assert gate['comfort_failure']['model'] == 'comfort', gate['comfort_failure']
assert 'real capacity route' in message and 'over 100%: route' in message, message  # which terms are over 100%
assert json.loads((work / 'route/unroutable.json').read_text())['failed']
assert (work / 'place/out.def').is_file(), 'the placement DEF is written for debugging'
assert not (work / 'route/routed.def').exists(), 'nothing is routed'
place_qor = json.loads((work / 'place/qor.json').read_text())
assert place_qor['route']['stopped'] == 'unroutable' and not place_qor['route']['complete'], place_qor['route']
assert 'legroute gate: global route FAILED' in (log + ''.join(p.read_text(errors='replace') for p in (root / 'stopped/logs').glob('*place*'))), 'the one log line'

# A partial run may stop successfully at the global-route probe. Once it
# requests a detailed route, a failed gate must survive the --until boundary.
for step in ('detail_router.route', 'signoff.timing'):
    partial, _ = run(step, IMPOSSIBLE + ['--until', step], code=13)
    assert partial['status'] == 'fail' and partial['error']['class'] == 'unroutable', partial
    assert (root / step / 'synth/route/unroutable.json').is_file()
    assert not (root / step / 'synth/route/routed.def').exists()

retried, _ = run('stopped', ['--set', 'synth.place.legroute.real_share=0.8'])
assert 'detail_router.route' in retried['recipe']
assert not (work / 'route/unroutable.json').exists()

# Debugging: the same placement routed anyway; the report is still written.
anyway, _ = run('anyway', IMPOSSIBLE + ['--set', 'synth.place.legroute.continue_on_failure=true'])
route = anyway['qor']['place']['route']
assert 'detail_router.route' in anyway['recipe'] and 'stopped' not in route, route
assert anyway['qor']['place']['legroute']['failure']['failed'], anyway['qor']['place']['legroute']
assert (root / 'anyway/synth/place/final/legroute_plan_selection.json').is_file()

# The comfort verdict (the steering plan decides, as before 12-02) on the same impossible demand also stops.
comfort, _ = run('comfort', ['--set', 'synth.place.legroute.verdict=comfort'], code=13)
cgate = json.loads((root / 'comfort/synth/place/final/legroute_plan_selection.json').read_text())
assert cgate['failure']['model'] == 'comfort' and cgate['verdict']['model'] == 'comfort', cgate['verdict']

# The two flags the one flag replaced are refused with a hint naming it.
for old in ('synth.place.legroute.stop_short=true', 'synth.route.short_route_anyway=true'):
    p = subprocess.run(base + ['--set', old, '--workdir', str(root / 'old')], capture_output=True, text=True, timeout=60)
    assert p.returncode == 2 and 'continue_on_failure' in (p.stdout + p.stderr), (old, p.returncode, p.stderr[-1000:])
print('ok')
