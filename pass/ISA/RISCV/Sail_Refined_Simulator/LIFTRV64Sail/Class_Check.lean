/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the class check (`lift_run64 check:class`)

The theorems about the whole machine (`Sail_Bridge.Rel.try_step64`, `lift_eq_sail_to_end64_run`,
`lift_eq_sail_to_end_from_image64_run`, `engine_eq_sail_to_end_from_image64`) hold for runs whose every step is in the
class `StepOK64` (`Sail_Bridge/Step.lean`), a predicate on `RV64_Arch_Model`'s machine alone. This module computes it:
- `stepFail m`: `none` when the step from `m` is in the class, else the first condition that fails, in the class's
  order (`Fail`): Sail's interrupt assertion (`IntrOK`); when no interrupt is pending, the fetch (`FetchOK`: each
  parcel's Sv39 walk reads only RAM outside the CLINT and the HTIF window, and the parcel, at its physical address, is
  in RAM outside them or outside every memory and window); the executed instruction's data access (`MemSide`: a
  load's, LR's, store's or SC's walk, and its bytes in RAM outside the windows or a device access, `devOK`; an AMO's
  `ReadWrite` translation successful, into aligned RAM outside the windows). Each piece mirrors one predicate of the bridge (`memOK` is `MemOK`, `devOK`
  is `DevOK`, `walkFail` is `WalkOK`, `xlatFail` is `XlatW`, ...). The bridge proves `stepFail m = none → StepOK64 m`
  (`Sail_Bridge.stepFail_sound`, `Sail_Bridge/ClassCheck.lean`), kernel-only.
- `classOKP n pages m cnt`: every step of the runner's loop (`Run.run`) before HTIF's end passes `stepFail`, the shape
  of the bridge's `RunOKP`; the bridge proves `classOKP … = true → RunOKP …` and `RunOK …`, and from them Sail's end for
  the runner's loop and for every engine with LIFT's contract (`Sail_Bridge/ClassCheck.lean`).
