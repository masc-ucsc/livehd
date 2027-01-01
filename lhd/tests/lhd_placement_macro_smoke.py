#!/usr/bin/env python3
"""Hermetic Slang -> opaque SRAM synthesis -> full H2D -> LEF/DEF and cache."""
import json
import math
import os
from pathlib import Path
import subprocess
import re

root = Path(os.environ['TEST_TMPDIR'])/'placement_macro'
root.mkdir()
data = Path('inou/lefdef/tests/data')
library = root/'cells.lib'
library.write_text((data/'sky130hd.lib').read_text()+"""
library(sram_view) {
 type(DATA) { bit_width: 5; bit_from: 4; bit_to: 0; }
 type(ADDR) { bit_width: 3; bit_from: 2; bit_to: 0; }
 cell(test_sram) {
  memory() { type: ram; address_width: 3; word_width: 5; }
  pin(CLK) { direction: input; clock: true; }
  pin(WE) { direction: input; }
  bus(A) { direction: input; bus_type: ADDR; }
  bus(D) { direction: input; bus_type: DATA; }
  bus(Q) { direction: output; bus_type: DATA;
    timing() { related_pin: "CLK"; timing_type: rising_edge; }
  }
 }
}
""")
lef = root/'ram.lef'
pins = [('CLK','INPUT',0,1),('WE','INPUT',0,2)]
pins += [(f'A[{i}]','INPUT',0,3+i) for i in range(3)]
pins += [(f'D[{i}]','INPUT',0,7+i) for i in range(5)]
pins += [(f'Q[{i}]','OUTPUT',15.8,2+i) for i in range(5)]
lef.write_text('VERSION 5.8 ;\nMACRO test_sram\n CLASS BLOCK ; SIZE 16 BY 16 ; SYMMETRY X Y ;\n'+''.join(f' PIN {n}\n  DIRECTION {direction} ; USE SIGNAL ;\n  PORT LAYER met1 ; RECT {x} {y} {x+.1} {y+.1} ; END\n END {n}\n' for n,direction,x,y in pins)+'END test_sram\nEND LIBRARY\n')
source=root/'top.v'
source.write_text("""module bank(input clk,we,input [2:0] a,input [4:0] d,output [4:0] q);
 wire [4:0] mid;
 test_sram ram0(.CLK(clk),.WE(we),.A(a),.D(d),.Q(mid));
 test_sram ram1(.CLK(clk),.WE(we),.A(a),.D(mid ^ {5{we}}),.Q(q));
endmodule
module top(input clk,we,input [2:0] a,input [4:0] d,output [4:0] q);
 wire [4:0] mid;
 bank u0(.clk(clk),.we(we),.a(a),.d(d),.q(mid));
 bank u1(.clk(clk),.we(we),.a(a),.d(mid),.q(q));
endmodule
""")
base=['lhd/lhd','synth',str(source),'--top','top','--workdir',str(root/'W'),'--set',f'synth.liberty={library}','--set', 'synth.rcx_rules=', '--set',f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}','--set','synth.timing=false','--set','synth.place.timing_driven=false','--set','compile.specialize_modules=true','--set','synth.place=true','--set','synth.place.macro=h2d','--set','synth.place.macro.legalize_cells=true','--set','synth.place.legalize=true','--set','synth.place.utilization=0.1','--set','synth.place.density=0.5','--set','synth.place.halo_tracks=0.5','--set','synth.place.iterations=10','--set','synth.place.grid.density=8','--set','synth.place.macro.K=2','--set','synth.place.macro.iters_per_outer=5','--set','synth.place.macro.evals=4','--set','synth.place.macro.seed_sa_evals=4','-q']
# Keep shared bank definitions and their colors for the floorplan grouping checks.
base += ['--set', 'synth.flat_sweep=false']
# H2D and the older isolated-stage checks pin the old plain controls.
base += [x for key,value in {'fp':'false','fp.pin_adjust':'false','macro.pin_adjust':'false','final':'false','macro.snap':'false','macro.align.weight':'0','scale_macro_density':'false','exact_macro_density':'false','adaptive_density':'false','routability':'false','macro_overlap':'0','macro_jitter':'0','schedule_iterations':'0','io_iterations':'0'}.items() for x in ['--set','synth.place.'+key+'='+value]]
def run(name,extra=(),success=True,unset=()):
 result=root/(name+'.json')
 overrides={extra[i+1].split('=',1)[0] for i in range(len(extra)-1) if extra[i]=='--set'}|{'synth.place.'+k for k in unset}
 command=[]
 i=0
 while i<len(base):
  if base[i]=='--set' and base[i+1].split('=',1)[0] in overrides:
   i+=2
  else:
   command.append(base[i]);i+=1
 completed=subprocess.run(command+list(extra)+['--result-json',str(result)],capture_output=True,text=True,timeout=30)
 # Early option-schema errors print the typed usage result before file emission.
 assert result.is_file() or not success,(completed.returncode,completed.stdout,completed.stderr)
 value=json.loads(result.read_text() if result.is_file() else completed.stdout)
 assert (completed.returncode==0)==success,(name,value,completed.stderr)
 if not success:assert value['error']['class']=='usage',value
 return value
