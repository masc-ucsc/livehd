# synth.fanout.max sweep: picorv32 (synthesis only)

Run 2026-12-11. The goal is to measure how the data fanout cap (`synth.fanout.max`, the old name
`synth.max_fanout` is retired) trades max frequency against cell count and against the share of
inverter/buffer cells, in synthesis only (no placement) with the virtual buffers realized.

## Setup

| item | value |
|---|---|
| design | `../lhdsuite/picorv32/pyrope2/picorv32_top.prp`, top `picorv32_top` (lhdsuite 1fbeee2) |
| tool | `bazel-bin/lhd/lhd`, `bazel build -c opt //lhd:lhd` built 2026-12-11 22:04 at livehd a18f75208 (5e96be63c, LEF rule handling, landed after the runs and does not touch a synthesis-only run) |
| library | `../lhdsuite/tech/asap7/asap7-rvt-ff.lib.gz` (ASAP7 RVT FF, merged; the lhdsuite bench library), gunzipped |
| constraints | `../lhdsuite/picorv32/synth/constraint.sdc` with `set clk_period 1000` changed to `set clk_period 500` (IO delays stay 20% of the period) |
| mapper | default (`synth.mapper=abc`), `synth.memory=macro` as in the lhdsuite bench |
| physical | none: no LEF, so the timer uses pin loads only (no wire model) |
| buffers | `synth.place.virtual_data_buffers.realize=true` |
| swept | `synth.fanout.max` = 4, 8, 12, 16 (default), 20, 8192 |

## Commands

```bash
cd ~/projs/livehd
bazel build -c opt //lhd:lhd > /tmp/build.log 2>&1   # do not pipe bazel into tail/head
OUT=$PWD/tmp/fanout1; mkdir -p $OUT
gunzip -c ../lhdsuite/tech/asap7/asap7-rvt-ff.lib.gz > $OUT/asap7.lib
sed 's/^set clk_period 1000/set clk_period 500/' ../lhdsuite/picorv32/synth/constraint.sdc > $OUT/picorv32.sdc

for fo in 4 8 12 16 20 8192; do
  d=$OUT/picorv32_fo$fo; rm -rf $d; mkdir -p $d
  bazel-bin/lhd/lhd synth ../lhdsuite/picorv32/pyrope2/picorv32_top.prp --top picorv32_top \
    --workdir $d/W --emit verilog:$d/net.v --result-json $d/result.json --stats \
    --set synth.memory=macro \
    --set synth.liberty=$OUT/asap7.lib \
    --set synth.sdc=$OUT/picorv32.sdc \
    --set synth.fanout.max=$fo \
    --set synth.place.virtual_data_buffers.realize=true \
    --set lhd.jobs=4 > $d/run.log 2>&1
done
```

Each run takes 7-10 s and about 0.5 GB RSS.

## Metrics

- **WNS, max_delay, area, cells**: `W/synth/timing.json` `designs[0]` (`wns`, `max_delay`, `area`, `cells`).
- **max freq** = 1 / (500 ps - WNS).
- **cell mix**: instances in `net.v` by cell name. INV = `INV*`, BUF = `BUF*` + `HB*`. The total
  includes the flops and matches `timing.json` `cells` for every run.

```bash
for fo in 4 8 12 16 20 8192; do
  d=$OUT/picorv32_fo$fo
  python3 - "$d" "$fo" <<'EOF'
import json, re, sys
d, fo = sys.argv[1], sys.argv[2]
t = json.load(open(f"{d}/W/synth/timing.json"))["designs"][0]
cells = re.findall(r"^\s*(\w+_ASAP7_75t_R)\s", open(f"{d}/net.v").read(), re.M)
inv = sum(c.startswith("INV") for c in cells)
buf = sum(c.startswith(("BUF", "HB")) for c in cells)
n = len(cells)
print(f"{fo:>5} wns={t['wns']:+.1f} fmax={1e6/(500-t['wns']):.0f}MHz cells={n} "
      f"inv={100*inv/n:.1f}% buf={100*buf/n:.1f}% inv+buf={100*(inv+buf)/n:.1f}% area={t['area']:.1f}")
EOF
done
```

## Results

| fanout.max | WNS (ps) | max_delay (ps) | max freq | cells | INV % | BUF % | INV+BUF % | area (um2) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | +12.3 | 473 | 2050 MHz | 9202 | 32.5 | 7.8 | 40.3 | 897.7 |
| 8 | +17.2 | 472.4 | 2071 MHz | 7226 | 19.2 | 4.9 | 24.1 | 793.2 |
| 12 | +13.6 | 471.4 | 2056 MHz | 6753 | 13.6 | 5.2 | 18.8 | 771.3 |
| 16 (default) | +12.2 | 476.7 | 2050 MHz | 6514 | 11 | 4.9 | 15.8 | 758.6 |
| 20 | +16.6 | 468.2 | 2069 MHz | 6423 | 10.2 | 4.5 | 14.7 | 752.6 |
| 8192 | +8.6 | 482.5 | 2035 MHz | 6145 | 8 | 2.8 | 10.8 | 736.4 |

