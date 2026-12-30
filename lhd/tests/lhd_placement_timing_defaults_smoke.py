#!/usr/bin/env python3
"""Full placement defaults to timing feedback; geometric debugging is explicit."""
import json
import os
import re
from pathlib import Path
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'timing_defaults'
root.mkdir()
source = root / 'dut.v'
source.write_text('module dut(input [1:0] a,b, output [1:0] y); assign y=a^b; endmodule\n')
lib = Path('inou/lefdef/tests/data')
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut',
        '--set', 'synth.mapper=abc', '--set', f'synth.liberty={lib}/sky130hd.lib',
        '--set', 'synth.rcx_rules=',
        '--set', f'synth.lef={lib}/sky130hd.tlef,{lib}/sky130hd.lef',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.timing_rounds=1', '-q']

def run(name, extra, success=True, expect=None, iterations=30, bins=8, period=10, error_class='usage', infer_top=False):
    report = root / (name + '.json')
    sdc = root / (name + '.sdc')
    sdc.write_text(f'create_clock -name virtual -period {period}\n'
                   'set_input_delay -clock virtual 0 [all_inputs]\n'
                   'set_output_delay -clock virtual 0 [all_outputs]\n')
    invocation = base + ['--set', f'synth.sdc={sdc}']
    if infer_top:
        i = invocation.index('--top')
        del invocation[i:i + 2]
    invocation[invocation.index('synth.place.grid.density=8')] = f'synth.place.grid.density={bins}'
    p = subprocess.run(invocation + ['--set', f'synth.place.iterations={iterations}'] + extra + ['--workdir', str(root/name), '--result-json', str(report)],
                       capture_output=True, text=True, timeout=10)
    assert report.exists(), (name, p.returncode, p.stdout, p.stderr)
    data = json.loads(report.read_text())
    assert (p.returncode == 0) == success, (name, data, p.stdout, p.stderr)
    if not success:
        error = data['error']
        assert error['class'] == error_class, (name, error)
        assert expect in error['message'], (name, expect, error)
    return data

run('retired_gp_margin', ['--set', 'synth.place=true', '--set', 'synth.place.resize.gp_margin=0.5'],
    success=False, expect='no longer a public option')
native = run('terminal_default', ['--set', 'synth.place=true', '--set', 'synth.place.legalize=true', '--set', 'synth.place.macro.timing_interval=5',
                                  '--set', 'synth.place.final.timing_start=5'])
# GP ranks paths for weights; detailed electrical repair follows legal GP.
assert not list((root/'terminal_default/synth/place').rglob('gp_buffer_repair_*.json'))
gp_ranking = [json.loads(line) for line in
              (root/'terminal_default/synth/place/final_timing.jsonl').read_text().splitlines()]
assert gp_ranking and all(p['ranking_only'] and p['delay'] is None for p in gp_ranking), gp_ranking
assert native['qor']['place']['physical_timing']['ranking_evaluations'] > 0, native
assert native['qor']['place']['physical_timing']['detailed_evaluations'] > 0, native

weights_path = root / 'timing_weights.json'
weights_record = {'class': 'livehd.placement.timing_weights', 'design': 'dut',
                  'id': 'timing-weights', 'max_weight': 4}
weights_path.write_text(json.dumps([weights_record, dict(weights_record, design='other', max_weight=5)]))
metadata_flags = [str(weights_path), '--set', 'synth.place=true']
metadata_weights = run('metadata_weights', metadata_flags, infer_top=True)['qor']['place']['timing_driven']
assert metadata_weights['timing_max_weight'] == 4, metadata_weights
override_weights = run('override_weights', metadata_flags + ['--set', 'synth.place.timing_max_weight=3'])['qor']['place']['timing_driven']
assert override_weights['timing_max_weight'] == 3, override_weights
weights_path.write_text(json.dumps([dict(weights_record, max_weight='4')]))
run('bad_metadata_weight', metadata_flags, success=False, expect='must be numeric', error_class='config')
weights_path.write_text(json.dumps([dict(weights_record, margin=0)]))
run('retired_metadata_margin', metadata_flags, success=False, expect="'margin' is no longer supported", error_class='config')
run('retired_timing_margin', ['--set', 'synth.place=true', '--set', 'synth.place.timing_margin=0'],
    success=False, expect='no longer')