# Exercise the accepted-plan worker handoff with actual SRAMs. The small budget
# deliberately forces multiple homes below the worker baseline; strict admission
# is tested separately in lhd_placement_chunks_smoke.
def check_chunk_stages():
    import urllib.request
    exe = str(Path('lhd/lhd').resolve())
    # The four directly chained memories belong to one color. Share the
    # write enable with just one of two more colors to exercise partial updates.
    staged_source = root / 'stages.v'
    staged_source.write_text(source.read_text().replace(
        'module top(input clk,we,', 'module top(input clk,we,input [15:0] x,y,output reg [15:0] count,acc,'
    ).replace(' bank u0(', ''' always @(posedge clk) begin
   count <= count + x;
   acc <= acc ^ y ^ {16{we}};
 end
 bank u0('''))
    work = root / 'chunk_stages'
    tech = f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}'
    options = ['--top', 'top',
               '--set', f'synth.liberty={library}', '--set', 'synth.rcx_rules=', '--set', tech, '--set', 'synth.flat_sweep=false',
               '--set', 'compile.specialize_modules=true', '--set', 'synth.timing=false',
               '--set', 'synth.place.timing_driven=false', '--set', 'synth.place.utilization=0.1',
               '--set', 'synth.place.density=0.5', '--set', 'synth.place.halo_tracks=0.5',
               '--set', 'synth.place.iterations=10',
               '--set', 'synth.place.chunk.require_fit=false', '-q']
    subprocess.run([exe, 'synth', 'chunk', 'plan', str(staged_source), '--workdir', str(work),
                    '--set', 'lhd.ram_budget_gb=0.0000390625', '--set', 'synth.place.snapshots=true', *options], check=True, timeout=25)
    directory = work / 'synth/place'
    frame = (directory / 'chunk-plan.def').read_text()
    assert set(re.findall(r'^TRACKS ([XY]) ', frame, re.M)) == {'X', 'Y'}, 'chunk assembly needs both routing axes'
    tracks = {}
    for axis, start, count, pitch, layer in re.findall(r'^TRACKS ([XY]) (-?\d+) DO (\d+) STEP (\d+) LAYER (\S+)', frame, re.M):
        tracks.setdefault((layer, axis), []).append(range(int(start), int(start) + int(count)*int(pitch), int(pitch)))
    die = list(map(int, re.search(r'DIEAREA \( (\d+) (\d+) \) \( (\d+) (\d+) \)', frame).groups()))
    pins = re.findall(r'\+ LAYER (\S+) .*?\+ PLACED \( (\d+) (\d+) \)', frame.split('\nPINS ', 1)[1].split('END PINS', 1)[0])
    assert pins
    for layer, x, y in pins:
        axis, coord = ('Y', int(y)) if int(x) in die[::2] else ('X', int(x))
        assert any(coord in grid for grid in tracks[layer, axis]), (layer, axis, coord)
    assert len(re.findall(r'^- \S+ test_sram ', frame, re.M)) == 4
    assert re.search(r'^NETS [1-9]\d* ;', frame, re.M) and '( PIN clk )' in frame

    def cmd(*args, ok=True):
        flags = ['--json'] if args[0] == 'list' else []
        proc = subprocess.run([exe, 'synth', 'chunk', *args, *flags], cwd=directory, capture_output=True, text=True, timeout=25)
        assert (proc.returncode == 0) == ok, (args, proc.stdout, proc.stderr)
        return json.loads(proc.stdout) if ok else proc.stderr

    rows = cmd('list')
    ids = [r['id'] for r in rows]
    assert len(ids) >= 3, rows
    plan = next(r for r in json.loads((directory/'chunks.json').read_text()) if r['class'].endswith('.chunk_plan'))
    jobs = next(r for r in json.loads((directory/'chunks.json').read_text()) if r['class'].endswith('.chunk_jobs'))
    initial_score = cmd('score')
    assert initial_score['stages']['seed'] == len(ids)
    assert abs(initial_score['hpwl_um']*jobs['dbu_per_um'] - jobs['assembly']['seed_hpwl_dbu']) < .01
    assert initial_score['estimated_wns_ps'] is None
    ram_home = next(c['id'] for c in plan['chunks'] if sum(m['macro'] for m in c['members']) >= 2)
    small = next(c['id'] for c in plan['chunks'] if sum(m['macro'] for m in c['members']) < 2)
    staged, = cmd('final', ram_home)
    report = json.loads(Path(staged['final']['report']).read_text())[0]
    assert staged['macro']['status'] == staged['final']['status'] == 'done'
    macro_report = json.loads(Path(staged['macro']['report']).read_text())[0]
    assert not macro_report['cells_legalized'] and not macro_report['detailed_place'], macro_report
    assert not report['cells_legalized'] and not report['detailed_place'], report
    assert report['solver_movable_nodes'] == report['movable_nodes'] - report['movable_macros']
    direct, = cmd('final', small)
    direct_report = json.loads(Path(direct['final']['report']).read_text())[0]
    assert direct['macro']['status'] == 'pending' and direct['final']['status'] == 'done'
    assert direct_report['solver_movable_nodes'] == direct_report['movable_nodes']
    assert 'unknown chunk' in cmd('macro', ids[0], 'absent', ok=False)
    assert len(cmd('list', '--status', 'pending')) == len(ids) - 1
    info = {i: cmd('show', i) for i in ids}
    initial = cmd('macro', ids[0], '--neighbors')
    assert {r['id'] for r in initial} == {ids[0], *info[ids[0]]['neighbors']}
    for i in ids:
        if not any(r['id'] == i for r in initial):
            cmd('macro', i)
    final = cmd('final', *ids)
    macros = 0
    for row in final:
        before = json.loads(Path(row['macro']['positions']).read_text())[0]
        after = {n: [x, y] for n, x, y in json.loads(Path(row['final']['positions']).read_text())[0]['nodes']}
        assert set(after) == {n for n, _, _ in before['nodes']}
        for idx, _, _ in before['macro_sizes_dbu']:
            name, *xy = before['nodes'][idx]
            assert after[name] == xy, (name, xy, after[name])
            macros += 1
    assert macros == 4

    # Change one shared contact through the GUI, read the dependency updates
    # from a separate CLI process, then recompute only the affected homes.
    owners = {}
    for i, detail in info.items():
        for port in detail['ports']:
            owners.setdefault(port['net_index'], []).append(i)
    net, homes = next((n, h) for n, h in owners.items() if 1 < len(h) < len(ids))
    src = homes[0]
    box = info[src]['box_dbu']
    prior = next(p['xy_dbu'] for p in info[src]['ports'] if p['net_index'] == net)
    xy = [box[2] if prior[0] == box[0] else box[0], (box[1] + box[3]) / 2]
    proc = subprocess.Popen([exe, 'synth', 'chunk', 'gui', '--no-open', '--gui-interactive'], cwd=directory, stdout=subprocess.PIPE, text=True)
    try:
        url, token = proc.stdout.readline().strip().split('#')
        with urllib.request.urlopen(url, timeout=5) as page:
            assert b'Run macro' in page.read()
        def action(**request):
            req = urllib.request.Request(url+'chunk', data=json.dumps(request).encode(),
                                         headers={'Authorization': 'Bearer '+token, 'Content-Type':'application/json'})
            with urllib.request.urlopen(req, timeout=15) as reply:
                return json.load(reply)
        macro_scene = action(cmd='scene', home=ram_home, stage='macro')['nodes']
        memories = [n for n, box in macro_scene.items() if box[4]]
        first = memories[0]
        second = next(n for n in memories[1:] if macro_scene[n][2:4] == macro_scene[first][2:4])
        swap = action(cmd='trial', home=ram_home, stage='macro', names=[first, second],
                      candidates={'exchange': {'swap': True, 'fix': 'xy'}}, iterations=0, wait=True)
        assert swap['candidates']['exchange']['status'] == 'done', swap
        action(cmd='view', trial=swap['id'], branch='exchange')
        exchanged = action(cmd='scene', home=ram_home, stage='macro')['nodes']
        assert exchanged[first][:2] == macro_scene[second][:2]
        assert exchanged[second][:2] == macro_scene[first][:2]
        action(cmd='view', branch='main')
        initial_scene = action(cmd='scene', home=ram_home)
        memory = next(n for n, b in initial_scene['nodes'].items() if b[4])
        assert action(cmd='select', home=ram_home, names=[memory])['count'] == 1
        ref = action(cmd='scene', home=ram_home)
        candidates = dict(held={'fix':'xy'}, free={})
        before = {row['id']:row['final']['positions'] for row in cmd('list')}
        assert len(action(cmd='assemble')['chunks'])==len(ids)
        candidates['sparse']={'density':.42}
        candidates['group']={'centroids':[{'id':'ram-row', 'members':[memory,next(n for n in ref['nodes'] if n!=memory)], 'layout':{'kind':'row'}, 'strength':0.2}]}
        trial = action(cmd='trial', candidates=candidates, hypothesis='Open space around a selected RAM', iterations=100, wait=True)
        assert all(r['status']=='done' and r['iterations']==100 for r in trial['candidates'].values()), trial
        assert trial['candidates']['free']['delta_control_dbu'] == 0
        assert trial['score_scope']=='assembled'
        assert trial['candidates']['free']['delta_assembled']['hpwl_um']==0
        assert trial['candidates']['group']['centroid_groups'] >= 1
        assert trial['candidates']['sparse']['target_density']==.42
        assert trial['candidates']['sparse']['overflow_fraction']>=0
        assert action(cmd='overview')['accepted']['hpwl_um']==cmd('score')['hpwl_um']
        action(cmd='finding',trial=trial['id'],text='Compare RAM displacement')
        assert action(cmd='history',query='RAM displacement')['experiments'][0]['id']==trial['id']
        choice = dict(trial=trial['id'], branch='held')
        action(cmd='view', **choice)
        branch = action(cmd='scene')
        assert branch['nodes'][memory] == ref['nodes'][memory] and branch['view'][1]=='held'
        action(cmd='keep', **choice)
        bundle_path = Path(directory) / 'constraints.json'
        [constraints] = [r for r in json.loads(bundle_path.read_text()) if r['class'] == 'livehd.placement.constraints']
        [held_macro] = [m for m in constraints['macros'] if m['name'] == memory]
        assert held_macro['frame'] == 'chunk' and held_macro['chunk'] == ram_home, held_macro
        kept_hpwl = cmd('score')['hpwl_um']
        trial_hpwl = trial['candidates']['held']['assembled']['hpwl_um']
        assert abs(kept_hpwl - trial_hpwl) < 1e-9, (kept_hpwl, trial_hpwl)
        assert all(row['final']['positions']==before[row['id']] for row in cmd('list') if row['id']!=ram_home)
        accepted = action(cmd='scene',overlay=True)
        assert accepted['gp_nodes'] and len(accepted['cell_density'])==accepted['bins']**2
        assert accepted['view'] is None and accepted['nodes']==branch['nodes'] and accepted['ports']==branch['ports']
        action(cmd='undo')
        restored = action(cmd='scene')
        assert restored['revision']==ref['revision'] and restored['nodes']==ref['nodes'] and restored['ports']==ref['ports']
        try:
            action(cmd='keep', **choice)
            raise AssertionError('accepted obsolete trial')
        except urllib.error.HTTPError as e:
            assert 'since the fork' in json.load(e)['error']
        action(cmd='discard',trial=trial['id'])
        action(cmd='replay',**choice)
        assert action(cmd='scene')['nodes']==branch['nodes']
        action(cmd='view',branch='main')
        preview = action(cmd='preview', id=src, stage='final')
        assert 0 < len(preview['boxes_dbu']) <= preview['owned']
        coordinated=action(cmd='trial',home=src,names=[],stage='macro',iterations=100,
                           hypothesis='Shift a shared terminal',candidates={'shift':{'io':{'net':net,'xy':xy}}},wait=True)
        assert set(coordinated['affected_homes'])==set(homes)
        for variant in coordinated['candidates'].values():
            assert set(variant['per_home_iterations'])==set(homes)
            assert variant['assembled']['hpwl_um'] is not None
        action(cmd='keep',trial=coordinated['id'],branch='shift')
        kept_hpwl = cmd('score')['hpwl_um']
        trial_hpwl = coordinated['candidates']['shift']['assembled']['hpwl_um']
        assert abs(kept_hpwl - trial_hpwl) < 1e-9, (kept_hpwl, trial_hpwl)
        assert next(p for p in cmd('show',src)['ports'] if p['net_index']==net)['xy_dbu']==xy
        assert all(row['final']['positions']==before[row['id']] for row in cmd('list') if row['id'] not in homes)
        action(cmd='undo')
        assert set(action(cmd='move-io', id=src, net=net, xy=xy)['changed']) == set(homes)
        assert {r['id'] for r in cmd('list','--stage','final','--status','stale')} == set(homes)
        suggested=action(cmd='next',objective='wns')['chunks'][0]
        assert suggested['home'] in homes and str(net) in suggested['reason']
        assert set(ids) - set(homes) == {r['id'] for r in cmd('list','--status','done')}
        assert cmd('final', src)[0]['final']['status'] == 'done'
        action(cmd='macro', ids=homes)
        for row in action(cmd='final', ids=homes):
            report = json.loads(Path(row['final']['report']).read_text())[0]
            measured = next(p for p in report['boundary'] if p['net_index'] == net)
            port = next(p for p in cmd('show', row['id'])['ports'] if p['net_index'] == net)
            assert measured['contact_dbu'] == port['xy_dbu']
        assert cmd('move-io', src, str(net), '--xy', *map(str, xy)) == {'changed': []}
        assert len(cmd('list','--stage','final','--status','done')) == len(ids)
    finally:
        proc.terminate()
        proc.wait(timeout=5)

    # Reopen the saved experiment and compare two final-stage forks with a single worker.
    proc = subprocess.Popen([exe,'synth','chunk','gui','--no-open','--gui-interactive','--workers','1'],cwd=directory,
                            stdout=subprocess.PIPE,text=True)
    try:
        url,token=proc.stdout.readline().strip().split('#')
        action(cmd='replay',**choice)
        assert action(cmd='scene')['nodes']==branch['nodes']
        assert action(cmd='history',query='RAM displacement')['experiments'][0]['decisions']
        action(cmd='view',branch='main')
        current=cmd('list')
        home=next(r['id'] for r in current if r['final']['solver_movable_nodes']>0)
        trial_final=action(cmd='trial',home=home,stage='final',names=[],iterations=100,
                           candidates={'density':{'density':.45}},wait=True)
        assert trial_final['stage']=='final' and trial_final['score_scope']=='assembled'
        measured=trial_final['candidates']['density']['assembled']
        assert measured['stages']['final']==len(ids)
        action(cmd='discard',trial=trial_final['id'])
        action(cmd='replay',trial=trial_final['id'],branch='density')
        assert action(cmd='watch')['can_keep']
        action(cmd='keep',trial=trial_final['id'],branch='density')
        assembly=action(cmd='place-design')
        assert abs(assembly['metrics']['hpwl_um'] - measured['hpwl_um']) < 1e-9
        assert all(r['owned']>=0 for r in assembly['chunks'])
        assert action(cmd='undo')['revision']==trial_final['checkpoint']
        unified = action(cmd='trial', home=home, stage='final', branches={'stay': {'moves': []}},
                         budget={'iterations': 0}, wait_ms=15000)
        assert unified['tier'] == 'T2' and unified['branches']['stay']['status'] == 'done', unified
        decision = action(cmd='compare', trial=unified['trial'], branch='stay', wait_ms=15000)
        assert decision['delta']['hpwl_um'] == 0, decision
        apply_request = dict(cmd='apply', trial=unified['trial'], branch='stay', request_id='test-apply')
        # Interrupt publication after SQLite commits by blocking the constraints mirror.
        bundle = directory / 'constraints.json'
        previous_bundle = bundle.read_bytes()
        bundle.unlink()
        bundle.mkdir()
        try:
            action(**apply_request)
            raise AssertionError('expected interrupted mirror publication')
        except urllib.error.HTTPError as error:
            assert error.code >= 400
        finally:
            bundle.rmdir()
            bundle.write_bytes(previous_bundle)
        kept = action(**apply_request)
        assert kept['kept'] == 'stay'
        [entry] = action(cmd='history', query=unified['trial'])['experiments']
        assert sum(d['action'] == 'kept' for d in entry['decisions']) == 1, entry
        assert action(**apply_request) == kept
        undo_request = dict(cmd='undo', trial=unified['trial'], request_id='test-undo')
        undone = action(**undo_request)
        assert undone['revision'] == unified['baseline']
        assert action(**undo_request) == undone
        assert action(**apply_request) == kept
        prior = action(cmd='overview')['accepted']
        recalled = cmd('restore-best', '--objective', 'hpwl')
        assert recalled['metrics']['hpwl_um'] <= prior['hpwl_um']
        assert not cmd('restore-best', '--objective', 'hpwl')['restored']
        if recalled['restored']:
            assert action(cmd='undo')['revision'] == prior['revision']
    finally:
        proc.terminate()
        proc.wait(timeout=5)

    # Exercise the source-backed CLI in a separate workspace. A failed source
    # build must leave the previous selection and completed placement usable.
    work = root / 'chunk_project'
    local_source = root / 'eco.v'
    design = ('module top(input clk,we, input [2:0] a, input [39:0] data, output [39:0] result);\n'
              + ''.join(f'test_sram ram{i}(.CLK(clk),.WE(we),.A(a),.D(data[{5*i} +: 5]),.Q(result[{5*i} +: 5]));\n'
                        for i in range(8)) + 'endmodule\n')
    local_source.write_text(design)
    subprocess.run([exe, 'synth', 'chunk', 'init', str(local_source), '--budget', '0.08MiB',
                    '--workdir', str(work), *options, '--', '-DCHUNK_TEST'], check=True, timeout=25)
    alternative = root / 'alternative'
    subprocess.run([exe, 'synth', 'chunk', 'init', '--from-workdir', str(work),
                    '--workdir', str(alternative), '--set', 'synth.place.chunk.target=3',
                    '--set', 'synth.place.density=0.62', '--set', 'lhd.jobs=2'],
                   check=True, timeout=25)
    fork = json.loads((alternative/'synth/place/chunk-project.json').read_text())
    parent = json.loads((work/'synth/place/chunk-project.json').read_text())
    assert fork['budget_gib'] == parent['budget_gib'] and fork['cwd'] == parent['cwd']
    assert fork['args'][-2:] == ['--', '-DCHUNK_TEST']
    assert [x for x in fork['args'] if x.startswith('synth.place.density=')] == ['synth.place.density=0.62']
    assert 'synth.place.chunk.target=3' in fork['args'] and 'synth.place.chunk.target=3' not in parent['args']
    # The managed CLI pipelines required macro handoffs under the local CPU ceiling.
    directory = alternative
    expected = [r['id'] for r in cmd('list')]
    placed = cmd('final', '--workers', '8', '--iterations', '6')
    assert [r['id'] for r in placed] == expected
    resources = cmd('resources')
    wave = resources['latest_wave']
    # lhd.jobs=2 resolves to min(2, available CPUs).
    assert not resources['running'] and resources['local_job_limit'] == wave['worker_limit'] in (1, 2), resources
    assert wave['thread_limit'] == 1 and 1 <= wave['peak_parallel_workers'] <= 2
    tasks = {(t['home'], t['stage']): t for t in wave['tasks']}
    assert any(phase == 'macro' for home, phase in tasks), tasks
    for row in placed:
        home = row['id']
        task = tasks[home, 'final']
        assert row['final']['status'] == 'done' and task['worker_threads'] == 1
        if row['macro']['status'] == 'done':
            assert task['requires'] == 'macro' and tasks[home, 'macro']['finished'] <= task['started']
        else:
            assert task['requires'] is None
    assert not cmd('final', '--workers', '2')
    directory = work  # commands discover synth/place from the workspace root
    cmd('macro')
    completed = cmd('final')
    assert len(completed) > 1
    prior = {r['id']: r['final']['positions'] for r in completed}
    noop = cmd('update')
    assert set(noop['unchanged']) == set(prior) and not noop['changed'], noop
    assert not cmd('macro') and not cmd('final')
    packets = work / 'synth/place/chunk-packets'
    assert len(list(packets.glob('*.bin'))) == len(prior)
    assert {r['id']: r['final']['positions'] for r in cmd('list')} == prior
    local_source.write_text('module broken(')
    assert 'floorplan export failed' in cmd('update', ok=False)
    assert {r['id']: r['final']['positions'] for r in cmd('list', '--stage', 'final', '--status', 'done')} == prior
    local_source.write_text(design.replace('data[0 +: 5]', '{data[4:2],data[0],data[1]}'))
    delta = cmd('update')
    dirty = set(delta['changed'] + delta['added'])
    assert len(dirty) == 1 and delta['unchanged'] and not delta['membership_changed'], delta
    carried = {r['id']: r['final']['positions'] for r in cmd('list', '--stage', 'final', '--status', 'done')}
    assert carried == {k: prior[k] for k in delta['unchanged']}, delta
    assert {r['id'] for r in cmd('macro')} == dirty
    assert {r['id'] for r in cmd('final')} == dirty
    resized = cmd('update', '--budget', '1GiB')
    assert resized['chunks'] == 1 and resized['removed'], resized
    assert cmd('list')[0]['budget_bytes'] == 1 << 30
    assert cmd('update')['changed'] == []

    # Reopen the managed plan and author through the real Unix-domain agent socket.
    import http.client
    import socket
    import time
    place = work / 'synth/place'
    window_log_path = root / 'window.log'
    window_log = window_log_path.open('w')
    proc = subprocess.Popen([exe, 'synth', 'chunk', 'update', '--workdir', str(work), '--gui', '--gui-no-open'],
                            stdout=window_log, stderr=window_log)
    try:
        def wait_for(fn):
            # Bazel bounds the test. GUI startup includes a new synth process
            # and can take longer on a cold or busy runner.
            while proc.poll() is None:
                value = fn()
                if value:
                    return value
                time.sleep(.03)
            raise AssertionError(f'floorplan window exited with status {proc.returncode}')

        pointer = place / 'gui_agent.json'

        def native_socket():
            try:
                return json.loads(pointer.read_text())['socket']
            except (FileNotFoundError, json.JSONDecodeError):
                return None

        sock = wait_for(native_socket)

        def request(route, body=None):
            with socket.socket(socket.AF_UNIX) as channel:
                channel.settimeout(5)
                channel.connect(sock)
                conn = http.client.HTTPConnection('localhost')
                conn.sock = channel
                conn.request('POST' if body else 'GET', route, body=json.dumps(body) if body else None,
                             headers={'Content-Type': 'application/json'})
                return json.load(conn.getresponse())

        def agent(**body):
            response = request('/agent', body)
            assert response['ok'], response
            return response

        def edit(field, op, apply=True, accepted=True):
            before = request('/state')
            seq = agent(cmd='chunk_edit', field=field, op=op, apply=apply)['sequence']
            def receipt():
                r = agent(cmd='command_status', sequence=seq)
                return r if r['status'] != 'queued' else None
            r = wait_for(receipt)
            assert r['status'] == ('applied' if accepted else 'rejected'), r
            # Follow the same versioned state and design endpoints as a second,
            # already-open browser. Only a committed edit publishes a new scene.
            after = request('/state?since=' + str(before['v']))
            assert after['epoch'] == before['epoch'] and after['phase'] == 'fp' and after['state'] == 'gate'
            assert json.loads(pointer.read_text()) == session
            committed = apply and accepted
            assert after['intent_revision'] == before['intent_revision'] + int(committed)
            assert (after['scene'] > before['scene']) if committed else (after['scene'] == before['scene'])
            if committed:
                live = agent(cmd='export', what='chunks')['chunks']
                published = request('/chunk-plan')['chunk_plan']['chunks']
                assert [(c['id'], c['box_dbu'], len(c['members'])) for c in published] == [
                    (c['id'], c['box_dbu'], c['members']) for c in live]
            if accepted:
                return agent(cmd='export', what='chunks', view='live' if apply else 'preview')['chunks']

        wait_for(lambda: request('/state')['state'] == 'gate')
        window = re.search(r'Live floorplan: (http://[^ ]+?)\n',(root/'window.log').read_text()).group(1)
        address, key = window.split('#')
        def window_target():
            req = urllib.request.Request(address+'target',headers={'Authorization':'Bearer '+key})
            with urllib.request.urlopen(req,timeout=3) as response:
                return response.read().decode()
        wait_for(lambda: '/?t=' in window_target())
        session = json.loads(pointer.read_text())
        home, = agent(cmd='export', what='chunks')['chunks']
        a, b = home['id'], 'second-home'
        contents = agent(cmd='export', what='chunk_members', chunk=a, offset=1, limit=4)
        assert contents['total'] == home['members'] and len(contents['members']) == 4
        selected = [dict(id=m['id'], macro=m['macro']) for m in contents['members'] if m['macro']][:3]
        assert len(selected) >= 2
        agent(cmd='select', names=['macro:'+m['id'] for m in selected])
        assert len(agent(cmd='selection')['names'])==len(selected)
        connected = agent(cmd='export', what='connected', kind='color', limit=3)
        assert all(r['name'].startswith('color:') and r['shared_nets']>0 for r in connected['nodes'])
        split = dict(split=a, new_id=b, members='selected')
        assert len(edit('topology', split, False)) == 2
        assert len(agent(cmd='export', what='chunks')['chunks']) == 1
        edit('topology', split)
        transfer = dict(transfer=b, to=a, members=selected[:1])
        edit('topology', dict(transfer=b, to=a, members=selected), accepted=False)
        two = edit('topology', transfer)
        members = agent(cmd='export', what='chunk_members', chunk=b)['members']
        assert {m['id'] for m in members} == {m['id'] for m in selected[1:]}
        assert len(edit('topology', dict(fuse=[a,b]))) == 1
        two = edit('topology', 'undo')
        left, right = [r['box_dbu'] for r in two]
        horizontal = left[1] == right[1] and left[3] == right[3]
        w, h = left[2]-left[0], left[3]-left[1]
        desired = w/h * (1.025 if horizontal else .975)
        reshape = dict(reshape=two[0]['id'], aspect_ratio=desired)
        edit('geometry', dict(reshape=a, aspect_ratio=1e12), accepted=False)
        preview = edit('geometry', reshape, False)
        assert agent(cmd='export', what='chunks')['chunks'] == two
        changed = edit('geometry', reshape)
        assert changed == preview and all(x['box_dbu'] != y['box_dbu'] for x,y in zip(changed,two))
        box = changed[0]['box_dbu']
        assert abs((box[2]-box[0])/(box[3]-box[1])-desired) < abs(w/h-desired)
        agent(cmd='select',names=['macro:'+selected[0]['id']])
        request('/cmd', {'cmd':'finish'})
        wait_for(lambda: json.loads((place/'chunk-project.json').read_text()).get('guidance'))
        wait_for(lambda: '/#' in window_target())
        sock = json.loads((place/'chunk_agent.json').read_text())['socket']
        url, token = window_target().split('#')
        def observer(**request):
            req = urllib.request.Request(url + 'chunk', data=json.dumps(request).encode(),
                                         headers={'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json'})
            with urllib.request.urlopen(req, timeout=5) as reply:
                return json.load(reply)

        assert observer(cmd='viewer') == {'interactive': False}
        assert observer(cmd='resources') == agent(cmd='resources')
        try:
            observer(cmd='keep')
            raise AssertionError('viewer was able to keep a branch')
        except urllib.error.HTTPError as error:
            assert error.code == 403
        note = observer(cmd='feedback', op='submit', text='Why this home?', view={'frame': 'fp'})
        agent(cmd='feedback', op='reply', id=note['id'], text='Keeps the group together', status='resolved')
        assert observer(cmd='feedback', op='get', id=note['id'])['note']['status'] == 'resolved'
        carried = agent(cmd='selection')
        member, = carried['floorplan_members']
        assert member['name'] == selected[0]['id'] and carried['names'] == [member['physical_name']]
    except Exception:
        print(window_log_path.read_text(), flush=True)
        raise
    finally:
        window_log.close()
        proc.terminate()
        proc.wait(timeout=5)

    manifest = json.loads((place/'chunk-project.json').read_text())['manifest']
    plan = next(r for r in json.loads((place/manifest).read_text()) if r['class'].endswith('chunk_plan'))
    assert [(r['id'],r['box_dbu']) for r in plan['chunks']] == [(r['id'],r['box_dbu']) for r in changed]
    assert {m['id'] for c in plan['chunks'] if c['id'] == b for m in c['members']} == {m['id'] for m in selected[1:]}
    assert cmd('update')['changed'] == []
    cmd('macro')
    cmd('final')
    assert {r['id'] for r in cmd('list','--stage','final','--status','done')} == {a,b}