## Observations

- The 500 ps target is met at every cap (WNS +8.6 to +17.2 ps). The design sizer stops at positive slack
  and recovers area, so the max freq column (2035-2071 MHz) does not separate the settings. A tighter
  period is needed to read the frequency effect of the cap. Without a wire model (no LEF), the large caps
  also miss the RC of high-fanout nets.
- The cap mostly changes cell count: 4 adds about 3,000 cells (+50%) and 22% area over 8192 with no
  frequency gain. INV+BUF goes from 40% (cap 4) to 24% (8), 16% (16) and 11% (no cap).
- Between 8 and 20 the cell count changes by 2-3% per step.
- Even at 8192, 10.8% of the cells are INV/BUF. That is not the cap: see the INV/BUF section below.

## Native mapper (same settings plus `synth.mapper=usyn pass.usyn.tmap=native`)

Same loop as above, with `--set synth.mapper=usyn --set pass.usyn.tmap=native` added, into `$OUT/picorv32_fo<N>_native`.
Each run takes about 130 s, because 8 alternative covers are mapped and sized (`synth.covers=auto`: the
native run misses 500 ps).

| fanout.max | WNS (ps) | max freq | cells | INV % | BUF % | INV+BUF % | area (um2) |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 16 (default) | -7.4 | 1971 MHz | 6297 | 9.2 | 6.1 | 15.3 | 795.5 |
| 8192 | -13.9 | 1946 MHz | 6223 | 8.8 | 1.9 | 10.7 | 772.2 |

## INV/BUF at fanout.max=8192: what they drive and why they are there

Even with the cap effectively off, the netlist keeps 10.8% (ABC) / 10.7% (native) INV+BUF. The netlist was
flattened (`assign`s and module ports followed, the register-file memory counted as a load) and every
INV/BUF output was traced to its loads.

| | ABC | native |
|---|---:|---:|
| WNS / cells | +8.6 ps / 6145 | -13.9 ps / 6223 |
| INV count | 494 | 547 |
| INV fanout median / avg / max | **2** / 3.8 / 99 | **1** / 4.9 / 68 |
| INV with exactly 1 load | 224 (45%) | 274 (50%) |
| INV with more than 8 loads | 27 | 83 |
| BUF count | 170 | 119 |
| BUF fanout median / avg / max | **9** / 13.4 / 92 | **11** / 16.8 / 97 |
| BUF whose input net also drives other loads directly | 170 of 170 | 118 of 119 |
| INV after a flop QN | 169 | 116 |
| INV feeding a flop D | 54 | 149 |
| INV that is the only load of a gate whose inverting form is a usable cell (missed merge) | 74 | 31 |
| INV that is the only load of a gate whose inverting form is dont_use | 62 | 182 |
| INV -> INV | 20 | 33 |
| INV whose only load is the memory | 1 | 30 |

The blocked merges, by gate: ABC OA211->OAI211 43, MAJ->MAJI 9, OR4->NOR4 5, AO32->AOI32 3, OR5->NOR5 1,
AND4->NAND4 1. Native AO32->AOI32 142, OA211->OAI211 31, OR5->NOR5 4, OR4->NOR4 3, AND5->NAND5 1, AO222->AOI222 1.

Insights:

- **The fanout cap is not what creates them.** The BUFs are real fanout buffers (median 9-11 loads), but none
  comes from the cap: the design fanout pass adds 0 buffers at 8192, and the design sizer already dissolved 495
  (ABC run). Every remaining BUF splits a net whose driver keeps some loads directly: load isolation for the
  critical sinks, produced by the mapping itself.
- **The INVs are polarity, not fanout** (median 1-2 loads). About half of them are not logic:
  1. *Flop polarity.* The mappers use `DFFHQNx1` (inverted output only; the only usable non-inverting flop is
     the large `DFFHQx4`). ABC puts the inversion after QN (169, and 167 of those QN nets also feed loads
     directly, so both polarities are used); native puts it on D (149).
  2. *dont_use library cells.* `../lhdsuite/tech/asap7/asap7-rvt-ff.lib.gz` marks 81 cells dont_use, every
     `xp` size among them. AOI32, OAI211, NAND4/5, NOR4/5, AOI222 and MAJI exist only in `xp` sizes, so a
     gate+INV pair of those cannot become one cell. Native: 142 AO32->INV pairs, nearly all on the flop D path
     (enable/reset logic + the inverted-output flop). This costs about 60 (ABC) / 180 (native) INVs on picorv32.
  3. *Missed merges* (inverting form usable, e.g. AO21->AOI21, AND2->NAND2): 74 ABC, 31 native.
  4. *Leftovers:* INV->INV chains (20 / 33) and, native only, 30 INVs feeding only the memory write port.