run('timing_warmup', ['--set', 'synth.place=true',
                      '--set', 'synth.place.min_iterations=260'], iterations=260)
warmup_ranking = [json.loads(line) for line in
                  (root/'timing_warmup/synth/place/final_timing.jsonl').read_text().splitlines()]
periodic = [p for p in warmup_ranking if not p['forced']]
# Stable geometry may skip periodic updates; it must not bypass warm-up.
assert all(p['iteration'] >= 200 for p in periodic), periodic
assert warmup_ranking, warmup_ranking
assert all(p['ranking_only'] and p['delay'] is None for p in warmup_ranking), warmup_ranking
run('invalid_timing_start', ['--set', 'synth.place=true', '--set', 'synth.place.final.timing_start=-1'],
    success=False, expect='timing_start')

assert native['qor']['place']['legal'], native
terminal = json.loads((root/'terminal_default/synth/place/final/terminal_legalize.json').read_text())
assert terminal['remainder_wire_weight'] == 4 and terminal['joint_minimize_total'], terminal
assert terminal['timed_nets'] > 0 and terminal['critical_nets'] > 0, terminal
legal_timing = [json.loads(line) for line in (root/'terminal_default/synth/place/final/legalize_timing.jsonl').read_text().splitlines()]
assert [entry['stage'] for entry in legal_timing] == ['global_placement', 'legalization'], legal_timing
assert all(entry['ranking_only'] and entry['wns'] is None and entry['tns'] is None
           for entry in legal_timing), legal_timing
assert native['qor']['sta']['designs'][0]['wns'] is not None, native
# OpenTimer reuses the placement session for the final report; the fast engine (default) re-binds, cheaply.
assert native['qor']['sta']['engine'] == 'fast' or native['qor']['sta']['physical_session_reused'], native

assert json.loads((root/'terminal_default/synth/place/route_options.json').read_text())['stages']['final']['model'] == 'rsmt'
phases = [p['name'] for p in native['phases']]
assert 'fp_plan.net_weights' in phases, phases
assert 'final_plan.timing_driven' in phases and 'final_plan.resize' in phases, phases
assert phases.index('final_plan.resize') < phases.index('global_router'), phases
# Explicit router grids must survive the generated frame and DEF handoff.
tracks = root / 'tracks.tcl'
# Once a design has TRACKS, only the tracked layers route (OpenROAD make_tracks): give the whole sky130hd stack.
tracks.write_text('make_tracks met1 -x_offset .17 -x_pitch .34 -y_offset .17 -y_pitch .34\n'
                  'make_tracks met2 -x_offset .23 -x_pitch .46 -y_offset .23 -y_pitch .46\n'
                  'make_tracks met3 -x_offset .34 -x_pitch .68 -y_offset .34 -y_pitch .68\n'
                  'make_tracks met4 -x_offset .46 -x_pitch .92 -y_offset .46 -y_pitch .92\n'
                  'make_tracks met5 -x_offset 1.7 -x_pitch 3.4 -y_offset 1.7 -y_pitch 3.4\n')
run('explicit_tracks', ['--set', 'synth.place=true', '--set', f'synth.place.tracks={tracks}'])
track_def = (root/'explicit_tracks/synth/place/out.def').read_text()
assert re.search(r'^TRACKS X 170 DO \d+ STEP 340 LAYER met1 ;$', track_def, re.M), track_def[:1000]
assert re.search(r'^TRACKS Y 170 DO \d+ STEP 340 LAYER met1 ;$', track_def, re.M), track_def[:1000]
native_debug = run('terminal_debug', ['--set', 'synth.place=true', '--set', 'synth.place.legalize=true', '--set', 'synth.place.timing_driven=false',
                                    '--set', 'synth.timing=false'])
