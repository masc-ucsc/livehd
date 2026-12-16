#!/usr/bin/env python3
"""Check three-wire screening in a family of simplified dielectric stacks.

Optional study, run with NumPy and SciPy. See rcpred_rocket.md for the
calibration targets and assumptions. All dimensions are nm, all C in fF.
"""
import argparse
from pathlib import Path


def write_patterns(folder):
    """Write paired reflection and order checks at 4000 DBU/µm."""
    folder.mkdir(parents=True, exist_ok=True)
    for upper in (3, 4):
        for reflected in (False, True):
            for reverse in (False, True):
                bottom = [("a", 2, 43200), ("b", 2, 43344)]
                wires = bottom[::-1] if reverse else bottom
                wires.append(("top", upper, 43344 if reflected else 43200))
                path = folder / f"m{upper}_reflect{int(reflected)}_reverse{int(reverse)}.def"
                with path.open("w") as f:
                    print('VERSION 5.8 ;\nDIVIDERCHAR "/" ;\nBUSBITCHARS "[]" ;\nDESIGN probe ;', file=f)
                    print("UNITS DISTANCE MICRONS 4000 ;\nDIEAREA ( 0 0 ) ( 86400 86544 ) ;", file=f)
                    print("TRACKS Y 0 DO 610 STEP 144 LAYER M2 ;", file=f)
                    print("TRACKS X 0 DO 610 STEP 144 LAYER M3 ;", file=f)
                    print(f"TRACKS Y 0 DO 450 STEP {144 if upper == 4 else 192} LAYER M4 ;", file=f)
                    print("COMPONENTS 0 ;\nEND COMPONENTS\nPINS 6 ;", file=f)
                    for name, layer, y in wires:
                        for i, (direction, x) in enumerate((("INPUT", 4000), ("OUTPUT", 44000))):
                            print(f"- {name}{i} + NET {name} + DIRECTION {direction} + USE SIGNAL + LAYER M{layer} "
                                  f"( -36 -36 ) ( 36 36 ) + PLACED ( {x} {y} ) N ;", file=f)
                    print("END PINS\nNETS 3 ;", file=f)
                    for name, layer, y in wires:
                        print(f"- {name} ( PIN {name}0 ) ( PIN {name}1 ) + ROUTED M{layer} "
                              f"( 4000 {y} 0 ) ( 44000 {y} 0 ) ;", file=f)
                    print("END NETS\nEND DESIGN", file=f)


def capacitance(rectangles, dielectric, panels):
    """Maxwell matrix for long rectangular conductors over a ground plane."""
    points, lengths, directions = [], [], []
    for x, y, width, height in rectangles:
        left, right = x - width / 2, x + width / 2
        corners = np.array([left + 1j*y, right + 1j*y, right + 1j*(y+height), left + 1j*(y+height)])
        for a, b in zip(corners, np.roll(corners, -1)):
            step = (b - a) / panels
            points.extend(a + step * (0.5 + np.arange(panels)))
            lengths.extend([abs(step)] * panels)
            directions.extend([step / abs(step)] * panels)
    z = np.array(points)
    u = np.array(directions)
    half = np.array(lengths) / 2

    def integral(v):
        # Integrate log(distance) along each charged boundary element.
        # This primitive also handles the self term at the panel midpoint.
        def primitive(x, y):
            return x * (np.log(np.hypot(x, y)) - 1) + y * np.arctan2(x, y)
        return (primitive(v.real + half, np.abs(v.imag)) - primitive(v.real - half, np.abs(v.imag))) / (2 * half)

    # Image charges below y=0 impose a grounded plane. Solve one unit
    # voltage excitation per conductor, then sum each conductor's charges.
    potential = integral((z[:, None] - z.conj()) * u) - integral((z[:, None] - z) * u.conj())
    basis = np.repeat(np.eye(len(rectangles)), panels * 4, axis=0)
    scale = 2 * np.pi * 8.8541878128e-12 * dielectric * 10e-6 * 1e15
    return scale * (basis.T @ np.linalg.solve(potential, basis))


def check(thickness, panels):
    def wires(height):
        return (0, height, 18, thickness), (36, height, 18, thickness)

    def residual(parameters):
        height, dielectric = parameters
        a, b = wires(height)
        single = capacitance([a], dielectric, panels)
        pair = capacitance([a, b], dielectric, panels)
        return [single[0, 0] / .62632 - 1, -pair[0, 1] / .961991 - 1]

    fit = least_squares(residual, [85, 3], bounds=([2, 1], [500, 10]))
    assert fit.success and max(abs(fit.fun)) < 1e-6
    height, dielectric = fit.x
    a, b = wires(height)

    def upper(gap, x=0):
        return (x, height + thickness + gap, 18, thickness)

    gap = brentq(lambda g: -capacitance([a, upper(g)], dielectric, panels)[0, 1] - .58, 1, 1000)
    offset = -capacitance([b, upper(gap)], dielectric, panels)[0, 1]
    triple = capacitance([a, b, upper(gap)], dielectric, panels)
    reflected = capacitance([a, b, upper(gap, 36)], dielectric, panels)[[1, 0, 2]][:, [1, 0, 2]]
    np.testing.assert_allclose(triple, reflected, atol=1e-9)
    np.testing.assert_allclose(triple, triple.T, atol=2e-5)
    assert np.all(triple.sum(axis=1) > 0) and np.linalg.eigvalsh(triple).min() > 0
    aligned, adjacent = -triple[0, 2], -triple[1, 2]
    print(f"{thickness:3} {panels:2} {height:7.2f} {dielectric:5.3f} {gap:6.2f} "
          f"{aligned:.5f} {adjacent:.5f} {aligned/.58:.4f} {adjacent/offset:.4f}")
    return aligned, adjacent


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write-defs", type=Path, help="only generate mirrored DEF layouts")
    args = parser.parse_args()
    if args.write_defs:
        write_patterns(args.write_defs)
        raise SystemExit

    import numpy as np
    from scipy.optimize import brentq, least_squares

    print("thickness panels height eps_r gap aligned offset aligned_ratio offset_ratio")
    for t in (18, 36, 54, 72, 104):
        np.testing.assert_allclose(check(t, 12), check(t, 24), rtol=.002)