- **Native mapper opportunities**, by size: choose the inversion side per flop (D vs QN) to avoid the 142
  blocked AO32->INV pairs; then remove the INV->INV chains and the 31 missed merges. Separately, whether the
  `xp` cells should stay dont_use in the lhdsuite library is a library decision; it is worth about 60-180 INVs
  here.

Analysis script: save the Python below as `$OUT/invbuf_fanout.py` (usage `python3 invbuf_fanout.py <net.v> <asap7.lib> [top]`):

```bash
python3 $OUT/invbuf_fanout.py $OUT/picorv32_fo8192/net.v $OUT/asap7.lib
python3 $OUT/invbuf_fanout.py $OUT/picorv32_fo8192_native/net.v $OUT/asap7.lib
```

```python
import re, sys
from collections import Counter

ID = r'(?:\\\S+|[A-Za-z_]\w*)'
OUT = {'Y', 'QN', 'Q', 'CON', 'SN', 'GCLK', 'rd_dout_0', 'rd_dout_1'}
COMPLEMENT = {'AND2': 'NAND2', 'AND3': 'NAND3', 'AND4': 'NAND4', 'AND5': 'NAND5', 'OR2': 'NOR2', 'OR3': 'NOR3',
              'OR4': 'NOR4', 'OR5': 'NOR5', 'AO21': 'AOI21', 'AO22': 'AOI22', 'AO211': 'AOI211', 'AO221': 'AOI221',
              'AO222': 'AOI222', 'AO32': 'AOI32', 'AO33': 'AOI33', 'OA21': 'OAI21', 'OA22': 'OAI22', 'OA211': 'OAI211',
              'OA222': 'OAI222', 'OA33': 'OAI33', 'XOR2': 'XNOR2', 'XNOR2': 'XOR2', 'NAND2': 'AND2', 'NAND3': 'AND3',
              'NOR2': 'OR2', 'NOR3': 'OR3', 'AOI21': 'AO21', 'AOI22': 'AO22', 'AOI211': 'AO211', 'AOI221': 'AO221',
              'OAI21': 'OA21', 'OAI22': 'OA22', 'MAJ': 'MAJI'}

def usable_bases(lib):  # cell base names (drive suffix stripped) with a size that is not dont_use
    t = open(lib, errors='replace').read()
    ok = set()
    for p in re.split(r'\n\s*cell\s*\(\s*"?', t)[1:]:
        n = re.match(r'(\w+)', p).group(1).replace('_ASAP7_75t_R', '')
        head = p[:p.find('pin (')] if 'pin (' in p else p[:3000]
        if not re.search(r'dont_use\s*:\s*true', head):
            ok.add(re.sub(r'x\d+f?$', '', n))
    return ok

def parse(path):
    txt = open(path).read()
    txt = re.sub(r'/\*.*?\*/', '', txt, flags=re.S)
    txt = re.sub(r'//.*', '', txt)
    txt = re.sub(r'^(\s*\w+)\s*#\s*\([^;]*?\)\s*(\w+\s*\()', r'\1 \2', txt, flags=re.M)  # instance parameters
    mods = {}
    for name, hdr, body in re.findall(r'module\s+(\w+)\s*\((.*?)\);(.*?)endmodule', txt, re.S):
        decl, ports = {}, []
        for d, hi, lo, n in re.findall(r'\b(input|output|wire)\s*(?:\[(\d+):(\d+)\])?\s*(' + ID + ')', hdr + ';' + body):
            decl[n] = int(hi) - int(lo) + 1 if hi else 1
            if d != 'wire':
                ports.append((d, n, decl[n]))
        assigns = [(a.strip(), b.strip()) for a, b in re.findall(r'assign\s+(.+?)\s*=\s*([^;]+);', body, re.S)]
        insts = []
        for cell, iname, pins in re.findall(r'^\s*(\w+)\s+(' + ID + r')\s*\((.*?)\);', body, re.S | re.M):
            if cell in ('assign', 'wire', 'input', 'output', 'module'):
                continue
            insts.append((cell, iname, {p: e.strip() for p, e in re.findall(r'\.(\w+)\s*\(([^()]*)\)', pins)}))
        mods[name] = dict(decl=decl, ports=ports, assigns=assigns, insts=insts)
    return mods

def bits(e, decl):  # expression -> bit names, MSB first
    e = e.strip()
    if e.startswith('{'):
        out, depth, cur = [], 0, ''
        for ch in e[1:-1]:
            depth += (ch == '{') - (ch == '}')
            if ch == ',' and depth == 0:
                out.append(cur); cur = ''
            else:
                cur += ch
        if cur.strip():
            out.append(cur)
        return [b for x in out for b in bits(x, decl)]
    if m := re.fullmatch(r"(\d+)'[bdh][0-9a-fA-Fxz_]+", e):
        return ['const'] * int(m[1])
    if m := re.fullmatch('(' + ID + r')\s*\[(\d+)\]', e):
        return [f'{m[1]}[{m[2]}]']
    if m := re.fullmatch('(' + ID + r')\s*\[(\d+):(\d+)\]', e):
        return [f'{m[1]}[{i}]' for i in range(int(m[2]), int(m[3]) - 1, -1)]
    if m := re.fullmatch('(' + ID + ')', e):
        return [f'{m[1]}[{i}]' for i in range(decl.get(m[1], 1) - 1, -1, -1)]
    raise ValueError(e)

def flatten(mods, top):
    parent, cells = {}, []
    def find(x):
        while parent.get(x, x) != x:
            parent[x] = parent.get(parent[x], parent[x]); x = parent[x]
        return x
    def union(a, b):
        if 'const' not in (a, b):
            ra, rb = find(a), find(b)
            if ra != rb: parent[ra] = rb
    def walk(mn, scope):
        M = mods[mn]
        q = lambda b: b if b == 'const' else scope + b
        for l, r in M['assigns']:
            for x, y in zip(bits(l, M['decl']), bits(r, M['decl'])): union(q(x), q(y))
        for cell, iname, pins in M['insts']:
            if cell in mods:
                sub = scope + iname + '/'
                for p, e in pins.items():
                    for x, y in zip(bits(p, mods[cell]['decl']), bits(e, M['decl'])): union(sub + x, q(y))
                walk(cell, sub)
            else:
                cells.append((cell.replace('_ASAP7_75t_R', ''), {p: [q(b) for b in bits(e, M['decl'])] for p, e in pins.items()}))
    walk(top, '')
    outs = [f'{n}[{i}]' for d, n, w in mods[top]['ports'] if d == 'output' for i in range(w)]
    ins = {f'{n}[{i}]' for d, n, w in mods[top]['ports'] if d == 'input' for i in range(w)}
    return cells, find, outs, ins

def kind(cell):
    if cell is None: return 'none'
    if cell.startswith('INV'): return 'INV'
    if cell.startswith(('BUF', 'HB')): return 'BUF'
    if cell.startswith('DFF'): return 'DFF'
    if cell.startswith('cgen_memory'): return 'MEM'
    return 'logic'

def main(netlist, lib, top):
    cells, find, outs, ins = flatten(parse(netlist), top)
    loads, drv = {}, {}
    for cell, pins in cells:
        for p, bs in pins.items():
            for b in bs:
                if b == 'const': continue
                if p in OUT: drv[find(b)] = cell
                else: loads.setdefault(find(b), []).append((cell, p))
    for o in outs:
        loads.setdefault(find(o), []).append(('PORT_OUT', 'out'))
    pis = {find(i) for i in ins}
    ok = usable_bases(lib)
    print(f'{netlist}: {len(cells)} cells')
    for K in ('INV', 'BUF'):
        fo = sorted(len(loads.get(find(p['Y'][0]), [])) for c, p in cells if kind(c) == K)
        n = len(fo)
        hist = Counter('0' if f == 0 else str(f) if f <= 4 else '5-8' if f <= 8 else '9-16' if f <= 16 else '17-32' if f <= 32 else '>32' for f in fo)
        print(f'  {K}: n={n} median={fo[n // 2]} avg={sum(fo) / n:.2f} max={fo[-1]} fanout={dict(sorted(hist.items()))}')
    inv = [(c, p) for c, p in cells if kind(c) == 'INV']
    src = Counter('PORT_IN' if find(p['A'][0]) in pis else kind(drv.get(find(p['A'][0]))) for c, p in inv)
    to_d = sum(1 for c, p in inv for lc, lp in loads.get(find(p['Y'][0]), []) if kind(lc) == 'DFF' and lp == 'D')
    to_mem_only = sum(1 for c, p in inv if [kind(lc) for lc, _ in loads.get(find(p['Y'][0]), [])] == ['MEM'])
    chains = src['INV']
    merge_ok, blocked = 0, Counter()
    for c, p in inv:
        a = find(p['A'][0]); d = drv.get(a)
        if kind(d) != 'logic' or len(loads.get(a, [])) != 1: continue
        base = re.sub(r'x\d+f?$', '', d); t = COMPLEMENT.get(base)
        if t and t in ok: merge_ok += 1
        else: blocked[f'{base}->{t}'] += 1
    buf_split = sum(1 for c, p in cells if kind(c) == 'BUF' and len(loads.get(find(p['A'][0]), [])) > 1)
    print(f'  INV input driven by: {dict(src)}')
    print(f'  INV after a flop QN: {src["DFF"]}, INV loads on flop D: {to_d}, INV->INV: {chains}, INV only feeding the memory: {to_mem_only}')
    print(f'  INV sole load of a gate: mergeable into a usable cell {merge_ok}, blocked {dict(blocked.most_common())}')
    print(f'  BUF whose input net also has other loads: {buf_split} of {sum(1 for c, p in cells if kind(c) == "BUF")}')

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else 'picorv32_top')
```

