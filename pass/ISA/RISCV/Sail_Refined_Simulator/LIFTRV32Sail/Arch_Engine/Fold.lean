/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the engine `arch`: the fold keeps the memory

Kernel-only and Sail-free (`.build-proj.sh` builds it through `LIFTRV32Sail.Audit`, which gates every theorem).
On `RV32_Arch_Model`'s side alone:
- **The step with its bytes** (`Step.lean`): `try_step` and `driverStep` are written as three parts by definition
  (`try_step_eq`, `driverStep_eq`); the first part with its bytes, `runHartFP`, is `run_hart_active`
  (`runHartFP_fst`), so `driverStepFP`'s step is `driverStep` (`driverStepFP_fst`); and the step changes memory
  only at its bytes, those of the store of the instruction it decoded, and below 2^32 (`runHartFP_frame`,
  `driverStepFP_frame`), from the frame of each instruction (`Fast_Arch_Proof.execute_mem`, through
  `notStored_storeBytes`), of the handlers and of the clock.
- **The frame of a step from the machine before it**, for every machine and every step: a driver step changes memory only at the bytes of its
  instruction's store (`Fast_Engine.footprint`; nothing for any other instruction, a trap, an interrupt, the clock),
  `Fast_Arch_Proof.driverStep_frame`. Its parts: the handlers, the clock and the CSR file write no memory
  (`handle_exception_mem`, `handle_interrupt_mem`, `exception_handler_mem`, `tick_clock_mem`, `write_CSR_mem`,
  `doCSR_mem`), the fetch writes none (`RV32_Arch_Model.fetch` returns no machine), a store writes only its bytes
  (`vmem_write_mem`), and an instruction writes only its store's bytes (`execute_mem`). Here, the same for each
  instruction table: each row of `semOf` (RV32I, M, the CSR and system instructions) and of `semOfC` (the
  compressed instructions), run as its `ISem` term, changes memory only at the bytes of its store
  (`semOf_frame`, `semOfC_frame`).
- **The page table** (`Pages.lean`): with no assumption on the table, its memory over `base` after `setByte` is the
  written byte at its address and the old memory elsewhere (`overlay_setByte`), and after `setBytes` of a list of
  addresses with their bytes, those bytes at those addresses (`overlay_setBytes_map`); the empty table's memory is
  `base` (`overlay_empty`).
- **The fold** (`fold_mem`): from a machine whose memory is the table's over `base`, the table after the fold of a
  driver step's bytes (`driverStepFP`) holds the step's memory at every address.
-/
import LIFTRV32Sail.Arch_Engine.Pages
import LIFTRV32Sail.Arch_Engine.Step
import LIFTRV32Sail.Fast_Arch_Proof.Frame
import LIFTRV32Sail.Fast_Arch_Proof.Mem

namespace LIFTRV32Sail.ISem

open LIFT.ISem LIFTRV32Sail.RV32_Arch_Model

/-- **The frame of the table `semOf`** (RV32I, M, the CSR and system instructions): a row's term, run on any
machine, changes memory only at the bytes of the instruction's store (none when it is not a store). -/
theorem semOf_frame {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x) (m : Machine)
    (y : Nat) (hy : Fast_Arch_Proof.NotStored m i y) : (archRun x.t x.env m).2.mem y = m.mem y := by
  rw [← semOf.sound h m]
  exact Fast_Arch_Proof.execute_mem m i y hy

/-- **The frame of the table `semOfC`** (the compressed instructions): a row's term, run on any machine, changes
memory only at the bytes of its base instruction's store (C.SW, C.SWSP; none for the others). -/
theorem semOfC_frame {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOfC i = some x) (m : Machine)
    (y : Nat) (hy : Fast_Arch_Proof.NotStored m i y) : (archRun x.t x.env m).2.mem y = m.mem y := by
  rw [← semOfC.sound h m]
  exact Fast_Arch_Proof.execute_mem m i y hy

end LIFTRV32Sail.ISem

namespace LIFTRV32Sail.Arch_Engine

/-! ## The page table -/

theorem pageByte_eq_bget (pg : ByteArray) (j : Nat) : pageByte pg j = Fast_Arch_Proof.bget pg j := rfl

theorem mkPage_size (f : Nat → UInt8) : (mkPage f).size = 4096 := by
  simp [mkPage, ByteArray.size]

theorem pageByte_mkPage (f : Nat → UInt8) (j : Nat) (hj : j < 4096) : pageByte (mkPage f) j = f j := by
  unfold pageByte
  rw [dite_cond_eq_true (eq_true (by rw [mkPage_size]; exact hj))]
  simp [mkPage, ByteArray.getElem_eq_getElem_data]

theorem pageOf_size (t : Pages) (base : LIFT.Mem) (p : Nat) : (pageOf t base p).size = 4096 := by
  unfold pageOf
  split
  · split
    · assumption
    · exact mkPage_size _
  · exact mkPage_size _

