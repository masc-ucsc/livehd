#!/usr/bin/env python3
"""synth.dr.hold_repair: hold repair after the route on the routed RC.

A tiny design routed twice from the same placement: without the repair, and with it at a hold target far
above what the design has (10% of the critical path), so endpoints fail and get delay chains. The repair must keep the route complete,
add cells, improve the hold slack the flow reports, keep setup WNS at or above min(before, margin), and write
route/post_hold.json; the delay cells are in the delivered DEF and the netlist. On by default: a design that meets
hold skips it (post_hold.json says 'hold met'); hold_repair=false writes no report."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'route_hold'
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
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n'
               'set_input_delay -clock clk 0.1 [all_inputs]\n'
               'set_output_delay -clock clk 0.1 [all_outputs]\n')
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', 'synth.place.utilization=0.30',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80']


def run(name, extra=()):
    result = root / (name + '.json')
    command = base + list(extra) + ['--workdir', str(root / name), '--result-json', str(result),
                                    '--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert p.returncode == 0, (name, value.get('error'), p.stderr[-3000:])
    return value


# On by default (2026-12-02). A design whose routed hold already meets the target skips the repair at no cost (no
# re-timing, no router call): the report says so and the design is unchanged. The inputs of this design fail hold by
# ~350 ps at the default 1% target, so a target below that shows the skip.
skip = run('skip', ['--set', 'synth.dr.hold_target_percent=-1000'])
skipped = json.loads((root / 'skip/synth/route/post_hold.json').read_text())
assert skipped.get('stop') == 'hold met' and 'rounds' not in skipped, skipped
assert '__pcrs_hold_' not in (root / 'skip_def/out.def').read_text(), 'no delay cell when hold is met'
off = run('off', ['--set', 'synth.dr.hold_repair=false'])
assert not (root / 'off/synth/route/post_hold.json').exists(), 'hold_repair=false: no report'

# This test library has no via resistance, so every net routed again is timed on the star estimate and the far-away
# setup WNS moves by a few ps: hold_keep_wns=false keeps only the 1% margin for the check below.
fixed = run('fixed', ['--set', 'synth.dr.hold_target_percent=10',
                      '--set', 'synth.dr.hold_repair_rounds=2', '--set', 'synth.dr.hold_keep_wns=false'])
route = fixed['qor']['place']['route']
assert route['complete'] and route['unrouted'] == 0 and route['findings'] == 0, route
report = json.loads((root / 'fixed/synth/route/post_hold.json').read_text())
rounds = report['rounds']
assert rounds and rounds[0]['failing'] > 0, report
kept = [r for r in rounds if r.get('kept')]
assert kept, report
assert report['added_cells'] > 0 and report['added_area_um2'] > 0, report
first = kept[0]
assert first['hold_tns_after_ps'] > first['hold_tns_ps'] or first['hold_wns_after_ps'] > first['hold_wns_ps'], first
path = 3600 - first['setup_wns_ps']
assert abs(report['setup_floor_ps'] - 0.01 * path) < 0.01, report
assert first['setup_wns_after_ps'] >= min(first['setup_wns_ps'], report['setup_floor_ps']) - 0.001 * path, first
delivered = (root / 'fixed_def/out.def').read_text()
assert '__pcrs_hold_' in delivered, 'the delay cells are in the delivered DEF'
print('ok', report['added_cells'], first)

# Short searches also apply to the fixed-site reroutes of the delay chains.
short = run('short', ['--set', 'synth.dr.short_search=true', '--set', 'synth.dr.budget_retry_mult=4',
                      '--set', 'synth.dr.hweight=1.2', '--set', 'synth.dr.hold_by_coverage=true',
                      '--set', 'synth.dr.hold_target_percent=10', '--set', 'synth.dr.hold_keep_wns=false'])
route = short['qor']['place']['route']
assert route['complete'] and not route['unrouted'] and not route['findings'], route
short_hold = json.loads((root / 'short/synth/route/post_hold.json').read_text())
assert any(r.get('kept') and r['route_calls'] and not r['new_findings'] for r in short_hold['rounds']), short_hold

# PCRS on both sides of global routing. With timed RCX, a hold trial
# changes the coupling of neighbouring nets as well as the new chains.
# The last accepted round must already have timed the delivered wires.
for stage in ('early', 'late'):
    settings = ['synth.clock.tree=true', f'synth.clock.tree.after_gr={str(stage == "late").lower()}',
                'synth.clock.audit=true', f'synth.dr.spef={root}/{stage}.spef', 'synth.dr.hold_target_percent=4',
                'synth.dr.hold_keep_wns=false', 'synth.dr.hold_max_area_frac=0.8']
    design = run(stage, [arg for option in settings for arg in ('--set', option)])
    route = design['qor']['place']['route']
    assert route['complete'] and not route['findings'] and not route['unrouted'], route
    folder = root / stage / 'synth'
    repair = json.loads((folder / 'route/post_hold.json').read_text())
    accepted = [r for r in repair['rounds'] if r.get('kept')]
    assert accepted and all(not r['star_rc_nets'] for r in accepted), repair
    rc = json.loads((folder / 'timing.json').read_text())['designs'][0]['parasitics']
    assert rc['model'] == 'detailed_route_rcx' and not rc['approximate'], rc
    assert accepted[-1]['trial_rc'] == rc['identity']
    domain, = json.loads((folder / 'route/clock_audit.json').read_text())['domains']
    for check in ('hold', 'setup'):
        assert abs(domain[check + '_wns_ps'] - accepted[-1][check + '_wns_after_ps']) <= 0.0051, (repair, domain)
    assert domain['hold_wns_ps'] >= 0.04 * (3600 - repair['rounds'][0]['setup_wns_ps']) and domain['setup_wns_ps'] > 0, domain