## Rerun after the fanout change (2026-12-12): old vs new

Same settings and commands as above (ABC: the Commands loop; native: plus `--set synth.mapper=usyn --set
pass.usyn.tmap=native`), output in `$OUT/picorv32_fo<N>_new` and `$OUT/picorv32_fo<N>_native_new`.

- **old**: the runs above, livehd a18f75208.
- **new**: livehd 0d0fba212 ("tmap: hold synth.fanout.max on every gate in synthesis-only runs", after b453e4dea
  "place/route: fanout cleanup across module boundaries ..."), built `-c opt` 2026-12-12 08:28 with the
  uncommitted working-tree edits of that moment (mostly place/route, plus small edits in `lhd/lhd.hpp` and
  `lhd/lhd_kernel_synth.cpp`).

"largest gate fanout" is the most data loads (clock pins excluded) on a net driven by a cell, from the
flattened netlist (same parser as `invbuf_fanout.py`). Cells "a -> b" changed; a single value did not.

### ABC mapper (default), old -> new

| fanout.max | WNS (ps) | max freq (MHz) | cells | INV % | BUF % | INV+BUF % | area (um2) | largest gate fanout |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | +12.3 -> +11.8 | 2050 -> 2048 | 9202 -> 9198 | 32.5 | 7.8 | 40.3 | 897.7 -> 897.2 | 5 -> 4 |
| 8 | +17.2 -> +17 | 2071 -> 2070 | 7226 | 19.2 | 4.9 | 24.1 | 793.2 -> 793.1 | 8 |
| 12 | +13.6 | 2056 | 6753 -> 6751 | 13.6 | 5.2 | 18.8 | 771.3 -> 770.9 | 12 |
| 16 (default) | +12.2 -> +12.6 | 2050 -> 2052 | 6514 -> 6518 | 11 | 4.9 | 15.8 -> 15.9 | 758.6 -> 758.7 | 16 |
| 20 | +16.6 | 2069 | 6423 | 10.2 | 4.5 | 14.7 | 752.6 | 20 |
| 8192 | +8.6 | 2035 | 6145 | 8 | 2.8 | 10.8 | 736.4 | 99 |

