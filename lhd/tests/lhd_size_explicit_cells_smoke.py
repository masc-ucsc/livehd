#!/usr/bin/env python3
"""Drive selection on named Liberty instances, with and without placed RC."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

root = Path(os.environ['TEST_TMPDIR'])
mapper = sys.argv[1] if len(sys.argv) > 1 else 'abc'
tech = Path('tech/lhdfake2n/base').absolute()
source = root / 'dut.v'
# The inverter name deliberately looks like a mapper-generated instance.
source.write_text('''module dut(input a, output y);
  wire b;
  B17 keep_buf (.A(a), .Y(b));
  I32 g42_I32 (.A(b), .Y(y));
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name v -period 0.030\n')


def run(engine, enabled):
    settings = [f'mapper={mapper}', f'liberty={tech}/cells.lib', f'sdc={sdc}', 'io_load=16', 'covers=false']
    if engine != 'unplaced':
        # Isolate placement sizing from the whole-design sweep.
        settings += ['design_size=false', 'place=true', f'place.resize.engine={engine}',
                     f'lef={tech}/tech.lef,{tech}/cells.lef', 'rcx_rules=', 'place.iterations=20',
                     'place.grid.density=8', 'place.io_resynth=0', 'place.timing_driven=false',
                     'place.growth=1', 'place.growth.sizing_share=1', 'place.halo_tracks=0']
    if enabled is not None:
        settings.append(f'size_explicit_cells={str(enabled).lower()}')
    # Toggle the permission in one workdir so a stale sizing decision cannot mask a failure.
    name = f'{engine}_{enabled}'
    net = root / f'{name}.v'
    report = root / f'{name}.json'
    p = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q', '--workdir', str(root / engine),
                        '--set', 'compile.slang.liberty_cells=true', '--emit', f'verilog:{net}', '--result-json', str(report),
                        *[arg for setting in settings for arg in ('--set', 'synth.' + setting)]],
                       capture_output=True, text=True)
    assert p.returncode == 0, (name, p.stdout[-2000:], p.stderr[-2000:])
    text = net.read_text()
    # Keep the buffer, its load and both instance names, even with spare slack.
    buf = re.search(r'\b(B\d+)\s+keep_buf\s*\(\s*\.A\(a\)\s*,\.Y\((\w+)\)', text)
    inv = re.search(r'\b(I\d+)\s+g42_I32\s*\(\s*\.A\((\w+)\)', text)
    assert buf and inv and buf[2] == inv[2], (name, text)
    if enabled is False:
        assert (buf[1], inv[1]) == ('B17', 'I32'), (name, text)
    else:
        assert inv[1] in ('I09', 'I61'), (name, text)
    return json.loads(report.read_text())['qor']['sta']['designs'][0]['wns']


for stage in ('unplaced', 'legacy', 'new'):
    default = run(stage, None)
    frozen = run(stage, False)
    assert frozen < 0 < default, (stage, frozen, default)
    assert run(stage, True) > frozen
