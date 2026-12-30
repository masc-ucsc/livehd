#!/usr/bin/env python3
"""The pin times of a placed register path with one long wire, as the timer computes them by default and with the effective load."""
import math
from pathlib import Path
import subprocess
import sys
import tempfile

BINARY = Path(sys.argv[1]).resolve()
TECH = Path('tech/lhdfake2n/base').resolve()
DEF = '''VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN path ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 3840 168 ) ;
COMPONENTS 3 ;
- first FD + PLACED ( 192 0 ) N ;
- gate I32 + PLACED ( 960 0 ) N ;
- last FD + PLACED ( 2880 0 ) N ;
END COMPONENTS
PINS 1 ;
- clk + NET clk + DIRECTION INPUT + USE SIGNAL + LAYER M4 ( -50 -12 ) ( 50 12 ) + FIXED ( 50 84 ) N ;
END PINS
NETS 4 ;
- clk ( PIN clk ) ( first K ) ( last K ) ;
- near ( first Q ) ( gate A ) ;
- far ( gate Y ) ( last D ) ;
- back ( last Q ) ( first D ) ;
END NETS
END DESIGN
'''
# 1 fF at the gate, and 4 fF behind 2 kohm.
SPEF = '''*SPEF "IEEE 1481-1998"
*DESIGN "path"
*DATE "test"
*VENDOR "test"
*PROGRAM "test"
*VERSION "1"
*DESIGN_FLOW "NAME_SCOPE LOCAL" "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 KOHM
*L_UNIT 1 UH
*PORTS
clk I
*D_NET clk 0
*CONN
*P clk I
*I first:K I
*I last:K I
*CAP
1 clk 0
2 first:K 0
3 last:K 0
*RES
1 clk first:K 0
2 clk last:K 0
*END
*D_NET near 0
*CONN
*I first:Q O
*I gate:A I
*CAP
1 first:Q 0
2 gate:A 0
*RES
1 first:Q gate:A 0
*END
*D_NET back 0
*CONN
*I last:Q O
*I first:D I
*CAP
1 last:Q 0
2 first:D 0
*RES
1 last:Q first:D 0
*END
*D_NET far 0.005
*CONN
*I gate:Y O
*I last:D I
*CAP
1 gate:Y 0.001
2 last:D 0.004
*RES
1 gate:Y last:D 2
*END
'''


def main():
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        for name, text in (('path.def', DEF), ('path.spef', SPEF), ('path.sdc', 'create_clock -name clk -period 0.5 [get_ports clk]\n')):
            (root / name).write_text(text)
        command = [BINARY, '--def', root / 'path.def', '--lef', TECH / 'tech.lef', '--lef', TECH / 'cells.lef', '--liberty', TECH / 'cells.lib',
                   '--sdc', root / 'path.sdc', '--spef', root / 'path.spef']

        def run(*options):
            lines = subprocess.run([*command, *options], check=True, capture_output=True, text=True).stdout.splitlines()
            rows = [line.split('\t') for line in lines]
            assert rows[0][0] == 'W' and len(rows[0]) == 5, rows[0]
            pins = {(r[1], r[2]): r[3:] for r in rows if r[0] == 'P'}
            ends = {(r[1], r[2]): [float(x) for x in r[3:]] for r in rows if r[0] == 'E'}
            assert len(pins) == 9 and set(ends) == {('first', 'D'), ('last', 'D')}, (pins, ends)
            assert pins['', 'clk'][0] == pins['last', 'K'][0] == 'clock' and pins['gate', 'Y'][0] == 'data', pins
            # The worst arrival of the two edges, an ideal wire in front of both clock pins, and 8 ps of setup.
            assert math.isclose(ends['last', 'D'][0], 500 - 8 - max(float(pins['last', 'D'][i]) for i in (1, 5)), abs_tol=1e-3), (pins, ends)
            assert math.isclose(float(rows[0][1]), min(setup for setup, _ in ends.values()), abs_tol=1e-3), rows
            return pins

        total, effective = run(), run('--driver-load', 'effective')
        for pins in (total, effective):
            wire, _, driver, cell, load = pins['last', 'D'][9:]
            assert (driver, cell) == ('0', 'FD') and math.isclose(float(wire), 2 * 4.5, rel_tol=1e-4) and math.isclose(float(load), 5.5, rel_tol=1e-4), pins
        assert total['gate', 'A'] == effective['gate', 'A']
        for edge in (1, 5):
            assert float(effective['gate', 'Y'][edge]) < float(total['gate', 'Y'][edge]) - 1, (total['gate', 'Y'], effective['gate', 'Y'])
        wrong = subprocess.run([*command, '--driver-load', 'some'], capture_output=True, text=True)
        assert wrong.returncode == 1 and '--driver-load expects total or effective' in wrong.stderr, wrong


main()