### Native mapper, old -> new (old only ran at 16 and 8192)

| fanout.max | WNS (ps) | max freq (MHz) | cells | INV % | BUF % | INV+BUF % | area (um2) | largest gate fanout |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | -0.2 | 1999 | 9307 | 26.3 | 13.2 | 39.6 | 952.9 | 4 |
| 8 | -11 | 1957 | 7256 | 14 | 9.1 | 23.1 | 836.4 | 8 |
| 12 | -12.7 | 1950 | 6760 | 10.2 | 7.3 | 17.5 | 809.1 | 12 |
| 16 (default) | -7.4 -> -9.5 | 1971 -> 1963 | 6297 -> 6300 | 9.2 | 6.1 | 15.3 | 795.5 -> 795.8 | 16 |
| 20 | -8.8 | 1965 | 6530 | 9.8 | 4.9 | 14.6 | 794.2 | 20 |
| 8192 | -13.9 | 1946 | 6223 | 8.8 | 1.9 | 10.7 | 772.2 | 97 |

Each native run takes about 130 s; they ran 3 at a time.

### Changes

- **ABC:** the cap is now held at 4 (the old run left 6 nets with 5 loads). Otherwise the changes are 2-4 cells
  and under 0.5 ps; 20 and 8192 are identical.
- **Native, 16:** WNS -7.4 -> -9.5 ps, +3 cells. A second new run alone reproduced -9.5 ps exactly (deterministic,
  a real change, not noise). **Native, 8192:** identical.
- **Native cell count is not monotonic in the cap** (20 has 230 more cells than 16): the native flow maps and
  sizes 8 alternative covers and keeps the best slack, `timing_balance` at 16 and `depth_unshared` at
  4/8/12/20/8192.
- **Gates hold the cap in every native run, design inputs do not (old and new):** `resetn` (a false path in the
  SDC) drives 311 gates directly at every cap, even with `virtual_data_buffers.realize=true`; at cap 4, 20
  `mem_rdata` bits also drive 5 loads. The ABC flow buffers `resetn` (no input over the cap).

## minion (not in the table)