# The four-bank fixture of the copy-count and fp=auto checks; the production default flow below starts from it.
FOUR_BANKS="""module bank(input clk,we,input [2:0] a,input [4:0] d,output [4:0] q);
 wire [4:0] mid0,mid1;
 test_sram ram0(.CLK(clk),.WE(we),.A(a),.D(d),.Q(mid0));
 test_sram ram1(.CLK(clk),.WE(we),.A(a),.D(mid0 ^ {5{we}}),.Q(mid1));
 test_sram ram2(.CLK(clk),.WE(we),.A(a),.D(mid1 ^ {5{we}}),.Q(q));
endmodule
module top(input clk,we,input [2:0] a,input [4:0] d,output [19:0] q);
 bank u0(.clk(clk),.we(we),.a(a),.d(d),.q(q[4:0]));
 bank u1(.clk(clk),.we(we),.a(a),.d(d),.q(q[9:5]));
 bank u2(.clk(clk),.we(we),.a(a),.d(d),.q(q[14:10]));
 bank u3(.clk(clk),.we(we),.a(a),.d(d),.q(q[19:15]));
endmodule
"""
# The production default flow on four six-SRAM banks: its own shard, it only needs the files it writes.
def check_default_flow():
 global base
 source.write_text(FOUR_BANKS)
 # The production default performs FP -> centroid snap -> macro GP/snap ->
 # fixed-macro cell GP in one synth invocation. Keep only the work budget small.
 source.write_text(source.read_text().replace('wire [4:0] mid0,mid1;', 'wire [4:0] mid0,mid1,mid2,mid3,mid4;').replace(
  'test_sram ram2(.CLK(clk),.WE(we),.A(a),.D(mid1 ^ {5{we}}),.Q(q));',
  'test_sram ram2(.CLK(clk),.WE(we),.A(a),.D(mid1 ^ {5{we}}),.Q(mid2));\n'
  'test_sram ram3(.CLK(clk),.WE(we),.A(a),.D(mid2),.Q(mid3));\n'
  'test_sram ram4(.CLK(clk),.WE(we),.A(a),.D(mid3),.Q(mid4));\n'
  'test_sram ram5(.CLK(clk),.WE(we),.A(a),.D(mid4),.Q(q));'))
 # 72x72 SRAMs keep each six-SRAM bank above the 3K equivalent-cell floorplan threshold (about 3.9K) on a core a
 # fifth the area of 160x160 SRAMs, so the default legroute gate (cell density counter included) stays cheap.
 lef.write_text(re.sub(r'\bSIZE [0-9.]+ BY [0-9.]+', 'SIZE 72 BY 72', lef.read_text()))
 # Remove the earlier explicit experimental/legacy choices to exercise defaults.
 clean=[];i=0
 while i<len(base):
  if base[i]=='--set' and base[i+1].startswith('synth.place.'):
   key=base[i+1].split('=',1)[0]
   # The default utilization (0.30) makes the 24-SRAM core a third of the 0.1 core, so the default legroute gate stays
   # cheap in a debug build.
   if key not in ['synth.place.density','synth.place.halo_tracks','synth.place.timing_driven']:  # no OpenTimer here
    i+=2;continue
  clean.append(base[i]);i+=1
 base=clean
 tech_rc=root/'tech_rc.tcl'
 tech_rc.write_text('set_cmd_units -resistance kohm -capacitance ff\nset_wire_rc -signal -resistance .0323151 -capacitance .173323\n')
 run('opt_in_three_pass',['--set','synth.place.fp=true','--set',f'synth.wire_rc={tech_rc}','--emit-dir',f'def:{root}/staged_def','--set','lhd.incremental=false','--set','synth.place.iterations=20','--set','synth.place.fp.iterations=20','--set','synth.place.io_iterations=10','--set','synth.place.snapshots=true'])
 p=root/'W/synth/place'
 flow=json.loads((p/'flow.json').read_text())
 fp=json.loads((p/'macro/fp_place.json').read_text())
 alignment=json.loads((p/'macro/alignment.json').read_text())
 assert flow['centroid_snap'] and flow['macro_snap'] and not flow['final_centroid_anchors'],flow
 assert flow['fixed_macros']==24 and fp['bins']==64 and fp['minimum_equivalent_cells']==3000,fp
 assert len(fp['candidates'])==4 and fp['minimum_copies_per_parent']==4 and fp['refinement_iterations']>0,fp
 assert alignment['snap'] and fp['fixed_targets_enabled'],(alignment,fp)
 rc=json.loads((p/'wire_rc.json').read_text())
 assert rc['source']==str(tech_rc) and abs(rc['horizontal_r']-32.3151)<1e-9 and abs(rc['horizontal_c']-.173323)<1e-9,rc
 pattern=r'^- (\S+) test_sram \+ FIXED \( (-?\d+) (-?\d+) \) (\S+) ;$'
 expected=re.findall(pattern,(p/'macro/fixed.def').read_text(),re.M)
 # Final driver exports have precisely the same locked SRAM frames.
 text=next((root/'staged_def').glob('*.def')).read_text()
 assert len(expected)==24 and re.findall(pattern,text,re.M)==expected
 assert not re.search(r'^- \S+ sky130_fd_sc_\S+ \+ FIXED',text,re.M)
 print('Opt-in 3-pass flow, both snaps, 3K/four-per-parent/64 bins and fixed macro frames pass')

 base[base.index(str(root/'W'))]=str(root/'default_W')
 # The legacy fp=false default (fp=auto, the default since 2026-11-07, selects FP for these 4x6 banks).
 run('default_macro_cells',['--set','synth.place.fp=false','--set',f'synth.wire_rc={tech_rc}','--set','lhd.incremental=false','--set','synth.place.iterations=20','--set','synth.place.io_iterations=10','--set','synth.place.snapshots=true'])
 p=root/'default_W/synth/place'
 assert (p/'gp.json').is_file() and (p/'out.def').is_file()
 flow=json.loads((p/'flow.json').read_text())
 assert flow['mode']=='macro-cells' and flow['fixed_macros']==24,flow
 assert not (p/'macro/fp_place.json').exists()
 assert json.loads((p/'macro/alignment.json').read_text())['snap']
 print('Legacy fp=false macro/cell stages retain macro snap without FP anchors')
 run('hierarchy_regular_snap',['--set','synth.place.fp=false','--set',f'synth.wire_rc={tech_rc}','--set','lhd.incremental=false','--set','synth.place.iterations=20','--set','synth.place.io_iterations=10','--set','synth.place.snapshots=true','--set','synth.place.macro.snap.mode=symmetry'])
 a=json.loads((p/'macro/alignment.json').read_text())
 assert a['snap_mode']=='symmetry' and a['snap'],a
 classes={n['node']:n['class'] for n in a['snap_classes']}
 assert len(classes)==24 and len(set(classes.values()))==4,a['snap_classes']
 for left,right,axis,offset in a['soft_constraints']:
  assert classes[left]==classes[right],(left,right)
 run('bad_snap_mode',['--set','synth.place.macro=none','--set','synth.place.macro.snap.mode=unknown'],False)
 print('Same-hierarchy/master regularity snap is opt-in and excludes cross-scope arcs')

