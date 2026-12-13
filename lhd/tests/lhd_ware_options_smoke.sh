#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -eu
python3 - <<'PY'
import json, os, pathlib, subprocess
from concurrent.futures import ThreadPoolExecutor
w = pathlib.Path(os.environ['TEST_TMPDIR'])/'ware-options'
w.mkdir(parents=True, exist_ok=True)
lhd = str(pathlib.Path('lhd/lhd').resolve())
lib = str(pathlib.Path('inou/prp/tests/abc/test.lib').resolve())
def run(*args):
    p = subprocess.run([lhd,*map(str,args),'-q'],capture_output=True,text=True,timeout=120)
    assert p.returncode == 0, (args,p.stdout,p.stderr)
    return p
# Mapped netlist vs source: a proof (formal.effort=proof), and the verdict must
# be PROVEN -- a TIMEOUT also exits 0, so the exit code alone is no gate.
def lec(name, src):
    result = w/f'lec-{name}.json'
    run('lec','--set','formal.effort=proof','--impl',f'lg:{w}/{name}-net','--ref',src,'--lib',f'lg:{w}/models',
        '--top','top','--workdir',w/f'lec-{name}','--result-json',result)
    verdict = json.loads(result.read_text())['lec']['verdict']
    assert verdict.startswith('proven-'), (name, verdict)
run('pass','liberty','gensim',lib,'--emit-dir',f'lg:{w}/models')

# The 5 sources are shared by the ware/stop combinations below; write them once.
SOURCES = [('arith','a+b+c-d','sum'),('cmp','a<b','lt'),('cmp','a>b','gt'),
           ('shift','a>>s','sra'),('shift','a<<s','shl')]
for kind,expr,macro in SOURCES:
    (w/f'{macro}.v').write_text(
        f'module top(input signed [16:0] a, input [10:0] b, input [8:0] c,d, input [5:0] s, output [{0 if kind=="cmp" else 16}:0] y); assign y={expr}; endmodule\n')

def combo(job):
    kind,macro,ware,stop = job
    src=w/f'{macro}.v'
    name=f'{macro}-{ware}-{stop}'
    args=['synth','--set','synth.mapper=abc',src,'--top','top','--set',f'synth.liberty={lib}','--set','synth.timing=false',
          '--set','lhd.jobs=1','--set',f'color.ware_{kind}={ware}','--set',f'color.synth.stop_{kind}={stop}',
          '--workdir',w/name,'--emit-dir',f'lg:{w}/{name}-net','--emit',f'verilog:{w}/{name}.v']
    if stop=='false' and ware=='true':
        args+=['--set','synth.tune.profile=on']  # candidate trials/cache run only on explicit request
    run(*args)
    net=(w/f'{name}.v').read_text()
    assert (f'__ware_{macro}_' in net)==(ware=='true'), (name,net)
    lec(name, src)
    if stop=='false' and ware=='true':
        before={p:p.read_text() for p in (w/name/'logs').glob('*.log')}
        run(*args)
        assert (w/f'{name}.v').read_text()==net, name
        logs='\n'.join(p.read_text()[len(before.get(p,'')):] for p in (w/name/'logs').glob('*.log'))
        assert 'ware candidate cache hit' in logs, (name,logs)
        assert 'ware candidate cache miss' not in logs, (name,logs)

# Narrow results retain all needed data bits, and counts wider than the data
# must overshift rather than wrap. Check both shift directions and signs.
def narrow(job):
    data_bits,count_bits,amount,shift,signed = job
    name=f'narrow-{data_bits}-{count_bits}-'+('shl' if shift=='<<' else 'shr')+'-'+(signed or 'unsigned')
    src=w/f'{name}.v'
    src.write_text(f'module top(input {signed} [{data_bits-1}:0] a, input [{count_bits-1}:0] s, output [8:0] y); assign y=a {shift} {amount}; endmodule\n')
    run('synth','--set','synth.mapper=abc',src,'--top','top','--set',f'synth.liberty={lib}','--set','synth.timing=false',
        '--set','lhd.jobs=1','--workdir',w/name,'--emit-dir',f'lg:{w}/{name}-net')
    lec(name, src)
    return src

# Every case below is independent (its own workdir, its own emitted netlist), so
# they run concurrently; each `lhd` is pinned to lhd.jobs=1 and the BUILD
# target reserves the fan-out with a cpu: tag.
jobs=[(k,m,wa,st) for k,_,m in SOURCES for wa in ('true','false') for st in ('true','false')]
narrows=[(d,c,a,sh,sg) for d,c,a in ((257,9,'s'),(17,32,'s'),(4,32,"32'd128"))
         for sh in ('>>>','<<') for sg in ('','signed')]
with ThreadPoolExecutor(max_workers=int(os.environ.get('WARE_SMOKE_JOBS','8'))) as pool:
    list(pool.map(combo, jobs))
    src=list(pool.map(narrow, narrows))[-1]

# The removed global option must fail validation rather than silently no-op.
p=subprocess.run([lhd,'synth',str(src),'--set','abc.ware=false','-q'],capture_output=True,text=True)
assert p.returncode != 0, p.stdout
error=json.loads(p.stdout)['error']
assert error['class']=='usage' and "unknown flag 'ware'" in error['message'] and 'pass.abc' in error['message'], error
print('PASS: independent stop/ware controls, mixed operand widths, hierarchy, equivalence and warm replay')
PY