`../lhdsuite/minion/pyrope2/minion_top.prp` with the same settings does not finish:
1. default flow: internal error after about 8.5 min (before mapping), `Subnode_group::validate: carry input
   needs one self-edge and one external initial driver` (`../hhds/hhds/graph.cpp:3781`). The satopt memory
   stage, which runs by default on a design with memories, triggers it; `--set pass.satopt=false` avoids it.
2. with `pass.satopt=false`: ABC runs for about 24 min, then `pass.bitwidth` fails with `concat-lane-width`
   (a 40-bit driver in a 5-bit concat lane, `minion/pyrope2/minion_dcache_top.prp:719`). About 40 min and
   3.2 GB RSS per attempt.

## PicoRV32 with independent reset fanout

**2026-12-12.** The new default is USYN with native mapping, 16 loads per data driver and **18 per reset driver**.
At data cap 16 the reset change saves **31 cells** (one more INV, 32 fewer BUF) versus inheriting 16.
The 988 remaining INV+BUF are **15.85%** of 6,235 cells. That is still above the previous **15.3%**.
The earlier native run left 311 direct reset loads. This run has four, with at most 18 loads on any reset branch.
Area fell from 795.8 to 794.0 µm² and WNS improved from −9.5 to −7.7 ps.

**Data cap 12.** Native uses 1,241 INV+BUF (18.35%), six more than with inherited reset and
about 55–61 more than the earlier run. ABC uses 1,268 (18.78%) and meets the 500 ps target.
Native misses by 12.8 ps. At cap 4, reset 18 saves 140 cells versus inheritance and improves
WNS from −9.44 to +0.41 ps. At cap 20 native saves 54–59 INV+BUF versus the earlier run,
but its share stays at 14.6% because the whole design shrank. There is no consistent reduction across caps.

### How to read the sweep

- **Prior** is the latest `0d0fba212` column above. **Inherit** is the current build with
  `synth.fanout.reset_max=0`. **Reset 18** is the current default. The two current sweeps used the
  same binary and differ only in reset policy. At 8192 only the inherited run also relaxes reset.
- Percentages count `INV*` plus `BUF*` and `HB*` divided by all mapped standard cells.
  Counts and the timing tables are for reset 18. Percentage-point differences use the published
  one-decimal baseline. Count ranges include every prior integer count that rounds to the printed total
  percentage. At 8192 the original exact counts are available. A change below 0.05 points may be rounding.
- The exported Verilog was flattened through aliases and ports. Peaks count non-clock loads on data gate
  outputs, primary data inputs, and the reset root and its BUF/INV descendants separately. All twelve
  default-policy exports obey both limits. All 32 `mem_rdata` bits obey the cap at four.
- Wall time is the synthesis invocation and RSS is the parent peak. Some runs overlapped other trials or
  builds. The previous native search tried eight covers. This build tried five or stopped early at timing
  closure. These times do not establish a mapper speedup. MHz uses the same 500 ps minus WNS formula.

### USYN with native mapping

| Data cap | Prior % | Inherit % | Reset 18 % | Δ pp vs prior | INV | BUF | INV+BUF | Δ count vs prior | Δ count vs inherit |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 39.6 | 41.15 | 40.27 | +0.67 | 2,460 | 1,293 | 3,753 | +63 to +72 | -140 |
| 8 | 23.1 | 24.44 | 24.10 | +1.00 | 983 | 685 | 1,668 | -11 to -5 | -31 |
| 12 | 17.5 | 18.28 | 18.35 | +0.85 | 702 | 539 | 1,241 | +55 to +61 | +6 |
| 16 | 15.3 | 16.26 | 15.85 | +0.55 | 610 | 378 | 988 | +21 to +27 | -31 |
| 20 | 14.6 | 14.57 | 14.60 | 0.00 | 598 | 299 | 897 | -59 to -54 | +2 |
| 8192 | 10.7 | 10.70 | 11.55 | +0.85 | 530 | 188 | 718 | +52 | +59 |

| Data cap | Cells | Area (µm²) | WNS (ps) | MHz | Wall (s) | RSS (MiB) | Peak data gate / data input / reset | Cover |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 9,320 | 961.1 | +0.4 | 2002 | 32.9 | 611 | 4 / 4 / 18 | unshared |
| 8 | 6,921 | 834.7 | -14.2 | 1945 | 73.8 | 586 | 8 / 5 / 18 | balance |
| 12 | 6,763 | 815.3 | -12.8 | 1950 | 91.2 | 626 | 12 / 5 / 18 | unshared |
| 16 | 6,235 | 794.0 | -7.7 | 1970 | 63.5 | 592 | 16 / 5 / 18 | balance |
| 20 | 6,145 | 788.1 | -8.3 | 1967 | 64.9 | 612 | 20 / 5 / 18 | balance |
| 8192 | 6,218 | 794.8 | -13.9 | 1946 | 56.3 | 573 | 78 / 5 / 18 | unshared |

