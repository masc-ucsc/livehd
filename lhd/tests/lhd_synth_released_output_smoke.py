#!/usr/bin/env python3
"""A top output that can release (high impedance) through lhd synth.

The netlist keeps an assign with 1'bz and warns once per port, synth.released_outputs=drive builds an output that always
drives, and a placement refuses the design before it maps. A reused region must not bring back the ports of an earlier run.
"""
import json
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ['TEST_TMPDIR'])
tech = Path('tech/lhdfake2n/base')
design = root / 'dut.prp'
source = '''pub mod dut(a:U8, b:U8, oe:Bool) -> (q:U8@[]:[drive=q_oe], q_oe:U8@[], p:U4@[]:[drive=p_oe], p_oe:U4@[], y:U8@[]) {
  q = a ^ b
  q_oe = if oe { 0xff } else { 0 }
  p = a#[0..=3] | b#[0..=3]
  p_oe = if a == b { 0xf } else { 0x3 }
  y = a & b
}
'''
pad = '''pub mod dut(b:U4, oe:Bool, io_in:U4:[drive=io_in_oe], io_in_oe:U4) -> (io:U4@[]:[drive=io_oe, pad=io_in], io_oe:U4@[], r:U4@[]) {
  io = b
  io_oe = if oe { 0xf } else { 0 }
  r = io_in & io_in_oe
}
'''


def run(text, *settings, work='work', ok=True, emit=('verilog', 'net.v')):
    design.write_text(text)
    report, diagnostics = root / 'result.json', root / 'diagnostics.jsonl'
    diagnostics.unlink(missing_ok=True)
    out = root / emit[1]
    out.unlink(missing_ok=True)
    proc = subprocess.run(['lhd/lhd', 'synth', str(design), '--top', 'dut.dut', '--workdir', str(root / work), '--result-json', str(report),
                           '--emit', f'diagnostics:{diagnostics}', '--emit', f'{emit[0]}:{out}', '--set', f'synth.liberty={tech}/cells.lib',
                           *[arg for setting in settings for arg in ('--set', 'synth.' + setting)], '-q'], capture_output=True, text=True)
    result = json.loads(report.read_text())
    assert (proc.returncode == 0) == ok, (proc.returncode, proc.stderr[-2000:], result.get('error'))
    messages = [json.loads(line) for line in diagnostics.read_text().splitlines()] if diagnostics.exists() else []
    return result, [m for m in messages if m['severity'] == 'warning'], out.read_text() if out.exists() else ''


def ports(netlist):
    header = re.search(r'^module dut\((.*?)\);', netlist, re.S | re.M).group(1)
    return dict((name, kind) for kind, name in re.findall(r'(input|output|inout)\b[^,\n]*?(\w+)\s*$', header, re.M))


def codes(warnings, code):
    return [m['message'] for m in warnings if m['code'] == code]


# keep (the default): the same assigns as the source, one warning for each output
_, warnings, kept = run(source)
assert set(ports(kept)) == {'a', 'b', 'oe', 'q', 'p', 'y'}, ports(kept)
assert kept.count("1'bz") == 2 and re.search(r"^assign p\[1:0\] = [^?]*;", kept, re.M), kept
assert re.search(r"^assign p\[3:2\] = .* \? .* : \{2\{1'bz\}\};", kept, re.M), kept
released = codes(warnings, 'output-can-release')
assert len(released) == 2 and '`q`' in released[0] and '`p`' in released[1], warnings

# a mapped region is reused, the ports are those of the source at hand
result, warnings, again = run(source)
assert again == kept and result['incremental']['abc']['hits'] > 0, result['incremental']
result, warnings, plain = run(source.replace(':[drive=p_oe]', ''))
assert ports(plain).get('p_oe') == 'output' and plain.count("1'bz") == 1, plain
assert len(codes(warnings, 'output-can-release')) == 1, warnings
assert run(source)[2] == kept