# Chunk work, the batch floorplan checks and the default flow use independent workdirs: one shard each.
def check_macro_seed():
    import sys
    design = root / 'registered.v'
    rtl = source.read_text()
    bank, top = rtl.split('module top', 1)
    top = top.replace('output [4:0] q', 'output reg [4:0] sampled')
    top = top.replace('wire [4:0] mid;', 'wire [4:0] mid,q; always @(posedge clk) sampled <= q ^ d;')
    design.write_text(bank + 'module top' + top)
    clock = root / 'top.sdc'
    clock.write_text('create_clock -name clk -period 10 [get_ports clk]\n')
    opts = {'synth.liberty': library, 'synth.rcx_rules': '', 'synth.lef': f'{data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}', 'synth.sdc': clock,
            'synth.place': 'true', 'synth.place.fp': 'centroid', 'synth.place.iterations': 10, 'synth.place.fp.iterations': 10,
            'synth.place.final.iterations': 10, 'synth.place.grid.density': 8, 'synth.place.halo_tracks': 2, 'synth.place.core_margin_tracks': 3, 'synth.place.utilization': 0.1,
            'synth.place.io_resynth': 0, 'synth.place.resize': 'false', 'synth.place.timing_driven': 'false', 'synth.place.pcrs': 'false',
            'synth.place.resynth': 'false', 'synth.place.wl_resynth': 'false', 'synth.place.legroute': 'false', 'synth.route': 'false',
            'synth.place.macro.arrangement_search.cell_iterations': 10, 'synth.place.macro.arrangement_search.eval_iterations': 10}
    args = [str(design), '--top', 'top'] + [x for k,v in opts.items() for x in ('--set', f'{k}={v}')]
    work = root / 'trained'
    def synth(where, *extra, success=True, args=args):
        ret = subprocess.run(['lhd/lhd', 'synth', *args, '--workdir', str(where), *extra], capture_output=True, timeout=25)
        assert (ret.returncode == 0) == success, (ret.stdout, ret.stderr)
        return where / 'synth/place'
    def train(where, *extra):
        subprocess.run([sys.executable, 'scripts/macro_seed.py', '--lhd', 'lhd/lhd', '--workdir', str(where), '--seeds', '1000', '--keep-trials',
                        *extra, '--', *args], check=True, timeout=30)
        return json.loads(next(where.glob('macro_seed/study-*/scores.json')).read_text())
    pattern = r'^- (\S+) test_sram \+ FIXED (\(.*?\) \S+)'
    def memories(path):
        return dict(re.findall(pattern, path.read_text(), re.M))
    def stage(p, name):
        return p / 'macro' / name if (p / 'macro' / name).exists() else p / name
    # The macro plan explores: four memories and constrained timing. Every candidate is scored and the
    # arrangement handed to the final cells is the selected one.
    explored = synth(root / 'explored', '--set', 'synth.place.macro.arrangement_search=true')
    plan = json.loads((explored / 'macro/explore.json').read_text())
    assert [c['name'] for c in plan['candidates']] == ['free', 'color-quadratic', 'hierarchy-spread'], plan
    assert all(math.isfinite(c['wns_ps']) for c in plan['candidates']), plan
    if plan['selected'] != 'free':
        chosen = json.loads((explored / 'macro/macro_seed.json').read_text())[0]['templates'][0]['hints']
        assert {h['subject'][0] for h in chosen} == set(memories(explored / 'out.def'))
    # By default it does not when its own solve kept the wires short. A solve is measured every 20 iterations.
    kept = synth(root / 'unexplored', args=[x.replace('synth.place.iterations=10', 'synth.place.iterations=40') for x in args])
    assert 1 <= json.loads((kept / 'macro/qor.json').read_text())['gp_wire_growth'] < 3
    assert not (kept / 'macro/explore.json').exists()
    # Offline training: each arrangement through the whole flow, exploration off.
    report = train(work)
    selected = json.loads((work / 'macro_seed/selected.json').read_text())[0]
    assert selected['selection']['candidate'] == report['selected']
    trials = {r['candidate']: r for r in report['trials']}
    assert set(trials) == {'free', 'color-quadratic', 'hierarchy-spread'}, trials
    assert all(r.get('valid') and math.isfinite(r['wns_ps']) for r in trials.values()), trials
    places = [Path(trials[n]['directory']) / 'work/synth/place' for n in ('free', 'color-quadratic', 'hierarchy-spread')]
    assert not any((p / 'macro/explore.json').exists() for p in places)
    assert len({tuple(sorted(stage(p, 'fp_membership.tsv').read_text().splitlines())) for p in places}) == 1
    for filename in ('fp_candidates.json', 'fp_pins.jsonl'):
        assert len({stage(p, filename).read_bytes() for p in places}) == 1, filename
    def pins(p):
        return (p / 'out.def').read_text().split('\nPINS ', 1)[1].split('END PINS', 1)[0]
    assert len({pins(p) for p in places}) > 1
    assert not (places[0] / 'macro/macro_seed.json').exists()
    states = [(p / 'macro/macro_seed.json').read_bytes() for p in places[1:]]
    assert states[0] != states[1]
    # Replay the published selection using only its project workdir: the chosen trial's memories, no exploration.
    replay = synth(work)
    chosen = Path(trials[report['selected']]['directory']) / 'work/synth/place'
    assert memories(replay / 'out.def') == memories(chosen / 'out.def')
    assert not (replay / 'macro/explore.json').exists()
    # A fixed state must cross the final-cell boundary exactly. This also exercises replay if the free control won.
    saved = places[1] / 'macro/macro_seed.json'
    replay = synth(root / 'fixed', '--set', f'synth.place.macro.seed_state={saved}', '--set', 'synth.place.macro.measure=true')
    assert (replay / 'macro/macro_seed.json').read_bytes() == saved.read_bytes()
    assert math.isfinite(json.loads((replay / 'macro/macro_handoff.json').read_text())['wns_ps'])
    before = memories(replay / 'macro/fixed.def')
    assert len(before) == 4 and before == memories(replay / 'out.def')
    assert not (replay / 'macro_seed.json').exists()
    authored = synth(work, str(saved))
    assert not (authored / 'macro/macro_seed.json').exists()
    assert memories(authored / 'out.def') == before
    # A supplied state is one more candidate through the whole flow.
    extended = train(root / 'trained-with-state', '--candidate', str(saved))
    assert {r['candidate'] for r in extended['trials']} == {'input-0', *trials}
    stale = root / 'stale.json'
    state = json.loads(saved.read_text())
    state[0]['templates'][0]['hints'].pop()
    stale.write_text(json.dumps(state))
    # Given explicitly, a state that no longer fits is an error; trained in the workdir, it warns and places freely.
    synth(root / 'stale', '--set', f'synth.place.macro.seed_state={stale}', success=False)
    (root / 'stale-work/macro_seed').mkdir(parents=True)
    (root / 'stale-work/macro_seed/selected.json').write_text(stale.read_text())
    ret = subprocess.run(['lhd/lhd', 'synth', *args, '--workdir', str(root / 'stale-work'), '--set', 'synth.place.macro.arrangement_search=false'],
                         capture_output=True, timeout=25)
    assert ret.returncode == 0 and b'macro-seed-stale' in ret.stdout + ret.stderr, (ret.stdout, ret.stderr)
    # Learned workdir poses can be disabled independently of explicit pose inputs.
    ignored = subprocess.run([*ret.args, '--set', 'synth.place.learn=off', '--set', 'synth.place.macro.seed_method=auto'],
                             capture_output=True, timeout=25)
    assert ignored.returncode == 0 and b'macro-seed-stale' not in ignored.stdout + ignored.stderr, (ignored.stdout, ignored.stderr)
    # Multiple homes force routing-track snapping at chunk edges. Every candidate must
    # consume the same accepted boxes, members and cut-net contacts.
    args[args.index('synth.place.fp=centroid')] = 'synth.place.fp=chunks'
    args += ['--set', 'synth.flat_sweep=false', '--set', 'compile.specialize_modules=true']
    homes = []
    for method in ('free', 'color-quadratic', 'hierarchy-spread'):
        physical = synth(root / ('chunks-' + method), '--set', 'synth.place.final=false', '--set', 'synth.place.macro.seed_method=' + method,
                         '--set', 'lhd.ram_budget_gb=0.000078125')
        plan, = json.loads((physical / 'fp_chunks.json').read_text())
        homes.append(plan['chunks'])
    assert len(homes[0]) > 1 and homes[0] == homes[1] == homes[2]
    # The adaptive macro-only stop must expose the same fixed coordinates
    # as the assembled pose, without leaking provisional cell locations.
    tied = root / 'tied.v'
    tied.write_text(design.read_text().replace('.A(a)', ".A({a[2:1],1'b0})"))
    adaptive = synth(root / 'adaptive', '--set', 'synth.place.final=false',
                     '--set', 'synth.place.chunk.target=1', '--set', 'synth.place.chunk.run=frames', args=[str(tied), *args[1:]])
    plan, = json.loads((adaptive / 'fp_chunks.json').read_text())
    assert len(plan['chunks']) == 1 and plan['fine_tiles']
    assert plan['memory_prediction']['context'].startswith('route-flow-')
    # Exporting one packet stops before routing and cannot train a routed peak.
    assert not (adaptive.parent.parent / 'place_memory.json').exists()
    assert all(m['id'] != '__ties' for m in plan['chunks'][0]['members'])
    frame = (adaptive / 'out.def').read_text()
    assert '__place_tielo_' in frame
    fixed = memories(adaptive / 'fixed.def')
    assert len(fixed) == 4 and fixed == dict(re.findall(pattern.replace('FIXED', 'PLACED'), frame, re.M))
    assert re.search(r'^COMPONENTS 4 ;', (adaptive / 'fixed.def').read_text(), re.M)
    assert not json.loads((adaptive / 'qor.json').read_text())['cells_legalized']
    # Local final placement uses the mapped connectivity and the exact
    # macro frame. It must not run the partitioner or macro placer again.
    local = ['--set', 'synth.place.chunk.run=local', '--until', 'global_router']
    synth(root / 'missing-frame', *local, success=False)
    worker_args = [x.replace('synth.place.legroute=false', 'synth.place.legroute=true') for x in args[1:]]
    packet = adaptive / 'workers/0'
    assert memories(packet / 'fixed.def') == fixed
    worker = synth(root / 'worker', *local, '--set', f'synth.input_mapped_def={packet / "out.def"}',
                   '--set', f'synth.place.floorplan={packet / "fixed.def"}', '--set', f'synth.place.start_map={packet / "seed.tsv"}',
                   args=[str(tied), *worker_args])
    assert memories(worker / 'out.def') == fixed
    assert not (worker / 'fp_chunks.json').exists() and not (worker / 'macro').exists()
    assert json.loads((worker / 'qor.json').read_text())['legroute']['signals'] > 0
    split = synth(root / 'worker-frames', '--set', 'synth.place.final=false',
                  '--set', 'synth.place.chunk.target=2', '--set', 'synth.place.chunk.run=frames', args=[str(tied), *args[1:]])
    pieces, = json.loads((split / 'fp_chunks.json').read_text())
    assert len(pieces['chunks']) == 2
    assert pieces['memory_prediction']['context'].startswith('route-flow-')
    assert pieces['memory_prediction']['whole_design_bytes'] > max(c['estimated_bytes'] for c in pieces['chunks'])
    packets = [split / 'workers' / str(i) for i in range(2)]
    def instances(path):
        body = (path / 'out.def').read_text().split('END COMPONENTS')[0]
        return set(re.findall(r'^- (\S+) ', body, re.M))
    a, b = map(instances, packets)
    assert a and b and a.isdisjoint(b) and a | b == instances(split)
    assert {name: pose for p in packets for name, pose in memories(p / 'fixed.def').items()} == memories(split / 'fixed.def')
    interfaces = {}
    pins = {}
    worker_area = 0
    for i, p in enumerate(packets):
        rows = (p / 'ports.tsv').read_text().splitlines()[1:]
        assert rows
        for row in rows:
            net, _, pin, direction, x, y, clock_net = row.split('\t')
            pins.setdefault(pin, []).append((str(i), direction, x, y))
            interfaces.setdefault(net, []).append((direction, x, y))
            assert f'( PIN {pin} )' in (p / 'out.def').read_text()
        routed = synth(root / f'local-{i}', *local, '--set', f'synth.input_mapped_def={p / "out.def"}',
                       '--set', f'synth.place.floorplan={p / "fixed.def"}', '--set', f'synth.place.start_map={p / "seed.tsv"}',
                       args=[str(tied), *worker_args])
        assert memories(routed / 'out.def') == memories(p / 'fixed.def')
        local_qor = json.loads((routed / 'qor.json').read_text())
        assert local_qor['legroute']['signals'] > 0
        worker_area += local_qor['core_area_um2']
    assert abs(worker_area - json.loads((split / 'qor.json').read_text())['core_area_um2']) < 1e-8
    assert any({d for d, _, _ in taps} == {'INPUT', 'OUTPUT'} and len({(x, y) for _, x, y in taps}) == 1
               for taps in interfaces.values())
    links = (split / 'workers/connections.tsv').read_text().splitlines()[1:]
    assert links
    for row in links:
        pin, src, dst, x, y, layer = row.split('\t')
        assert layer and sorted(pins.pop(pin)) == sorted([(src, 'OUTPUT', x, y), (dst, 'INPUT', x, y)])
    assert all(len(owners) == 1 for owners in pins.values())
    chip = root / 'connected'
    timed_library = root / 'worker.lib'
    timed_library.write_text(library.read_text().replace('timing_type: rising_edge; }', '''timing_type: rising_edge;
        cell_rise(scalar) { values("0.08"); } cell_fall(scalar) { values("0.08"); }
        rise_transition(scalar) { values("0.04"); } fall_transition(scalar) { values("0.04"); } }'''))
    joined = subprocess.run(['lhd/lhd', 'synth', 'chunk', 'route', '--workdir', str(split.parent.parent),
                             '--output', str(chip), '--until', 'global_router', '--set', f'synth.liberty={timed_library}',
                             '--set', 'synth.place.iterations=10', '--set', 'synth.place.final.iterations=10',
                             '--set', 'synth.place.resynth=false', '--set', 'synth.place.wl_resynth=false'],
                            capture_output=True, timeout=25)
    assert joined.returncode == 0, (joined.stdout, joined.stderr)
    summary = json.loads((chip / 'summary.json').read_text())
    coverage = summary['connected_timing']
    joined_units = json.loads((chip / 'check/timing.json').read_text())['time_unit']
    assert joined_units == json.loads((chip / '0/work/synth/timing.json').read_text())['time_unit']
    memory = summary['routing_memory']
    assert memory['unpartitioned_estimate_bytes'] == pieces['memory_prediction']['whole_design_bytes']
    assert memory['largest_worker_estimate_bytes'] == max(c['estimated_bytes'] for c in pieces['chunks'])
    peaks = memory['process_peak_rss_bytes']
    assert set(peaks) == {'0/signals', '1/signals', '0/global_router', '1/global_router', 'chip', 'check'}
    assert memory['all_stages_measured'] and min(peaks.values()) > 0
    assert max(peaks.values()) == memory['largest_measured_rss_bytes'] == peaks[memory['largest_measured_stage']]
    assert coverage['crossings'] == coverage['paired'] == len(links)
    # Clock routes may already exist at GR. Signal guides cannot prove
    # that the contacts are physically connected across every worker.
    assert coverage['crossing_nets_checked'] == coverage['crossing_open_nets'] == 0
    for i in range(2):
        local_rc = chip / str(i) / 'work/synth/place/worker.rc'
        assert 'virtual_buffers' not in json.loads(local_rc.read_text())
        timed, = json.loads((chip / str(i) / 'work/synth/timing.json').read_text())['designs']
        assert summary['chunks'][i]['cells'] == timed['cells']
        assert summary['chunks'][i]['area_um2'] == timed['area']
        physical = json.loads((chip / str(i) / 'global_router.json').read_text())['qor']['place']
        assert summary['chunks'][i]['cell_area_um2'] == physical['global_route']['cell_area_um2']
        assert summary['chunks'][i]['cell_density'] == physical['global_route']['cell_density']
    available = sum(c['core_area_um2'] - c['macro_reserved_area_um2'] for c in summary['chunks'])
    assert abs(available - summary['cell_available_area_um2']) < 1e-8
    assert abs(summary['cell_density'] - sum(c['cell_area_um2'] for c in summary['chunks']) / available) < 1e-10
    assert coverage['estimated_links'] == coverage['unclocked_flops'] == 0
    assert 'ROW ' in (chip / 'chip/crossings.def').read_text()
    assert (chip / 'chip/crossings.def').read_bytes() == (chip / 'check/crossings.def').read_bytes()
    standalone = synth(root / 'standalone', '--set', 'synth.place.chunk.run=export', '--set', 'synth.place.macro=none',
                       '--set', 'synth.place.chunk.adaptive_aspect=true', '--set', 'synth.place.chunk.target=1',
                       args=[str(tied), *args[1:]])
    exported, = json.loads((standalone / 'fp_chunks.json').read_text())
    assert plan['communication']['fixed_contacts'] == exported['communication']['fixed_contacts']
    assert plan['fine_tiles'] == exported['fine_tiles']
    assert plan['chunks'][0]['members'] == exported['chunks'][0]['members']