### ABC comparison

| Data cap | Prior % | Inherit % | Reset 18 % | Δ pp vs prior | INV | BUF | INV+BUF | Δ count vs prior | Δ count vs inherit |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 40.3 | 40.31 | 40.32 | +0.02 | 2,992 | 717 | 3,709 | -2 to +6 | +1 |
| 8 | 24.1 | 24.11 | 24.11 | +0.01 | 1,391 | 351 | 1,742 | -3 to +4 | 0 |
| 12 | 18.8 | 18.78 | 18.78 | -0.02 | 917 | 351 | 1,268 | -4 to +2 | 0 |
| 16 | 15.9 | 15.89 | 15.89 | -0.01 | 716 | 320 | 1,036 | -3 to +2 | 0 |
| 20 | 14.7 | 14.67 | 14.96 | +0.26 | 652 | 312 | 964 | +17 to +23 | +22 |
| 8192 | 10.8 | 10.81 | 11.04 | +0.24 | 494 | 186 | 680 | +16 | +16 |

| Data cap | Cells | Area (µm²) | WNS (ps) | MHz | Wall (s) | RSS (MiB) | Peak data gate / data input / reset |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 9,199 | 898.1 | +11.5 | 2047 | 7.8 | 576 | 4 / 4 / 4 |
| 8 | 7,226 | 793.2 | +17.0 | 2070 | 7.7 | 481 | 8 / 5 / 8 |
| 12 | 6,751 | 770.9 | +13.6 | 2056 | 7.9 | 473 | 12 / 5 / 12 |
| 16 | 6,518 | 758.7 | +12.6 | 2052 | 7.6 | 478 | 16 / 5 / 16 |
| 20 | 6,445 | 755.8 | +16.6 | 2069 | 7.8 | 478 | 20 / 8 / 18 |
| 8192 | 6,161 | 743.4 | +8.6 | 2035 | 7.4 | 470 | 99 / 5 / 15 |

### Controls

With reset inheriting data, ABC reproduces all six earlier percentages to one decimal.
The native run at 8192 has **530 INV + 129 BUF**, down from 547 + 119. The connectivity check
above still finds 116 inverters immediately after flop QN, 146 inverter loads on flop D and 142
AO32 → INV pairs with an unavailable inverting form. Reset 18 adds 59 buffers at this data cap.

For the next table, rerun native with `synth.fanout.reset_max=8192` to isolate the cost of enforcing
reset. Deltas are inherited minus relaxed. At 16, the same cover gains 55 INV+BUF when enforcing reset
with no WNS change. At 8, the winner changes too, so the delta includes a logic change.

| Data cap | Direct reset loads, inherited / relaxed | Relaxed INV + BUF | Relaxed % | Extra INV+BUF with inherited cap | Δ WNS (ps) | Δ area (µm²) | Relaxed cover |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 2 / 372 | 2438 + 1252 | 39.86 | +203 | +5.72 | +11.28 | unshared |
| 8 | 4 / 369 | 984 + 705 | 23.42 | +10 | -13.80 | -0.93 | unshared |
| 12 | 2 / 371 | 683 + 504 | 17.69 | +48 | -0.12 | +5.96 | unshared |
| 16 | 4 / 304 | 592 + 372 | 15.52 | +55 | +0.00 | +8.65 | balance |
| 20 | 4 / 304 | 580 + 296 | 14.30 | +19 | +0.00 | +3.47 | balance |

The following fixed native cover uses `synth.covers=false` and `synth.fanout.reset_max=0`.
Keeping the base recipe separates data-cap sensitivity from the search for the fastest cover.

| Cap | Base cells | INV | BUF | INV+BUF % | WNS (ps) | Area (µm²) | Wall (s) | Peak RSS (MiB) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 9,000 | 2,397 | 1,326 | 41.37 | -27.5 | 955.0 | 12.1 | 564 |
| 8 | 6,969 | 993 | 732 | 24.75 | -28.8 | 837.8 | 13.0 | 469 |
| 12 | 6,454 | 673 | 542 | 18.83 | -21.4 | 810.4 | 14.0 | 476 |
| 16 | 6,278 | 622 | 417 | 16.55 | -25.0 | 799.7 | 12.0 | 543 |
| 20 | 6,170 | 610 | 322 | 15.11 | -8.6 | 790.7 | 14.8 | 551 |
| 8192 | 5,867 | 521 | 132 | 11.13 | -25.0 | 767.5 | 14.9 | 551 |

### Reproduction and checks

