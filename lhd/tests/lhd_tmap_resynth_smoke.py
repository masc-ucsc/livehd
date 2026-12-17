#!/usr/bin/env python3
"""Cone restructuring planned on the incremental timer (pass/place/resynthesize.cpp).

The seven-cell fixture library gives the mapper nothing to change in a cone, so the run uses it with seven more
combinational cells (lhd/tests/sky130hd_comb7.{lib,lef}.part: inv_2, nand3_1, and2_1, or2_1, a21oi_1, o21ai_1 and
xnor2_1, copied unchanged from the OpenROAD-flow-scripts sky130hd platform files, which redistribute the SkyWater PDK
under Apache-2.0).

A: a placed run with pass.usyn.tmap=native and synth.timing.targets=true cuts the fanout-free cone of every shared
   target that is a root of mapped logic, maps and proves it, and tries it on the what-if timer of the placement
   that is delivered: after the final solve (global_router.resynth, qor.place.resynth_final), not before it.
   Every root is accounted for, the plan never leaves the slack worse than it found it, the kept cones are spliced
   and confirmed by a full evaluation (kept only when that one is not slower), what the final solve reported stays
   in the QoR, and the netlist is PROVEN-full against the source.
B: without the shared targets the cones are not planned: the run has the older final_plan.resynth and no plan."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, 'lhd/tests')
from sky130_fixture import part_library  # noqa: E402

root = Path(os.environ['TEST_TMPDIR']) / 'tmapresynth'
root.mkdir()
data_dir = Path('inou/lefdef/tests/data')
lib, lef = part_library(root, 'comb', 'sky130hd_comb7')
lhd = 'lhd/lhd'

(root / 'alu.v').write_text('''module alu(input clk, input rst, input [7:0] a, input [7:0] b, input [2:0] op,
           output reg [7:0] y, output reg z, output [7:0] acc);
  reg [7:0] r;
  reg [7:0] t;
  always @* begin
    case (op)
      3'd0: t = a + b;
      3'd1: t = a - b;
      3'd2: t = a & b;
      3'd3: t = a | b;
      3'd4: t = a ^ b;
      3'd5: t = (a < b) ? 8'd1 : 8'd0;
      3'd6: t = a << b[2:0];
      default: t = r + a;
    endcase
  end
  always @(posedge clk) begin
    if (rst) begin r <= 8'd0; y <= 8'd0; z <= 1'b0; end
    else begin r <= r ^ t; y <= t; z <= (t == 8'd0); end
  end
  assign acc = r;
endmodule
''')
(root / 'alu.sdc').write_text('create_clock -name clk -period 1.5 [get_ports clk]\n')


def place(tag, *extra):
    # Compare resynthesis policies on one floorplan. A core search can
    # restore an earlier winner and report only the physical cache lookup.
    result = root / f'{tag}.json'
    completed = subprocess.run([lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '-q', '--workdir', str(root / tag),
                                '--set', f'synth.liberty={lib}', '--set', 'synth.mapper=usyn', '--set',
                                'pass.usyn.tmap=native', '--set', f'synth.sdc={root}/alu.sdc', '--set', 'synth.place=true',
                                '--set', 'synth.place.legalize=true', '--set', 'synth.place.utilization=0.30',
                                '--set', 'synth.rcx_rules=',
                                '--set', f'synth.lef={data_dir}/sky130hd.tlef,{lef}', '--set',
                                'synth.place.iterations=40', *extra, '--result-json', str(result)],
                               capture_output=True, text=True, timeout=240)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    data = json.loads(result.read_text())
    assert completed.returncode == 0, (tag, data.get('error'))
    return data


# A: the cones of the shared targets are planned on the timer of the delivered placement.
# Exercise every qualifying cone in this small fixture so the test reaches the splice.
data = place('targets', '--set', 'synth.timing.targets=true', '--set', 'synth.timing.window_percent=100',
             '--set', 'synth.timing.max_cell_percent=100')
assert 'global_router.resynth' in data['recipe'] and 'final_plan.resynth' not in data['recipe'], data['recipe']
qor = data['qor']['place']
assert 'resynth' not in qor and 'final_legalization' in qor and 'before_final_legalization' in qor, sorted(qor)
report = qor['resynth_final']
plan = report['plan']
outcomes = ('uncut', 'one_cell', 'overlapping', 'unmapped', 'unchanged', 'over_growth_budget', 'unmodelled', 'not_faster',
            'kept')
assert plan['roots'] > 0 and plan['roots'] == sum(plan[k] for k in outcomes), plan
assert plan['roots'] <= report['target_selected'], (plan, report['target_selected'])
assert plan['unmapped'] == 0 and plan['unmodelled'] == 0, plan  # every cone was mapped, proved and timed
assert plan['wns_after_ps'] >= plan['wns_before_ps'] - 1e-3 and plan['tns_after_ps'] >= plan['tns_before_ps'] - 1e-3, plan
assert len(plan['cones']) == plan['kept'] and all(c['cells'] >= 1 and c['root'] for c in plan['cones']), plan
# A kept cone says which mapping gave it: the delay one (0) or the area-recovering alternative (1).
assert all(c['candidate'] in (0, 1) for c in plan['cones']), plan
assert sum(c['candidate'] for c in plan['cones']) == plan['kept_alternative'], plan
assert report['attempts'] == len(report['commits']) and not report['trials'], report
# This design and library keep a cone: without one, nothing below checks the splice. If a change of the mapper or
# the placer leaves no cone to keep here, pick another period or design rather than dropping the check.
assert plan['kept'] > 0 and report['commits'], plan
placed_def = (root / 'targets/synth/place/out.def').read_text()
accepted = [c for c in report['commits'] if c['accepted']]
assert len(accepted) <= 1, report['commits']  # the cones stop at the first confirmed set
for commit in report['commits']:
    assert 0 < commit['cones'] <= plan['kept'] and commit['applied'] > 0, commit
    assert not commit['accepted'] or (commit['wns_ps'] >= commit['before_wns_ps'] - 1e-3
                                      and commit['tns_ps'] >= commit['before_tns_ps'] - 1e-3), commit
if accepted:
    assert report['accepted'] == accepted[0]['applied'] and '__place_resynth' in placed_def, report['commits']
    # the confirmed design is delivered (or the resize polish that runs after it, when it took a move)
    polish = qor.get('resize_polish') or {}
    delivered = polish['after']['wns_ps'] if polish.get('accepted') else accepted[0]['wns_ps']
    assert abs(qor['wns'] * 1000 - delivered) < 1, (qor['wns'], accepted[0], polish.get('after'))
else:
    assert report['accepted'] == 0 and '__place_resynth' not in placed_def, report['commits']
subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(lib), '--emit-dir', f'lg:{root}/cells', '--workdir',
                str(root / 'gensim'), '-q'], check=True, capture_output=True, timeout=240)
out = root / 'targets.lec.json'
subprocess.run([lhd, 'lec', '--impl', f'lg:{root}/targets/synth/net', '--ref', f'verilog:{root}/alu.v', '--top', 'alu',
                '--lib', f'lg:{root}/cells', '--set', 'formal.effort=proof', '--workdir', str(root / 'lec'), '--result-json',
                str(out)], capture_output=True, timeout=240)
verdict = json.loads(out.read_text())
assert 'lec' in verdict, verdict.get('error')
assert verdict['lec']['verdict'] == 'proven-full' and not verdict['lec']['bounded'], verdict['lec']['verdict']

# B: without the shared targets nothing is planned.
data = place('plain')
assert 'final_plan.resynth' in data['recipe'] and 'global_router.resynth' not in data['recipe'], data['recipe']
report = data['qor']['place']['resynth']
assert 'resynth_final' not in data['qor']['place'] and 'plan' not in report and 'commits' not in report, report
# The depth candidate is tried only if neither ordinary cover was kept.
extra = place('depth', '--set', 'synth.timing.targets=true', '--set', 'synth.timing.window_percent=100',
              '--set', 'synth.timing.max_cell_percent=100', '--set', 'synth.depth.max=8',
              '--set', 'synth.depth.choices=16', '--set', 'synth.covers=false')
detail = extra['qor']['place']['resynth_final']['plan']
assert 0 < detail['depth_trials'] <= detail['roots'], detail
assert detail['depth_kept'] + detail['depth_no_room'] <= detail['depth_trials'], detail
assert detail['kept_alternative'] + detail['depth_kept'] <= detail['kept'], detail
print('PASS')