def check_macro_backoff():
    # The first handoff cannot route at either track share. Growing
    # once more recovers the 26% case, while 5% exhausts the budget.
    # Spread the bus over the available tracks so a single crowded IO
    # tile does not limit every core size in the backoff search.
    # A narrow frame keeps the recovery case congested through the first retry with track-based clearance.
    fixed = ['place.utilization=0.3875']
    for case, share, flags in [('grow', .05, []), ('recover', .26, ['place.area_search.start=0.75', 'place.aspect=0.6']), ('fixed', .05, ['place.die=0,0,25,25']),
                               ('untimed', .05, fixed), ('calibrated', .05, fixed + ['place.learn=on'])]:
        work = root / case
        cmd = ['lhd/lhd', 'synth', str(source), '--top', 'top', '--workdir', str(work), '--until', 'global_router',
               '--result-json', str(root / (case + '.json'))]
        for opt in [f'liberty={library}', 'rcx_rules=', f'lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}',
                    'flat_sweep=false', 'timing=false', 'place.timing_driven=false', 'place=true', 'place.halo_tracks=2',
                    'place.io.spread=true', 'place.iterations=30', 'place.area_restarts=3', f'place.legroute.real_share={share}',
                    'place.legroute.plan.tile_rounds=1', 'place.legroute.area_restarts=0', *flags]:
            cmd += ['--set', 'synth.' + opt]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        failed = case in ('fixed', 'grow')
        assert p.returncode == (7 if failed else 0), p.stderr[-1200:]
        memo = work / 'place_search.txt'
        assert memo.exists() == (case == 'recover')
        # A failure names what the next run tries. A core that is too small to place anything leaves nothing to try.
        tries, learns = ('The next full run of this command tries ', '--set synth.place.learn=on --until global_router')
        assert (p.stderr.count(tries), p.stderr.count(learns)) == {'recover': (0, 0), 'fixed': (0, 1)}.get(case, (1, 0)), p.stderr[-1200:]
        result = json.loads((root / (case + '.json')).read_text())
        if case == 'fixed':
            assert 'fixed core' in result['error']['message'] and 'replanning generated macros' not in p.stderr
        elif case in ('untimed', 'calibrated'):
            assert result['qor']['place']['legroute']['failure']['failed']
            if case == 'calibrated':
                profile = json.loads((work / 'place_calibration.json').read_text())
                assert not profile['trials'][-1]['passed']
        else:
            if case == 'recover':
                assert not result['qor']['place']['legroute']['failure']['failed']
                assert memo.read_text().split()[1] == '0.3750'
            assert re.search(r'replanning generated macros at utilization [0-9.]+ with [1-9]\d* measured colors', p.stderr)
            assert 'macro replan: density reserve' in p.stderr


