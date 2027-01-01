#!/usr/bin/env python3
"""A native memory proxy beside a movable LEF macro (a fakeram-like BLOCK).
The packed proxies are routing-track aligned against fixed geometry only: the
movable macro is placed and aligned later by global placement, never checked
as if fixed at its unplaced origin (NVDLA partition_o under BSYN failed with
'fixed macro pin misses routing tracks'). Both mappers place."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, 'lhd/tests')
from sky130_fixture import DATA, splice  # noqa: E402

root = Path(os.environ['TEST_TMPDIR']) / 'memory_macro'
root.mkdir()
# A 6x6 um BLOCK whose met3 pins sit off the 0.68 um met3 track phase at
# the origin (y spans 1.21-1.51 and 2.55-2.85 miss the tracks at 0.34 + 0.68 k).
lef = '''MACRO blk_ram
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 6 BY 6 ;
  SYMMETRY X Y R90 ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER met3 ;
        RECT 0 1.21 0.3 1.51 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER met3 ;
        RECT 0 2.55 0.3 2.85 ;
    END
  END Y
  OBS
    LAYER met1 ;
      RECT 0.5 0.5 5.5 5.5 ;
  END
END blk_ram
'''
lib = '''  cell ("blk_ram") {
    area : 36;
    pin ("A") { direction : input; capacitance : 0.002; }
    pin ("Y") { direction : output; }
  }
'''
liberty, cells_lef = splice(root, 'blk', lib, lef)
source = root / 'top.v'
source.write_text('''module top(input clk, en, input [2:0] wa, ra, input [3:0] din, output [3:0] y, output z);
 reg [3:0] mem [0:7];
 always @(posedge clk) if (en) mem[wa] <= din;
 assign y = mem[ra];
 blk_ram u_ram(.A(en), .Y(z));
endmodule
''')
sdc = root / 'clock.sdc'
sdc.write_text('create_clock -name clk -period 10 [get_ports clk]\n')
for case in ('abc', 'bsyn', 'seeded'):
    mapper = 'abc' if case == 'seeded' else case
    work = root / f'W_{case}'
    report = root / f'{case}.json'
    extra = []
    if case == 'seeded':
        extra += ['--set', 'synth.place.density=0.45', '--set', 'synth.place.area_search.max=0.55', '--set', 'synth.place.halo_tracks=0.5']
    else:
        extra += ['--set', 'synth.place.utilization=0.30']
    p = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'top', '--workdir', str(work),
                        '--set', f'synth.liberty={liberty}', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={DATA}/sky130hd.tlef,{cells_lef}',
                        '--set', f'synth.sdc={sdc}', '--set', 'synth.memory=macro', '--set', f'synth.mapper={mapper}',
                        '--set', 'compile.slang.liberty_cells=true', '--set', 'synth.timing=false',
                        '--set', 'synth.place=true', '--set', 'synth.place.legalize=true', '--set', 'synth.place.timing_driven=false',
                        '--set', 'synth.place.iterations=40', '--set', 'synth.place.grid.density=8',
                        '--emit-dir', f'def:{root}/{case}_def', '--result-json', str(report), '-q'] + extra,
                       capture_output=True, text=True, timeout=20)
    assert report.is_file(), (mapper, p.returncode, p.stdout[-2000:], p.stderr[-2000:])
    data = json.loads(report.read_text())
    assert p.returncode == 0, (mapper, data.get('error'))
    place = data['qor']['place']
    assert place['legal'] and place['estimated_macros'] == 1, (mapper, place)
    # The physical block and the generated memory proxy both consume sites.
    proxy = (work / 'synth/place/memory_proxies.lef').read_text()
    width, height = map(float, re.search(r'SIZE ([.0-9]+) BY ([.0-9]+)', proxy).groups())
    assert abs(place['hard_macro_area_um2'] - (36 + width * height)) < 1e-8
    assert place['macro_reserved_area_um2'] > place['hard_macro_area_um2']
    free_area = place['core_area_um2'] - place['macro_reserved_area_um2']
    assert abs(place['cell_available_area_um2'] - free_area) < 1e-9
    assert abs(place['cell_density'] - place['cell_area_um2'] / free_area) < 1e-9
    if case == 'seeded':
        # The first snapped frame is final. Continuing the density sweep would move fixed SRAMs.
        assert json.loads((work / 'synth/place/flow.json').read_text())['fixed_macros'] >= 1
        assert float((work / 'place_search.txt').read_text().split()[3]) == 0.45
        assert p.stderr.count('core search: density ') == 1, p.stderr[-2000:]
    text = (root / f'{case}_def' / 'out.def').read_text()
    placed = re.search(r'^- (\S*u_ram\S*) blk_ram \+ (\w+) \( (-?\d+) (-?\d+) \)', text, re.M)
    assert placed, (mapper, 'the BLOCK macro is placed')
    # Recompute both exclusions from the final DEF, including any overlap
    # and clipping at the row ends, independently of placement's area sweep.
    dbu = int(re.search(r'UNITS DISTANCE MICRONS (\d+)', text)[1])
    rows = [tuple(map(int, match)) for match in re.findall(
        r'^ROW \S+ \S+ (\d+) (\d+) \S+ DO (\d+) BY 1 STEP (\d+)', text, re.M)]
    x, y, count, step = rows[0]
    core = (x, y, x + count * step, rows[-1][1] + rows[1][1] - y)
    pads = json.loads((work / 'synth/place/flow.json').read_text()).get('macro_halos', {})
    dx, dy = place['halo']['x_dbu'], place['halo']['y_dbu']
    def clipped_area(*boxes):
        left, bottom, right, top = zip(core, *boxes)
        return max(0, min(right) - max(left)) * max(0, min(top) - max(bottom))
    boxes = []
    for inst, master, x, y, orient in re.findall(
            r'^- (\S+) (blk_ram|__livehd_memory_\S+) \+ \w+ \( (\d+) (\d+) \) (\w+)', text, re.M):
        w, h = (6, 6) if master == 'blk_ram' else (width, height)
        if orient in ('W', 'E', 'FW', 'FE'):
            w, h = h, w
        l, b, r, t = pads.get(inst, {}).get('halo_dbu', (dx, dy, dx, dy))
        boxes.append((int(x) - l, int(y) - b, int(x) + round(w * dbu) + r, int(y) + round(h * dbu) + t))
    assert len(boxes) == 2
    reserved = sum(clipped_area(box) for box in boxes) - clipped_area(*boxes)
    assert abs(place['macro_reserved_area_um2'] - reserved / dbu ** 2) < 1e-8
print('memory proxy beside a movable LEF macro: placed under abc and bsyn')
