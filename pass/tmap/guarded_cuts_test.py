# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
import tempfile
import unittest
from unittest.mock import patch

from guarded_cuts import main, select


def trial(slacks, buffers, **changes):
    row = {
        "slacks": dict(enumerate(slacks)),
        "endpoints": list(range(len(slacks))),
        "buf": buffers,
        "inv": 2,
        "area": 10,
        "wns": min(slacks),
        "tns": sum(min(v, 0) for v in slacks),
    }
    row.update(changes)
    return row


class GuardTest(unittest.TestCase):
    def test_trial_flags_precede_frontend_separator(self):
        with tempfile.TemporaryDirectory() as root:
            argv = ["guarded_cuts", "--workdir", f"{root}/trials", "--protect", "5", "--cuts", "12", "7", "--"]
            argv.extend(["top.v", "--", "-DSYNTHESIS"])
            with (
                patch("sys.argv", argv),
                patch("guarded_cuts.subprocess.run") as run,
                patch("guarded_cuts.measure", return_value=trial([1], 2)),
                patch("builtins.print"),
            ):
                main()
            self.assertEqual(run.call_count, 2)
            for call, budget in zip(run.call_args_list, [12, 7], strict=True):
                cmd = call.args[0]
                self.assertEqual(cmd[cmd.index("--") :], ["--", "-DSYNTHESIS"])
                self.assertIn(f"pass.usyn.tmap_cut_limit={budget}", cmd)

    def test_ties_and_worst_path_migration(self):
        base = trial([-4, -2, -2, 4], 8)
        tied = trial([-3, 1, -3, 4], 2)
        new_path = trial([-4, 1, 1, -3], 1)
        best, count = select([base, tied, new_path], 50)
        self.assertEqual(count, 3)
        self.assertIs(best, base)
        self.assertIn("endpoint", tied["reject"])
        self.assertIn("distribution", new_path["reject"])

    def test_guard_and_count(self):
        base = trial([-4, -1, 2, 5], 8)
        valid = trial([-3, -1, 1, 6], 5)
        rows = [
            base,
            trial([-3, -1, 2], 0),
            trial([-3, -1, 2, 5], 0, area=11),
            trial([-3, -1, -1, -1], 0),
            trial([-3, -1, 2, 5], 2, inv=9),
            valid,
            trial([-2, -1, 2, 5], 6),
        ]
        self.assertIs(select(rows, 50)[0], valid)
        self.assertIs(select([base, valid], 100)[0], base)


if __name__ == "__main__":
    unittest.main()
