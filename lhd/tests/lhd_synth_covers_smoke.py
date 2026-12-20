#!/usr/bin/env python3
"""synth.covers: a synthesis-only run that misses its SDC maps the mapper's alternative recipes too and keeps the best.

A: with an unreachable period each mapper tries its recipes, the kept one has the best slack of those tried (within the
   1% that keeps an earlier cover), the run ends with that slack, no trial directory or trial cache is left in the
   workdir, and lhd lec proves the kept netlist PROVEN-full against the source.
B: synth.covers=false maps once.
C: a period the design meets maps once: there is nothing to recover.
D: an option the run sets drops the recipes that would change it.
The unreachable period is 1 ps: its 0.4 ps mapping target is under ABC's integer picosecond (pass.abc failed on it)."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'covers'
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
(root / 'tight.sdc').write_text('create_clock -name clk -period 0.001 [get_ports clk]\n')
(root / 'loose.sdc').write_text('create_clock -name clk -period 1000 [get_ports clk]\n')

subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(lib), '--emit-dir', f'lg:{root}/cells', '--workdir',
                str(root / 'gensim'), '-q'], check=True, capture_output=True, timeout=240)

COVERS = re.compile(r'synth\[stats\]: covers: (\d+) mapped and sized, (\w+) kept: \[(.*)\]')
SIZING = re.compile(r'synth\[stats\]: design sizing: .*wns -?[\d.]+ -> (-?[\d.]+) ps')


def synth(tag, mapper, sdc, *extra):
    work, result = root / tag, root / f'{tag}.json'
    argv = [lhd, 'synth', str(root / 'alu.v'), '--top', 'alu', '--stats', '--workdir', str(work), '--set',
            f'synth.liberty={lib}', '--set', f'synth.mapper={mapper}', '--set', f'synth.sdc={root}/{sdc}.sdc',
            '--result-json', str(result)] + list(extra)
    # The GIA recipe comparison requires the ABC mapping provider.
    if mapper == 'usyn' and not any(a.startswith('pass.usyn.tmap=') for a in extra):
        argv += ['--set', 'pass.usyn.tmap=abc']
    done = subprocess.run(argv, capture_output=True, text=True, timeout=280)
    assert done.returncode == 0 and result.is_file(), (tag, done.returncode, done.stdout[-2000:], done.stderr[-2000:])
    steps = [step for step in json.loads(result.read_text())['recipe'] if step.startswith('synth.covers.')]
    return work, done.stdout, steps


def lec(tag, work):
    out = root / f'{tag}.lec.json'
    subprocess.run([lhd, 'lec', '--impl', f'lg:{work}/synth/net', '--ref', f'verilog:{root}/alu.v', '--top', 'alu', '--lib',
                    f'lg:{root}/cells', '--set', 'formal.effort=proof', '--workdir', str(root / f'lec_{tag}'),
                    '--result-json', str(out)], capture_output=True, timeout=240)
    data = json.loads(out.read_text())
    assert 'lec' in data, (tag, data.get('error'))
    assert data['lec']['verdict'] == 'proven-full' and not data['lec']['bounded'], (tag, data['lec']['verdict'])


def check_recipes(mapper, own):
    # A: every recipe is tried, the best is kept and is what the run ends with.
    work, out, steps = synth(f'{mapper}_tight', mapper, 'tight')
    covers = COVERS.search(out)
    assert covers, out[-3000:]
    tried = {name: float(wns) for name, wns in re.findall(r'(\w+) wns (-?[\d.]+) ps', covers.group(3))}
    assert len(tried) == int(covers.group(1)) >= 4 and 'base' in tried, tried
    assert not any(name.startswith('flat') for name in tried), tried
    kept = covers.group(2)
    assert all(tried[kept] >= wns - 0.011 * abs(wns) for wns in tried.values()), (kept, tried)
    assert steps == [f'synth.covers.tried={len(tried)}.kept={kept}'], steps
    final = float(SIZING.findall(out)[-1])
    assert abs(final - tried[kept]) <= 0.05 + 0.001 * abs(final), (final, kept, tried)
    assert not (work / 'synth' / 'cover').exists() and not (work / 'synth' / 'cover_cache').exists(), sorted(
        path.name for path in (work / 'synth').iterdir())
    lec(f'{mapper}_tight', work)

    # B: off.
    _, out, steps = synth(f'{mapper}_off', mapper, 'tight', '--set', 'synth.covers=false')
    assert not COVERS.search(out) and not steps, (steps, out[-1500:])

    _, out, steps = synth(f'{mapper}_debug', mapper, 'tight', '--set', 'synth.flatten_debug_only=true')
    assert not COVERS.search(out) and not steps, (steps, out[-1500:])

    # C: nothing to recover.
    _, out, steps = synth(f'{mapper}_loose', mapper, 'loose')
    assert not COVERS.search(out) and not steps, (steps, out[-1500:])

    # D: the run's own choice of an option stays: fewer recipes are tried.
    _, out, steps = synth(f'{mapper}_own', mapper, 'tight', '--set', own)
    fewer = COVERS.search(out)
    assert (int(fewer.group(1)) if fewer else 1) < len(tried), (fewer and fewer.group(0), tried)


def check_native():
    # A priced native cover keeps an unpriced control. A native provider does
    # not run ABC's GIA recipes, so a change to those options alone is no trial.
    # The ALU adds, so the default synth.ware.direct=auto offers generated blocks.
    work, out, steps = synth('native_price', 'usyn', 'tight', '--set', 'pass.usyn.tmap=native',
                             '--set', 'synth.tmap_wire_cost=20', '--set', 'synth.fanout.audit=true')
    covers = COVERS.search(out)
    assert covers, out[-3000:]
    names = re.findall(r'(\w+) wns ', covers.group(3))
    assert names[:2] == ['base', 'unpriced'] and len(names) == len(set(names)), names
    assert set(names) - {'base', 'unpriced'} == {'unshared', 'balance', 'prefix', 'ware'}, names
    assert steps == [f'synth.covers.tried={len(names)}.kept={covers.group(2)}'], steps
    audit = json.loads((work / 'synth/fanout.json').read_text())
    assert not audit['checked']['over'] and not audit['unresolved'], audit['checked']
    slacks = [e['slack_ps'] for e in audit['setup_endpoints'] if e['slack_ps'] is not None]
    sta = json.loads((work / 'synth/timing.json').read_text())
    timing = sta['designs'][0]
    assert sta['time_unit'] == 'ns' and slacks and abs(min(slacks) - timing['wns'] * 1000) < 0.01, (slacks, timing['wns'])
    assert 0 < audit['buffers'] + audit['inverters'] <= timing['cells']
    lec('native_price', work)

    # ABC AIG synthesis followed by the native technology mapper, including a
    # register boundary. Reusing the directory with another provider must miss.
    for provider, warm in [('native', False), ('native', True), ('abc', False)]:
        tag = 'abc_handoff'
        work, _, _ = synth(tag, 'abc', 'tight', '--set', f'pass.abc.tmap={provider}', '--set', 'synth.covers=false',
                           '--set', 'pass.abc.pre=resyn2')
        result = json.loads((root / f'{tag}.json').read_text())
        report = result['qor']['abc']
        assert report['mapper'] == 'abc' and report['provider'] == provider, report
        cache = report['incremental']
        assert cache['hits' if warm else 'misses'] == cache['regions'] > 0, cache
        if provider == 'native' and not warm:
            assert result['qor']['sta']['designs'][0]['timing_cells_complete']
            lec(tag, work)


# Keep each provider's proof and replay in the same workdir. Direct runs check all three paths.
shards = int(os.environ.get('TEST_TOTAL_SHARDS', 1))
shard = int(os.environ.get('TEST_SHARD_INDEX', 0))
assert shards in (1, 3) and 0 <= shard < shards, (shards, shard)
if shards > 1:
    Path(os.environ['TEST_SHARD_STATUS_FILE']).touch()
if shards == 1 or shard == 0:
    check_recipes('usyn', 'pass.usyn.tmap_pre=&dch')
if shards == 1 or shard == 1:
    check_recipes('abc', 'pass.abc.pre=balance')
if shards == 1 or shard == 2:
    check_native()
print('ok')