assert native_debug['qor']['place']['legal'], native_debug
assert json.loads((root/'terminal_debug/synth/place/terminal_legalize.json').read_text())['timed_nets'] == 0
run('terminal_gp_only', ['--set', 'synth.place=true', '--set', 'synth.place.mode=gp'])
assert not (root/'terminal_gp_only/synth/place/terminal_legalize.json').exists()
# Timing refinement and resizing still run when routing owns cell legalization.
timed = run('default', ['--set', 'synth.place=true'])
q = timed['qor']['place']
assert not q['legal'] and not q['cells_legalized'] and q['preserve_imported_ties'] is False, q
gp_history = json.loads((root/'default/synth/place/gp_history.json').read_text())
assert gp_history['cell_legalization_seconds'] == gp_history['detailed_placement_seconds'] == 0, gp_history
assert not list((root/'default/synth/place').rglob('terminal_legalize.json'))
# With no macros the default alignment must not impose its 500-iteration ramp.
alignment = json.loads((root/'default/synth/place/alignment.json').read_text())
assert alignment['global_same_master'] and alignment['weight'] == 25, alignment
assert alignment['gp_alignment_seconds'] == 0, alignment
td = q['timing_driven']
assert td['initial_timing_source'] == 'post_synthesis_estimated_wire', td
assert set(td['initial_weights'].values()) == {1}, td
assert td['timing_min_weight'] == .5 and td['timing_max_weight'] == 2 and td['timing_smoothing'] == .5, td
assert td['timing_pull'] == 4 and td['timing_exponent'] == 1, td
assert td['skipped_setup_met'] and td['rounds'] == [], td
assert 'fp_plan.net_weights' in [p['name'] for p in timed['phases']]

# The same XOR paths get extra weight when their clock period leaves no setup slack.
tight = run('tight', ['--set', 'synth.place=true'], period=0.4)
tight_td = tight['qor']['place']['timing_driven']
assert tight_td['initial_timing_source'] == 'post_synthesis_estimated_wire', tight_td
assert max(tight_td['initial_weights'].values()) > 1, tight_td
assert not tight_td['skipped_setup_met'] and tight_td['rounds'], tight_td

debug = run('debug', ['--set', 'synth.place=true', '--set', 'synth.place.timing_driven=false',
                      '--set', 'synth.place.macro.align.weight=0', '--set', 'synth.place.preserve_imported_ties=true'])
assert json.loads((root/'debug/synth/place/alignment.json').read_text())['weight'] == 0
assert debug['qor']['place']['preserve_imported_ties'] is True
assert not debug['qor']['place']['cells_legalized'] and 'timing_driven' not in debug['qor']['place']
assert not any('post_synth_timing' in p['name'] for p in debug['phases'])
plain = run('synthesis_only', [])
assert 'place' not in plain['qor']
gp = run('gp_only', ['--set', 'synth.place=true', '--set', 'synth.place.mode=gp'])
assert 'timing_driven' not in gp['qor']['place']
run('no_sta', ['--set', 'synth.place=true', '--set', 'synth.timing=false'], success=False, expect='OpenTimer')
no_sta_debug = run('no_sta_debug', ['--set', 'synth.place=true', '--set', 'synth.timing=false',
                                  '--set', 'synth.place.timing_driven=false'])
assert not no_sta_debug['qor']['place']['cells_legalized'] and 'sta' not in no_sta_debug['qor']
# A real Liberty cell classified as a macro supplies an FP candidate without a
# second timing library. Native FIFO proxies are pre-fixed and cannot qualify.
source.write_text('module dut(input [1:0] a,b,output [1:0] y);assign y=~(a^b);endmodule\n')
lef = (lib/'sky130hd.lef').read_text()
start = lef.index('MACRO sky130_fd_sc_hd__inv_1\n')
klass = lef.index('CLASS CORE', start)
lef = lef[:klass] + lef[klass:].replace('CLASS CORE', 'CLASS BLOCK', 1)
macro_lef = root/'macro.lef'
macro_lef.write_text(lef)
base[base.index(f'synth.lef={lib}/sky130hd.tlef,{lib}/sky130hd.lef')] = f'synth.lef={lib}/sky130hd.tlef,{macro_lef}'
ram = run('fp_macro', ['--set', 'synth.place=true',
                     '--set', 'synth.place.halo_tracks=0',
                     '--set', 'synth.place.fp=true', '--set', 'synth.place.fp.colors=true', '--set', 'synth.place.fp.minimum=0',
                     '--set', 'synth.place.fp.iterations=120', '--set', 'synth.place.utilization=0.1'])
