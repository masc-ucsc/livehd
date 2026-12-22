#!/usr/bin/env python3
"""pass.usyn.tmap=native: the LiveHD technology mapper (pass/tmap) behind USYN, with no ABC step.

A: an ALU with registers maps to cells of the Liberty only, the report names the provider, STA runs on the
   result, and lhd lec proves the mapped netlist PROVEN-full against the source.
B: the same run again in the same workdir restores every mapped region from the cache.
C: a delay target is accepted and the netlist is still PROVEN-full.
D: an unknown provider name is a usage error that lists the three.
E: with the shared timing selector on (synth.timing.targets) and a library that has drive strengths, the whole
   design is sized on the native timer after mapping: cells change drive strength, the total negative slack
   improves, the worst slack is no worse than without the step, and the netlist is still PROVEN-full.
F: synth.clock.icg_fanout: a gated clock on 40 flops is dealt out through buffers at the default cap of 12, stays one
   net with 0 (for a clock tree built from positions), and a cap of 1 is refused."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'tmapnative'
root.mkdir()
lib = Path('inou/lefdef/tests/data/sky130hd.lib')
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

subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(lib), '--emit-dir', f'lg:{root}/cells', '--workdir',
                str(root / 'gensim'), '-q'], check=True, capture_output=True, timeout=240)


def synth(tag, work, *extra):
    result = root / f'{tag}.json'
    argv = [lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '-q', '--workdir', str(work), '--set',
            f'synth.liberty={lib}', '--emit',
            f'verilog:{root}/{tag}.v', '--result-json', str(result)] + list(extra)
    completed = subprocess.run(argv, capture_output=True, text=True, timeout=240)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    return completed.returncode, json.loads(result.read_text())


def lec(tag, work):
    out = root / f'{tag}.lec.json'
    subprocess.run([lhd, 'lec', '--impl', f'lg:{work}/synth/net', '--ref', f'verilog:{root}/alu.v', '--top', 'alu', '--lib',
                    f'lg:{root}/cells', '--set', 'formal.effort=proof', '--workdir', str(root / f'lec_{tag}'),
                    '--result-json', str(out)], capture_output=True, timeout=240)
    data = json.loads(out.read_text())
    assert 'lec' in data, (tag, data.get('error'))
    assert data['lec']['verdict'] == 'proven-full' and not data['lec']['bounded'], (tag, data['lec']['verdict'])


# A: USYN with its implicit native mapping defaults maps with the native provider, cells of the library only, timed and proven.
work = root / 'W'
usyn = ('--set', 'synth.mapper=usyn')
code, data = synth('cold', work, *usyn)
assert code == 0, data.get('error')
mapped = data['qor']['abc']
assert mapped['provider'] == 'native' and mapped['mapper'] == 'usyn', mapped
assert mapped['total']['gates'] > 100 and mapped['total']['area'] > 0, mapped['total']
assert mapped['incremental']['misses'] == mapped['incremental']['regions'] > 0, mapped['incremental']
netlist = (root / 'cold.v').read_text()
cells = set(re.findall(r'^\s*(sky130_fd_sc_hd__\w+)\s', netlist, re.M))
assert {'sky130_fd_sc_hd__dfxtp_1', 'sky130_fd_sc_hd__nand2_1'} <= cells, cells
assert cells <= {f'sky130_fd_sc_hd__{c}' for c in ('buf_1', 'conb_1', 'dfxtp_1', 'inv_1', 'nand2_1', 'nor2_1', 'xor2_1')}, cells
sta = data['qor']['sta']['designs'][0]
assert sta['timing_cells_complete'] and sta['max_delay'] > 0, sta
lec('cold', work)

# B: nothing changed, every region is a cache hit.
explicit = ('--set', 'synth.mapper=usyn', '--set', 'pass.usyn.tmap=native')
code, data = synth('warm', work, *explicit, '--set', 'synth.depth.report=true')
assert code == 0, data.get('error')
warm = data['qor']['abc']
assert warm['incremental']['hits'] == warm['incremental']['regions'] and warm['incremental']['misses'] == 0, warm['incremental']
assert warm['total'] == mapped['total'], (warm['total'], mapped['total'])
unconstrained = data['qor']['sta']['designs'][0]['logic_depth']
assert not unconstrained['timed'] and 'worst_setup' not in unconstrained, unconstrained
assert unconstrained['hold']['checks'] == 0 and unconstrained['reg_reg']['endpoints'] > 0, unconstrained

# An explicit request for a missing provider must never fall back to the native default.
if not json.loads(subprocess.check_output([lhd, 'list', 'options', '^pass.abc.tmap$']))['items']:
    for tag, option in [('abc_logic', 'synth.mapper=abc'), ('abc_map', 'pass.usyn.tmap=abc')]:
        code, result = synth(tag, root / tag, '--set', option)
        assert code == 7 and result['error']['class'] == 'unsupported', result.get('error')
        assert 'unavailable' in result['error']['message'] and not (root / f'{tag}.v').exists()

# The two spellings must agree in a fresh workdir and reuse each other's cache in either direction.
other = root / 'explicit'
for tag, args, cached in [('explicit', explicit, False), ('implicit', usyn, True)]:
    code, data = synth(tag, other, *args)
    assert code == 0, data.get('error')
    report = data['qor']['abc']
    assert (report['mapper'], report['provider'], data['qor']['usyn']['tmap']) == ('usyn', 'native', 'native')
    saved = json.loads((other / 'synth/manifest.json').read_text())['synth']['qor']
    assert (saved['abc']['mapper'], saved['abc']['provider'], saved['usyn']['tmap']) == ('usyn', 'native', 'native')
    assert (other / 'usyn_cache/tmap/native').is_dir()
    assert report['total'] == mapped['total'] and (root / f'{tag}.v').read_text() == netlist
    cache = report['incremental']
    assert cache['hits' if cached else 'misses'] == cache['regions'] > 0, cache

# C: with a delay target.
(root / 'alu.sdc').write_text('create_clock -name clk -period 4 [get_ports clk]\n')
work_t = root / 'WT'
code, data = synth('timed', work_t, *usyn, '--set', f'synth.sdc={root}/alu.sdc')
assert code == 0, data.get('error')
assert data['qor']['abc']['provider'] == 'native', data['qor']['abc']
lec('timed', work_t)

# Depth recovery compares complete mappings and may retain the original.
# Replay must select the same netlist regardless of which trials hit caches.
work_d = root / 'WD'
depth_args = (*usyn, '--set', f'synth.sdc={root}/alu.sdc', '--set', 'synth.depth.max=4', '--set', 'synth.depth.choices=12',
              '--set', 'synth.covers=false')
code, first = synth('depth', work_d, *depth_args)
assert code == 0, first.get('error')
depth = json.loads((work_d / 'synth/timing.json').read_text())['designs'][0]['logic_depth']
assert depth['target'] == 4 and depth['reg_reg']['endpoints'] > 0 and depth['reg_reg']['over'] > 0, depth
assert depth['timed'] and 'worst_setup' in depth, depth
hold = depth['hold']
assert (hold['checks'] == 0) == (hold['wns_ps'] is None) == (hold['tns_ps'] is None), hold
assert hold['checks'] >= hold['violations'] >= 0, hold
lec('depth', work_d)
code, replay = synth('replay', work_d, *depth_args)
assert code == 0, replay.get('error')
assert (root / 'depth.v').read_bytes() == (root / 'replay.v').read_bytes()
assert replay['qor']['abc']['incremental']['misses'] == 0

code, untimed = synth('untimed_depth', root / 'WU', *usyn, '--set', 'synth.timing=false', '--set', 'pass.usyn.depth_max=4', '--set', 'synth.covers=false')
assert code == 0, untimed.get('error')
assert any('untimed maximum' in step for step in untimed['recipe']), untimed['recipe']
structural = json.loads((root / 'WU/synth/depth.json').read_text())
assert structural['target'] == 4, structural
assert not structural['timed'] and 'worst_setup' not in structural and structural['reg_reg']['over'] > 0, structural
assert structural['hold']['checks'] == 0 and not (root / 'WU/synth/timing.json').exists()

for search in ('care', 'divisors', 'pins'):
    option = f'synth.depth.{search}'
    code, result = synth(search, root / search, '--set', 'synth.depth.choices=12', '--set', option + '=true')
    assert code == 7 and result['error']['class'] == 'unsupported', result.get('error')
    assert option in result['error']['message'] and not (root / f'{search}.v').exists()


# D: an unknown provider.
bogus = subprocess.run([lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '-q', '--workdir', str(root / 'WB'), '--set',
                        f'synth.liberty={lib}', '--set', 'synth.mapper=usyn', '--set', 'pass.usyn.tmap=emap'],
                       capture_output=True, text=True, timeout=240)
assert bogus.returncode != 0 and 'none|abc|native' in bogus.stdout + bogus.stderr, (bogus.stdout[-800:], bogus.stderr[-800:])


# E: whole-design sizing on the cells the shared selector names.
def stronger(text, name, factor=4):
    """The fixture has one drive strength per cell: the same cell again, `factor` times as strong."""
    start = text.index(f'cell ("sky130_fd_sc_hd__{name}_1")')
    depth, end = 0, start
    while True:
        end = min(i for i in (text.find('{', end), text.find('}', end)) if i >= 0)
        depth += 1 if text[end] == '{' else -1
        end += 1
        if depth == 0:
            break
    scale = lambda m: f'{m.group(1)}{float(m.group(2)) * factor:.10f}'
    block = text[start:end].replace(f'{name}_1")', f'{name}_{factor}")', 1)
    block = re.sub(r'((?:^|\s)\w*capacitance : )([0-9.]+)', scale, block)
    block = re.sub(r'(\sarea : )([0-9.]+)', lambda m: f'{m.group(1)}{float(m.group(2)) * 2:.10f}', block)
    block = re.sub(r'index_2\("([^"]+)"\)',
                   lambda m: 'index_2("' + ', '.join(f'{float(v) * factor:.10f}' for v in m.group(1).split(',')) + '")', block)
    return text[:end] + '\n    ' + block + text[end:]


sized_lib = root / 'sized.lib'
text = lib.read_text()
for name in ('inv', 'buf', 'nand2', 'nor2', 'xor2'):
    text = stronger(text, name)
sized_lib.write_text(text)
subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(sized_lib), '--emit-dir', f'lg:{root}/sized_cells', '--workdir',
                str(root / 'sized_gensim'), '-q'], check=True, capture_output=True, timeout=240)
(root / 'fast.sdc').write_text('create_clock -name clk -period 1.5 [get_ports clk]\n')


def sized(tag, *extra):
    result = root / f'{tag}.json'
    work = root / f'W_{tag}'
    completed = subprocess.run([lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '-q', '--workdir', str(work), '--set',
                                f'synth.liberty={sized_lib}', '--set', 'synth.mapper=usyn', '--set', 'pass.usyn.tmap=native',
                                '--set', f'synth.sdc={root}/fast.sdc', '--emit', f'verilog:{root}/{tag}.v', '--result-json',
                                str(result)] + list(extra), capture_output=True, text=True, timeout=240)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    data = json.loads(result.read_text())
    assert completed.returncode == 0, (tag, data.get('error'))
    return work, data


_, plain = sized('regional', '--set', 'synth.design_size=false')
assert not any('synth.tmap.size' in step for step in plain['recipe']), plain['recipe']
work_s, data = sized('design', '--set', 'synth.timing.targets=true', '--set', 'synth.timing.max_cell_percent=100')
step = [s for s in data['recipe'] if s.startswith('synth.tmap.size.')]
assert len(step) == 1, data['recipe']
moved = re.fullmatch(r'synth\.tmap\.size\.up=(\d+)\.down=(\d+)\.swap=(\d+)', step[0])
assert moved and int(moved.group(1)) + int(moved.group(2)) > 0, step  # a smaller cell also unloads a late driver
assert int(moved.group(3)) > 0, step  # two inputs that read the same way traded pins: the proof below covers it
assert any(p['name'] == 'pass.tmap.size' for p in data['phases']), [p['name'] for p in data['phases']]
before, after = plain['qor']['sta']['designs'][0], data['qor']['sta']['designs'][0]
assert before['wns'] < 0, before['wns']  # the constraint is tight enough to select cells
assert after['wns'] >= before['wns'] and after['tns'] > before['tns'], (before['wns'], after['wns'], before['tns'], after['tns'])
assert re.search(r'^\s*sky130_fd_sc_hd__\w+_4\s', (root / 'design.v').read_text(), re.M)
out = root / 'design.lec.json'
subprocess.run([lhd, 'lec', '--impl', f'lg:{work_s}/synth/net', '--ref', f'verilog:{root}/alu.v', '--top', 'alu', '--lib',
                f'lg:{root}/sized_cells', '--set', 'formal.effort=proof', '--workdir', str(root / 'lec_design'),
                '--result-json', str(out)], capture_output=True, timeout=240)
verdict = json.loads(out.read_text())
assert verdict.get('lec', {}).get('verdict') == 'proven-full' and not verdict['lec']['bounded'], verdict.get('lec', verdict.get('error'))

# F: the mapper's clock fanout tree on a derived clock.
(root / 'gated.v').write_text('''module gated(input clk, input en, input [39:0] d, output reg [39:0] q);
  wire gclk = clk & en;
  always @(posedge gclk) q <= d;
endmodule
''')


def gated(tag, *extra):
    result = root / f'{tag}.json'
    completed = subprocess.run([lhd, 'synth', str(root / 'gated.v'), '--top', 'gated', '-q', '--workdir', str(root / f'W_{tag}'),
                                '--set', f'synth.liberty={lib}', '--set', 'synth.mapper=usyn', '--set', 'pass.usyn.tmap=native',
                                '--emit', f'verilog:{root}/{tag}.v', '--result-json', str(result)] + list(extra),
                               capture_output=True, text=True, timeout=240)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    text = (root / f'{tag}.v').read_text() if completed.returncode == 0 else ''
    return completed.returncode, json.loads(result.read_text()), len(re.findall(r'^\s*sky130_fd_sc_hd__buf_1\s', text, re.M)), text


code, _, buffers, text = gated('gated_default')
assert code == 0 and buffers == 2 and 'clkbuf' in text, (code, buffers)  # 40 flops, at most 24 per buffer
assert len(re.findall(r'^\s*sky130_fd_sc_hd__dfxtp_1\s', text, re.M)) == 40
# Check every stage, including the driver above two levels of buffers. Neither the primary clock
# nor the data/reset caps should change the derived-clock budget.
for tag, extra, cap in [
    ('gated_early', ['synth.place.virtual_buffers.realize=true', 'synth.fanout.max=16', 'synth.fanout.reset_max=18'], 24),
    ('gated_clock', ['synth.fanout.clock_max=4', 'synth.fanout.max=0', 'synth.fanout.reset_max=0'], 4),
    ('gated_override', ['synth.fanout.clock_max=4', 'synth.clock.icg_fanout=10'], 10),
    ('gated_late', ['synth.place.virtual_buffers.realize=false'], 0),
]:
    code, _, buffers, text = gated(tag, '--set', 'synth.fanout.audit=true', *[a for item in extra for a in ('--set', item)])
    assert code == 0, tag
    audit = json.loads((root / f'W_{tag}/synth/fanout.json').read_text())
    clocks = [n for n in audit['nets'] if n['role'] == 'clock' and n['kind'] != 'input']
    assert clocks and all(n['limit'] == cap for n in clocks), (tag, clocks)
    if cap:
        assert max(n['loads'] for n in clocks) == cap and audit['checked']['over'] == 0, (tag, clocks)
        assert sum(n['kind'] == 'buffer' for n in clocks) == buffers > 0, (tag, clocks)
    else:
        assert not buffers and max(n['loads'] for n in clocks) == 40 and all(n['virtual'] for n in clocks), clocks
code, refused, _, _ = gated('gated_bad_clock', '--set', 'synth.fanout.clock_max=1')
assert code != 0 and 'clock_max' in json.dumps(refused), (code, refused)
code, _, buffers, text = gated('gated_whole', '--set', 'synth.clock.icg_fanout=0')
assert code == 0 and buffers == 0 and 'clkbuf' not in text, (code, buffers)
assert len(re.findall(r'^\s*sky130_fd_sc_hd__dfxtp_1\s', text, re.M)) == 40
code, refused, _, _ = gated('gated_one', '--set', 'synth.clock.icg_fanout=1')
assert code != 0 and 'icg_fanout' in json.dumps(refused), (code, refused)
print('lhd_tmap_native_smoke: ok')
