# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
import csv
import http.client
import json
import pathlib
import re
import socket
import subprocess
import sys
import tempfile
import time
import unittest

import rf_shared_tracks

ROUTER = pathlib.Path(sys.argv.pop(1)).resolve()
CHUNKS = pathlib.Path(sys.argv.pop(1)).resolve()
FEEDBACK = pathlib.Path(sys.argv.pop(1)).resolve()
TECH = 'VERSION 5.8 ;\nBUSBITCHARS "[]" ;\nDIVIDERCHAR "/" ;\n'
TECH += "UNITS DATABASE MICRONS 1000 ; END UNITS\nSITE core CLASS CORE ; SIZE 0.054 BY 0.270 ; END core\n"
# Routing and cut layers in the fixture carry their own spacing and enclosure rules.
RULES = {
    2: ("0.018", "0.036", " AREA 0.000666 ; MINSIZE 0.037 0.018 ;\n"
        ' PROPERTY LEF58_SPACING "SPACING 0.018 ENDOFLINE 0.025 WITHIN 0.02 ENDTOEND 0.031 PARALLELEDGE 0.025 WITHIN 0.02 ;" ;\n'
        ' PROPERTY LEF58_EOLKEEPOUT "EOLKEEPOUT 0.025 EXTENSION 0.0 0.0125 0.031 CORNERONLY ;" ;\n'
        ' PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER WIDTH 0.0 SPACING 0.02 ;" ;\n'),
    4: ("0.024", "0.048", " AREA 0.002 ;\n"
        ' PROPERTY LEF58_SPACING "SPACING 0.024 ENDOFLINE 0.025 WITHIN 0.04 ENDTOEND 0.04 ;" ;\n'
        ' PROPERTY LEF58_EOLKEEPOUT "EOLKEEPOUT 0.025 EXTENSION 0.048 0.02425 0.048 CORNERONLY ;" ;\n'
        ' PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER CORNERONLY 0.048 WIDTH 0.0 SPACING 0.04 ;" ;\n'
        " SPACINGTABLE PARALLELRUNLENGTH 0.0 WIDTH 0.0 0.024 WIDTH 0.025 0.072 ;\n"),
    6: ("0.032", "0.064", " AREA 0.0021875 ;\n"
        ' PROPERTY LEF58_SPACING "SPACING 0.032 ENDOFLINE 0.0375 WITHIN 0.04 ENDTOEND 0.04 ;" ;\n'
        ' PROPERTY LEF58_EOLKEEPOUT "EOLKEEPOUT 0.05 EXTENSION 0.048 0.03225 0.048 CORNERONLY ;" ;\n'
        ' PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER CORNERONLY 0.048 WIDTH 0.0 SPACING 0.04 ;" ;\n'
        " SPACINGTABLE PARALLELRUNLENGTH 0.0 WIDTH 0.0 0.032 WIDTH 0.033 0.072 ;\n"),
}
# name: half sizes of the lower pad, the cut and the upper pad, and the cut spacing
VIAS = {
    "VIA12": ((9, 11), (9, 9), (14, 9), "0.018"),
    "VIA23": ((14, 9), (9, 9), (9, 14), "0.018"),
    "VIA34": ((9, 17), (9, 12), (20, 12), "0.034"),
    "VIA45": ((23, 12), (12, 12), (12, 23), "0.034"),
    "VIA56": ((12, 27), (12, 16), (23, 16), "0.034"),
    "VIA67": ((27, 16), (16, 16), (16, 27), "0.034"),
}
TRACKS = []
for number in range(1, 8):
    horizontal = number % 2 == 0
    direction = "HORIZONTAL" if horizontal else "VERTICAL"
    width, pitch, rules = RULES.get(number - number % 2, ("0.018", "0.036", ""))
    TECH += (f"LAYER M{number}\n TYPE ROUTING ; DIRECTION {direction} ; PITCH {pitch} ; WIDTH {width} ; SPACING {width} ;\n"
             f"{rules}END M{number}\n")
    if number < 7:
        TECH += f"LAYER V{number}\n TYPE CUT ; SPACING {VIAS[f'VIA{number}{number + 1}'][3]} ;\nEND V{number}\n"
    step = round(float(pitch) * 1000)
    TRACKS.append(f"TRACKS {'Y' if horizontal else 'X'} {step // 2 if step == 36 else 6 if step == 48 else 22} "
                  f"DO {720 // step} STEP {step} LAYER M{number} ;")
for name, (lower, cut, upper, _) in VIAS.items():
    k = int(name[3])

    def rect(half):
        return f"RECT {-half[0] / 1000} {-half[1] / 1000} {half[0] / 1000} {half[1] / 1000} ;"

    TECH += (f"VIA {name} DEFAULT\n LAYER M{k} ; {rect(lower)}\n LAYER V{k} ; {rect(cut)}\n"
             f" LAYER M{k + 1} ; {rect(upper)}\nEND {name}\n")
TECH += "END LIBRARY\n"
CELLS = """VERSION 5.8 ;
MACRO BUF
 CLASS CORE ; ORIGIN 0 0 ; SIZE 0.054 BY 0.270 ; SYMMETRY X ;
 PIN A
  DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.009 0.001 0.045 0.055 ; END
 END A
 PIN Z
  DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 0.009 0.105 0.045 0.155 ; END
 END Z
END BUF
END LIBRARY
"""


class RouteTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = pathlib.Path(tmp.name)
        (self.root / "tech.lef").write_text(TECH)
        (self.root / "cells.lef").write_text(CELLS)

    def frame(self, components=(), nets=(), pins=(), tracks=TRACKS, sites=10):
        def section(name, records):
            return f"{name} {len(records)} ;\n" + "\n".join(records) + f"\nEND {name}\n"

        return ("VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN tiny ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 720 720 ) ;\n"
                f"ROW row core 0 270 N DO {sites} BY 1 STEP 54 0 ;\n" + "\n".join(tracks) + "\n"
                + section("COMPONENTS", components) + section("PINS", pins)
                + section("NETS", nets) + "END DESIGN\n")

    def run_router(self, frame, *opts, output="out.def", success=True):
        (self.root / "in.def").write_text(frame)
        run = subprocess.run([ROUTER, "--set", "lhd.role=route_worker", *opts, "in.def", output, "tech.lef", "cells.lef"],
                             cwd=self.root, capture_output=True, text=True, timeout=10)
        if success:
            self.assertEqual(run.returncode, 0, run.stderr)
            return json.loads(run.stdout)
        self.assertGreater(run.returncode, 0, run.stderr)
        return run.stderr

    def test_wired_endpoint_and_clock_driver_keep_sites(self):
        for clock in (False, True):
            with self.subTest(clock=clock):
                cells = ["- other BUF + PLACED ( 100 270 ) N ;",
                         "- anchor BUF + PLACED ( 108 270 ) N ;",
                         "- sink BUF + FIXED ( 270 270 ) N ;"]
                wire = "+ USE CLOCK" if clock else "+ FIXED M2 ( 126 414 ) ( 306 * )"
                frame = self.frame(cells, [f"- n ( anchor Z ) ( sink A ) {wire} ;"])
                self.run_router(frame, "--prelegal", "--limit", "0")
                out = (self.root / "out.def").read_text()
                self.assertIn("anchor BUF + PLACED ( 108 270 ) N", out)
                self.assertIn("other BUF + PLACED ( 54 270 ) N", out)

    def test_clock_list_and_off_row_driver(self):
        (self.root / "clock.txt").write_text("clock\n")
        frame = self.frame(["- buf BUF + PLACED ( 109 272 ) N ;", "- sink BUF + FIXED ( 270 270 ) N ;"],
                           ["- clock ( buf Z ) ( sink A ) ;"])
        stats = self.run_router(frame, "--clock-nets", "clock.txt", "--prelegal", "--limit", "0", "--verify")
        self.assertEqual(stats["verify_cell_off_site"], 0)
        self.assertEqual(stats["cells_settled_up_front"], 1)
        (self.root / "clock.txt").write_text("buf/Z\n")  # an endpoint names the same net whatever the net is called
        stats = self.run_router(frame, "--clock-nets", "clock.txt", "--prelegal", "--limit", "0", "--verify")
        self.assertEqual(stats["cells_settled_up_front"], 1)
        (self.root / "clock.txt").write_text("stale_name\n")
        self.assertIn("stale_name", self.run_router(frame, "--clock-nets", "clock.txt", success=False))

    def test_congestion_gcell_follows_row_height_and_small_flop_footprint(self):
        def clocked(name, width, height, clock=True):
            return (f"MACRO {name}\n CLASS CORE ; SITE core ; SIZE {width} BY {height} ;\n"
                    f" PIN trig DIRECTION INPUT ; USE {'CLOCK' if clock else 'SIGNAL'} ; END trig\n"
                    " PIN i DIRECTION INPUT ; END i\n PIN o DIRECTION OUTPUT ; END o\n"
                    f"END {name}\n")

        masters = (clocked("compact", "0.216", "0.270") + clocked("square", "0.432", "0.270")
                   + clocked("tall", "0.648", "0.540") + clocked("triple", "0.648", "0.810")
                   + clocked("plain", "0.324", "0.270", clock=False))
        frame = self.frame().replace("( 720 720 )", "( 2160 2160 )")
        stats = self.run_router(frame)
        self.assertEqual((stats["gcell_width_dbu"], stats["gcell_height_dbu"]), (1080, 1080))
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", masters + "END LIBRARY"))
        for name, width, height, total in [(None, 612, 270, 8), ("square", 1080, 270, 8), ("tall", 1296, 540, 4),
                                           ("triple", 1296, 810, 2)]:
            with self.subTest(master=name):
                design = (frame.replace("COMPONENTS 0 ;", f"COMPONENTS 1 ;\n- u {name} + FIXED ( 0 270 ) N ;")
                          if name else frame)
                stats = self.run_router(design)
                w, h = stats["gcell_width_dbu"], stats["gcell_height_dbu"]
                self.assertEqual((w, h, stats["gcell_flop_height_dbu"]), (width, 1080, height))
                self.assertEqual((w // stats["gcell_flop_width_dbu"]) * (h // height), total)

        # Liberty identifies the unmarked clock and distinguishes a latch from a single-bit ff.
        (self.root / "cells.lib").write_text('library (t) { cell (plain) { ff (q, qn) { clocked_on : "trig"; } }'
                                             ' cell (compact) { latch (q, qn) { enable : "trig"; } } }')
        stats = self.run_router(frame, "--liberty", "cells.lib")
        self.assertEqual((stats["gcell_flop_width_dbu"], stats["gcell_width_dbu"]), (324, 936))

        # Change only the vertical DEF pitch. The width snaps to it and the four-row height stays fixed.
        sparse_tracks = frame.replace("STEP 36 LAYER M3", "STEP 72 LAYER M3")
        stats = self.run_router(sparse_tracks)
        self.assertEqual((stats["gcell_width_dbu"], stats["gcell_height_dbu"]), (576, 1080))

        # A two-row placement site declares its constituent single rows in LEF.
        (self.root / "tech.lef").write_text(TECH.replace(
            "END core", "END core\nSITE pair CLASS CORE ; SIZE 0.054 BY 0.540 ; ROWPATTERN core N core FS ; END pair"))
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", clocked("tall", "0.648", "0.540") + "END LIBRARY"))
        stats = self.run_router(frame.replace("ROW row core", "ROW row pair"))
        self.assertEqual((stats["gcell_width_dbu"], stats["gcell_height_dbu"], stats["gcell_flop_height_dbu"]), (1296, 1080, 540))

    def test_prelegal_sink_overlaps_fixed_cell(self):
        cells = ["- buf BUF + FIXED ( 270 270 ) N ;", "- immovable BUF + FIXED ( 54 270 ) N ;",
                 "- sink BUF + PLACED ( 54 270 ) N ;"]
        frame = self.frame(cells, ["- clk ( buf Z ) ( sink A ) + USE CLOCK ;"])
        stats = self.run_router(frame, "--prelegal", "--limit", "0", "--verify")
        self.assertEqual(stats["verify_cell_overlap"], 0)
        self.assertEqual(stats["cells_settled_up_front"], 1)

    def test_off_row_cell_has_nearest_site(self):
        frame = self.frame(["- buf BUF + PLACED ( 55 1000 ) N ;"])
        stats = self.run_router(frame, "--prelegal", "--verify")
        self.assertEqual(stats["verify_cell_off_site"], 0)
        self.assertEqual(stats["plan_cells_left_out"], 0)

    # ---- rows and exclusions: the final footprint is checked against the original rows and blockages ----
    def placed(self, name):
        found = re.search(rf"- {name} \S+ \+ PLACED \( (\d+) (\d+) \)", (self.root / "out.def").read_text())
        return int(found[1]), int(found[2])

    def test_unsupported_blockage_is_refused(self):
        frame = self.frame().replace("NETS 0", "BLOCKAGES 1 ;\n- LAYER M2 + SPACING 100 RECT ( 0 0 ) ( 54 54 ) ;\nEND BLOCKAGES\nNETS 0")
        self.assertIn("BLOCKAGES", self.run_router(frame, success=False))

    def test_routing_blockage_enters_occupancy(self):
        frame = self.frame().replace("NETS 0", "BLOCKAGES 1 ;\n- LAYER M2 RECT ( 0 0 ) ( 54 54 ) ;\nEND BLOCKAGES\nNETS 0")
        self.assertEqual(self.run_router(frame)["routing_blockage_rects"], 1)

    def test_gap_between_subrows_is_not_a_site(self):
        frame = self.frame(["- c BUF + PLACED ( 108 270 ) N ;"], sites=2)
        frame = frame.replace("TRACKS X 18", "ROW more core 216 270 N DO 2 BY 1 STEP 54 0 ;\nTRACKS X 18", 1)
        stats = self.run_router(frame, "--prelegal", "--verify")
        self.assertEqual(stats["row_stretches_closed_by_split_rows"], 1)
        self.assertEqual((stats["verify_cell_off_site"], stats["verify_cell_overlap"]), (0, 0))
        self.assertIn(self.placed("c"), ((54, 270), (216, 270)))

    def test_placement_blockage_closes_sites(self):
        frame = self.frame(["- c BUF + PLACED ( 108 270 ) N ;"])
        frame = frame.replace("NETS 0", "BLOCKAGES 1 ;\n- PLACEMENT RECT ( 108 270 ) ( 216 540 ) ;\nEND BLOCKAGES\nNETS 0")
        stats = self.run_router(frame, "--prelegal", "--verify")
        self.assertEqual(stats["row_stretches_closed_by_blockages"], 1)
        self.assertEqual((stats["verify_cell_off_site"], stats["verify_cell_overlap"]), (0, 0))
        self.assertIn(self.placed("c"), ((54, 270), (216, 270)))
        # the same pose taken as legal is caught by the check
        self.assertEqual(self.run_router(frame, "--verify")["verify_cell_overlap"], 1)

    def test_macro_spanning_two_rows(self):
        (self.root / "cells.lef").write_text(CELLS.replace(
            "END LIBRARY", "MACRO BLK\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.108 BY 0.540 ;\nEND BLK\nEND LIBRARY"))
        frame = self.frame(["- big BLK + FIXED ( 108 270 ) N ;", "- c BUF + PLACED ( 108 540 ) FS ;"])
        frame = frame.replace("TRACKS X 18", "ROW upper core 0 540 FS DO 10 BY 1 STEP 54 0 ;\nTRACKS X 18", 1)
        stats = self.run_router(frame, "--prelegal", "--verify")
        self.assertEqual(stats["row_stretches_closed_by_macros"], 2)  # its own row and the one above
        self.assertEqual((stats["verify_cell_off_site"], stats["verify_cell_overlap"]), (0, 0))
        self.assertIn(self.placed("c"), ((54, 540), (216, 540)))

    def test_clock_sink_settles_across_a_tap(self):
        cells = ["- l0 BUF + FIXED ( 0 270 ) N ;", "- l1 BUF + FIXED ( 54 270 ) N ;", "- tap BUF + FIXED ( 108 270 ) N ;",
                 "- buf BUF + FIXED ( 378 270 ) N ;", "- sink BUF + PLACED ( 108 270 ) N ;"]
        frame = self.frame(cells, ["- clk ( buf Z ) ( sink A ) + USE CLOCK ;"])
        stats = self.run_router(frame, "--prelegal", "--limit", "0", "--verify")
        self.assertEqual((stats["verify_cell_off_site"], stats["verify_cell_overlap"]), (0, 0))
        self.assertEqual(self.placed("sink"), (162, 270))

    def test_rotated_placed_macro_stays_at_its_pose(self):
        block = "MACRO BLK\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.324 BY 0.054 ;\nEND BLK\nEND LIBRARY"
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block))
        cells = ["- block BLK + PLACED ( 216 270 ) E ;", "- beside BUF + FIXED ( 324 270 ) N ;",
                 "- overlap BUF + PLACED ( 216 540 ) N ;"]
        frame = self.frame(cells).replace("TRACKS X 18", "ROW upper core 0 540 N DO 10 BY 1 STEP 54 0 ;\nTRACKS X 18", 1)
        stats = self.run_router(frame, "--prelegal", "--verify")
        self.assertEqual(stats["verify_cell_overlap"], 0)
        self.assertEqual(self.placed("block"), (216, 270))
        self.assertNotEqual(self.placed("overlap"), (216, 540))

    def test_no_available_row(self):
        cells = ["- fixed BUF + FIXED ( 0 270 ) N ;", "- extra BUF + PLACED ( 0 270 ) N ;"]
        stats = self.run_router(self.frame(cells, sites=1), "--prelegal")
        self.assertEqual(stats["cells_without_site"], 1)
        self.assertEqual(stats["plan_cells_left_out"], 1)

    def test_nested_conductors(self):
        nets = [f"- {name} + ROUTED M2 ( {lo} 54 0 ) ( {hi} * 0 ) ;"
                for name, lo, hi in (("long", 90, 630), ("a", 144, 198), ("b", 360, 414))]
        stats = self.run_router(self.frame(nets=nets), "--verify")
        self.assertEqual(stats["verify_short"], 2)
        # Existing metal still gets checked below and above a range applied to new signal wires.
        for layer in ("M2", "M6"):
            old_metal = [net.replace("M2", layer) for net in nets]
            if layer == "M6":
                old_metal = [net.replace("54 0", "22 0") for net in old_metal]
            constrained = self.run_router(self.frame(nets=old_metal), "--layers", "M3:M4", "--verify")
            self.assertEqual(constrained["verify_short"], 2)

    def test_missing_tracks(self):
        msg = self.run_router(self.frame(tracks=[t for t in TRACKS if " M3 " not in t]), success=False)
        self.assertIn("M3", msg)

    def test_named_signal_range_above_pin_access(self):
        names = dict(zip((f"M{i}" for i in range(1, 8)), ("contact", "escape", "vertical", "horizontal", "through", "bus", "top")))
        def rename(text):
            return re.sub(r"\bM[1-7]\b", lambda m: names[m[0]], text)
        extra = "LAYER buried TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.036 ; WIDTH 0.018 ; END buried\n"
        (self.root / "tech.lef").write_text(rename(TECH).replace("LAYER contact\n", extra + "LAYER contact\n", 1))
        (self.root / "cells.lef").write_text(rename(CELLS))
        frame = rename(self.two_cells())
        stats = self.run_router(frame, "--layers", "vertical:horizontal", "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertFalse({k: v for k, v in stats.items() if k.startswith("verify_") and v})
        out = (self.root / "out.def").read_text().split("NETS 1 ;")[-1]
        self.assertIn("horizontal (", out)
        self.assertIn("VIA12", out)
        self.assertNotRegex(out, r"(?:ROUTED|NEW) (?:buried|through|bus|top) ")
        # Escape metal can enclose a via pair at either pin. It cannot bridge the 216 DBU between cells.
        for lo, hi in re.findall(r"escape \( (\d+) \d+ 0 \) \( (\d+) \* 0 \)", out):
            self.assertLessEqual(abs(int(hi) - int(lo)), 40, out)

    def test_whitespace_and_comments_preserve_routes(self):
        pins = [f"- p{i} + NET sig + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) "
                f"+ FIXED ( {x} 54 ) N ;" for i, x in enumerate((90, 306))]
        frame = self.frame(nets=["-\tsig ( PIN p0 ) ( PIN p1 ) ;"], pins=pins)
        frame = frame.replace("NETS 1 ;", "NETS\t1 ; # example: - sig ;")
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        out = (self.root / "out.def").read_text()
        self.assertRegex(out, r"\( PIN p1 \)\s+\+ ROUTED M2")
        self.assertIn("# example: - sig ;", out)

    def test_merged_track_retains_terminal_contact(self):
        pins = [f"- p{i} + NET sig + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) "
                f"+ FIXED ( {x} 54 ) N ;" for i, x in enumerate((90, 198, 306))]
        frame = self.frame(nets=["- sig ( PIN p0 ) ( PIN p1 ) ( PIN p2 ) ;"], pins=pins)
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual(stats["verify_open_nets"], 0)
        self.assertEqual(stats["wl_M2"], 256)
        out = (self.root / "out.def").read_text()
        contacts = re.findall(r"\( (\d+) \* 0 \)\n\s+NEW M2 \( \1 54 0 \)", out)
        self.assertTrue(any(178 <= int(x) <= 218 for x in contacts), out)

    def test_dbu_and_output_errors(self):
        # At 2000 units per micron the frame's tracks are half as far apart as the LEF's wires need.
        self.assertIn("tracks of M2", self.run_router(self.frame().replace("MICRONS 1000", "MICRONS 2000"), success=False))
        self.assertTrue(self.run_router(self.frame(), output="missing/out.def", success=False))

    # ---- verification: every finding carries its net and its geometry ----
    def test_branches_share_one_via(self):
        self.with_vias()
        pins = [f"- p{i} + NET n + DIRECTION INOUT + LAYER M{layer} ( -19 -9 ) ( 19 9 ) "
                f"+ FIXED ( {x} {y} ) N ;" for i, (x, y, layer) in enumerate(((234, 126, 2), (558, 18, 3)))]
        frame = self.frame(["- b BUF + FIXED ( 540 0 ) N ;"], ["- n ( b A ) ( PIN p0 ) ( PIN p1 ) ;"], pins, sites=13)
        stats = self.run_router(frame.replace("core 0 270 N", "core 0 0 N"), "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})

    def test_m1_access_at_pin_edge_avoids_a_blocked_cut(self):
        self.with_vias()
        cells = CELLS.replace("RECT 0.009 0.105 0.045 0.155", "RECT 0.009 0.105 0.043 0.155")
        (self.root / "cells.lef").write_text(cells)
        frame = self.two_cells().replace("NETS 1", "BLOCKAGES 1 ;\n- LAYER V1 RECT ( 82 398 ) ( 107 423 ) ;\nEND BLOCKAGES\nNETS 1")
        stats = self.run_router(frame, "--verify")
        self.assertEqual((stats["nets_routed"], stats["pin_access_retries"]), (1, 1))
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})

        # The blocked net exhausts its retry allowance before the longer net gets its first turn.
        pins = [f"- p{i} + NET later + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) + FIXED ( {x} 54 ) N ;"
                for i, x in enumerate((90, 666))]
        frame = frame.replace("PINS 0 ;", "PINS 2 ;\n" + "\n".join(pins))
        frame = frame.replace("NETS 1 ;", "NETS 2 ;\n- later ( PIN p0 ) ( PIN p1 ) ;")
        stats = self.run_router(frame, "--recovery-only", "--final-passes", "1", "--repair-retries", "0.01", "--report", "nets.tsv")
        self.assertEqual(stats["repair_retries"], 0)
        self.assertEqual(stats["nets_stopped_by_repair_budget"], 1)
        self.assertRegex((self.root / "nets.tsv").read_text(), r"(?m)^later\t2\t\d+\trouted\t")

    def test_mirrored_cell_settles_on_a_compatible_row(self):
        (self.root / "cells.lef").write_text(CELLS.replace("SYMMETRY X ;", "SYMMETRY Y ;"))
        frame = self.frame(["- hold BUF + FIXED ( 0 270 ) N ;", "- move BUF + PLACED ( 0 270 ) FN ;"], sites=1)
        frame = frame.replace("720 720", "720 1200").replace("ROW row", "ROW r2 core 0 540 FS DO 1 BY 1 STEP 54 0 ;\n"
                              "ROW r3 core 0 810 N DO 1 BY 1 STEP 54 0 ;\nROW row")
        stats = self.run_router(frame, "--prelegal", "--limit", "0", "--verify")
        self.assertIn("- move BUF + PLACED ( 0 810 ) FN", (self.root / "out.def").read_text())
        self.assertEqual(stats["verify_cell_off_site"], 0)
        illegal = frame.replace("( 0 270 ) FN", "( 0 540 ) S")
        self.assertEqual(self.run_router(illegal, "--limit", "0", "--verify")["verify_cell_off_site"], 1)

    def test_floating_cells_keep_room_for_their_pins(self):
        # Two one-site cells with two signal pins each, dropped on the same spot. At 0.8 pins per site a cell needs three
        # sites of row, so the second settles three sites from the first; without the option it takes the next site.
        cells = ["- a BUF + PLACED ( 216 270 ) N ;", "- b BUF + PLACED ( 230 270 ) N ;"]
        frame = self.frame(cells, ["- n ( a Z ) ( b A ) ;"])
        for options, gap, roomy in ([], 54, 0), (["--pin-footprint-per-site", "0.8"], 162, 2), (["--pin-footprint-per-site", "0.05"], 54, 0), (["--pin-footprint-per-site", "1e-100"], 54, 0):
            stats = self.run_router(frame, "--prelegal", "--limit", "0", *options)
            out = (self.root / "out.def").read_text()
            xs = sorted(int(x) for x in re.findall(r"- [ab] BUF \+ PLACED \( (\d+) 270 \)", out))
            self.assertEqual((xs[1] - xs[0], stats.get("pin_footprint_cells", 0)), (gap, roomy), options)
        self.assertEqual(stats["pin_footprint_given_up"], 1)  # a ten-site row cannot give each cell its eight extra sites

    def test_spread_moves_the_wishes_of_a_cloud_apart(self):
        # Forty cells overlapping within 300 nm, in a frame four tiles wide. The plan alone packs them around that
        # spot; with the spread their wished places move apart and into the next tiles first, so they settle over more
        # rows and a larger area.
        tracks = [line.replace("DO 20", "DO 130") for line in TRACKS]
        cells = [f"- c{i} BUF + PLACED ( {400 + 7 * i} {270 * (1 + i % 2)} ) N ;" for i in range(40)]
        frame = self.frame(cells, ["- n ( c0 Z ) ( c1 A ) ;"], tracks=tracks, sites=80)
        frame = frame.replace("DIEAREA ( 0 0 ) ( 720 720 )", "DIEAREA ( 0 0 ) ( 4608 2304 )")
        frame = frame.replace("ROW row core 0 270 N DO 80 BY 1 STEP 54 0 ;", "\n".join(
            f"ROW r{k} core 0 {270 * (k + 1)} {'N' if k % 2 == 0 else 'FS'} DO 80 BY 1 STEP 54 0 ;" for k in range(4)))
        extent = {}
        for name, options in ("plain", []), ("spread", ["--spread", "0.3"]):
            stats = self.run_router(frame, "--prelegal", "--limit", "0", *options)
            at = re.findall(r"- c\d+ BUF \+ PLACED \( (\d+) (\d+) \)", (self.root / "out.def").read_text())
            self.assertEqual(len(at), 40)
            placed = re.findall(r"- c(\d+) BUF \+ PLACED \( (\d+) (\d+) \)", (self.root / "out.def").read_text())
            distances = [abs(int(x) - (400 + 7 * int(i))) + abs(int(y) - 270 * (1 + int(i) % 2)) for i, x, y in placed]
            self.assertEqual(stats["settle_disp_nm"], sum(distances))
            self.assertEqual(stats["settle_disp_max_nm"], max(distances))
            xs = [int(x) for x, _ in at]
            extent[name] = (max(xs) - min(xs) + 54) * len({y for _, y in at})  # sites of row the cells spread over
        self.assertNotIn("spread_rounds", self.run_router(frame, "--prelegal", "--limit", "0"))
        self.assertGreater(stats["spread_over_permille_start"], 300)
        self.assertLess(stats["spread_over_permille_end"], stats["spread_over_permille_start"] // 2)
        self.assertGreater(stats["spread_mean_shift_nm"], 0)
        self.assertGreater(extent["spread"], extent["plain"], extent)

    def test_macro_edge_pin_is_reached_through_a_stub(self):
        # The pin is an off-track M3 bar at the bottom edge, under a blockage that covers the macro on M1 to M3.
        self.with_vias()
        block = ("MACRO BLK\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.216 BY 0.150 ;\n PIN P\n  DIRECTION INPUT ; PORT LAYER M3 ; "
                 "RECT 0.100 0.000 0.118 0.054 ; END\n END P\n OBS\n"
                 + "".join(f"  LAYER M{k} ; RECT 0 0 0.216 0.150 ;\n" for k in (1, 2, 3)) + " END\nEND BLK\nEND LIBRARY")
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block))
        frame = self.frame(["- big BLK + FIXED ( 306 536 ) N ;", "- a BUF + FIXED ( 108 270 ) N ;"], ["- n ( a Z ) ( big P ) ;"])
        stats = self.run_router(frame, "--verify-report", "found.tsv")
        self.assertEqual((stats["nets_routed"], stats["edge_pin_stubs"], stats["edge_pin_stub_wires"]), (1, 1, 1))
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})
        self.assertRegex((self.root / "out.def").read_text(), r"M3 \( 415 336 0 \) \( \* 590 0 \)")

        # With the long extension blocked, the first crossing track below the pin is still accessible.
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block.replace("0.118 0.054", "0.118 0.018")))
        frame = frame.replace("( 306 536 )", "( 306 538 )")
        frame = frame.replace("NETS 1", "BLOCKAGES 1 ;\n- LAYER M3 RECT ( 405 395 ) ( 425 425 ) ;\nEND BLOCKAGES\nNETS 1")
        stats = self.run_router(frame, "--verify-report", "found.tsv")
        self.assertEqual((stats["nets_routed"], stats["edge_pin_stub_wires"]), (1, 1))
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})
        self.assertRegex((self.root / "out.def").read_text(), r"M3 \( 415 502 0 \) \( \* 556 0 \)")

    def test_macro_pin_and_short_extension_cover_via(self):
        self.with_vias()
        block = ("MACRO SRAM\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.216 BY 0.270 ;\n"
                 " PIN P\n DIRECTION INPUT ; PORT LAYER M4 ; RECT 0 0.060 0.072 0.084 ; END\n END P\n"
                 " OBS\n LAYER M3 ; RECT 0 0 0.216 0.270 ;\n LAYER M4 ; RECT 0 0 0.216 0.270 ;\n END\nEND SRAM\n")
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block + "END LIBRARY"))
        frame = self.frame(["- ram SRAM + FIXED ( 279 270 ) N ;", "- a BUF + FIXED ( 108 270 ) N ;"],
                           ["- n ( a Z ) ( ram P ) ;"])
        # Only the part of the via enclosure beyond the pin needs new M4.
        frame = frame.replace("NETS 1", "BLOCKAGES 1 ;\n- LAYER M4 RECT ( 55 282 ) ( 173 306 ) ;\nEND BLOCKAGES\nNETS 1")
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual(stats["edge_pin_stub_wires"], 1)
        self.assertFalse({k: v for k, v in stats.items() if k.startswith("verify_") and v})
        self.assertIn("M4 ( 267 342 0 ) ( 351 * 0 )", (self.root / "out.def").read_text())
        blocked = self.run_router(frame.replace("173 306", "185 306"), "--verify")
        self.assertEqual(blocked["nets_routed"], 0)
        # This pin already meets the area rule. Eight DBU still need to extend
        # beyond its edge to enclose the via at the nearest free M5 track.
        long_pin = block.replace("0.072 0.084", "0.084 0.084")
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", long_pin + "END LIBRARY"))
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertFalse({k: v for k, v in stats.items() if k.startswith("verify_") and v})
        self.assertIn("M4 ( 271 342 0 ) ( 363 * 0 )", (self.root / "out.def").read_text())

    def test_direct_macro_via_keeps_pin_metal_in_the_lef(self):
        self.with_vias()
        block = ("MACRO BLK\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.216 BY 0.216 ;\n"
                 " PIN P\n  DIRECTION INPUT ; PORT LAYER M3 ; RECT 0.100 0.040 0.118 0.112 ; END\n"
                 " END P\nEND BLK\nEND LIBRARY")
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block))
        frame = self.frame(["- big BLK + FIXED ( 306 360 ) N ;", "- a BUF + FIXED ( 108 270 ) N ;"],
                           ["- n ( a Z ) ( big P ) ;"])
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual(stats.get("edge_pin_stub_wires", 0), 0)
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})

        # A direct VIA34 needs 17 DBU of M3 enclosure on each end. Centred on the M4 track at 486, its pad
        # exactly fills this short pin. Shrinking the pin by one DBU disallows it.
        # Block the M2 landing so VIA23 cannot reach the pin with its shorter M3 enclosure.
        frame = frame.replace("NETS 1", "BLOCKAGES 1 ;\n- LAYER M2 RECT ( 380 475 ) ( 450 497 ) ;\nEND BLOCKAGES\nNETS 1")
        for bottom, expected in (("0.109", 1), ("0.110", 0)):
            short = block.replace("0.100 0.040 0.118 0.112", f"0.100 {bottom} 0.118 0.143")
            (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", short))
            stats = self.run_router(frame, "--verify")
            self.assertEqual(stats["nets_routed"], expected)
            self.assertEqual(stats.get("edge_pin_stub_wires", 0), 0)
            self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v},
                             {} if expected else {"verify_nets_without_wires": 1})

    def test_on_track_via_inside_macro_pin_and_one_dbu_outside(self):
        self.with_vias()
        tech = self.root / "tech.lef"
        tech.write_text(tech.read_text().replace(
            "VIA VIA45 DEFAULT\n LAYER M4 ; RECT -0.009 -0.011 0.009 0.011",
            "VIA VIA45 DEFAULT\n LAYER M4 ; RECT -0.023 -0.012 0.023 0.012"))
        block = ("MACRO SRAM\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 0.216 BY 0.270 ;\n"
                 " PIN P\n DIRECTION INPUT ; PORT LAYER M4 ; RECT 0.036 0.060 0.108 0.084 ; END\n"
                 " END P\nEND SRAM\n")
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", block + "END LIBRARY"))
        for x, expected in ((301, 0), (302, 1)):
            frame = self.frame(["- ram SRAM + FIXED ( 216 270 ) N ;"],
                               [f"- n ( ram P ) + ROUTED M4 ( {x} 342 ) VIA45 ;"])
            self.run_router(frame, "--verify-report", "found.tsv")
            self.assertEqual(("min-length", "M4", "n") in self.findings(), bool(expected))

    def test_track_wire_clears_off_track_pin_metal(self):
        # Wider M2 via pads need a wider M2 pitch to clear a wire on the next track: the stack check rejects a
        # technology where they do not, so the LEF pitch follows the 48 nm tracks the frame uses.
        tech = self.root / "tech.lef"
        text = tech.read_text().replace(
            "LAYER M2 ; RECT -0.014 -0.009 0.014 0.009",
            "LAYER M2 ; RECT -0.014 -0.012 0.014 0.012")
        relaxed = text.replace("LAYER M2\n TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.036",
                               "LAYER M2\n TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.048")
        self.assertNotEqual(relaxed, text)
        tech.write_text(relaxed)
        strap = """MACRO STRAP
 CLASS CORE ; ORIGIN 0 0 ; SIZE 0.108 BY 0.270 ;
 PIN P
  DIRECTION INPUT ; PORT LAYER M2 ;
   RECT 0.010 0.123 0.100 0.141 ;
   RECT 0.020 0.075 0.038 0.132 ;
  END
 END P
END STRAP
"""
        (self.root / "cells.lef").write_text(CELLS.replace("END LIBRARY", strap + "END LIBRARY"))
        tracks = ["TRACKS Y 18 DO 15 STEP 48 LAYER M2 ;" if " M2 " in line else line for line in TRACKS]
        pins = [f"- {name} + NET {net} + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) + FIXED ( {x} {y} ) N ;"
                for name, net, x, y in (("left", "cross", 90, 354), ("right", "cross", 450, 354),
                                        ("pad", "hold", 450, 402))]
        frame = self.frame(["- strap STRAP + FIXED ( 216 270 ) N ;"],
                           ["- cross ( PIN left ) ( PIN right ) ;", "- hold ( PIN pad ) ( strap P ) ;"],
                           pins, tracks)
        stats = self.run_router(frame, "--verify")
        self.assertEqual(stats["nets_routed"], 2)
        out = (self.root / "out.def").read_text().split("- cross ", 1)[1].split(";", 1)[0]
        pieces = re.findall(r"M2 \( (\d+) 354 0 \) \( (\d+) \* 0 \)", out)
        self.assertFalse(any(int(lo) < 254 and int(hi) > 236 for lo, hi in pieces), out)

    def with_vias(self):
        pass  # the fixture's technology always has them

    def findings(self):
        rows = [line.split("\t") for line in (self.root / "found.tsv").read_text().splitlines()[1:]]
        return {(r[0], r[1], r[2].split(" (")[0]) for r in rows}

    def two_cells(self, wiring=""):
        cells = ["- a BUF + FIXED ( 108 270 ) N ;", "- b BUF + FIXED ( 324 270 ) N ;"]
        return self.frame(cells, [f"- n ( a Z ) ( b A ) {wiring};"])

    def test_retry_after_work_limit(self):
        # The cutoff is counted, not timed (owner rule 2026-12-02): one expansion of work lets the first net route and
        # defers the second (reason work_limit) on any machine and load; a retry with no limit routes it.
        self.with_vias()
        cells = ["- a BUF + FIXED ( 108 270 ) N ;", "- b BUF + FIXED ( 324 270 ) N ;"]
        (self.root / "in.def").write_text(self.frame(cells, ["- n ( a Z ) ( b A ) ;", "- m ( b Z ) ( a A ) ;"]))
        for _ in range(2):  # the same count and the same DEF every time
            # These reciprocal nets share the same two pin-access columns. Price through traffic there
            # so the first connection leaves a landing for the deferred one on retry.
            run = subprocess.run([ROUTER, "--set", "lhd.role=route_worker", "--agent", "--work-limit", "1", "--pin-cost", "5",
                                  "--pin-tile", "1", "--verify",
                                  "in.def", "out.def", "tech.lef", "cells.lef"],
                                 cwd=self.root, input="retry 300000 1 1 2\nretry 300000 1 1 work=0\nfinish\n",
                                 capture_output=True, text=True, check=True, timeout=10)
            initial, refused, resumed, stats = run.stdout.split("\n", 3)
            first = json.loads(initial)
            self.assertEqual((first["routed"], first["deferred"]), (1, 1))
            self.assertEqual(first["failures"][0]["reason"], "work_limit")
            self.assertIn("work=EXPANSIONS", json.loads(refused)["error"])  # a bare number is the retired seconds
            self.assertEqual(json.loads(resumed)["pending"], 0)
            self.assertEqual(json.loads(stats).get("verify_nets_without_wires", 0), 0)
            self.assertEqual(json.loads(stats).get("nets_stopped_by_work_limit"), 1)

    def test_time_limit_is_retired(self):
        self.with_vias()
        err = self.run_router(self.two_cells(), "--time-limit", "100", success=False)
        self.assertIn("--work-limit", err)

    def test_reserve_named_cell_access_before_route(self):
        self.with_vias()
        cells = self.root / "access.txt"
        cells.write_text("a\na\n")
        stats = self.run_router(self.two_cells(), "--reserve-cells", str(cells), "--verify")
        self.assertEqual(stats.get("cells_reserved_up_front"), 1)
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})
        cells.write_text("wrong_frame\n")
        self.assertIn("unknown pin-access cell", self.run_router(self.two_cells(), "--reserve-cells", str(cells), success=False))

    def test_live_release_and_retry(self):
        self.with_vias()
        (self.root / "in.def").write_text(self.two_cells())
        run = subprocess.run([ROUTER, "--set", "lhd.role=route_worker", "--agent", "--verify", "in.def", "out.def", "tech.lef", "cells.lef"],
                             cwd=self.root, input="release n\nretry 300000 1 1 work=0\nfinish\n",
                             capture_output=True, text=True, check=True, timeout=10)
        ready, released, retried, final = run.stdout.split("\n", 3)
        self.assertEqual([json.loads(x)["pending"] for x in (ready, released, retried)], [0, 1, 0])
        self.assertEqual(json.loads(final)["verify_open_nets"], 0)

    def test_empty_and_stale_worker_assignment(self):
        self.with_vias()
        assignment = self.root / "nets.txt"
        assignment.write_text("")
        stats = self.run_router(self.two_cells(), "--only", str(assignment), "--verify")
        self.assertEqual(stats["verify_nets_without_wires"], 1)
        assignment.write_text("missing\n")
        self.assertIn("missing", self.run_router(self.two_cells(), "--only", str(assignment), success=False))

    def test_lhd_route_bundle_chunk_and_repair(self):
        self.with_vias()
        bundle = self.root / "placed"
        bundle.mkdir()
        for name in ("tech.lef", "cells.lef"):
            (self.root / name).rename(bundle / name)
        (bundle / "lefs.json").write_text('["tech.lef","cells.lef"]')
        (bundle / "pcrs_clock.sdc").write_text("# clock handoff\n")
        (bundle / "out.def").write_text(self.two_cells())

        def invoke(*args):
            run = subprocess.run([ROUTER, *args, "--result-json", "result.json"], cwd=self.root,
                                 text=True, capture_output=True, timeout=12)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            return json.loads((self.root / "result.json").read_text())

        partial = invoke("route", "def:placed", "--workdir", "flat", "--set", "route.limit=0")
        self.assertEqual(partial["qor"]["unrouted"], 1)
        self.assertEqual(partial["qor"]["open_nets"], 1)
        self.assertFalse(partial["qor"]["complete"])
        fixed = invoke("route", "repair", "def:placed", "route:flat/route", "--workdir", "fixed")
        self.assertEqual(fixed["qor"]["violations"], {})
        (self.root / "routing.toml").write_text('[route]\ngrid = "2x1"\n')
        chunk = invoke("route", "chunk", "--in", "def:placed", "--config", "routing.toml",
                       "--set", "lhd.jobs=1", "--workdir", "chunk", "--emit-dir", "def:result")
        self.assertEqual(chunk["qor"]["grid"], [2, 1])
        self.assertEqual(chunk["qor"]["violations"], {})
        self.assertEqual((self.root / "chunk/route/finish/routed.def").read_bytes(), (self.root / "result/out.def").read_bytes())
        self.assertEqual((self.root / "result/pcrs_clock.sdc").read_bytes(), (bundle / "pcrs_clock.sdc").read_bytes())
        self.assertEqual(json.loads((self.root / "result/lefs.json").read_text()), ["tech.lef", "cells.lef"])
        reread = invoke("route", "verify", "def:result", "--workdir", "chunk")
        self.assertTrue(reread["qor"]["complete"])
        self.assertEqual(reread["qor"]["open_nets"], 0)
        self.assertEqual(reread["command"], "route verify")
        self.assertEqual(reread["qor"]["violations"], {})
        reused = invoke("route", "chunk", "def:placed", "reuse:chunk/route", "--set", "grid=2x1", "--workdir", "reuse")
        self.assertEqual(reused["qor"]["retained"], chunk["qor"]["retained"])
        self.assertTrue((self.root / "reuse/route/worker-0").is_symlink())
        published = (self.root / "chunk/route").resolve()
        again = invoke("route", "chunk", "def:placed", "--set", "grid=2x1", "--workdir", "chunk")
        self.assertEqual(again["qor"]["reused_workers"], 2)
        self.assertNotEqual((self.root / "chunk/route").resolve(), published)
        self.assertTrue((published / "finish/routed.def").is_file())
        new = invoke("route", "chunk", "def:placed", "--set", "grid=1x1", "--workdir", "chunk")
        self.assertEqual(new["qor"]["reused_workers"], 0)
        bounded = invoke("route", "chunk", "def:placed", "--set", "grid=1x1", "--set", "route.layers=M2:M4", "--workdir", "chunk")
        self.assertEqual(bounded["qor"]["reused_workers"], 0)
        self.assertEqual(bounded["qor"]["violations"], {})
        self.assertEqual(json.loads((self.root / "chunk/route/inputs.json").read_text())["layers"], "M2:M4")

        (bundle / "out.def").write_text(self.two_cells("+ ROUTED M2 ( 586 414 0 ) ( 650 * 0 ) "))
        broken = invoke("route", "verify", "def:placed", "--workdir", "broken")["qor"]
        self.assertFalse(broken["complete"])
        self.assertEqual(broken["unrouted"], 0)
        self.assertEqual(broken["open_nets"], 1)
        self.assertEqual(broken["violations"]["verify_open_nets"], 1)


    def test_frame_step_uses_def_grid_then_compatible_lef_dimensions(self):
        header = self.frame(tracks=()).replace("MICRONS 1000", "MICRONS 2000")
        row = "ROW row core 0 270 N DO 10 BY 1 STEP 54 0 ;"
        self.assertIn(row, header)
        # LEF units differ from the DEF. Each nonpreferred pitch is deliberately smaller.
        tech = ("VERSION 5.8 ;\nUNITS DATABASE MICRONS 10000 ; END UNITS\n"
                "SITE slim CLASS CORE ; SIZE 0.073 BY 0.280 ; END slim\n"
                "SITE other CLASS CORE ; SIZE 0.105 BY 0.320 ; END other\n"
                "LAYER east TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.009 0.063 ; WIDTH 0.012 ; END east\n"
                "LAYER north TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.041 0.008 ; WIDTH 0.012 ; END north\nEND LIBRARY\n")
        defs = self.root / "grid.def"
        lib = self.root / "grid.lef"
        lib.write_text(tech)
        (self.root / "cells.lef").write_text(CELLS.replace("CLASS CORE ; ORIGIN", "CLASS CORE ; SITE slim ; ORIGIN"))

        def check(dim, replacement, expected, components=""):
            frame = header.replace(row, replacement)
            if components:
                frame = frame.replace("COMPONENTS 0 ;", "COMPONENTS 1 ;\n" + components)
            defs.write_text(frame)
            result = subprocess.run([ROUTER, "--set", "lhd.role=route_worker", "--frame-step", dim, defs, "-", lib, "cells.lef"],
                                    capture_output=True, cwd=self.root, text=True, timeout=10)
            if isinstance(expected, int):
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(int(result.stdout), expected)
            else:
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(expected, result.stderr)

        check("site", "ROW r slim 0 0 N DO 10 BY 1\n STEP 121 0 ;", 121)
        check("pitch", "TRACKS Y 10 DO 5 STEP 180 LAYER east ;\nTRACKS X 12 DO 5\n STEP 109 LAYER north ;", 109)
        check("site", "ROW r slim 0 0 N ;", 146)
        check("site", "ROW r other 0 0 W ;", 640)
        check("site", "", 146, "- c BUF + FIXED ( 0 0 ) N ;")
        check("site", "", "ambiguous row site width")
        check("site", "ROW a slim 0 0 N ;\nROW b other 0 280 FS ;", "ambiguous row site width")
        check("site", "ROW r absent 0 0 N ;", "missing row site width for absent")
        check("pitch", "", 82)
        lib.write_text(tech.replace("SITE other CLASS CORE", "SITE other CLASS PAD"))
        check("site", "", 146)
        lib.write_text("VERSION 5.8 ;\nEND LIBRARY\n")
        check("site", "", "missing row site width")
        check("pitch", "", "missing routing-track pitch")

    def test_parallel_chunks_and_feedback(self):
        self.with_vias()
        frame = self.two_cells().replace("( 720 720 )", "( 1440 720 )").replace("( 108 270 )", "( 216 270 )")
        frame = frame.replace("\n- ", "\n    - ").replace("( a Z ) ( b A )", "( a Z )\n        ( b A )")
        frame = frame.replace("BUF + FIXED", "BUF\n        + FIXED")
        frame = frame.replace("\nCOMPONENTS ", "\n  COMPONENTS ").replace("\nDIEAREA ", "\n  DIEAREA ")
        (self.root / "in.def").write_text(frame)
        args = [CHUNKS, "--lhd", ROUTER, "--grid", "2", "1", "--out", "trial",
                "in.def", "tech.lef", "cells.lef"]
        trial = subprocess.run(args, cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertEqual(trial.returncode, 0, trial.stderr)
        self.assertEqual(json.loads(trial.stdout)["retained"], 1)
        self.assertEqual(json.loads(trial.stdout)["violations"], {})
        # Both cell origins are in the lower region, while their pin landings extend above it.
        plan = [{"class": "livehd.placement.chunk_plan", "design": "tiny", "chunks": [
            {"id": "low", "box_dbu": [0, 0, 1440, 275]}, {"id": "high", "box_dbu": [0, 275, 1440, 720]}]}]
        (self.root / "seam.json").write_text(json.dumps(plan))
        spill = subprocess.run([CHUNKS, "--lhd", ROUTER, "--plan", "seam.json", "--out", "spill",
                                "in.def", "tech.lef", "cells.lef"], cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertEqual(spill.returncode, 0, spill.stderr)
        stats = json.loads(spill.stdout)
        self.assertEqual((stats["retained"], stats["unrouted"], stats["violations"]), (0, 0, {}))
        with (self.root / "spill/worker-0/feedback.tsv").open() as report:
            net = next(csv.DictReader(report, delimiter="\t"))
            self.assertEqual((net["status"], net["inside_chunk"]), ("routed", "0"))
        automatic = subprocess.run([CHUNKS, "--out", "automatic", "in.def", "tech.lef", "cells.lef"],
                                   cwd=self.root, capture_output=True, text=True, check=True, timeout=10)
        self.assertEqual(json.loads(automatic.stdout)["grid"], [2, 1])
        # The agent may release one worker while reusing all of the other packets.
        args[args.index("trial")] = "released"
        reused = subprocess.run([*args, "--reuse", "trial", "--release", "0"], cwd=self.root,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(reused.returncode, 0, reused.stderr)
        self.assertEqual(json.loads(reused.stdout)["retained"], 0)
        self.assertEqual(json.loads(reused.stdout)["violations"], {})

        self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", output="routed.def")
        repair = subprocess.run([FEEDBACK, "--protect-failures", "feedback.tsv",
                                 "--out", "repair", ".", "tech.lef", "cells.lef"],
                                cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertEqual(repair.returncode, 0, repair.stderr)
        self.assertEqual(json.loads(repair.stdout)["previous_unrouted"], 1)
        self.assertEqual(json.loads(repair.stdout)["prior_failure_nets"], 1)
        self.assertEqual(json.loads(repair.stdout)["radius"], 540)
        self.assertEqual(json.loads(repair.stdout)["violations"], {})

    def test_targeted_repair_preserves_unselected_open(self):
        self.with_vias()
        frame = self.frame([f"- {name} BUF + FIXED ( {x} 270 ) N ;"
                            for name, x in [("a", 108), ("b", 324), ("c", 216), ("d", 432)]],
                           ["- n ( a Z ) ( b A ) ;", "- later ( c Z ) ( d A ) ;"])
        self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", output="routed.def")
        (self.root / "targets").write_text("n\n")
        repair = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--targets", "targets", "--out", "focus", ".", "tech.lef", "cells.lef"],
                                cwd=self.root, capture_output=True, text=True, check=True, timeout=10)
        result = json.loads(repair.stdout)
        self.assertEqual((result["targeted_unrouted"], result["previous_unrouted"]), (1, 2))
        self.assertEqual(result["violations"], {"verify_nets_without_wires": 1})
        self.assertEqual([r["net"] for r in result["first_failures"]], ["later"])

    def test_targeted_repair_accepts_disconnected_wire(self):
        # A net with existing wire can be absent from the worker's mutable cohort.
        # The verifier sees both the disconnected wire and the bare net.
        frame = self.frame([f"- {name} BUF + FIXED ( {x} 270 ) N ;"
                            for name, x in [("a", 108), ("b", 324), ("c", 216), ("d", 432)]],
                           ["- n ( a Z ) ( b A )\n      + ROUTED M2 ( 586 414 0 ) ( 650 * 0 ) ;",
                            "- later ( c Z ) ( d A ) ;"])
        (self.root / "targets").write_text("n\n")
        for folder, report in (("readback", []), ("reported", ["--verify-report", "findings.tsv"])):
            with self.subTest(folder=folder):
                self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", *report, output="routed.def")
                repair = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--targets", "targets", "--out", folder,
                                         ".", "tech.lef", "cells.lef"],
                                        cwd=self.root, capture_output=True, text=True, timeout=10)
                self.assertEqual(repair.returncode, 0, repair.stderr)
                result = json.loads(repair.stdout)
                self.assertEqual((result["targeted_unrouted"], result["previous_unrouted"]), (1, 2))
                self.assertEqual(result["violations"], {"verify_nets_without_wires": 1})
                self.assertEqual([r["net"] for r in result["first_failures"]], ["later"])
                self.assertEqual(json.loads((self.root / folder / "released.json").read_text()), ["n"])

    def test_targeted_repair_keeps_unselected_disconnected_wire(self):
        # The repair worker never sees the second disconnected net. The merged report must still list it.
        frame = self.frame([f"- {name} BUF + FIXED ( {x} 270 ) N ;"
                            for name, x in [("a", 108), ("b", 324), ("c", 216), ("d", 432)]],
                           ["- n ( a Z ) ( b A )\n      + ROUTED M2 ( 586 414 0 ) ( 650 * 0 ) ;",
                            "- later ( c Z ) ( d A )\n      + ROUTED M2 ( 586 522 0 ) ( 650 * 0 ) ;"])
        (self.root / "targets").write_text("n\n")
        self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", output="routed.def")
        repair = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--targets", "targets", "--out", "focus",
                                 ".", "tech.lef", "cells.lef"],
                                cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertEqual(repair.returncode, 0, repair.stderr)
        result = json.loads(repair.stdout)
        self.assertEqual((result["targeted_unrouted"], result["previous_unrouted"]), (1, 2))
        self.assertEqual([(r["net"], r["why"]) for r in result["first_failures"]], [("later", "disconnected")])

    def test_repair_reads_back_nets_omitted_from_worker_report(self):
        self.with_vias()
        (self.root / "cohort").write_text("")
        self.run_router(self.two_cells(), "--only", "cohort", "--report", "feedback.tsv", output="routed.def")
        self.assertEqual(len((self.root / "feedback.tsv").read_text().splitlines()), 1)
        for previous, folder in ((".", "fixed"), ("fixed", "rechecked")):
            run = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--out", folder, previous, "tech.lef", "cells.lef"],
                                 cwd=self.root, capture_output=True, text=True, check=True, timeout=10)
            summary = json.loads(run.stdout)
            self.assertEqual(summary["violations"], {})
            if previous == ".":
                self.assertEqual(summary["previous_unrouted"], 1)
            else:
                self.assertEqual(summary["released"], 0)
                self.assertEqual((self.root / folder / "routed.def").read_bytes(),
                                 (self.root / previous / "routed.def").read_bytes())

    def test_repair_accepts_indented_placed_def(self):
        self.with_vias()
        frame = self.two_cells().replace("\n- ", "\n    - ").replace("( a Z ) ( b A )", "( a Z )\n        ( b A )")
        frame = frame.replace("BUF + FIXED", "BUF\n        + FIXED")
        frame = frame.replace("\nEND NETS", "\n  END NETS")
        self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", output="routed.def")
        run = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--all-pins", "--out", "fixed", ".", "tech.lef", "cells.lef"],
                             cwd=self.root, capture_output=True, text=True, check=True, timeout=10)
        self.assertEqual(json.loads(run.stdout)["violations"], {})
        self.assertEqual(json.loads(run.stdout)["previous_unrouted"], 1)
        self.assertTrue((self.root / "fixed/seed.def").read_text().rstrip().endswith("END DESIGN"))

    def test_agent_socket_preserves_existing_file(self):
        (self.root / "in.def").write_text(self.two_cells())
        with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
            path = pathlib.Path(tmp) / "agent.sock"
            path.write_text("keep")
            run = subprocess.run([CHUNKS, "--lhd", ROUTER, "--agent-socket", path, "--out", "trial",
                                  "in.def", "tech.lef", "cells.lef"], cwd=self.root, capture_output=True, text=True, timeout=5)
            self.assertNotEqual(run.returncode, 0)
            self.assertEqual(path.read_text(), "keep")
            self.assertFalse((self.root / "trial").exists())

    def test_pin_access_release_preserves_upper_tracks(self):
        self.with_vias()
        pins = [f"- p{i} + NET high + DIRECTION INOUT + LAYER M4 ( -20 -18 ) ( 20 18 ) "
                f"+ FIXED ( {x} 54 ) N ;" for i, x in enumerate((90, 306))]
        frame = self.frame(["- a BUF + FIXED ( 108 270 ) N ;", "- b BUF + FIXED ( 324 270 ) N ;"],
                           ["- n ( a Z ) ( b A ) ;", "- high ( PIN p0 ) ( PIN p1 )\n"
                            "      + ROUTED M4 ( 90 54 12 ) ( 306 * 12 ) ;"], pins)
        self.run_router(frame, "--limit", "0", "--report", "feedback.tsv", output="routed.def")
        for folder, extra, expected in (("all", [], ["high"]), ("lower", ["--pin-access-layers"], [])):
            run = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--all-pins", *extra, "--out", folder, ".", "tech.lef", "cells.lef"],
                                 cwd=self.root, capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(json.loads((self.root / folder / "released.json").read_text()), expected)
            self.assertEqual(json.loads(run.stdout)["violations"], {})

    def test_repair_matches_each_endpoint_and_both_via_pads(self):
        self.with_vias()

        def terminal(name, net, layer, x, y):
            return (f"- {name} + NET {net} + DIRECTION INOUT + LAYER {layer} ( -20 -20 ) ( 20 20 ) "
                    f"+ FIXED ( {x} {y} ) N ;")

        pins = [terminal("lower", "open", "M2", 126, 90), terminal("upper", "open", "M4", 594, 534)]
        nets = ["- open ( PIN lower ) ( PIN upper ) ;"]
        for name, layer, x, y in (("near_low", "M2", 90, 54), ("wrong_low", "M4", 90, 54),
                                  ("wrong_high", "M2", 486, 486), ("near_high", "M4", 486, 486)):
            pins.extend([terminal(name + "a", name, layer, x, y), terminal(name + "b", name, layer, x + 144, y)])
            nets.append(f"- {name} ( PIN {name}a ) ( PIN {name}b )\n"
                        f"      + ROUTED {layer} ( {x} {y} 12 ) ( {x + 144} * 12 ) ;")
        for net, x, via in (("crossing", 558, "VIA34"), ("local", 630, "custom")):
            pins.extend([terminal(net + "a", net, "M3", x, 582), terminal(net + "b", net, "M4", x, 582)])
            nets.append(f"- {net} ( PIN {net}a ) ( PIN {net}b )\n      + ROUTED M3 ( {x} 582 ) {via} ;")
        vias = ("VIAS 1 ;\n- custom + RECT M3 ( -9 -17 ) ( 9 17 ) + RECT V3 ( -9 -12 ) ( 9 12 ) "
                "+ RECT M4 ( -20 -12 ) ( 20 12 ) ;\nEND VIAS\n")
        wall = "BLOCKAGES 7 ;\n" + "".join(f"- LAYER M{i} RECT ( 260 0 ) ( 420 720 ) ;\n" for i in range(1, 8)) + "END BLOCKAGES\n"
        frame = self.frame(nets=nets, pins=pins).replace("COMPONENTS 0", vias + wall + "COMPONENTS 0", 1)
        self.run_router(frame, "--report", "feedback.tsv", output="routed.def")
        report = self.root / "feedback.tsv"
        with report.open() as src:
            rows = csv.DictReader(src, delimiter="\t")
            fields = rows.fieldnames
            failure = next(r for r in rows if r["net"] == "open")
        self.assertEqual((failure["status"], failure["fail_pin"], json.loads(failure["fail_access_layers"])), ("failed", "upper", ["M4"]))
        upper = {"near_high", "crossing", "local"}
        for mode, expected in (("reported", upper), ("all", upper | {"near_low"}), ("legacy", upper),
                               ("saved", {"near_low"}), ("inaccessible", set())):
            with self.subTest(mode=mode):
                row = failure.copy()
                if mode == "saved":
                    row.update(fail_x_dbu="126", fail_y_dbu="90", fail_access_layers='["M2"]')
                if mode == "inaccessible":
                    row["fail_access_layers"] = "[]"
                with report.open("w") as dst:
                    columns = [f for f in fields if f != "fail_access_layers"] if mode == "legacy" else fields
                    writer = csv.DictWriter(dst, fieldnames=columns, delimiter="\t", extrasaction="ignore")
                    writer.writeheader()
                    writer.writerow(row)
                cmd = [FEEDBACK, "--lhd", ROUTER, "--radius", "74", "--pin-access-layers", "--out", mode]
                if mode == "all":
                    cmd.append("--all-pins")
                run = subprocess.run([*cmd, ".", "tech.lef", "cells.lef"], cwd=self.root, capture_output=True, text=True, timeout=10)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertEqual(set(json.loads((self.root / mode / "released.json").read_text())), expected)

    def test_placement_home_socket(self):
        self.with_vias()
        (self.root / "in.def").write_text(self.two_cells().replace("( 108 270 )", "( 216 270 )"))
        plan = [{"class": "livehd.placement.chunk_plan", "design": "tiny", "chunks": [
            {"id": "mac", "box_dbu": [0, 0, 500, 720], "region_dbu": [[0, 0, 500, 360], [0, 360, 450, 720]]},
            {"id": "glue", "box_dbu": [500, 0, 720, 720]}]}]
        (self.root / "plan.json").write_text(json.dumps(plan))
        # Bazel's TEST_TMPDIR may exceed the Unix sockaddr path limit.
        with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
            sock = pathlib.Path(tmp) / "route.sock"
            with subprocess.Popen([CHUNKS, "--lhd", ROUTER, "--plan", "plan.json", "--agent-socket", sock, "--out", "homes",
                                   "in.def", "tech.lef", "cells.lef"], cwd=self.root,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
                try:
                    deadline = time.monotonic() + 5
                    for cmd in ("status", "finish"):
                        conn = http.client.HTTPConnection("localhost", timeout=5)
                        # The socket path exists between bind and listen while the server sets its permissions.
                        # Retry startup only, before sending any command.
                        while True:
                            with socket.socket(socket.AF_UNIX) as link:
                                link.settimeout(conn.timeout)
                                try:
                                    link.connect(str(sock))
                                except (FileNotFoundError, ConnectionRefusedError):
                                    if proc.poll() is not None:
                                        self.fail(f"route agent exited before {cmd}: {proc.stderr.read()}")
                                    if cmd != "status" or time.monotonic() >= deadline:
                                        raise
                                    time.sleep(0.02)
                                    continue
                                self.assertTrue(sock.exists())
                                conn.sock = link
                                conn.request("POST", "/agent", body=json.dumps({"cmd": cmd}))
                                reply = json.loads(conn.getresponse().read())
                                self.assertTrue(reply["ok"], reply)
                                break
                    stdout, stderr = proc.communicate(timeout=5)
                    self.assertEqual(proc.returncode, 0, stderr)
                    self.assertEqual(json.loads(stdout)["homes"], ["mac", "glue"])
                    self.assertFalse(sock.exists())
                finally:
                    if proc.poll() is None:
                        proc.terminate()

    def test_long_share_and_invalid_fractions(self):
        self.with_vias()
        stats = self.run_router(self.two_cells(), "--long-frac", "1")
        self.assertEqual(stats["long_first_nets"], 1)
        for option, value in [("--space-frac", "1.2"), ("--long-frac", "nan"), ("--pd-alpha", "-1")]:
            self.assertIn("between", self.run_router(self.two_cells(), option, value, success=False))

    def test_pin_dense_tile_moves_wires_up(self):
        self.with_vias()
        plain = self.run_router(self.two_cells())
        dense = self.run_router(self.two_cells(), "--pin-cost", "5", "--pin-tile", "1")
        self.assertEqual((plain["nets_routed"], dense["nets_routed"], dense["pin_dense_tiles"]), (1, 1, 1))
        self.assertNotIn("pin_dense_tiles", plain)
        self.assertLess(dense["wl_M3"], plain["wl_M3"])
        self.assertGreater(dense["wl_M4"] + dense.get("wl_M5", 0), plain.get("wl_M4", 0) + plain.get("wl_M5", 0))
        self.assertLess(dense["wl_M2"], plain["wl_M2"])
        self.assertIn("pin-tile", self.run_router(self.two_cells(), "--pin-tile", "0", success=False))
        self.assertIn("costs", self.run_router(self.two_cells(), "--pin-cost", "-1", success=False))

    def test_complete_net_verifies_clean(self):
        self.with_vias()
        stats = self.run_router(self.two_cells(), "--verify-report", "found.tsv")
        self.assertEqual(stats["nets_routed"], 1)
        self.assertEqual({k: v for k, v in stats.items() if k.startswith("verify_") and v}, {})
        self.assertEqual(self.findings(), set())

    def test_timing_eco_keeps_clock_and_unselected_signal(self):
        pins, nets = [], []
        for net, y in (("critical", 54), ("other", 270), ("clk", 486)):
            for suffix, x in (("a", 90), ("b", 306)):
                pins.append(f"- {net}_{suffix} + NET {net} + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) "
                            f"+ FIXED ( {x} {y} ) N ;")
            nets.append(f"- {net} ( PIN {net}_a ) ( PIN {net}_b ) ;")
        stats = self.run_router(self.frame(nets=nets, pins=pins), "--verify", output="routed.def")
        (self.root / "stats.json").write_text(json.dumps(stats))
        (self.root / "pins.tsv").write_text('"critical_a" -10 0\n"other_a" 3 0\n"clk_a" -20 1\n')
        run = subprocess.run([FEEDBACK, "--lhd", ROUTER, "--timing-eco", "pins.tsv", "--net-count", "1", "--out", "eco", ".",
                              "tech.lef", "cells.lef"], cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual((self.root / "eco/nets.txt").read_text(), "critical\n")
        self.assertEqual(json.loads(run.stdout)["violations"], {})
        for net in ("other", "clk"):
            pattern = rf"(?ms)^- {net} \( PIN .*?;"
            self.assertEqual(re.search(pattern, (self.root / "routed.def").read_text())[0],
                             re.search(pattern, (self.root / "eco/routed.def").read_text())[0])

    def test_omitted_net_is_reported(self):
        self.with_vias()
        stats = self.run_router(self.two_cells(), "--limit", "0", "--verify-report", "found.tsv")
        self.assertEqual(stats["verify_nets_without_wires"], 1)
        self.assertEqual(self.findings(), {("no-wires", "", "n")})

    def test_dangling_via_off_its_pin(self):
        self.with_vias()
        wiring = "+ ROUTED M1 ( 600 414 ) VIA12 NEW M2 ( 586 414 0 ) ( 650 * 0 ) "
        stats = self.run_router(self.two_cells(wiring), "--verify-report", "found.tsv")
        self.assertEqual(stats["verify_v1_off_pin"], 1)
        self.assertEqual(stats["verify_open_nets"], 1)
        self.assertEqual(self.findings(), {("v1-off-pin", "M1", "n"), ("open", "", "n")})
        self.assertIn("\t591\t403\t609\t425", (self.root / "found.tsv").read_text())

    def test_foreign_nets_on_a_terminal(self):
        pins = ["- p0 + NET sig + DIRECTION INOUT + LAYER M2 ( -20 -9 ) ( 20 9 ) + FIXED ( 306 54 ) N ;"]
        nets = ["- sig ( PIN p0 ) ;", "- b + ROUTED M2 ( 250 54 0 ) ( 300 * 0 ) ;", "- c + ROUTED M2 ( 320 54 0 ) ( 400 * 0 ) ;"]
        stats = self.run_router(self.frame(nets=nets, pins=pins), "--verify-report", "found.tsv")
        self.assertEqual(stats["verify_short"], 2)
        # The two foreign wires are also closer than the end-to-end spacing across the 40 nm port.
        self.assertEqual(self.findings(), {("short", "M2", "b sig"), ("short", "M2", "sig c"), ("end-to-end", "M2", "b c")})

    def test_shared_track_multi_metal_mux_crossbar(self):
        self.assertIn("costs", self.run_router(self.two_cells(), "--cell-cost", "-0.1", success=False))
        for mode, prelegal in (("legal", False), ("prelegal", True)):
            with self.subTest(mode=mode):
                bundle = self.root / f"xbar_{mode}"
                _, total_nets = rf_shared_tracks.build_shared_track_bundle(bundle, bits=8, prelegal=prelegal)
                workdir = self.root / f"work_{mode}"
                extra = ["--set", "route.prelegal=true", "--set", "route.spread=0.8", "--set", "route.pin_footprint_per_site=25"] if prelegal else []
                run = subprocess.run(
                    [
                        ROUTER,
                        "route",
                        f"def:{bundle}",
                        f"timing:{bundle / 'timing.tsv'}",
                        "--workdir",
                        str(workdir),
                        "--set",
                        "lhd.incremental=false",
                        "--set",
                        "route.access_patterns=true",
                        "--set",
                        "route.complex_first=true",
                        "--set",
                        "route.cell_cost=0.2",
                        *extra,
                        "--result-json",
                        str(self.root / f"res_{mode}.json"),
                    ],
                    cwd=self.root,
                    capture_output=True,
                    text=True,
                    timeout=20,
                )
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                result = json.loads((self.root / f"res_{mode}.json").read_text())
                stats = json.loads((workdir / "route" / "stats.json").read_text())
                self.assertTrue(result["qor"]["complete"], result["qor"])
                self.assertEqual(result["qor"]["unrouted"], 0)
                self.assertEqual(result["qor"]["violations"], {})
                self.assertEqual(stats["nets_routed"], total_nets)
                self.assertEqual(stats["shared_track_cells"], 32)  # 24 stage-1 + 8 stage-2 muxes; BUFx2 and DFFHQNx1 excluded
                self.assertGreater(stats.get("pattern_cells_reserved", 0) + stats.get("pattern_cells_settled", 0), 0)
                self.assertGreater(stats.get("complex_first_nets", 0), 0)


if __name__ == "__main__":
    unittest.main()