theorem div_mod_page (p j : Nat) (hj : j < 4096) : (p * 4096 + j) / 4096 = p ∧ (p * 4096 + j) % 4096 = j := by
  omega

/-- Byte `j` of `pageOf t base p` is the byte of `overlay t base` at `p * 4096 + j`. -/
theorem pageByte_pageOf (t : Pages) (base : LIFT.Mem) (p j : Nat) (hj : j < 4096) :
    (pageByte (pageOf t base p) j).toBitVec = overlay t base (p * 4096 + j) := by
  obtain ⟨h1, h2⟩ := div_mod_page p j hj
  unfold overlay pageOf
  simp only [h1, h2]
  split
  · split
    · rfl
    · rw [pageByte_mkPage _ _ hj]
  · rw [pageByte_mkPage _ _ hj]

theorem pageByte_pageSet (pg : ByteArray) (j k : Nat) (b : UInt8) (hj : j < pg.size) :
    pageByte (pageSet pg j b) k = if j = k then b else pageByte pg k := by
  unfold pageSet
  rw [dite_cond_eq_true (eq_true hj), pageByte_eq_bget, pageByte_eq_bget, Fast_Arch_Proof.bget_set]

/-- **The table's memory after `setByte`**: the byte at its address, the old memory elsewhere; for every table. -/
theorem overlay_setByte (t : Pages) (base : LIFT.Mem) (a : Nat) (b : UInt8) (k : Nat) :
    overlay (setByte t base a b) base k = if k = a then b.toBitVec else overlay t base k := by
  unfold setByte
  have hdef : overlay (t.insert (a / 4096) (pageSet (pageOf t base (a / 4096)) (a % 4096) b)) base k =
      match (t.insert (a / 4096) (pageSet (pageOf t base (a / 4096)) (a % 4096) b))[k / 4096]? with
      | some pg => (pageByte pg (k % 4096)).toBitVec
      | none => base k := rfl
  rw [hdef, Std.HashMap.getElem?_insert]
  by_cases hp : a / 4096 = k / 4096
  · have hp' : (a / 4096 == k / 4096) = true := by simp [hp]
    simp only [hp', ite_true]
    have hs : a % 4096 < (pageOf t base (a / 4096)).size := by rw [pageOf_size]; omega
    rw [pageByte_pageSet _ _ _ _ hs]
    by_cases hk : k = a
    · subst hk; simp
    · have hne : a % 4096 ≠ k % 4096 := by omega
      simp only [hne, ite_false, hk]
      have hk4 : k % 4096 < 4096 := Nat.mod_lt _ (by decide)
      rw [pageByte_pageOf _ _ _ _ hk4, hp]
      congr 1
      omega
  · have hp' : (a / 4096 == k / 4096) = false := by simp [hp]
    have hk : k ≠ a := by intro h; subst h; exact hp rfl
    simp only [hp', Bool.false_eq_true, ite_false, hk]
    rfl

/-- **The table's memory after `setBytes`** of the addresses `fp` with the bytes `g`: `g`'s byte at an address of
`fp`, the old memory elsewhere; for every table. -/
theorem overlay_setBytes_map (base : LIFT.Mem) (g : Nat → UInt8) (y : Nat) :
    ∀ (fp : List Nat) (t : Pages), overlay (setBytes t base (fp.map fun x => (x, g x))) base y =
      if y ∈ fp then (g y).toBitVec else overlay t base y
  | [], t => by simp [setBytes]
  | x :: xs, t => by
    simp only [List.map_cons, setBytes]
    rw [overlay_setBytes_map base g y xs, overlay_setByte]
    by_cases hx : y ∈ xs
    · simp [hx]
    · by_cases hyx : y = x
      · subst hyx; simp
      · simp [hx, hyx]

/-- The empty table's memory is `base`. -/
theorem overlay_empty (base : LIFT.Mem) : overlay {} base = base := by
  funext a
  show (match ({} : Pages)[a / 4096]? with
    | some pg => (pageByte pg (a % 4096)).toBitVec
    | none => base a) = base a
  rw [show ({} : Pages)[a / 4096]? = none from Std.HashMap.getElem?_empty]

/-! ## The step with its bytes -/

open RV32_Arch_Model

/-- `try_step` is `run_hart_active`, then the rest (`tryStepAfter`), by definition. -/
theorem try_step_eq (m : Machine) :
    try_step m = tryStepAfter (run_hart_active { m with minstret_increment := should_inc_minstret m m.priv }) := rfl

/-- `driverStep` is `try_step`, then the rest (`driverStepAfter`), by definition. -/
theorem driverStep_eq (m : Machine) (n : Nat) : driverStep m n = driverStepAfter (try_step m) n := rfl

/-- **`runHartFP`'s step is `run_hart_active`.** -/
theorem runHartFP_fst (m : Machine) : (runHartFP m).1 = run_hart_active m := by
  unfold runHartFP run_hart_active
  rcases dispatchInterrupt m m.priv with _ | ⟨intr, priv⟩
  · dsimp only
    rcases fetch m with w | h | ⟨e, addr⟩
    · rfl
    · by_cases hc : currentlyEnabled m .Ext_Zca = true
      · simp only [hc, ↓reduceIte]
        generalize ext_decode_compressed h = i
        cases i <;> rfl
      · simp only [hc, Bool.false_eq_true, ↓reduceIte]
    · rfl
  · rfl

/-- **`driverStepFP`'s step is `driverStep`.** -/
theorem driverStepFP_fst (m : Machine) (n : Nat) : (driverStepFP m n).1 = driverStep m n := by
  rw [driverStep_eq, try_step_eq, ← runHartFP_fst]
  rfl

/-- A byte outside `storeBytes m i` (or at or above 2^32) is not one `i` can write on `m`. -/
theorem notStored_storeBytes (m : Machine) (i : Instr) (x : Nat) (hx : x ∉ storeBytes m i ∨ 2 ^ 32 ≤ x) :
    Fast_Arch_Proof.NotStored m i x := by
  intro imm rs2 rs1 width hi
  unfold storeBytes at hx
  rw [hi] at hx
  rcases hx with hx | hx
  · rw [Fast_Arch_Proof.notMem_range] at hx
    rcases hx with hx | hx
    · exact .inl hx
    · exact .inr (.inl hx)
  · exact .inr (.inr hx)

/-- The machine of `r` differs from `m` only at the bytes of `r` (and at or above 2^32). -/
def FrameOK (m : Machine) (r : (Step × Machine) × List Nat) : Prop :=
  ∀ x, x ∉ r.2 ∨ 2 ^ 32 ≤ x → r.1.2.mem x = m.mem x

/-- **The frame of `runHartFP`**: its machine changes memory only at its bytes, those of the store of the
instruction it executed (and below 2^32). -/
theorem runHartFP_frame (m : Machine) : FrameOK m (runHartFP m) := by
  unfold runHartFP
  split
  · intro x _; rfl
  · split
    · intro x _; rfl
    · dsimp only
      split
      · split
        · intro x _; rfl
        · intro x hx
          exact Fast_Arch_Proof.execute_mem _ _ x (notStored_storeBytes _ _ x hx)
      · intro x _; rfl
    · dsimp only
      intro x hx
      exact Fast_Arch_Proof.execute_mem _ _ x (notStored_storeBytes _ _ x hx)

/-- **The frame of `driverStepFP`**: a driver step changes memory only at `driverStepFP`'s bytes (the bytes of the
store of the instruction the step executed; none for any other step) and at or above 2^32. For every machine and
step. -/
theorem driverStepFP_frame (a a' : Machine) (n n' : Nat) (fp : List Nat)
    (h : driverStepFP a n = (some (a', n'), fp)) : ∀ x, x ∉ fp ∨ 2 ^ 32 ≤ x → a'.mem x = a.mem x := by
  have h1 : driverStep a n = some (a', n') := by rw [← driverStepFP_fst, h]
  have h2 : (runHartFP { a with minstret_increment := should_inc_minstret a a.priv }).2 = fp :=
    congrArg Prod.snd h
  intro x hx
  unfold driverStep at h1
  split at h1
  · simp at h1
  · rename_i w m hts
    obtain ⟨hw, -, hmem⟩ := Fast_Arch_Proof.try_step_stepped a m w hts
    have hm : m.mem x = a.mem x := by
      rw [hmem, ← runHartFP_fst]
      exact runHartFP_frame _ x (h2 ▸ hx)
    subst hw
    simp only [Bool.false_eq_true, ↓reduceIte] at h1
    split at h1 <;> simp only [Option.some.injEq, Prod.mk.injEq] at h1 <;> obtain ⟨rfl, rfl⟩ := h1
    · rw [Fast_Arch_Proof.tick_clock_mem]; exact hm
    · exact hm

/-! ## The fold -/

/-- **The fold keeps the memory**: from a machine `a` whose memory is the table's over `base`, after a driver step
from `a` to `a'` with its bytes `fp` (`driverStepFP`), the table after the fold of `fp` holds `a'`'s memory at every
address. For every machine and step: the step changes memory only at those bytes (`driverStepFP_frame`), and the
fold writes them as the step left them. -/
theorem fold_mem (t : Pages) (base : LIFT.Mem) (a a' : RV32_Arch_Model.Machine) (n n' : Nat) (fp : List Nat)
    (hm : a.mem = overlay t base) (h : driverStepFP a n = (some (a', n'), fp)) :
    overlay (fold t base fp a') base = a'.mem := by
  have hframe := driverStepFP_frame a a' n n' fp h
  funext y
  unfold fold
  rw [overlay_setBytes_map]
  split
  · rfl
  · rename_i hy
    rw [hframe y (.inl hy), hm]

end LIFTRV32Sail.Arch_Engine