- `classLoop`: what `lift_run64 check:class` runs. It is `Run.run` (with the registers compacted after each step, as
  `arch`; `classLoop_run`), with `stepFail` on the machine each step starts from; it keeps the first step outside the
  class and counts them. `classLoop_first`: when it reports no step outside the class, `classOKP` holds of the run.

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`, which gates its theorems).
-/
import LIFTRV64Sail.Engine

namespace LIFTRV64Sail.Class_Check

open LIFTRV RV64_Arch_Model

/-! ## Why a step is outside the class -/

/-- The kind of a data access. -/
inductive Acc where
  | load | store | amo
  deriving Repr, DecidableEq

/-- **Why a step is outside the class**, the first condition of `StepOK64` that fails. -/
inductive Fail where
  /-- Sail's interrupt assertion fails: S is off and `mideleg` is not 0 (`IntrOK`). -/
  | intr
  /-- The Sv39 walk of the fetch at `va` reads the PTE at `pte`, which is not 8 bytes of RAM outside the windows. -/
  | fetchWalk (va pte : BitVec 64)
  /-- The parcel fetched at `va` is at the physical address `pa`, neither in RAM outside the windows nor outside RAM,
  ROM and the windows (in ROM or in a window). -/
  | fetchMem (va pa : BitVec 64)
  /-- The Sv39 walk of the data access at `va` reads the PTE at `pte`, not 8 bytes of RAM outside the windows. -/
  | dataWalk (k : Acc) (va pte : BitVec 64)
  /-- The data access of `w` bytes at `va` is at the physical address `pa`: for a load or a store, neither in RAM
  outside the windows nor a device access (1, 2, 4 or 8 bytes in the CLINT or HTIF's window, or outside every memory
  and window); for an AMO, not aligned in RAM outside the windows. -/
  | dataMem (k : Acc) (va pa : BitVec 64) (w : Nat)
  /-- The AMO's `ReadWrite` translation of `va` faults. -/
  | amoFault (va : BitVec 64)
  deriving Repr, DecidableEq

/-! ## The checks, one per predicate of the class -/

/-- `MemOK`: `n` bytes at `x`, `n > 0`, in RAM, outside the CLINT and the HTIF window. -/
def memOK (a : Machine) (x : BitVec 64) (n : Nat) : Bool :=
  decide (0 < n) && decide (plat_ram_base ≤ x.toNat) && decide (x.toNat + n ≤ plat_ram_base + plat_ram_size) &&
    !within_mmio_readable a x n && !within_mmio_writable a x n

/-- `DevOK`: 1, 2, 4 or 8 bytes in the CLINT or HTIF's window, or outside RAM, ROM and both windows. -/
def devOK (a : Machine) (x : BitVec 64) (n : Nat) : Bool :=
  (n == 1 || n == 2 || n == 4 || n == 8) && (within_mmio_readable a x n || !within_phys_mem x n)

/-- `FetchFault`: a parcel outside RAM, ROM and the windows (the fetch's access fault). -/
def fetchFault (a : Machine) (pa : BitVec 64) : Bool :=
  !within_mmio_readable a pa 2 && !within_phys_mem pa 2

/-- `AmoArch`: an AMO's bytes aligned, in RAM, outside the windows. -/
def amoArch (a : Machine) (x : BitVec 64) (w : Nat) : Bool :=
  memOK a x w && decide (0x80000000 ≤ x.toNat) && decide (x.toNat + w ≤ 0x100000000) && decide (x.toNat % w = 0)

/-- The PTE address a walk reads at `level` from the table `base` (the bridge's `pteAddr`). -/
def pteAddr (vpn : BitVec 27) (base : BitVec 44) (level : Nat) : BitVec 64 :=
  ((base ++ vpn.extractLsb' (level * 9) 9) ++ 0#3).zeroExtend 64

/-- `WalkOK`: the first PTE address the walk from `base` at `level` reads that is not 8 bytes of RAM outside the
windows, or `none`. The walk reads the next level's PTE only below a valid PTE that is not a leaf. -/
def walkFail (a : Machine) (vpn : BitVec 27) : BitVec 44 → Nat → Option (BitVec 64)
  | base, 0 => if memOK a (pteAddr vpn base 0) 8 then none else some (pteAddr vpn base 0)
  | base, l + 1 =>
    if memOK a (pteAddr vpn base (l + 1)) 8 then
      let pte := readBytes a.mem 8 (pteAddr vpn base (l + 1)).toNat
      let pte : BitVec 64 := pte.cast (by decide)
      if !pte_is_invalid a (pte.extractLsb 7 0) (ext_bits_of_PTE pte) && pte_is_non_leaf (pte.extractLsb 7 0) then
        walkFail a vpn (PPN_of_PTE pte) l
      else none
    else some (pteAddr vpn base (l + 1))

/-- `XlatW`: where the access's translation mode is Sv39, the walk's first PTE address outside the class, or `none`. -/
def xlatFail (a : Machine) (v : BitVec 64) (ac : AccessType) : Option (BitVec 64) :=
  if translationMode a (effectivePrivilege ac a.csr.mstatus a.priv) = .Sv39 then
    walkFail a (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) (_get_Satp64_PPN a.csr.satp) 2
  else none

/-- `LoadOK` (`ac = .Read`) and `StoreOK` (`ac = .Write`): the translation in the class, and the bytes at its physical
address in RAM outside the windows or a device access (`devOK`). -/
def dataFail (k : Acc) (a : Machine) (x : BitVec 64) (w : Nat) (ac : AccessType) : Option Fail :=
  match xlatFail a x ac with
  | some p => some (.dataWalk k x p)
  | none =>
    match xlatPA a x ac with
    | .Ok pa => if memOK a pa w || devOK a pa w then none else some (.dataMem k x pa w)
    | .Err _ => none

/-- `AmoAccOK`: the `ReadWrite` translation in the class and successful, at an aligned address in RAM outside the
windows. -/
def amoFail (a : Machine) (x : BitVec 64) (w : Nat) : Option Fail :=
  match xlatFail a x .ReadWrite with
  | some p => some (.dataWalk .amo x p)
  | none =>
    match xlatPA a x .ReadWrite with
    | .Ok pa => if amoArch a pa w then none else some (.dataMem .amo x pa w)
    | .Err _ => some (.amoFault x)

/-- `MemSide`: the data access of the instruction the step executes, on the machine after the fetch. -/
def memSideFail (a : Machine) : Instr → Option Fail
  | .LOAD imm rs1 _ _ w => dataFail .load a (rX_bits a rs1 + imm.signExtend 64) w .Read
  | .STORE imm _ rs1 w => dataFail .store a (rX_bits a rs1 + imm.signExtend 64) w .Write
  | .LOADRES _ _ rs1 w _ => dataFail .load a (rX_bits a rs1) w .Read
  | .STORECON _ _ _ rs1 w _ => dataFail .store a (rX_bits a rs1) w .Write
  | .AMO _ _ _ _ rs1 w _ => amoFail a (rX_bits a rs1) w
  | .C_LW uimm rsc _ =>
    dataFail .load a (rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4 .Read
  | .C_LD uimm rsc _ =>
    dataFail .load a (rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8 .Read
  | .C_SW uimm rsc1 _ =>
    dataFail .store a (rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4 .Write
  | .C_SD uimm rsc1 _ =>
    dataFail .store a (rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8 .Write
  | .C_LWSP uimm _ => dataFail .load a (rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4 .Read
  | .C_LDSP uimm _ => dataFail .load a (rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8 .Read
  | .C_SWSP uimm _ => dataFail .store a (rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4 .Write
  | .C_SDSP uimm _ => dataFail .store a (rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8 .Write
  | _ => none

/-- The pc is misaligned for this `misa` (the bridge's `Misaligned`). -/
def misaligned (a : Machine) : Bool :=
  access a.pc 1 != 0#1 && !currentlyEnabled a .Ext_Zca

/-- `FetchOK`: a misaligned pc, or each parcel's translation in the class and the parcel, at its physical address,
outside every memory and window (the access fault) or in RAM outside the windows (the second parcel translated on the
machine after the first one's TLB fill). -/
def fetchFail (a : Machine) : Option Fail :=
  if misaligned a then none
  else
    match xlatFail a a.pc .InstructionFetch with
    | some p => some (.fetchWalk a.pc p)
    | none =>
      match xlatPA a a.pc .InstructionFetch with
      | .Err _ => none
      | .Ok pa =>
        if fetchFault a pa then none
        else if !memOK a pa 2 then some (.fetchMem a.pc pa)
        else if isRVC (readBytes a.mem 2 pa.toNat) then none
        else
          match xlatFail a (a.pc + 2#64) .InstructionFetch with
          | some p => some (.fetchWalk (a.pc + 2#64) p)
          | none =>
            match xlatPA (xlatFill a a.pc .InstructionFetch) (a.pc + 2#64) .InstructionFetch with
            | .Err _ => none
            | .Ok pa2 => if memOK a pa2 2 || fetchFault a pa2 then none else some (.fetchMem (a.pc + 2#64) pa2)

/-- The instruction a step from `a` executes, if it executes one (the bridge's `instrOf`). -/
def stepInstr (a : Machine) : Option Instr :=
  match dispatchInterrupt a a.priv with
  | some _ => none
  | none =>
    match fetch a with
    | (.F_Error _ _, _) => none
    | (.F_RVC h, m) => if currentlyEnabled m .Ext_Zca then some (ext_decode_compressed h) else none
    | (.F_Base w, m) => some (ext_decode m w)

/-- `IntrOK`: S enabled, or no interrupt delegated. -/
def intrOK (a : Machine) : Bool :=
  currentlyEnabled a .Ext_S || a.csr.mideleg == 0#64

/-- **The class check of a step**: `none` when the step from `a` is in the class `StepOK64`, else the first
condition that fails. -/
def stepFail (a : Machine) : Option Fail :=
  if !intrOK a then some .intr
  else
    match dispatchInterrupt a a.priv with
    | some _ => none
    | none =>
      match fetchFail a with
      | some f => some f
      | none =>
        match stepInstr a with
        | none => none
        | some i => memSideFail (fetch a).2 i

/-- The machine `try_step` runs `run_hart_active` on (the class is asked of it). -/
def preStep (m : Machine) : Machine := { m with minstret_increment := should_inc_minstret m m.priv }

/-! ## Runs -/

/-- **The class check of a run of the runner's loop** (`Run.run`): every step before HTIF's end passes `stepFail`
(the shape of the bridge's `RunOKP`). -/
def classOKP : Nat → Std.HashMap Nat ByteArray → Machine → Nat → Bool
  | 0, _, _, _ => true
  | n + 1, pages, m, cnt =>
    m.htif.done ||
      ((stepFail (preStep m)).isNone &&
        classOKP n (Run.fold pages m (driverStep m cnt).1 (driverStep m cnt).2.1).1
          (Run.fold pages m (driverStep m cnt).1 (driverStep m cnt).2.1).2 (driverStep m cnt).2.2)

/-- A step outside the class: its number (the first step is 0), its pc and privilege, and why. -/
structure Outside where
  step : Nat
  pc   : BitVec 64
  priv : Priv
  fail : Fail

/-- **`lift_run64 check:class`'s loop**: `Run.run`, with the registers compacted after each step (as `arch`), and
before each step until HTIF's end, `stepFail` on the machine the step starts from. It returns the run's result, the
first step outside the class (its number counted from `k`) and the number of steps outside it (from `out`). -/
def classLoop (pages : Std.HashMap Nat ByteArray) (m : Machine) (cnt k : Nat) (first : Option Outside) (out : Nat) :
    Nat → (Machine × Nat × Run.Stop) × Option Outside × Nat
  | 0 => ((m, 0, .fuel), first, out)
  | n + 1 =>
    if m.htif.done then ((m, n + 1, .done), first, out)
    else
      let fo : Option Outside × Nat :=
        match stepFail (preStep m) with
        | none => (first, out)
        | some f => (match first with | some o => some o | none => some ⟨k, m.pc, m.priv, f⟩, out + 1)
      let (st, m', cnt') := driverStep m cnt
      let (pages, m') := Run.fold pages m st m'
      classLoop pages (compactX m') cnt' (k + 1) fo.1 fo.2 n

/-- The start of `classLoop` for a program image: the image's page table and `lift_run64`'s start machine with the
table's memory (as `archLoad`; it is `Run.start img tohost`, `classStart_eq`). -/
def classStart (img : HDLProof.Run.Image) (tohost : Option Nat) : Std.HashMap Nat ByteArray × Machine :=
  let pages := Run.pagesOfImage img
  (pages, { Run.start img tohost with mem := Run.memOfPages pages })

theorem classStart_eq (img : HDLProof.Run.Image) (tohost : Option Nat) :
    classStart img tohost = (Run.pagesOfImage img, Run.start img tohost) := rfl

/-- `compactX` leaves the machine as it is (`EngineSound.compactX_eq`, which `lift_run64` does not import). -/
theorem compactX_id (a : Machine) : compactX a = a := by
  simp [compactX]

/-- **`classLoop` runs `Run.run`**: the same machine, steps left and stop. -/
theorem classLoop_run : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : Machine) (cnt k : Nat)
    (first : Option Outside) (out : Nat), (classLoop pages m cnt k first out n).1 = Run.run pages m cnt n
  | 0, _, _, _, _, _, _ => rfl
  | n + 1, pages, m, cnt, k, first, out => by
    unfold classLoop Run.run
    split
    · rfl
    · simp only [compactX_id]
      exact classLoop_run n _ _ _ _ _ _

/-- **When `classLoop` reports no step outside the class, the run is in the class** (`classOKP`), and it started with
none. -/
theorem classLoop_first : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : Machine) (cnt k : Nat)
    (first : Option Outside) (out : Nat), (classLoop pages m cnt k first out n).2.1 = none →
      first = none ∧ classOKP n pages m cnt = true
  | 0, _, _, _, _, _, _, h => ⟨h, rfl⟩
  | n + 1, pages, m, cnt, k, first, out, h => by
    unfold classLoop at h
    simp only [classOKP]
    split at h
    · rename_i hd
      exact ⟨h, by simp [hd]⟩
    · rename_i hd
      simp only [compactX_id] at h
      have ih := classLoop_first n _ _ _ _ _ _ h
      cases hs : stepFail (preStep m) with
      | none =>
        rw [hs] at ih
        simp only at ih
        exact ⟨ih.1, by simp [hd, ih.2]⟩
      | some f =>
        rw [hs] at ih
        simp only at ih
        cases first <;> simp at ih

/-- **`lift_run64 check:class` on a program image**: when it reports no step outside the class, the runner's loop
from the image's start is in the class. -/
theorem classLoop_image (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat)
    (h : (classLoop (classStart img tohost).1 (classStart img tohost).2 0 0 none 0 n).2.1 = none) :
    classOKP n (Run.pagesOfImage img) (Run.start img tohost) 0 = true :=
  (classLoop_first n _ _ 0 0 none 0 h).2

/-! ## The report -/

def accName : Acc → String
  | .load => "load" | .store => "store" | .amo => "amo"

/-- `Fail` as `lift_run64`'s words: `why=<condition>` and its addresses. -/
def Fail.text : Fail → String
  | .intr => "why=intr"
  | .fetchWalk va pte => s!"why=fetch_walk va={Run.hexW va.toNat 16} pte={Run.hexW pte.toNat 16}"
  | .fetchMem va pa => s!"why=fetch_mem va={Run.hexW va.toNat 16} pa={Run.hexW pa.toNat 16}"
  | .dataWalk k va pte => s!"why={accName k}_walk va={Run.hexW va.toNat 16} pte={Run.hexW pte.toNat 16}"
  | .dataMem k va pa w => s!"why={accName k}_mem va={Run.hexW va.toNat 16} pa={Run.hexW pa.toNat 16} width={w}"
  | .amoFault va => s!"why=amo_fault va={Run.hexW va.toNat 16}"

def privLetter : Priv → String
  | .user => "U" | .supervisor => "S" | .machine => "M"

/-- The class part of `lift_run64 check:class`'s line. -/
def classText (first : Option Outside) (out : Nat) : String :=
  match first with
  | none => "class=inside"
  | some o =>
    s!"class=outside first_step={o.step} pc={Run.hexW o.pc.toNat 16} priv={privLetter o.priv} {o.fail.text} outside_steps={out}"

end LIFTRV64Sail.Class_Check