assert not ram['qor']['place']['cells_legalized'], ram
macro_qor = json.loads((root/'fp_macro/synth/place/macro/qor.json').read_text())
assert not macro_qor['cells_legalized'], macro_qor
macro_gp = json.loads((root/'fp_macro/synth/place/macro/gp_history.json').read_text())
assert macro_gp['macro_legalization_seconds'] > 0, macro_gp
assert macro_gp['cell_legalization_seconds'] == macro_gp['detailed_placement_seconds'] == 0, macro_gp
fp = json.loads((root/'fp_macro/synth/place/macro/fp_place.json').read_text())
assert fp['timing_interval'] == 50, fp
# This short, coarse-grid FP never spreads to overflow 0.2. Its interval samples
# rank only when the overflow has crossed a milestone not yet used
# (synth.place.timing_milestones, default 0.5,0.3,0.2,0.1), each milestone once:
# here the iteration-50 sample (overflow about 0.23) consumes 0.5 and 0.3 in one
# ranking, and the later samples never reach 0.2.
milestones = [.5, .3, .2, .1]
schedule = fp['timing_density_schedule']
assert fp['fp_overflow'] > .2 and schedule and min(s['overflow'] for s in schedule) > .2, fp
for sample in schedule:
    crossed = [m for m in milestones if sample['overflow'] <= m]
    assert sample['invoked'] == bool(crossed) and not sample['forced'], (sample, schedule)
    milestones = [m for m in milestones if m not in crossed]
assert fp['timing_checkpoints'] == sum(s['invoked'] for s in schedule), fp
# Each FP checkpoint ranks once; detailed repair follows placement.
assert fp['timing_sta_calls'] == fp['timing_checkpoints'], fp
assert fp['timing_resized_cells'] == 0, fp
assert fp['centroid_align_weight'] == 0 and fp['centroid_align_seconds'] == 0, fp
assert fp['centroid_parent_weight'] == 0 and fp['centroid_parent_seconds'] == 0, fp
assert not fp['fixed_anchor_macros_only'], fp
assert fp['pin_adjust_enabled'] and fp['pin_updates'] > 0, fp
assert fp['macro_pin_adjust_enabled'], fp
run('fp_disabled_pins', ['--set', 'synth.place=true', '--set', 'synth.place.halo_tracks=0',
                         '--set', 'synth.place.fp=true', '--set', 'synth.place.fp.colors=true',
                         '--set', 'synth.place.fp.minimum=0', '--set', 'synth.place.fp.iterations=60',
                         '--set', 'synth.place.utilization=0.1',
                         '--set', 'synth.place.fp.pin_adjust=false', '--set', 'synth.place.macro.pin_adjust=false'])
