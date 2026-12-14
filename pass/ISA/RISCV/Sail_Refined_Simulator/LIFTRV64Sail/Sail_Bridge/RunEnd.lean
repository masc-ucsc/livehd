/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: runs to the program's end

Route 1's RV32 `Loop.lean`, `Run.lean` and `RunEnd.lean` at RV64, over `Arch_Model`'s own run loop (`driverRun`: the
driver step `Arch_Model.driverStep`, `try_step` and `tick_clock` every second step, until HTIF's `done`). `driverRun` is
`Run.run`'s loop without its page table. The program runner's own loop, `Run.run`, also folds each retired store's
bytes into a page table and gives the machine the table's memory again (`Run.fold`, for speed); the theorem over it
(`run_to_endP`, `lift_eq_sail_to_end64_run`) carries the invariant that the table's pages hold 4096 bytes and its
memory is the machine's (true at the start: `Run.start` takes `memOfImage`), and the fold keeps the step's memory for
every step of the class (`fold_step`, `Fold.lean`).

**Sail's loop**, as its Lean backend emits it (`loop.while_0 n`: at most `n` iterations, each checking HTIF's `done`
first; `loop.while_body_0`: `try_step`, then, unless `done`, the step count for the clock and `tick_clock` every second
step). `loop_while_add`: `n + m` iterations are `n`, then `m` more; `loop_while_done`: from a state where `done`
holds, the loop stops.

**How the two loops end, from the code.** After the step that sets `done`, Sail's body does not tick the clock;
`Arch_Model.driverStep` ticks it when the step is the second since the last tick (only `mcycle`, `mtime` and `mip`
change, not HTIF). So at the end Sail's state is related to the machine after the last `try_step`, whose HTIF (`done`,
the exit code) is that of `driverRun`'s last machine.

