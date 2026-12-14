"""abstraction_driver_test.sh: a second template family for the mixed CEGAR test: `relay_test`, a
one-place relay (a register that takes one word and gives it back), with one axis `data`:
`unchanged` (the word given back is the word taken) is more precise than `free` (nothing is said
about it). Channels `in` (allowed when empty) and `out` (allowed when full)."""
import abs_dsl
from abs_dsl import Axis, Family, Lattice, Spec, family


@family
class Relay(Family):
    """params: {"W": the word's width}; point: {"data": "unchanged" | "free"}."""
    name = "relay_test"

    def lattice(self):
        return Lattice([Axis("data", ["unchanged", "free"])])

    def spec(self, name, point):
        W = int(self.params.get("W", 4))
        sp = Spec(name, [f"abstraction_driver_test.sh: the family relay_test at data={point['data']}"])
        sp.inp("sel", 2)
        sp.inp("x", W)
        sp.reg("full", 1)
        if point["data"] == "unchanged":
            sp.reg("d", W)
            sp.out("y", W, "d")
        sp.out("ok_in", 1, "!full")
        sp.out("ok_out", 1, "full")
        sp.wire("e_in", 1, "sel == 2'd0")
        sp.wire("e_out", 1, "sel == 2'd1")
        sp.upd("full", "e_in", "1'b1")
        sp.upd("full", "e_out", "1'b0")
        if point["data"] == "unchanged":
            sp.upd("d", "e_in", "x")
            sp.upd("d", "e_out", f"{W}'d0")
        sp.chan("in", "sel=0", "ok_in", resp=["x"])
        sp.chan("out", "sel=1", "ok_out", obs=["y"] if point["data"] == "unchanged" else [])
        return sp