disabled_pins = json.loads((root/'fp_disabled_pins/synth/place/macro/fp_place.json').read_text())
assert not disabled_pins['pin_adjust_enabled'] and disabled_pins['pin_updates'] == 0, disabled_pins
assert not disabled_pins['macro_pin_adjust_enabled'] and disabled_pins['macro_pin_updates'] == 0, disabled_pins
assert fp['routability_macro_weight'] == 1 and fp['routability_macro_range'] == 2, fp
alignment = json.loads((root/'fp_macro/synth/place/macro/alignment.json').read_text())
assert alignment['global_same_master'] and alignment['weight'] == 25 and alignment['sigma'] == .25, alignment
assert alignment['start'] == 100 and alignment['full'] == 500, alignment
assert not (root/'fp_macro/synth/place/alignment.json').exists()
final_history = json.loads((root/'fp_macro/synth/place/gp_history.json').read_text())
assert all(s['align_force'] == 0 and s['align_pairs'] == 0 for s in final_history['samples']), final_history
assert fp['fp_routing_history'], fp
assert not fp['fp_timing_observed'], fp
assert 'fp_continuation_iteration' in fp and 'fp_timing_satisfied_at_last_checkpoint' in fp, fp
assert not fp['timing_after_density'] and fp['timing_density_schedule'], fp
# Its samples stay above 0.2 and rank only on a fresh milestone (checked above).
assert all(p['overflow'] > .2 for p in fp['timing_density_schedule']), fp
# A coarse grid makes this two-gate fixture density-feasible so it exercises
# ranking after density, complementing the milestone-gated case above.
gated_result = run('fp_gated', ['--set', 'synth.place=true', '--set', 'synth.place.core_margin_tracks=3', '--set', 'synth.place.halo_tracks=0',
                 '--set', 'synth.place.fp=true', '--set', 'synth.place.fp.colors=true', '--set', 'synth.place.fp.minimum=0',
                 '--set', 'synth.place.fp.iterations=120', '--set', 'synth.place.utilization=0.1',
                 '--set', 'synth.place.fp.timing_after_density=true',
                 '--set', 'synth.place.timing_spread_weight=1',
                 '--set', 'synth.place.macro.timing_interval=10',
                 '--set', 'synth.place.macro.align.global=true', '--set', 'synth.place.macro.align.weight=1',
                 '--set', 'synth.place.macro.align.sigma=0.25', '--set', 'synth.place.macro.align.start=0',
                 '--set', 'synth.place.macro.align.full=20',
                 '--set', 'synth.place.fp.align.weight=1', '--set', 'synth.place.fp.align.start=0',
                 '--set', 'synth.place.fp.align.full=20',
                 '--set', 'synth.place.fp.parent_weight=1', '--set', 'synth.place.fp.parent_outside=4',
                 '--set', 'synth.place.fp.anchor.macros_only=true',
                 '--set', 'synth.place.fp.pin_adjust=true', '--set', 'synth.place.fp.pin_adjust.interval=10',
                 '--set', 'synth.place.macro.pin_adjust=true', '--set', 'synth.place.macro.pin_adjust.interval=10',
                 '--set', 'synth.place.macro.pin_adjust.step=0.05', '--set', 'synth.place.macro.pin_adjust.improvement=0',
                 '--set', 'synth.place.routability_macro_weight=0', '--set', 'synth.place.routability_macro_range=3',
                 '--set', 'synth.place.timing_max_weight=3', '--set', 'synth.place.timing_smoothing=0.25',
                 '--set', 'synth.place.stop_overflow=0.08', '--set', 'synth.place.initial_density_weight=0.02',
                 '--set', 'synth.place.fp.timing_movement=0.01', '--set', 'synth.place.fp.timing_max_updates=2'], bins=2)
gated = json.loads((root/'fp_gated/synth/place/macro/fp_place.json').read_text())
assert json.loads((root/'fp_gated/synth/place/macro/alignment.json').read_text())['global_same_master']
assert gated['centroid_align_weight'] == 1 and gated['centroid_align_sigma'] == .25, gated
assert gated['centroid_align_start'] == 0 and gated['centroid_align_full'] == 20, gated
assert gated['centroid_align_seconds'] > 0 and gated['macro_centroid_align_seconds'] == 0, gated
assert gated['centroid_parent_weight'] == 1 and gated['centroid_parent_outside'] == 4, gated
assert gated['centroid_parent_seconds'] > 0 and gated['macro_centroid_parent_seconds'] == 0, gated
assert gated['snap_max_boundary_violation_dbu'] == 0, gated
assert gated['fixed_anchor_macros_only'], gated
assert gated['pin_updates'] > 1 and gated['macro_pin_updates'] > 0, gated
pin_root = root/'fp_gated/synth/place'
fp_pins = [json.loads(s) for s in (pin_root/'macro/fp_pins.jsonl').read_text().splitlines()]
macro_pins = [json.loads(s) for s in (pin_root/'macro/macro_pins.jsonl').read_text().splitlines()]
assert all(s['stage'] == 'fp' for s in fp_pins)
assert all(s['stage'] == 'macro' and not s['initialize'] for s in macro_pins)
assert all(s['weighted_hpwl_after_dbu'] <= s['weighted_hpwl_before_dbu'] + 1e-6 for s in macro_pins)
assert not (pin_root/'fp_pins.jsonl').exists() and not (pin_root/'macro_pins.jsonl').exists()
fixed = (pin_root/'macro/fixed.def').read_text().split('\nPINS ',1)[1].split('END PINS',1)[0]
for pin in macro_pins[-1]['pins']:
    assert re.search(r'- ' + re.escape(pin['name']) + r'(?=\s).*?\+ FIXED \( '
                     + str(pin['x']) + ' ' + str(pin['y']) + r' \)', fixed, re.S), pin