**The run theorem** (`run_to_end`): if every driver step of `Arch_Model`'s run before HTIF's end is a step of the class
(`RunOK`, a predicate on `Arch_Model`'s run alone) and the run ends with `done` within its fuel `n`, then from every
related Sail state, `n` iterations of Sail's loop end in a state related to a machine with the HTIF of `driverRun`'s last
machine (`done`, the same exit code); and Sail's own `loop ()` returns there (`sail_loop_to_end`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.StepRun
import LIFTRV64Sail.Sail_Bridge.Fold
import LIFTRV64Sail.Sail_Bridge.DecodeCov
import LIFTRV64Sail.Run

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open Sail PreSail LeanRV64IMAC.Functions

/-! ## Sail's loop -/

theorem loop_while_zero (iv : Nat × Nat) : loop.while_0 0 iv = pure iv := rfl

theorem loop_while_succ (n : Nat) (iv : Nat × Nat) :
    loop.while_0 (n + 1) iv =
      (do if ← loop.while_cond_0 iv then loop.while_0 n (← loop.while_body_0 iv) else pure iv) := rfl

/-- lean-sail's `whileFuelM` in a state monad whose condition never changes the state: `n + m` iterations are `n`
iterations, then `m` more from where they stopped (route 1's RV32 `whileFuelM_add`). -/
theorem whileFuelM_add {ε σ α : Type} (cond : α → EStateM ε σ Bool) (f : α → EStateM ε σ α)
    (hc : ∀ x s b s', cond x s = EStateM.Result.ok b s' → s' = s) (n m : Nat) (x : α) :
    whileFuelM (n + m) cond x f = (whileFuelM n cond x f >>= fun y => whileFuelM m cond y f) := by
  simp only [whileFuelM]
  induction n generalizing x with
  | zero => simp only [Nat.zero_add, whileFuelM.go.eq_1]; funext s; rfl
  | succ n ih =>
    funext s
    rw [Nat.add_right_comm, whileFuelM.go.eq_2, whileFuelM.go.eq_2]
    simp only [bind, EStateM.bind]
    rcases hcx : cond x s with ⟨b, s1⟩ | ⟨e, s1⟩
    · cases b with
      | false =>
        obtain rfl := hc x s false s1 hcx
        cases m with
        | zero => rfl
        | succ m =>
          simp only [Bool.false_eq_true, ite_false, whileFuelM.go.eq_2, bind, EStateM.bind, hcx, pure,
            EStateM.pure]
      | true =>
        simp only [ite_true, EStateM.bind]
        rcases f x s1 with ⟨y, s2⟩ | ⟨e, s2⟩
        · exact congrFun (ih y) s2
        · rfl
    · rfl

theorem loop_while_cond_state (iv : Nat × Nat) (s : St) (b : Bool) (s' : St)
    (h : loop.while_cond_0 iv s = EStateM.Result.ok b s') : s' = s := by
  revert h
  simp only [loop.while_cond_0, Sail.readReg, PreSail.readReg, bind, EStateM.bind, get, getThe,
    MonadStateOf.get, EStateM.get, pure, EStateM.pure]
  cases s.regs.get? Register.htif_done <;>
    simp [throw, throwThe, MonadExceptOf.throw, EStateM.throw, EStateM.pure]
  exact fun _ h => h.symm

theorem loop_while_add (n m : Nat) (iv : Nat × Nat) :
    loop.while_0 (n + m) iv = (loop.while_0 n iv >>= fun iv' => loop.while_0 m iv') :=
  whileFuelM_add loop.while_cond_0 loop.while_body_0 loop_while_cond_state n m iv

theorem loop_eq : loop () = (loop.while_0 (2 ^ 62) (0, 0) >>= fun _ => pure ()) := rfl

variable {a : Arch_Model.Machine} {s : St}

/-- **Sail's loop stops at HTIF's end.** -/
theorem loop_while_done (h : Rel a s) (hd : a.htif.done = true) (m : Nat) (iv : Nat × Nat) :
    loop.while_0 m iv s = .ok iv s := by
  have hdone := h.readReg .htif_done _ rfl
  simp only [expect, hd] at hdone
  obtain ⟨i, k⟩ := iv
  cases m with
  | zero => rfl
  | succ m =>
    rw [loop_while_succ]
    csr_rw [loop.while_cond_0, hdone, LeanRV64IMAC.Functions.not, Bool.not_true]

/-! ## One iteration -/

theorem tick_clock_htif : (Arch_Model.tick_clock a).htif = a.htif := by
  unfold Arch_Model.tick_clock Arch_Model.clint_dispatch; split <;> rfl

/-- **One iteration, HTIF still running after the step**: Sail's loop body is the driver step. -/
theorem loopBody_run (h : Rel a s) (hs : StepAgree64 a) (hd : (Arch_Model.try_step a).2.htif.done = false)
    (i k : Nat) : ∃ s', loop.while_body_0 (i, k) s = .ok ((Arch_Model.driverStep a i).2.2, k) s' ∧
      Rel (Arch_Model.driverStep a i).2.1 s' := by
  obtain ⟨s1, hstep, h1⟩ := hs s h k
  have hdone := h1.readReg .htif_done _ rfl
  simp only [expect, hd] at hdone
  by_cases hi : i + 1 = 2
  · obtain ⟨s2, ht, h2⟩ := h1.tick_clock
    refine ⟨s2, ?_, ?_⟩
    · csr_rw [loop.while_body_0, hstep, hdone, plat_insns_per_tick, Arch_Model.driverStep,
        Arch_Model.plat_insns_per_tick, hi, ht, beq_self_eq_true, LeanRV64IMAC.Functions.not]
      simp [hi, csr_map_apply, ht, bindR_ok, csr_pure_apply]
    · simp only [Arch_Model.driverStep, Arch_Model.plat_insns_per_tick, hi, beq_self_eq_true, ite_true]
      exact h2
  · refine ⟨s1, ?_, ?_⟩
    · have hne : (i + 1 == 2) = false := by simpa using hi
      csr_rw [loop.while_body_0, hstep, hdone, plat_insns_per_tick, Arch_Model.driverStep,
        Arch_Model.plat_insns_per_tick, hne]
      simp [hi, hne, bindR_ok, csr_pure_apply]
    · have hne : (i + 1 == 2) = false := by simpa using hi
      simp only [Arch_Model.driverStep, Arch_Model.plat_insns_per_tick, hne, Bool.false_eq_true, ite_false]
      exact h1

/-- **The last iteration**: on a step after which HTIF has signalled the end, Sail's loop body is `try_step` alone
(it reads the exit code, and neither counts the step for the clock nor ticks it). -/
theorem loopBody_end (h : Rel a s) (hs : StepAgree64 a) (hd : (Arch_Model.try_step a).2.htif.done = true)
    (i k : Nat) : ∃ s', loop.while_body_0 (i, k) s = .ok (i, k) s' ∧ Rel (Arch_Model.try_step a).2 s' := by
  obtain ⟨s1, hstep, h1⟩ := hs s h k
  refine ⟨s1, ?_, h1⟩
  have hdone := h1.readReg .htif_done _ rfl
  simp only [expect, hd] at hdone
  have hexit := h1.readReg .htif_exit_code _ rfl
  csr_rw [loop.while_body_0, hstep, hdone, hexit]

/-! ## The run -/

/-- **`Arch_Model`'s run loop**: at most `n` driver steps (`Arch_Model.driverStep`), until HTIF reports the end
(`Run.run`'s loop without its page table). -/
def driverRun (m : Arch_Model.Machine) (cnt : Nat) : Nat → Arch_Model.Machine × Nat × LIFTRV64Sail.Run.Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (_, m', cnt') := Arch_Model.driverStep m cnt
      driverRun m' cnt' n

/-- **The class of runs** (a predicate on `Arch_Model`'s run alone): every driver step of `driverRun` from `m` with
counter `cnt` and fuel `n`, before HTIF's end, is a step of the class (`StepOK64`). -/
def RunOK : Nat → Arch_Model.Machine → Nat → Prop
  | 0, _, _ => True
  | n + 1, m, cnt => m.htif.done = false →
      StepOK64 { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv } ∧ RunOK n (Arch_Model.driverStep m cnt).2.1 (Arch_Model.driverStep m cnt).2.2

theorem run_done_eq (m : Arch_Model.Machine) (cnt n : Nat) (hd : m.htif.done = true) :
    driverRun m cnt (n + 1) = (m, n + 1, .done) := by
  simp [driverRun, hd]

/-- **The run theorem.** If `Arch_Model`'s run from `(a, cnt)` with fuel `n` ends with HTIF's `done` and each of its
driver steps before the end is a step of the class, then from every Sail state related to `a`, `n` iterations of
Sail's loop end in a state related to a machine whose HTIF is that of the run's last machine. -/
theorem run_to_end : ∀ (n : Nat) (a : Arch_Model.Machine) (cnt k : Nat) (s : St), Rel a s → RunOK n a cnt →
    (driverRun a cnt n).2.2 = .done →
    ∃ (a' : Arch_Model.Machine) (s' : St) (cnt' : Nat), Rel a' s' ∧
      a'.htif = (driverRun a cnt n).1.htif ∧ loop.while_0 n (cnt, k) s = .ok (cnt', k) s'
  | 0, a, cnt, k, s, h, _, hd => by simp [driverRun] at hd
  | n + 1, a, cnt, k, s, h, hr, hd => by
    by_cases hdn : a.htif.done = true
    · refine ⟨a, s, cnt, h, by rw [run_done_eq a cnt n hdn], loop_while_done h hdn _ _⟩
    · have hdn' : a.htif.done = false := by simpa using hdn
      obtain ⟨hs, hrest⟩ := hr hdn'
      have hag := hs.agree decCov
      have hdone := h.readReg .htif_done _ rfl
      simp only [expect, hdn'] at hdone
      have hrun : driverRun a cnt (n + 1) =
          driverRun (Arch_Model.driverStep a cnt).2.1 (Arch_Model.driverStep a cnt).2.2 n := by
        simp only [driverRun, hdn', Bool.false_eq_true, ite_false]
      rw [hrun] at hd ⊢
      by_cases hend : (Arch_Model.try_step a).2.htif.done = true
      · -- the step sets `done`: Sail's body does not tick; the run stops at the next check
        obtain ⟨s1, hb, h1⟩ := loopBody_end h hag hend cnt k
        have hdrv : (Arch_Model.driverStep a cnt).2.1.htif = (Arch_Model.try_step a).2.htif := by
          simp only [Arch_Model.driverStep]; split <;> simp [tick_clock_htif]
        cases n with
        | zero => simp [driverRun] at hd
        | succ n =>
          rw [run_done_eq _ _ n (by rw [hdrv]; exact hend)]
          refine ⟨_, s1, cnt, h1, hdrv.symm, ?_⟩
          rw [loop_while_succ]
          csr_rw [loop.while_cond_0, hdone, LeanRV64IMAC.Functions.not, Bool.not_false, hb,
            loop_while_done h1 hend]
      · have hend' : (Arch_Model.try_step a).2.htif.done = false := by simpa using hend
        obtain ⟨s1, hb, h1⟩ := loopBody_run h hag hend' cnt k
        obtain ⟨a', s', cnt', h', hh, hl⟩ := run_to_end n _ _ k s1 h1 hrest hd
        refine ⟨a', s', cnt', h', hh, ?_⟩
        rw [loop_while_succ]
        csr_rw [loop.while_cond_0, hdone, LeanRV64IMAC.Functions.not, Bool.not_false, hb, hl]

/-- A run that stops with `.done` stops on a machine with `done`. -/
theorem run_done_htif : ∀ (n : Nat) (m : Arch_Model.Machine) (cnt : Nat),
    (driverRun m cnt n).2.2 = .done → (driverRun m cnt n).1.htif.done = true
  | 0, m, cnt, hd => by simp [driverRun] at hd
  | n + 1, m, cnt, hd => by
    by_cases hdn : m.htif.done = true
    · rw [run_done_eq m cnt n hdn]; exact hdn
    · have hdn' : m.htif.done = false := by simpa using hdn
      have e : driverRun m cnt (n + 1) =
          driverRun (Arch_Model.driverStep m cnt).2.1 (Arch_Model.driverStep m cnt).2.2 n := by
        simp only [driverRun, hdn', Bool.false_eq_true, ite_false]
      rw [e] at hd ⊢
      exact run_done_htif n _ _ hd

/-- **Sail's own `loop` returns at the program's end**: from `(a, 0)` with the run of `run_to_end` and `n ≤ 2 ^ 62`
(its fuel), Sail's top-level `loop ()` returns in a state related to a machine whose HTIF (`done`, the exit code) is
that of `Arch_Model`'s run's last machine. -/
theorem sail_loop_to_end (n : Nat) (hn : n ≤ 2 ^ 62) (a : Arch_Model.Machine) (s : St) (h : Rel a s)
    (hr : RunOK n a 0) (hd : (driverRun a 0 n).2.2 = .done) :
    ∃ (a' : Arch_Model.Machine) (s' : St), Rel a' s' ∧ a'.htif = (driverRun a 0 n).1.htif ∧
      loop () s = .ok () s' := by
  obtain ⟨a', s', cnt', h', hh, hl⟩ := run_to_end n a 0 0 s h hr hd
  have hend : a'.htif.done = true := by rw [hh]; exact run_done_htif n a 0 hd
  refine ⟨a', s', h', hh, ?_⟩
  rw [loop_eq, show 2 ^ 62 = n + (2 ^ 62 - n) by omega, loop_while_add]
  csr_rw [hl, loop_while_done h' hend]

/-! ## From a program image -/

/-- **`Arch_Model` = Sail to the program's end, from a program image** (the RV64 analogue of route 1's
`lift_eq_sail_to_end_from_image_classS`, over `driverRun`): if `Arch_Model`'s run from its start on the image
(`Run.start img tohost`) ends with HTIF's `done` within `n ≤ 2 ^ 62` driver steps, each of its steps before the end a
step of the class (`RunOK`, a predicate on `Arch_Model`'s run alone), then from every Sail state related to that start,
Sail's own `loop ()` returns in a state whose HTIF registers say `done` with `Arch_Model`'s exit code. -/
theorem lift_eq_sail_to_end64 (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) (hn : n ≤ 2 ^ 62) (s0 : St)
    (h0 : Rel (LIFTRV64Sail.Run.start img tohost) s0) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 = .done) :
    ∃ s', loop () s0 = .ok () s' ∧ s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some (driverRun (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif.exit_code := by
  obtain ⟨a', s', h', hh, hl⟩ := sail_loop_to_end n hn _ s0 h0 hr hd
  have hend : a'.htif.done = true := by rw [hh]; exact run_done_htif n _ 0 hd
  refine ⟨s', hl, ?_, ?_⟩
  · have := h'.o .htif_done _ rfl
    simpa [expect, hend] using this
  · have := h'.o .htif_exit_code _ rfl
    simpa [expect, hh] using this

/-! ## The program runner's own loop, with its page table -/

/-- `Run.fold`'s machine is the step's machine with another memory. -/
theorem fold_fields (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (st : Arch_Model.Step)
    (m' : Arch_Model.Machine) :
    (LIFTRV64Sail.Run.fold pages m st m').2 = { m' with mem := (LIFTRV64Sail.Run.fold pages m st m').2.mem } := by
  unfold LIFTRV64Sail.Run.fold
  dsimp only
  repeat' split
  all_goals rfl

/-- `Rel` asks nothing of memory outside RAM. -/
theorem Rel.memRAM (h : Rel a s) (mem' : LIFT.Mem) (hm : ∀ k, inRAM k → mem' k = a.mem k) :
    Rel { a with mem := mem' } s :=
  ⟨h.x, fun r v hv => h.o r v hv,
    fun k hk => by show s.mem.get? k = some (mem' k); rw [hm k hk]; exact h.mem k hk,
    h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0⟩

/-- **The page table holds the step's memory on RAM** (`Run.fold`, a predicate on `Arch_Model`'s run alone): after a
step from `m` to `m'` with result `st`, the machine the runner continues from has `m'`'s bytes on RAM. `fold_step`
(`Fold.lean`) proves it for every step of the class. -/
def FoldOK (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (st : Arch_Model.Step)
    (m' : Arch_Model.Machine) : Prop :=
  ∀ k, inRAM k → (LIFTRV64Sail.Run.fold pages m st m').2.mem k = m'.mem k

theorem Rel.fold (h : Rel m' s) {pages : Std.HashMap Nat ByteArray} {m : Arch_Model.Machine} {st : Arch_Model.Step}
    (hf : FoldOK pages m st m') : Rel (LIFTRV64Sail.Run.fold pages m st m').2 s := by
  rw [fold_fields]
  exact h.memRAM _ hf

theorem fold_htif (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (st : Arch_Model.Step)
    (m' : Arch_Model.Machine) : (LIFTRV64Sail.Run.fold pages m st m').2.htif = m'.htif := by
  rw [fold_fields]

/-- **The class of the runner's runs** (a predicate on `Arch_Model`'s run alone): every step of `Run.run` before HTIF's
end is a step of the class (`StepOK64`). The page-table fold needs nothing more (`fold_step`). -/
def RunOKP : Nat → Std.HashMap Nat ByteArray → Arch_Model.Machine → Nat → Prop
  | 0, _, _, _ => True
  | n + 1, pages, m, cnt => m.htif.done = false →
      StepOK64 { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv } ∧
      RunOKP n (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).1
        (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).2
        (Arch_Model.driverStep m cnt).2.2

theorem runP_done_eq (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (cnt n : Nat)
    (hd : m.htif.done = true) : LIFTRV64Sail.Run.run pages m cnt (n + 1) = (m, n + 1, .done) := by
  simp [LIFTRV64Sail.Run.run, hd]

theorem runP_step (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (cnt n : Nat)
    (hd : m.htif.done = false) : LIFTRV64Sail.Run.run pages m cnt (n + 1) =
      LIFTRV64Sail.Run.run
        (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).1
        (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).2
        (Arch_Model.driverStep m cnt).2.2 n := by
  simp only [LIFTRV64Sail.Run.run, hd, Bool.false_eq_true, ite_false]

/-- **The run theorem over the runner's own loop** (`Run.run`, with its page table): from a table whose pages hold 4096
bytes and whose memory is the machine's. -/
theorem run_to_endP : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (a : Arch_Model.Machine) (cnt k : Nat) (s : St),
    Rel a s → LIFTRV64Sail.Run.PagesOK pages → LIFTRV64Sail.Run.memOfPages pages = a.mem → RunOKP n pages a cnt →
    (LIFTRV64Sail.Run.run pages a cnt n).2.2 = .done →
    ∃ (a' : Arch_Model.Machine) (s' : St) (cnt' : Nat), Rel a' s' ∧
      a'.htif = (LIFTRV64Sail.Run.run pages a cnt n).1.htif ∧ loop.while_0 n (cnt, k) s = .ok (cnt', k) s'
  | 0, pages, a, cnt, k, s, h, _, _, _, hd => by simp [LIFTRV64Sail.Run.run] at hd
  | n + 1, pages, a, cnt, k, s, h, hp, hi, hr, hd => by
    by_cases hdn : a.htif.done = true
    · exact ⟨a, s, cnt, h, by rw [runP_done_eq pages a cnt n hdn], loop_while_done h hdn _ _⟩
    · have hdn' : a.htif.done = false := by simpa using hdn
      obtain ⟨hs, hrest⟩ := hr hdn'
      obtain ⟨hf, hp', hi'⟩ := fold_step decCov cnt hp hi h.inv.pc0 hs
      have hag := hs.agree decCov
      have hdone := h.readReg .htif_done _ rfl
      simp only [expect, hdn'] at hdone
      rw [runP_step pages a cnt n hdn'] at hd ⊢
      by_cases hend : (Arch_Model.try_step a).2.htif.done = true
      · obtain ⟨s1, hb, h1⟩ := loopBody_end h hag hend cnt k
        have hdrv : (Arch_Model.driverStep a cnt).2.1.htif = (Arch_Model.try_step a).2.htif := by
          simp only [Arch_Model.driverStep]; split <;> simp [tick_clock_htif]
        have hfh := fold_htif pages a (Arch_Model.driverStep a cnt).1 (Arch_Model.driverStep a cnt).2.1
        cases n with
        | zero => simp [LIFTRV64Sail.Run.run] at hd
        | succ n =>
          rw [runP_done_eq _ _ _ n (by rw [hfh, hdrv]; exact hend)]
          refine ⟨_, s1, cnt, h1, by rw [hfh, hdrv], ?_⟩
          rw [loop_while_succ]
          csr_rw [loop.while_cond_0, hdone, LeanRV64IMAC.Functions.not, Bool.not_false, hb,
            loop_while_done h1 hend]
      · have hend' : (Arch_Model.try_step a).2.htif.done = false := by simpa using hend
        obtain ⟨s1, hb, h1⟩ := loopBody_run h hag hend' cnt k
        obtain ⟨a', s', cnt', h', hh, hl⟩ := run_to_endP n _ _ _ k s1 (h1.fold (fun k _ => hf k)) hp' hi' hrest hd
        refine ⟨a', s', cnt', h', hh, ?_⟩
        rw [loop_while_succ]
        csr_rw [loop.while_cond_0, hdone, LeanRV64IMAC.Functions.not, Bool.not_false, hb, hl]

theorem runP_done_htif : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (cnt : Nat),
    (LIFTRV64Sail.Run.run pages m cnt n).2.2 = .done → (LIFTRV64Sail.Run.run pages m cnt n).1.htif.done = true
  | 0, _, m, cnt, hd => by simp [LIFTRV64Sail.Run.run] at hd
  | n + 1, pages, m, cnt, hd => by
    by_cases hdn : m.htif.done = true
    · rw [runP_done_eq pages m cnt n hdn]; exact hdn
    · have hdn' : m.htif.done = false := by simpa using hdn
      rw [runP_step pages m cnt n hdn'] at hd ⊢
      exact runP_done_htif n _ _ _ hd

/-- **`Arch_Model` = Sail to the program's end, over the program runner's own loop** (`Run.run` from
`Run.start img tohost` with the image's page table, as `lift_run64` runs it): if that run ends with HTIF's `done`
within `n ≤ 2 ^ 62` steps, each step before the end a step of the class (`RunOKP`: the page-table fold needs nothing
more, `fold_step`), then from every Sail state related to the start, Sail's own `loop ()` returns in a state whose HTIF
registers say `done` with `Arch_Model`'s exit code. -/
theorem lift_eq_sail_to_end64_run (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) (hn : n ≤ 2 ^ 62)
    (s0 : St) (h0 : Rel (LIFTRV64Sail.Run.start img tohost) s0)
    (hr : RunOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 =
      .done) :
    ∃ s', loop () s0 = .ok () s' ∧ s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img)
        (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif.exit_code := by
  obtain ⟨a', s', cnt', h', hh, hl⟩ :=
    run_to_endP n _ _ 0 0 s0 h0 (LIFTRV64Sail.Run.pagesOfImage_ok img) rfl hr hd
  have hend : a'.htif.done = true := by rw [hh]; exact runP_done_htif n _ _ 0 hd
  refine ⟨s', ?_, ?_, ?_⟩
  · rw [loop_eq, show 2 ^ 62 = n + (2 ^ 62 - n) by omega, loop_while_add]
    csr_rw [hl, loop_while_done h' hend]
  · have := h'.o .htif_done _ rfl
    simpa [expect, hend] using this
  · have := h'.o .htif_exit_code _ rfl
    simpa [expect, hh] using this

end LIFTRV64Sail.Sail_Bridge