def check_stored_search():
    """The first core is too small, and the next trial places with what it measured. That placement is stored as well: the same design
    is restored, and one with other logic keeps the core and the memories."""
    work = root / 'stored'
    design = root / 'stored.v'
    text = source.read_text()

    def synth(name, logic):
        design.write_text(text.replace('mid ^ {5{we}}', logic))
        cmd = ['lhd/lhd', 'synth', str(design), '--top', 'top', '--workdir', str(work), '--result-json', str(root / (name + '.json'))]
        for opt in [f'liberty={library}', 'rcx_rules=', f'lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}', 'flat_sweep=false',
                    'timing=false', 'place.timing_driven=false', 'place=true', 'place.halo_tracks=2', 'place.aspect=0.6', 'place.io.spread=true',
                    # the first core is too small for cells that push each other apart
                    'place.iterations=30', 'place.cell_repulsion.weight=1', 'place.area_restarts=3', 'place.legroute.real_share=0.24',
                    'place.legroute.plan.tile_rounds=1', 'place.legroute.area_restarts=0']:
            cmd += ['--set', 'synth.' + opt]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        assert p.returncode == 0, p.stderr[-1200:]
        placed = (work / 'synth/place/out.def').read_text()
        memories = re.findall(r'^- (\S+) test_sram\s+\+ \w+ (\( -?\d+ -?\d+ \) \w+)', placed, re.M)
        assert len(memories) == 4
        return 'replanning generated macros' in p.stderr, json.loads((root / (name + '.json')).read_text())['recipe'], sorted(memories), placed

    replanned, recipe, memories, placed = synth('stored_first', 'mid ^ {5{we}}')
    assert replanned and 'physical_cache.lookup' not in recipe
    again = synth('stored_again', 'mid ^ {5{we}}')
    assert not again[0] and 'physical_cache.lookup' in again[1] and again[3] == placed
    edited = synth('stored_edited', 'mid ^ {we, we, we, we, a[0]}')
    assert not edited[0] and 'pass.place.seed' in edited[1] and edited[2] == memories


shards = int(os.environ.get('TEST_TOTAL_SHARDS', 1))
assert shards in (1, 4)
if shards > 1:
    Path(os.environ['TEST_SHARD_STATUS_FILE']).touch()
shard = int(os.environ.get('TEST_SHARD_INDEX', 0))
if shards == 1 or shard == 0:
    check_chunk_stages()
if shards > 1 and shard == 2:
    check_default_flow()
if shards == 1 or shard == 3:
    check_macro_seed()
    check_macro_backoff()
    check_stored_search()
if shards > 1 and shard != 1:
    raise SystemExit(0)

first=run('cold',['--emit-dir',f'def:{root}/def','--emit-dir',f'verilog:{root}/net','--set','synth.place.snapshots=true'])
assert first['qor']['place']['legal'] and first['qor']['place']['macro']['mode']=='h2d',first
report=root/'W/synth/place/macro_topology.json'
cold=json.loads(report.read_text())
assert cold['legal'] and not cold['cache_hit'] and len(cold['macros'])==4,cold
snapshots=list((root/'W/synth/place').glob('h2d_round*_gp.json'))
assert len(snapshots)==len(cold['iterations']),(snapshots,cold['iterations'])
for snapshot in snapshots:
 frame=json.loads(snapshot.read_text())
 assert frame['stage']=='global_placement_before_legalization' and frame['coordinate_units']=='DBU',frame
 names={n[0] for n in frame['nodes']}
 assert len(names)==len(frame['nodes']) and sum('ram' in n for n in names)==4,names
assert (root/'W/synth/place/h2d.png').read_bytes().startswith(b'\x89PNG\r\n\x1a\n')
net='\n'.join(p.read_text() for p in (root/'net').glob('*.v'))
assert net.count('test_sram ')==4 and 'cgen_memory' not in net,net
old_def=(root/'def/out.def').read_bytes()
run('warm',['--emit-dir',f'def:{root}/def'])
warm=json.loads(report.read_text())
assert warm['cache_hit'] and (root/'def/out.def').read_bytes()==old_def,warm
# A standard-cell cone edit reuses the macro frame before block ECO locking.
frame=lambda r:[(g['id'],g['x'],g['y'],g['orientation'],g['members']) for g in r['groups']]
source.write_text(source.read_text().replace('mid ^ {5{we}}','mid ^ d'))
run('eco')
eco=json.loads(report.read_text())
assert eco['cache_hit'] and frame(eco)==frame(warm),eco
run('changed',['--set','synth.place.macro.seed=123'])
assert not json.loads(report.read_text())['cache_hit']
for key,value in [('search','bogus'),('K','0'),('alpha','nan'),('anchors','bogus')]:
 run('bad_'+key,['--set',f'synth.place.macro.{key}={value}'],False)
run('bad_mode',['--set','synth.place.macro=gp'],False)
run('bad_gp',['--set','synth.place.mode=gp'],False)
for i, setting in enumerate(('eval_iterations=10,2oops', 'eval_iterations=-1', 'eval_iterations=4294967296',
                             'eval_iterations=invalid', 'eval_iterations=10,,20', 'margin_ps=NaN', 'margin_ps=2ps')):
    key = 'synth.place.macro.arrangement_search.' + setting
    bad = run(f'bad_arrangement_{i}', ['--set', key], False)
    assert key.split('=')[0] in bad['error']['message'], bad
