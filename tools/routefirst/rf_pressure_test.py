# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
import tempfile
import unittest
from pathlib import Path

from rf_pressure import measure


class PressureTest(unittest.TestCase):
    def test_recovery_and_location(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            hints = root / "gcell.hints"
            hints.write_text(
                "grid 0 0 100 50 2 1\nutil_h 1 0.5\ncell inst 1\n"
                "net a 0 1 2 2 0 1 0 0 0 0\nnet b 1 1 3 1 0 0 0 0 0\n"
                "net c 1 1 2 1 1 0 0 0 0\nnet d 0 1 2 2 0 1 0 0 0 0\n"
            )
            (root / "feedback.tsv").write_text(
                "net\tstatus\tfail_x_dbu\tfail_y_dbu\tcalls\trouted_by\tpins\thpwl\twire_dbu\n"
                "a\trouted\t5\t5\t2\tripup\t2\t100\t200\n"
                "b\trouted\t\t\t1\tpass0_first\t3\t100\t200\n"
                "c\trouted\t\t\t1\tpass0_first\t2\t10\t30\n"
                "d\tfailed\t105\t5\t4\t\t2\t100\t0\n"
                "e\tunattempted\t\t\t0\t\t2\t50\t0\n"
                "f\trouted\t105\t5\t1\tpass0_first\t2\t50\t60\n"
            )
            (root / "findings.tsv").write_text(
                "kind\tnets\txl\txh\tyl\tyh\nno-wires\td\t0\t0\t0\t0\nshort\ta c\t5\t10\t0\t10\n"
                "open\tf (2 parts)\t0\t0\t0\t0\n"
            )
            totals, rows = measure(root, hints)
            a, b = rows
            self.assertEqual(totals["difficult"], 1)
            self.assertEqual(totals["retry"], 1)
            self.assertEqual(totals["detour"], 1)
            self.assertEqual(totals["ordinary"], 2)
            self.assertEqual(totals["unresolved"], 3)
            self.assertEqual(totals["missing_pin"], 2)
            self.assertEqual(totals["guided"], 4)
            self.assertEqual((a["unresolved"], b["unresolved"]), (1, 1))
            self.assertEqual((a["failed_pins"], b["failed_pins"]), (0, 1))
            self.assertEqual((a["markers"], b["markers"]), (1, 0))
            self.assertEqual(a["difficult_fraction"], 0.333333)
            self.assertEqual(b["util_h"], 0.5)
            self.assertIsNone(a["util_v"])
            self.assertEqual(b["cells"], 1)


if __name__ == "__main__":
    unittest.main()
