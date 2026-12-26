#!/usr/bin/env python3
"""The workdir physical record of the native mapper (pass/tmap).

A: a placed run writes <workdir>/bsyn_cache/physical_record.json: every measured root is
   a literal of the cover of its region, measured after the final placement, with the row of its timing relation;
   the registers of the bodies are there by name, the port bits with their boundary times.
B: the same run again restores the placement and leaves the record as it was.
C: with the mapped cache, the kept edits and the placement removed, the same logic maps again: no mapping reads the record by default,
   so the netlist and its placement are those of A.
D: the same with pass.bsyn.record_wires=true: the cells are sized with the wires the placement measured, the run
   places and records again, and the netlist is PROVEN-full against the source."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'tmaprecord'
root.mkdir()
data_dir = Path('inou/lefdef/tests/data')
lib = data_dir / 'sky130hd.lib'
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
period_ps = 1200  # well out of reach, so that the placement measures roots which miss the clock
(root / 'alu.sdc').write_text(f'create_clock -name clk -period {period_ps / 1000} [get_ports clk]\n')
work = root / 'W'
shard = work / 'bsyn_cache' / 'physical_record.json'


# The record is measured on the final placement whatever spread it: the routability gate (covered by the placement
# smokes) is off, or its resumes on the 40-step placement of four cold runs take the test past its limit in a debug build.
# So are the cell rounds of the search, for the same reason.
def place(tag, *extra):
    result = root / f'{tag}.json'
    completed = subprocess.run([lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '-q', '--workdir', str(work), '--set',
                                f'synth.liberty={lib}', '--set', 'synth.mapper=bsyn',
                                '--set', f'synth.sdc={root}/alu.sdc', '--set', 'synth.place=true', '--set', 'synth.rcx_rules=', '--set',
                                f'synth.lef={data_dir}/sky130hd.tlef,{data_dir}/sky130hd.lef', '--set',
                                'synth.place.iterations=40', '--set', 'synth.place.legroute=false', '--set',
                                'synth.backsynth.cell_work=0', *extra,
                                '--result-json', str(result)],
                               capture_output=True, text=True, timeout=240)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    data = json.loads(result.read_text())
    assert completed.returncode == 0, (tag, data.get('error'))
    return data


def recorded(data):
    step = [s for s in data['recipe'] if s.startswith('pass.tmap.record.')]
    assert len(step) == 1, data['recipe']
    counts = re.fullmatch(r'pass\.tmap\.record\.regions=(\d+)\.roots=(\d+)\.ports=(\d+)', step[0])
    assert counts, step
    return [int(v) for v in counts.groups()]


def check(record, roots, ports):
    assert record['timing'] == 'fast', record['timing']
    assert len(record['relations']) == 1 and abs(record['relations'][0][0] - period_ps) < 1e-3, record['relations']
    # Direct adders have measured boundary ports without mapped cover literals.
    measured = [r for r in record['regions'].values() if r['roots'] or r['ports']]
    assert all(r['roots'] or r['structure'].startswith('ware/') for r in measured)
    assert measured and all(r['stage'] == 'final' and r['occurrences'] >= 1 for r in measured), measured
    assert sum(len(r['roots']) for r in measured) == roots and sum(len(r['ports']) for r in measured) == ports
    worst = min(row[9] for r in measured for row in r['roots'] if len(row) == 10)
    assert abs(worst - record['relations'][0][1]) < 1, (worst, record['relations'])  # the worst path ends at a root
    for region in measured:
        literals = [row[0] for row in region['roots']]
        assert literals == sorted(set(literals)) and set(literals) <= set(region['cover']), region['structure']
        assert all(row[3] > 0 and row[7] >= 0 for row in region['roots']), region['structure']  # a load; a wire or none
        assert all(row[8] >= row[6] for row in region['roots']), region['structure']  # the tree holds the net
        assert all(len(at) == 3 and at[2] >= at[1] for at in region['state'].values()), region['state']
        assert all(len(at) in (2, 5) for at in region['ports'].values()), region['ports']
    # the registers of the bodies are kept by their source names, with the wire they drive
    names = {name for r in measured for name in r['state']}
    assert {'y[0]', 'y[7]', 'r[0]', 'r[7]'} <= names, sorted(names)
    # a port bit on a timed path keeps its boundary time: period, arrival (input) or required time (output), slack
    timed = [at for r in measured for at in r['ports'].values() if len(at) == 5]
    assert len(timed) >= 16 and all(abs(at[2] - period_ps) < 1e-3 and -period_ps < at[3] < 2 * period_ps for at in timed), timed[:4]
    return measured


# A: the record of a placed run.
data = place('cold')
regions, roots, ports = recorded(data)
assert regions >= 1 and roots > 100 and ports >= 20, (regions, roots, ports)
assert any(p['name'] == 'pass.tmap.record' for p in data['phases']), [p['name'] for p in data['phases']]
first = shard.read_text()
record = json.loads(first)
measured = check(record, roots, ports)
generated_modules = {row['module'] for row in data['qor']['abc']['regions'] if row['cache'] == 'generated'}
assert {name for name, row in record['regions'].items() if row['structure'].startswith('ware/')} == generated_modules
assert all(record['regions'][name]['ports'] for name in generated_modules)
assert any(delay > 0 for r in measured for delay in r['wire_delays'])
assert all(len(r['wire_delays']) == len(r['roots']) for r in measured)
assert any(row[7] > 0 for r in measured for row in r['roots'])  # the placement gave the nets wire
sizing = [s for s in data['recipe'] if s.startswith('synth.tmap.size')]

# B: nothing changed: the placement is restored and the record stays.
data = place('warm')
cache = data['qor']['abc']['incremental']
generated = sum(r['structure'].startswith('ware/') for r in measured)
assert cache['generated'] == generated and cache['hits'] == cache['regions'] - generated > 0 and cache['misses'] == 0, cache
assert shard.read_text() == first



def again(tag, *extra):
    for stale in ('bsyn_cache/backsynth', 'physical_cache', 'place_cache', 'sta_cache', 'logs'):
        shutil.rmtree(work / stale, ignore_errors=True)
    # The first mapping, the one for the reachable clock and the covers of both keep their own mapped regions, and any of
    # them can win. Leave their physical measurements in place for the same cold remap.
    for stale in list((work / 'bsyn_cache').rglob('tmap')):
        shutil.rmtree(stale)
    data = place(tag, *extra)
    assert data['qor']['abc']['incremental']['misses'] > 0, data['qor']['abc']['incremental']
    logs = ''.join(p.read_text(errors='replace') for p in sorted((work / 'logs').glob('*pass_bsyn*')))
    return data, re.findall(r'pass\.bsyn: (\d+) cell\(s\) mapped with the wire the workdir physical record measured', logs)


# C: the same logic maps again. The record is there and no mapping reads it: the mapping of A, the sizing of A.
data, wired = again('again')
assert not wired, wired
assert [s for s in data['recipe'] if s.startswith('synth.tmap.size')] == sizing, (data['recipe'], sizing)
assert recorded(data) == [regions, roots, ports], (recorded(data), regions, roots, ports)

# D: on request the regions that map again are sized with the measured wires.
data, wired = again('wires', '--set', 'pass.bsyn.record_wires=true')
# Every measured root, and the mean wire for the other cells. The mappings that lose can have fewer cells.
assert wired and max(map(int, wired)) >= roots and min(map(int, wired)) > 0, (wired, roots)
regions, roots, ports = recorded(data)
check(json.loads(shard.read_text()), roots, ports)
subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(lib), '--emit-dir', f'lg:{root}/cells', '--workdir',
                str(root / 'gensim'), '-q'], check=True, capture_output=True, timeout=240)
def prove(tag):
    out = root / f'{tag}.lec.json'
    subprocess.run([lhd, 'lec', '--impl', f'lg:{work}/synth/net', '--ref', f'verilog:{root}/alu.v', '--top', 'alu', '--lib',
                    f'lg:{root}/cells', '--set', 'formal.effort=proof', '--workdir', str(root / f'{tag}.lec'), '--result-json', str(out)],
                   capture_output=True, timeout=240)
    verdict = json.loads(out.read_text())
    assert 'lec' in verdict, verdict.get('error')
    assert verdict['lec']['verdict'] == 'proven-full' and not verdict['lec']['bounded'], verdict['lec']['verdict']

prove('wires')

# E: replay the measured roots and boundary budgets through a cold native cover.
work.joinpath('bsyn_cache/physical_record.json').write_text(first)
data, wired = again('targets', '--set', 'synth.timing.targets=true', '-d', 'cover-feedback',
                    '--emit', f'diagnostics:{root}/cover.jsonl')
logs = (root / 'cover.jsonl').read_text()
rows = re.findall(r'used (\d+) critical roots, (\d+) input arrivals, (\d+) output budgets', logs)
assert rows and any(int(roots) for roots, _, _ in rows), logs[-3000:]
assert any(int(inputs) or int(outputs) for _, inputs, outputs in rows), rows
prove('targets')
print('PASS')