# drive: no mask port, no Z, no warning
_, warnings, driven = run(source, 'released_outputs=drive')
assert set(ports(driven)) == {'a', 'b', 'oe', 'q', 'p', 'y'} and "1'bz" not in driven, driven
assert not codes(warnings, 'output-can-release'), warnings
assert run(source, 'released_outputs=drive', work='cold')[2] == driven
assert 'keep|drive' in run(source, 'released_outputs=maybe', ok=False)[0]['error']['message']

# an enable that the parent ties off: the output always drives, no mask and no warning
tied = '''comb ram(a:U4, off:Bool) -> (q:U4:[drive=q_oe], q_oe:U4) {
  q = a
  q_oe = if off { 0 } else { 0xf }
}
pub mod dut(a:U4, b:U4, oe:Bool) -> (q:U4@[]:[drive=q_oe], q_oe:U4@[]) {
  const r = ram(a=a ^ b, off=OFF)
  q = r.q
  q_oe = r.q_oe
}
'''
_, warnings, netlist = run(tied.replace('OFF', 'false'))
assert set(ports(netlist)) == {'a', 'b', 'oe', 'q'} and "1'bz" not in netlist and not codes(warnings, 'output-can-release'), (warnings, netlist)
_, warnings, netlist = run(tied.replace('OFF', 'oe'))
assert "1'bz" in netlist and len(codes(warnings, 'output-can-release')) == 1, (warnings, netlist)

# an inout stays one pin with a warning. It can not always drive
_, warnings, netlist = run(pad)
assert ports(netlist) == {'b': 'input', 'oe': 'input', 'io': 'inout', 'r': 'output'}, netlist
assert len(codes(warnings, 'output-can-release')) == 1 and not codes(warnings, 'input-tests-release'), warnings
assert 'inout `io`' in run(pad, 'released_outputs=drive', ok=False)[0]['error']['message']

# an input tested for Z has no cell either
tested = 'pub mod dut(a:U4:[drive=a_oe], a_oe:U4) -> (y:U4@[]) {\n  y = a & a_oe\n}\n'
_, warnings, netlist = run(tested)
assert "!== 1'bz" in netlist and len(codes(warnings, 'input-tests-release')) == 1, (warnings, netlist)

# the mapped design equals its source as two ordinary outputs
_, _, _ = run(source)
subprocess.run(['lhd/lhd', 'pass', 'liberty', 'gensim', f'{tech}/cells.lib', '--emit-dir', f'lg:{root}/models/', '-q'], check=True, capture_output=True)
design.write_text(source)
subprocess.run(['lhd/lhd', 'synth', str(design), '--top', 'dut.dut', '--workdir', str(root / 'work'), '--set', f'synth.liberty={tech}/cells.lib',
                '--emit-dir', f'lg:{root}/net/', '-q'], check=True, capture_output=True)
proof = root / 'lec.json'
subprocess.run(['lhd/lhd', 'lec', '--impl', f'lg:{root}/net/', '--ref', f'pyrope:{design}', '--lib', f'lg:{root}/models/', '--workdir', str(root / 'lec'),
                '--set', 'formal.effort=proof', '--result-json', str(proof), '-q'], capture_output=True)
assert json.loads(proof.read_text())['lec']['verdict'].startswith('proven'), proof.read_text()

# a placement stops before the mapping, and names each port
place = ('place=true', f'lef={tech}/tech.lef,{tech}/cells.lef', 'rcx_rules=')
for text, names in ((source, ('output `q`', 'output `p`')), (pad, ('inout `io`',)), (tested, ('tested input `a`',))):
    result, _, _ = run(text, *place, work='placed', ok=False)
    assert all(name in result['error']['message'] for name in names), result['error']
    assert not any('abc' in phase['name'] or 'bsyn' in phase['name'] for phase in result['phases']), result['phases']
run(source, *place, 'released_outputs=drive', work='placed')