run('bad_align',['--set','synth.place.macro=none','--set','synth.place.macro.align.weight=25','--set','synth.place.macro.align.start=100','--set','synth.place.macro.align.full=100'],False)
run('bad_snap_gp',['--set','synth.place.macro=none','--set','synth.place.mode=gp','--set','synth.place.macro.snap=true'],False)
outputs=Path(os.environ['TEST_UNDECLARED_OUTPUTS_DIR'])
outputs.mkdir(parents=True,exist_ok=True)
for name in ['macro_topology.json','h2d.png','out.def']:
 (outputs/name).write_bytes((root/'W/synth/place'/name).read_bytes())
(outputs/'cold_macro_topology.json').write_text(json.dumps(cold,indent=2)+'\n')
for mode in ['r8h','r8h2','r8h3']:
 run('removed_'+mode,['--set','synth.place.macro='+mode],False)
# Ordinary cell GP must preserve mirrored imported FIXED SRAMs in snapshots.
def_text=(root/'W/synth/place/out.def').read_text()
ram_name=re.search(r'^- (\S+) test_sram ',def_text,re.M)[1]
def fix_ram(match):
 line=match[0].replace(' + PLACED ',' + FIXED ')
 if match[1]==ram_name:line=re.sub(r'\) [A-Z]+ ;$',') FN ;',line)
 return line
def_text=re.sub(r'^- (\S+) test_sram [^\n]+ ;$',fix_ram,def_text,flags=re.M)
def_text=re.sub(r'(^PINS .*?^END PINS)',lambda m:m[0].replace(' + PLACED ',' + FIXED '),def_text,flags=re.M|re.S)
floorplan=root/'mirrored.def';floorplan.write_text(def_text)
run('fixed_mirror',['--set','synth.place.macro=none','--set','lhd.incremental=false','--set',f'synth.place.floorplan={floorplan}','--set','synth.place.snapshots=true'])
frame=json.loads((root/'W/synth/place/gp.json').read_text())
assert next(n for n in frame['nodes'] if n[0]==ram_name)[3]==4,frame['stage']

# A standalone cutout rebuilds the hard SRAM bus pins from their physical bit nets.
def check_macro_fork():
 import time
 import urllib.request
 argv=base.copy()
 argv[argv.index('--workdir')+1]=str(root/'macro-fork')
 argv[argv.index('synth.place.macro=h2d')]='synth.place.macro=none'
 argv+=['--set',f'synth.place.floorplan={floorplan}','--set','synth.place.gui.break=macro,final','--gui-no-open','--gui-interactive']  # any first stop: the parent forks there
 log=root/'macro-fork.log'
 with log.open('w') as output:
  parent=subprocess.Popen(argv,stdout=output,stderr=subprocess.STDOUT)
  def wait(check):
   # A watchdog only (a loaded machine needs far longer than a fixed few seconds): it fails loudly with the log.
   deadline=time.monotonic()+180
   while time.monotonic()<deadline:
    if result:=check():
     return result
    assert parent.poll() is None,log.read_text()[-1800:]
    time.sleep(.025)
   raise AssertionError(log.read_text()[-1800:])
  def call(page,cmd,**data):
   host, token=page.split('/?t=')
   post=urllib.request.Request(host+'/agent?t='+token,data=json.dumps(dict(cmd=cmd,**data)).encode())
   return json.loads(urllib.request.urlopen(post,timeout=15).read())
  try:
   page=wait(lambda:re.search(r'lhd synth --gui: (http://127\S+)',log.read_text()))[1]
   wait(lambda:call(page,'state')['state']=='gate')
   geo=call(page,'geometry',brief=True)
   core=[p/geo['dbu_per_um'] for p in geo['core_dbu']]
   assert call(page,'cmd',command={'cmd':'fork','box':core})['ok']
   fork=wait(lambda:call(page,'state',fields='forks')['forks'])[0]
   wait(lambda:call(fork['url'],'state')['state']=='gate')
   macros=call(fork['url'],'export',what='macros')['macros']
   assert len(macros)==4,macros
   assert call(fork['url'],'cmd',command={'cmd':'finish'})['ok']
   assert call(page,'cmd',command={'cmd':'finish'})['ok']
   assert parent.wait(timeout=15)==0,log.read_text()[-1800:]
  finally:
   if parent.poll() is None:
    parent.terminate()
    parent.wait(timeout=5)

check_macro_fork()
# A fresh placement accepts one complete design metadata array. Swap two identical macros to make the
# requested placement distinct from the solver's original answer; check every pose in the delivered DEF.
def macro_poses(text):
 return {n:(int(x),int(y),o) for n,x,y,o in re.findall(r'^- (\S+) test_sram \+ (?:PLACED|FIXED) \( (-?\d+) (-?\d+) \) ([A-Z]+) ;',text,re.M)}
wanted=macro_poses(def_text)
assert len(wanted)==4
a,b=sorted(wanted)[:2]
wanted[a],wanted[b]=wanted[b],wanted[a]
dbu=int(re.search(r'UNITS DISTANCE MICRONS (\d+)',def_text)[1])
poses=[dict(id=n,kind='position',subject=[n],frame='floorplan',anchor='lower_left',
            master='test_sram',x_um=x/dbu,y_um=y/dbu,orientation=o) for n,(x,y,o) in wanted.items()]
# Even an unannotated batch produces a reusable design record, using the physical handoff as the source of truth.
generated=json.loads((root/'W/synth/place/metadata.json').read_text())
saved=next(r for r in generated if r['class']=='livehd.placement.state' and r['design']=='top')['templates'][0]['hints']
assert {p['subject'][0]:(round(p['x_um']*dbu),round(p['y_um']*dbu),p['orientation']) for p in saved}==macro_poses((root/'W/synth/place/out.def').read_text())
foreign={'class':'example.review','id':'keep-this','design':'top','value':[3,1,4]}
sim={'class':'livehd.sim.tuning','design':'top','id':'sim','schema':'lhd-sim-tune-file-1','knobs':{'dirty':True,'fence':0}}
other={'class':'livehd.placement.state','design':'another','id':'macro-positions','schema_version':1,'templates':[]}
# Join positional files from different passes; even independently named, disjoint macro records can be consolidated.
collateral=root/'sim-and-review.json'
collateral.write_text(json.dumps([sim,foreign,other]))
metadata=root/'design.json'
def save_poses():
 metadata.write_text(json.dumps([{'class':'livehd.placement.state','id':f'bank-{i}',
  'schema_version':1,'design':'top','templates':[{'module':'top','hints':[p]}]} for i,p in enumerate(poses)]))
save_poses()
cmd=base.copy()
cmd[cmd.index('--workdir')+1]=str(root/'replayed')
cmd[cmd.index('synth.place.macro=h2d')]='synth.place.macro=none'
cmd+= [str(metadata),str(collateral)]
def replay(cmd):
 return subprocess.run(cmd,capture_output=True,text=True,timeout=30)
def check_run(cmd,work):
 done=replay(cmd)
 assert not done.returncode,(done.stdout,done.stderr)
 dest=work/'synth/place'
 text=(dest/'out.def').read_text()
 assert macro_poses(text)==wanted
 records=json.loads((dest/'metadata.json').read_text())
 assert all(r in records for r in [sim,foreign,other]),records
 assert len([r for r in records if r.get('class')=='livehd.placement.state' and r.get('design')=='top'])==1,records
 return dest
dest=check_run(cmd,root/'replayed')
check_run(cmd,root/'replayed')  # the placement-cache merge has the same contract
joined=cmd[:-2]+[str(dest/'metadata.json')]
joined[joined.index('--workdir')+1]=str(root/'single_file')
single_dest=check_run(joined,root/'single_file')
# The canonical macro records use the same binder, including saved chunk-relative origins.
constraints_file = root/'portable-constraints.json'
origin = [100, 200]
constraints_file.write_text(json.dumps([sim, foreign, other, {
 'class':'livehd.placement.constraints', 'id':'accepted', 'schema_version':1, 'design':'top', 'dbu_per_um':dbu,
 'chunks':{'origins_dbu':{'home':origin}},
 'macros':[dict(name=n, master='test_sram', mode='fixed', frame='chunk', chunk='home',
                x_um=(x-origin[0])/dbu, y_um=(y-origin[1])/dbu, orient=o) for n,(x,y,o) in wanted.items()],
}]))
portable=joined[:-1]+[str(constraints_file)]
portable[portable.index('--workdir')+1]=str(root/'portable')
check_run(portable,root/'portable')
# Changing metadata outside placement keeps the same physical cache key, but output follows this invocation.
collateral.write_text(json.dumps([sim,other]))
without_review=replay(cmd)
assert not without_review.returncode,(without_review.stdout,without_review.stderr)
assert foreign not in json.loads((dest/'metadata.json').read_text())
collateral.write_text(json.dumps([sim,foreign,other]))
# The imported benchmark pins remain exactly where the downstream scorer reads them, including their orientations.
pin_frame=root/'placed-ports.def'
with_pins=joined[:-1]+[str(single_dest/'metadata.json'),'--set',f'synth.place.floorplan={pin_frame}','--set','synth.place.preserve_imported_io=true']
with_pins[with_pins.index('--workdir')+1]=str(root/'ports')
def pin_poses(t):
 section=t.split('\nPINS ',1)[1].split('END PINS')[0]
 return {m[1]:(m[2],m[3],m[4],m[5]) for m in re.finditer(r'^- (\S+).*?\+ (PLACED|FIXED) \( (-?\d+) (-?\d+) \) (\w+) ;',section,re.M|re.S)}
# Use a port-only frame; the imported design's fixed macro constraints deliberately differ from the swapped poses.
frame_text=re.sub(r'\nCOMPONENTS \d+ ;.*?END COMPONENTS', '\nCOMPONENTS 0 ;\nEND COMPONENTS', def_text,flags=re.S)
pin_frame.write_text(re.sub(r'\nPINS \d+ ;.*?END PINS',lambda m:m[0].replace('+ FIXED (','+ PLACED ('),frame_text,flags=re.S))
port_dest=check_run(with_pins,root/'ports')
initial=pin_poses(pin_frame.read_text())
assert initial and any(p[0]=='PLACED' for p in initial.values()),initial
assert pin_poses((port_dest/'out.def').read_text())=={n:('FIXED',*p[1:]) for n,p in initial.items()}
# Exact replay must diagnose conflicts, including hard exclusions that imported FIXED macros can ordinarily occupy.
def rejected_frame(frame,expected_message):
 command=with_pins.copy()
 command[command.index(f'synth.place.floorplan={pin_frame}')]=f'synth.place.floorplan={frame}'
 command[command.index('--workdir')+1]=str(root/('reject-'+frame.stem))
 bad=replay(command)
 assert bad.returncode and expected_message in bad.stdout+bad.stderr,(bad.stdout,bad.stderr)