original_pins = (pin_root/'macro/out.def').read_text().split('\nPINS ',1)[1].split('END PINS',1)[0]
# The handoff freezes IOs only for this solve; final output restores the original
# user constraints. Compare every coordinate, shape and net field exactly.
assert fixed == original_pins.replace(' + PLACED (', ' + FIXED ('), 'handoff changed IO geometry'
final_pins = (pin_root/'out.def').read_text().split('\nPINS ',1)[1].split('END PINS',1)[0]
assert original_pins == final_pins, 'final cell placement changed IO geometry or original constraints'
assert (root/'fp_gated/synth/place/macro/fp_history.jsonl').exists()
assert gated['timing_after_density'] and gated['timing_checkpoints'] > 0, gated
assert gated['timing_spread_weight'] == 1, gated
assert gated['routability_macro_weight'] == 0 and gated['routability_macro_range'] == 3, gated
assert all(sample['macro_routing_force'] == 0 for sample in gated['fp_routing_history']), gated
assert gated['timing_max_weight'] == 3 and gated['timing_smoothing'] == .25, gated
assert gated['timing_max_updates'] == 2 and gated['timing_checkpoints'] <= 2, gated
assert gated['timing_stop_overflow'] == .08 and gated['initial_density_weight'] == .02, gated
weighted = gated_result['qor']['place']['timing_driven']
assert weighted['timing_max_weight'] == 3 and weighted['timing_smoothing'] == .25, weighted
assert max(weighted['initial_weights'].values()) <= 3, weighted
macro_trace = [json.loads(line) for line in
               (root/'fp_gated/synth/place/macro/macro_timing.jsonl').read_text().splitlines()]
assert macro_trace and len(macro_trace) <= 2, macro_trace
assert all(sample['stage'] == 'macro' for sample in macro_trace), macro_trace
for path in (root/'fp_gated/synth/place').rglob('gp_history.json'):
    history = json.loads(path.read_text())
    # the region refinement (bus order, on by default) starts from the placement's converged density weight
    assert history['stop_overflow'] == .08, (path, history)
    assert history['initial_density_weight'] == .02 or history.get('density_weight_seeded'), (path, history)
    assert history['timing_spread_weight'] == 1, (path, history)

assert gated['timing_density_schedule'], gated
for sample in gated['timing_density_schedule']:
    assert not sample['invoked'] or sample['forced'] or sample['overflow'] <= gated['timing_stop_overflow'], sample
run('fp_align_bad', ['--set', 'synth.place=true', '--set', 'synth.place.fp.align.weight=-1'],
    success=False, expect='fp alignment')
run('macro_interval_negative', ['--set', 'synth.place=true', '--set', 'synth.place.macro.timing_interval=-1'],
    success=False, expect='macro.timing_interval')
run('macro_pin_interval_zero', ['--set', 'synth.place=true', '--set', 'synth.place.macro.pin_adjust.interval=0'],
    success=False, expect='macro pin adjustment')
run('routing_weight_negative', ['--set', 'synth.place=true', '--set', 'synth.place.routability_macro_weight=-1'],
    success=False, expect='macro routing pressure')
run('routing_range_zero', ['--set', 'synth.place=true', '--set', 'synth.place.routability_macro_range=0'],
    success=False, expect='macro routing pressure')
# These controls share one message that does not name the option.
for name, setting in [('weight_below_one', 'timing_max_weight=0.5'),
                      ('pull_negative', 'timing_pull=-1'),
                      ('pull_above_range', 'timing_pull=101'),
                      ('min_weight_zero', 'timing_min_weight=0'),
                      ('min_weight_above_one', 'timing_min_weight=1.1'),
                      ('spread_below_zero', 'timing_spread_weight=-0.1'),
                      ('spread_above_one', 'timing_spread_weight=1.1'),
                      ('smoothing_range', 'timing_smoothing=1.1'),
                      ('overflow_range', 'stop_overflow=-0.1'),
                      ('density_weight_zero', 'initial_density_weight=0'),
                      ('timing_budget_small', 'fp.timing_max_updates=1')]:
    run(name, ['--set', 'synth.place=true', '--set', 'synth.place.' + setting], success=False,
        expect='timing/density tuning controls')
assert not list(root.rglob('resize_timing_*.json')), 'placement feedback wrote per-trial timing JSON'
assert any(p['name'] == 'timing.incremental' for p in timed['phases'])
print('placement timing defaults: weighted full flow, debug opt-out, synthesis/GP modes passed')
