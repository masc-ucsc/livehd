/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: from a program image to the program's end

The end-to-end theorem at RV64 (route 1's RV32 `lift_eq_sail_to_end_from_image_classS`). It joins two results:
- the start (`OracleStart.lean`, `oracle_start_rel`): Sail's start sequence, run on the oracle's start state with the
  whole RAM filled, ends in a state related by `Rel` to `Run.start img tohost` (`RV64_Arch_Model.init` on the image);
- the run (`RunEnd.lean`, `lift_eq_sail_to_end64`, `sail_loop_to_end`): from a Sail state related to `Run.start img
  tohost`, if `RV64_Arch_Model`'s run (`driverRun`) ends with HTIF's `done` within `n ≤ 2 ^ 62` driver steps, each step
  before the end in the class (`RunOK`, a predicate on `RV64_Arch_Model`'s run alone), then Sail's own `loop ()` returns in
  a state whose HTIF registers say `done` with `RV64_Arch_Model`'s exit code.

So, from a program image whose entry is even, what the oracle runs (`lift_oracle64 fill:2097152 loop:sail`: the start
sequence, then Sail's `loop ()`) ends with `htif_done` and `RV64_Arch_Model`'s exit code. The assumptions left:
- the image's entry is even (a fact about the image; every riscv-test's is);
- the run is in the class and ends within its fuel (`RunOK`, `driverRun … = .done`: predicates on `RV64_Arch_Model`'s run
  alone), and `n ≤ 2 ^ 62`, Sail's loop's fuel;
- Sail's start state is the oracle's with the whole RAM filled (`fill` = `ramKiB`; the default fill is 64 KiB, see
  `OracleStart.lean`).
`driverRun` is `Run.run`'s loop without its page table (`RunEnd.lean`). The same over `Run.run` itself, the loop
`lift_run64` runs with the image's page table (`lift_eq_sail_to_end_from_image64_run`, from `lift_eq_sail_to_end64_run`):
each step before the end in the class (`RunOKP`), and nothing about the page table, since the fold keeps the memory for
every step of the class (`fold_step`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.RunEnd
import LIFTRV64Sail.Sail_Bridge.OracleStart

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-- **From a program image, Sail runs to the program's end with `RV64_Arch_Model`, related all the way.** If `RV64_Arch_Model`'s
run from `Run.start img tohost` ends with HTIF's `done` within `n ≤ 2 ^ 62` driver steps, each step before the end in
the class (`RunOK`), and the image's entry is even, then Sail's start sequence followed by its own `loop ()`, from the
oracle's start state with the whole RAM filled, returns in a state `s'` related by `Rel` to a machine `a'` whose HTIF
(`done`, the exit code) is that of `RV64_Arch_Model`'s run's last machine. -/
theorem sail_rel_to_end_from_image64 (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0)
    (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 = .done) :
    ∃ (a' : RV64_Arch_Model.Machine) (s' : St), Rel a' s' ∧
      a'.htif = (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif ∧
      (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
        (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel img tohost heven
  obtain ⟨a', s', h', hh, hl⟩ := sail_loop_to_end n hn _ s1 hrel hr hd
  exact ⟨a', s', h', hh, by rw [Start.bind_of hstart]; exact hl⟩

/-- **`RV64_Arch_Model` = Sail from a program image to the program's end** (the RV64 analogue of route 1's
`lift_eq_sail_to_end_from_image_classS`, over `driverRun`). Let the image's entry be even. If `RV64_Arch_Model`'s run from its
start on the image (`Run.start img tohost`) ends with HTIF's `done` within `n ≤ 2 ^ 62` driver steps, each of its steps
before the end a step of the class (`RunOK`, a predicate on `RV64_Arch_Model`'s run alone), then Sail's own start sequence
followed by its own `loop ()`, from the oracle's start state with the whole RAM filled (`startState img ramKiB`),
returns in a state whose `htif_done` is true and whose `htif_exit_code` is `RV64_Arch_Model`'s exit code. -/
theorem lift_eq_sail_to_end_from_image64 (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif.exit_code := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel img tohost heven
  obtain ⟨s', hl, hdone, hexit⟩ := lift_eq_sail_to_end64 img tohost n hn s1 hrel hr hd
  exact ⟨s', by rw [Start.bind_of hstart]; exact hl, hdone, hexit⟩

/-- **`RV64_Arch_Model` = Sail from a program image to the program's end, over the program runner's own loop**
(`Run.run` from `Run.start img tohost` with the image's page table, the loop `lift_run64` runs; `RunEnd.lean`'s
`lift_eq_sail_to_end64_run`). Let the image's entry be even. If that run ends with HTIF's `done` within `n ≤ 2 ^ 62`
steps, each step before the end a step of the class (`RunOKP`, a predicate on `RV64_Arch_Model`'s run alone; the page
table's fold needs nothing more, `fold_step`), then Sail's own start sequence followed by its own `loop ()`, from the
oracle's start state with the whole RAM filled (`startState img ramKiB`), returns in a state whose `htif_done` is true
and whose `htif_exit_code` is the run's exit code. -/
theorem lift_eq_sail_to_end_from_image64_run (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62)
    (hr : RunOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 =
      .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img)
        (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif.exit_code := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel img tohost heven
  obtain ⟨s', hl, hdone, hexit⟩ := lift_eq_sail_to_end64_run img tohost n hn s1 hrel hr hd
  exact ⟨s', by rw [Start.bind_of hstart]; exact hl, hdone, hexit⟩

end LIFTRV64Sail.Sail_Bridge