rejected_frame(floorplan,'conflicts with fixed floorplan macro')
bx,by,_=wanted[a]
blocked=root/'excluded.def'
blocked.write_text(pin_frame.read_text().replace('END DESIGN',f'BLOCKAGES 1 ;\n- PLACEMENT RECT ( {bx} {by} ) ( {bx+100} {by+100} ) ;\nEND BLOCKAGES\nEND DESIGN'))
rejected_frame(blocked,'overlaps a hard floorplan exclusion')
# A matching originally FIXED pose also cannot override an explicit hard area.
fixed_blocked=root/'fixed-excluded.def'
fixed_blocked.write_text(blocked.read_text().replace('COMPONENTS 0 ;',f'COMPONENTS 1 ;\n- {a} test_sram + FIXED ( {bx} {by} ) {wanted[a][2]} ;',1))
rejected_frame(fixed_blocked,'overlaps a hard floorplan exclusion')
# At the same input path, an impossible or unresolved new pose must not return the cached success.
poses[0]['x_um']=-1000
save_poses()
bad=replay(cmd)
assert bad.returncode and 'outside the core' in bad.stdout+bad.stderr,(bad.stdout,bad.stderr)
poses[0]['subject']=['absent_bank']
save_poses()
bad=replay(cmd)
assert bad.returncode and 'absent_bank' in bad.stdout+bad.stderr,(bad.stdout,bad.stderr)
# Two replicated three-SRAM scopes exceed the equivalent-cell threshold.
lef.write_text(lef.read_text().replace('SIZE 16 BY 16','SIZE 160 BY 160'))
source.write_text("""module bank(input clk,we,input [2:0] a,input [4:0] d,output [4:0] q);
 wire [4:0] mid0,mid1;
 test_sram ram0(.CLK(clk),.WE(we),.A(a),.D(d),.Q(mid0));
 test_sram ram1(.CLK(clk),.WE(we),.A(a),.D(mid0 ^ {5{we}}),.Q(mid1));
 test_sram ram2(.CLK(clk),.WE(we),.A(a),.D(mid1),.Q(q));
endmodule
module top(input clk,we,input [2:0] a,input [4:0] d,output [9:0] q);
 bank u0(.clk(clk),.we(we),.a(a),.d(d),.q(q[4:0]));
 bank u1(.clk(clk),.we(we),.a(a),.d(d),.q(q[9:5]));
endmodule
""")
common=['--set','synth.place.fp.iterations=20','--set','synth.place.fp.minimum=1000','--set','synth.place.fp.min_copies=2','--set','lhd.incremental=false','--set','synth.place.iterations=20','--set','synth.place.grid.density=32','--set','synth.place.io_iterations=10','--set','synth.place.snapshots=true']
run('centroid_baseline',common+['--set','synth.place.macro=none'])
baseline_frame=json.loads((root/'W/synth/place/gp.json').read_text())
competition=['macro_edge_snap','macro_dead_space','macro_refine','macro_anchor']
qor=json.loads((root/'W/synth/place/qor.json').read_text())
# The default values leave every optional feature off. The edge snap needs a core full of cells, and this one is nearly empty.
assert [k for k in competition if k in qor]==['macro_edge_snap'],qor.keys()
assert qor['macro_edge_snap']['auto_x'] and qor['macro_edge_snap']['x_um']==qor['macro_edge_snap']['y_um']==0,qor['macro_edge_snap']
# Explicit opt-ins exercise every optional feature.
run('competition_opt_in',common+['--set','synth.place.macro=none','--set','synth.place.macro.edge_snap_tracks=auto','--set','synth.place.macro.dead_space=auto','--set','synth.place.macro.refine.rounds=1','--set','synth.place.macro.anchor=true'])
qor=json.loads((root/'W/synth/place/qor.json').read_text())
assert all(k in qor for k in competition),qor.keys()
# Floorplan GP and snap are independent of the legacy macro experiment mode.
run('fp_snap',common+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.iterations=20'])
fp=json.loads((root/'W/synth/place/fp_place.json').read_text())
assert fp['mode']=='fp-snap-frozen-targets' and fp['bins']==32 and len(fp['candidates'])==2,fp
assert fp['fp_iterations']>0 and fp['refinement_repulsion_weight']==0 and fp['fixed_anchor_weight']>0,fp
assert (root/'W/synth/place/fp_gp.json').is_file() and (root/'W/synth/place/gp.json').is_file()
assert all(len(c[k])==2 for c in fp['candidates'] for k in ['before','target','refinement_gp','legal']),fp
assert not fp['placement_cache_reused'],fp
run('bad_fp',['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.snap.alignment=-1'],False)
run('fp_h2d',['--set','synth.place.macro=h2d','--set','synth.place.fp=true'],False)
print('Opt-in floorplan GP, circle snap, frozen targets and zero refinement repulsion pass')

# No-snap must bypass the fitter exactly, rather than merely weaken alignment.
run('fp_no_snap',common+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.snap=false','--set','synth.place.fp.iterations=20'])
fp=json.loads((root/'W/synth/place/fp_place.json').read_text())
assert not fp['snap_enabled'] and fp['snap_seconds']==0 and fp['snap_attempted']==0 and not fp['relations'],fp
assert fp['fixed_targets_enabled'] and fp['refinement_iterations']>0,fp
assert all(c['target']==c['before'] for c in fp['candidates']),fp
# With a separate FP cap, zero main iterations legalizes that first GP directly.
direct_common=[v if v!='synth.place.iterations=20' else 'synth.place.iterations=0' for v in common]
run('fp_direct',direct_common+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.snap=false','--set','synth.place.fp.iterations=20','--set','synth.place.fp.anchor.weight=0'])
fp=json.loads((root/'W/synth/place/fp_place.json').read_text())
assert fp['mode']=='fp-direct-macro-frame' and fp['fp_iterations']>0 and fp['refinement_iterations']==0,fp
assert not fp['fixed_targets_enabled'] and not fp['snap_enabled'],fp
assert all(c['before']==c['refinement_gp'] for c in fp['candidates']),fp
assert json.loads((root/'W/synth/place/gp.json').read_text())['iteration']==0
print('Unsnapped fixed targets and direct first-GP macro-frame controls pass')

# Production default is four siblings per immediate parent. The earlier
# two-copy fixtures intentionally set min_copies=2 to exercise geometry.
default_common=[]
i=0
while i<len(common):
 if common[i]=='--set' and common[i+1].split('=',1)[0] in ['synth.place.fp.min_copies','synth.place.fp.minimum']:i+=2;continue
 default_common.append(common[i]);i+=1
run('fp_default_four_rejects_two',default_common+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.minimum=0'])
copy_report=json.loads((root/'W/synth/place/fp_candidates.json').read_text())
assert copy_report['minimum_copies_per_parent']==4 and not copy_report['instances'],copy_report
run('fp_color_fallback',default_common+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.colors=true','--set','synth.place.fp.minimum=1000','--set','synth.place.fp.iterations=20'])
color_report=json.loads((root/'W/synth/place/fp_candidates.json').read_text())
color_fp=json.loads((root/'W/synth/place/fp_place.json').read_text())
assert color_report['instances'] and all(g['kind']=='color' and not g['snap_eligible'] and g['repulsion_scope']==0 for g in color_report['instances']),color_report
# Unique colors get no relations, but core containment still moves a circle that sticks out of the core.
assert all(math.dist(c['before'],c['target'])<=color_fp['snap_max_displacement']+1e-6 for c in color_fp['candidates']) and not color_fp['relations'] and color_fp['snap_attempted']==0,color_fp
for value in ['1','0','2.5']:
 run('bad_fp_copies_'+value,common+['--set','synth.place.macro=none','--set','synth.place.fp.min_copies='+value],False)
source.write_text(FOUR_BANKS)
run('fp_default_four',default_common+['--set','synth.place.fp.minimum=0']+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.iterations=20'])
copy_report=json.loads((root/'W/synth/place/fp_candidates.json').read_text())
assert copy_report['minimum_copies_per_parent']==4 and len(copy_report['instances'])==4,copy_report
assert all(c['copy_parent']=='' and c['copies_per_parent']==4 for c in copy_report['instances']),copy_report
run('fp_five_rejects_four',default_common+['--set','synth.place.fp.minimum=0']+['--set','synth.place.macro=none','--set','synth.place.fp=true','--set','synth.place.fp.min_copies=5'])
assert not json.loads((root/'W/synth/place/fp_candidates.json').read_text())['instances']
print('Default four copies per immediate parent, configurable threshold and invalid counts pass')

# fp=auto: the four banks hold every memory, so the repeated share selects the floorplan stage.
for stale in ['fp_place.json','fp_auto.json']:
 (root/'W/synth/place'/stale).unlink(missing_ok=True)
run('fp_auto_on',default_common+['--set','synth.place.fp.minimum=0','--set','synth.place.macro=none','--set','synth.place.fp=auto','--set','synth.place.fp.iterations=20'])
auto=json.loads((root/'W/synth/place/fp_auto.json').read_text())
assert auto['enabled'] and auto['trigger']=='repetition' and auto['share']>.99 and auto['groups'][0]['count']==4,auto
assert auto['memories']==12 and auto['groups'][0]['memories_per_copy']==3,auto
assert json.loads((root/'W/synth/place/qor.json').read_text())['fp_auto']['enabled']
assert (root/'W/synth/place/fp_place.json').is_file()
for stale in ['fp_place.json','fp_auto.json']:
 (root/'W/synth/place'/stale).unlink()
run('fp_auto_off',default_common+['--set','synth.place.macro=none','--set','synth.place.fp=auto','--set','synth.place.fp.auto.min_copies=5'])
auto=json.loads((root/'W/synth/place/fp_auto.json').read_text())
assert not auto['enabled'] and auto['trigger']=='none' and not auto['groups'],auto
assert not (root/'W/synth/place/fp_place.json').exists()
# synth.place.fp defaults to auto (approved 2026-11-07): with no fp setting the same banks select it.
for stale in ['fp_place.json','fp_auto.json']:
 (root/'W/synth/place'/stale).unlink(missing_ok=True)
run('fp_auto_default',default_common+['--set','synth.place.fp.minimum=0','--set','synth.place.macro=none','--set','synth.place.fp.iterations=20'],unset=['fp'])
auto=json.loads((root/'W/synth/place/fp_auto.json').read_text())
assert auto['enabled'] and json.loads((root/'W/synth/place/qor.json').read_text())['fp_auto']['enabled'],auto
assert (root/'W/synth/place/fp_place.json').is_file()
# The legacy default stays available as synth.place.fp=false: no detection, no floorplan stage.
for stale in ['fp_place.json','fp_auto.json']:
 (root/'W/synth/place'/stale).unlink()
run('fp_legacy_false',default_common+['--set','synth.place.fp.minimum=0','--set','synth.place.macro=none','--set','synth.place.fp=false'])
assert not (root/'W/synth/place/fp_auto.json').exists() and not (root/'W/synth/place/fp_place.json').exists()
assert 'fp_auto' not in json.loads((root/'W/synth/place/qor.json').read_text())
for value in ['maybe','2']:
 run('bad_fp_mode_'+value,['--set','synth.place.macro=none','--set','synth.place.fp='+value],False)
run('bad_fp_auto_share',['--set','synth.place.macro=none','--set','synth.place.fp=auto','--set','synth.place.fp.auto.share=1.5'],False)
print('fp=auto selects the floorplan stage only for repeated flop+memory area')
if shards == 1:
    check_default_flow()  # last: it rewrites the shared LEF, source and base command