Use the setup and synthesis command at the start of this file with a fresh workdir for each case.
Omit mapper flags for USYN + native. Add `--set synth.mapper=abc` for the ABC rows.
Set `--set synth.fanout.reset_max=18` or `0` explicitly to reproduce each policy.
The main sweeps keep `synth.covers=auto`. All runs use the same lhdsuite revision, clock, IO delays,
ASAP7 library, macro memory, realized buffers and four jobs. No LEF, placement or routing was used.
These results measure mapped timing and cell counts. They cannot establish wire length or routed timing.

Optimized working tree based on `7271b16f7`, binary SHA-256
`de7031928887733ba440e241acf88ac9c82e71fc4de9650735500217cf52e1f6`.
The rebuilt default binary (`49082e4ca7b90c19a891c7e59efd5c431c2f4bc1a25d649a96845c539316f7d5`)
gave byte-identical Verilog to explicit 18 at data caps 4 and 16. Its mapped fanout audits found zero
excess and zero unresolved loads across 9,415 and 6,330 checked nets respectively.
All 35 sweep and control exports passed structural checks. Yosys SAT proved the other 34 against the
inherited native cap-16 export with matched register state, comparing outputs, next state and clocks.
This checks consistency among mapped exports. RTL equivalence is a separate question.
Local commands, hashes, netlists, timing reports, proof logs and `report.csv` are in
`tmp/fanout1/defaults_7271b16f7/`.

## Cut selection at data 12 and reset 18

**Selecting seven priority cuts removed 44 INV+BUF (3.55%) while improving the worst 5% of timed
setup endpoints.** The share fell from 18.35% to 17.76%, still above the historical 17.5% with
unbuffered reset. The new netlist uses 22 fewer INV and 22 fewer BUF, adds 21 other cells and saves
23 cells overall. The cap remains 12 and reset stays at 18. The design still misses 500 ps.

The automatic cap-12 winner was `unshared`. Fixing that recipe and retaining the default 12 priority
cuts reproduced its exported Verilog byte for byte. The table varies only the number of priority cuts
retained at each node. **Cut budget and fanout limit are separate settings.** Candidate budgets were
chosen after exploratory trials on this design. This is a measured example, not a general choice of budget.

| Cuts | INV | BUF | Total cells | Area (µm²) | WNS (ps) | TNS (ps) | Smallest slack gain among protected (ps) | Wall (s) | RSS (MiB) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 12 | 702 | 539 | 6,763 | 815.34 | -12.83 | -344.23 | baseline | 11.04 | 543 |
| **7** | **680** | **517** | **6,740** | **814.21** | **-11.24** | **-280.26** | **+0.203** | 11.10 | 539 |
| 8 | 719 | 515 | 6,755 | 814.86 | -9.30 | -190.66 | -0.441 | 11.14 | 543 |
| 10 | 706 | 530 | 6,760 | 814.95 | -7.85 | -177.44 | +0.077 | 10.95 | 542 |
| 20 | 710 | 528 | 6,755 | 814.32 | -6.79 | -92.30 | +0.994 | 11.80 | 541 |

The guard compares the worst setup check at each named endpoint after sizing, including ties at the
cutoff. Of 761 endpoints, 727 had finite setup slack. With 5% protected, all 37 improved at seven cuts.
Eight cuts improved WNS but slowed three protected endpoints, so the guard rejected it. The guard also
checks the sorted worst 37 slacks, total negative slack, area, endpoint coverage and fanout.
A separate shared-cone trial (`tmap_sharing_fanout=8`, timing window 5%) saved 50 INV+BUF and
improved the original 37 endpoints, but worsened the 37th ranked slack when other paths moved into
the set. This is why both checks matter.

**At 10% protection the baseline wins.** Seven cuts slowed 18 of 73 protected endpoints by up to
2.70 ps. None of the four alternatives passed the 10% guard. These are mapped setup results.
They do not certify every path to a given endpoint, hold timing or routing quality.
All five exports passed the same matched-state SAT comparison used above.

### Reproduce the cut trial

Use a new workdir for each invocation. The five runs took 56.03 s of synthesis in total.
The selected netlist is `$OUT/cut_trials/7/net.v` and the decision is in `selection.json`.
Use `--protect 10` to test the stricter policy. The optimized binary used here had SHA-256
`7e3da867b61ea46e8e1395530d60df80aa4507b31ed27f61b37a832a9c7ecdd0`.

```bash
python3 pass/tmap/guarded_cuts.py --workdir "$OUT/cut_trials" --protect 5 --cuts 12 7 8 10 20 -- \
  ../lhdsuite/picorv32/pyrope2/picorv32_top.prp --top picorv32_top \
  --set synth.memory=macro --set synth.liberty="$OUT/asap7.lib" --set synth.sdc="$OUT/picorv32.sdc" \
  --set synth.fanout.max=12 --set lhd.jobs=4 --set synth.covers=false --set pass.usyn.tmap_sharing_fanout=0
```
