/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: RV32_Arch_Model's step, framed

What `RV32_Arch_Model`'s driver step does not change, proved once for every step:
- memory changes only at the bytes of the instruction's store (`footprint`), and only below 2^32;
- after a step, `nextPC` equals `pc`;
- the driver's tick count stays 0 or 1.

The slow path (`Slow.lean`) needs these to convert `RV32_Arch_Model`'s state back to `Fast_Engine`'s.
-/
import LIFTRV32Sail.Fast_Engine.Step
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail RV32_Arch_Model LIFTRV

@[simp] theorem setCsr_mem (m : Machine) (c : Csr) : (m.setCsr c).mem = m.mem := rfl
@[simp] theorem wX_bits_mem (m : Machine) (r v) : (wX_bits m r v).mem = m.mem := rfl
@[simp] theorem set_next_pc_mem (m : Machine) (p) : (set_next_pc m p).mem = m.mem := rfl
@[simp] theorem tick_pc_mem (m : Machine) : (tick_pc m).mem = m.mem := rfl
@[simp] theorem clint_dispatch_mem (m : Machine) : (clint_dispatch m).mem = m.mem := rfl
@[simp] theorem tick_clock_mem (m : Machine) : (tick_clock m).mem = m.mem := by
  unfold tick_clock; split <;> rfl

theorem trap_handler_mem (m : Machine) (p i c pc info) : (trap_handler m p i c pc info).2.mem = m.mem := by
  unfold trap_handler; split <;> rfl
theorem exception_handler_mem (m : Machine) (p c pc) : (exception_handler m p c pc).2.mem = m.mem := by
  unfold exception_handler; split
  · exact trap_handler_mem ..
  · rfl
  · rfl
theorem handle_exception_mem (m : Machine) (v e) : (handle_exception m v e).mem = m.mem := by
  unfold handle_exception; simp only [set_next_pc_mem]; exact exception_handler_mem ..
theorem handle_interrupt_mem (m : Machine) (i p) : (handle_interrupt m i p).mem = m.mem := by
  unfold handle_interrupt; simp only [set_next_pc_mem]; exact trap_handler_mem ..
theorem write_CSR_mem (m : Machine) (c v) : (write_CSR m c v).2.mem = m.mem := by
  unfold write_CSR; split <;> first | rfl | (simp [set_mtvec, set_xepc])
theorem doCSR_mem (m : Machine) (c v rd op w) : (doCSR m c v rd op w).2.mem = m.mem := by
  unfold doCSR; split
  · rfl
  · split <;> simp [write_CSR_mem]
theorem jump_to_mem (m : Machine) (t) : (jump_to m t).2.mem = m.mem := by
  unfold jump_to; split <;> rfl

theorem writeBytes_other (mem : LIFT.Mem) (a : Nat) (n : Nat) (v : BitVec (8 * n)) (x : Nat)
    (h : x < a ∨ a + n ≤ x) : writeBytes mem a n v x = mem x := by
  induction n generalizing mem a with
  | zero => rfl
  | succ n ih =>
    simp only [writeBytes]
    rw [ih _ _ _ (by omega)]
    have : x ≠ a := by omega
    simp [LIFT.Mem.write, this]

theorem clint_store_mem (m : Machine) (p w d) : (clint_store m p w d).2.mem = m.mem := by
  unfold clint_store; dsimp only; repeat' split
  all_goals rfl
theorem htif_store_mem (m : Machine) (p w d) : (htif_store m p w d).2.mem = m.mem := by
  unfold htif_store; dsimp only; repeat' split
  all_goals rfl
theorem mmio_write_mem (m : Machine) (p w d) : (mmio_write m p w d).2.mem = m.mem := by
  unfold mmio_write; split
  · exact clint_store_mem ..
  · split
    · exact htif_store_mem ..
    · rfl

/-- An access below 2^32 inside RAM or the ROM ends at or below 2^32 (`Platform.ram_fits`,
`Platform.rom_fits`). -/
theorem within_phys_mem_bound (pl : Platform) (p : physaddr) (hp : p.toNat < 2 ^ 32) (w : Nat)
    (h : within_phys_mem pl p w = true) : p.toNat + w ≤ 2 ^ 32 := by
  have h1 := pl.ram_fits
  have h2 := pl.rom_fits
  unfold within_phys_mem at h
  simp at h; omega

theorem checked_mem_write_mem (m : Machine) (p : physaddr) (hp : p.toNat < 2 ^ 32) (w d) (x : Nat)
    (h : x < p.toNat ∨ p.toNat + w ≤ x ∨ 2 ^ 32 ≤ x) : (checked_mem_write m p w d).2.mem x = m.mem x := by
  unfold checked_mem_write
  split
  · rw [mmio_write_mem]
  · split
    · rename_i hpm
      have := within_phys_mem_bound m.plat p hp w hpm
      exact writeBytes_other _ _ _ _ _ (by omega)
    · rfl

theorem translateAddr_eq (m : Machine) (v : BitVec 32) (ac) : translateAddr m v ac = .Ok (v.zeroExtend 34) := by
  unfold translateAddr; split <;> rfl

/-- A store's memory effect: only bytes `[vaddr, vaddr + width)` below 2^32 change. -/
theorem vmem_write_mem (m : Machine) (rs : regidx) (off : BitVec 32) (width : Nat) (d) (acc) (x : Nat)
    (h : x < (ext_data_get_addr m rs off).toNat ∨ (ext_data_get_addr m rs off).toNat + width ≤ x ∨ 2 ^ 32 ≤ x) :
    (vmem_write m rs off width d acc).2.mem x = m.mem x := by
  unfold vmem_write
  dsimp only
  split
  · rfl
  · unfold vmem_write_addr
    rw [translateAddr_eq]
    dsimp only
    unfold mem_write_value
    have hlt := (ext_data_get_addr m rs off).isLt
    have hx := checked_mem_write_mem m ((ext_data_get_addr m rs off).zeroExtend 34)
      (by simp [BitVec.toNat_setWidth]; rw [Nat.mod_eq_of_lt (by omega)]; omega) width d x
      (by simp [BitVec.toNat_setWidth]; rw [Nat.mod_eq_of_lt (by omega)]; omega)
    split <;> rename_i heq <;> rw [heq] at hx <;> exact hx


/-- The effective address of a store or load. -/
abbrev eaOf (m : Machine) (rs1 : regidx) (imm : BitVec 12) : Nat := (rX_bits m rs1 + imm.signExtend 32).toNat

/-- `x` is not a byte the instruction `i` can write on `m`: not a byte of its store, when its base
instruction (`expandC`: itself, or the base instruction of a compressed one) is a store. -/
def NotStored (m : Machine) (i : Instr) (x : Nat) : Prop :=
  ∀ imm rs2 rs1 width, expandC i = .STORE imm rs2 rs1 width →
    x < eaOf m rs1 imm ∨ eaOf m rs1 imm + width ≤ x ∨ 2 ^ 32 ≤ x

/-- The base instruction of any instruction is not a compressed one. -/
theorem isC_expandC (i : Instr) : isC (expandC i) = false := by
  cases i <;> rfl

/-- `execute_mem` for an instruction that is not compressed. -/
theorem execute_mem_base (m : Machine) (i : Instr) (x : Nat) (hc : isC i = false)
    (h : ∀ imm rs2 rs1 width, i = .STORE imm rs2 rs1 width →
      x < eaOf m rs1 imm ∨ eaOf m rs1 imm + width ≤ x ∨ 2 ^ 32 ≤ x) :
    (execute m i).2.mem x = m.mem x := by
  cases i with
  | STORE imm rs2 rs1 width =>
    have h := h imm rs2 rs1 width rfl
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE
    dsimp only
    have := vmem_write_mem m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write x h
    split <;> rename_i heq <;> rw [heq] at this <;> exact this
  | JAL imm rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_mem m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all
  | JALR imm rs1 rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_mem m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | rfl | exact congrFun (jump_to_mem _ _) x
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> rfl
  | MRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_MRET; dsimp only
    split
    · rfl
    · simp only [set_next_pc_mem]; rw [exception_handler_mem]
  | SRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | rfl | exact congrFun (exception_handler_mem _ _ _ _) x
  | WFI => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> rfl
  | CSRReg csr rs1 rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRReg; rw [doCSR_mem]
  | CSRImm csr imm rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRImm; rw [doCSR_mem]
  | _ => first | (cases hc; done) | (simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; rfl)

theorem execute_mem (m : Machine) (i : Instr) (x : Nat) (h : NotStored m i x) :
    (execute m i).2.mem x = m.mem x := by
  rw [execute_expandC]
  exact execute_mem_base m (expandC i) x (isC_expandC i) h

theorem notMem_range (e w x : Nat) : x ∉ (List.range w).map (e + ·) ↔ x < e ∨ e + w ≤ x := by
  simp only [List.mem_map, List.mem_range, not_exists, not_and]
  constructor
  · intro h; by_cases h1 : x < e
    · exact .inl h1
    · right; by_cases h2 : e + w ≤ x
      · exact h2
      · exact absurd (by omega : e + (x - e) = x) (h (x - e) (by omega))
  · intro h k hk; omega


theorem fetch_minc (a : Machine) (b : Bool) : fetch { a with minstret_increment := b } = fetch a := rfl
theorem ext_decode_minc (a : Machine) (b : Bool) (w) : ext_decode { a with minstret_increment := b } w = ext_decode a w := rfl

/-- Every parcel decodes to a compressed instruction (`C_ILLEGAL` included). -/
theorem isC_ext_decode_compressed (h : BitVec 16) : isC (ext_decode_compressed h) = true := by
  unfold ext_decode_compressed
  simp only []
  repeat' split
  all_goals rfl

/-- A 32-bit word never decodes to a compressed instruction, so it is its own base instruction. -/
theorem expandC_ext_decode (m : Machine) (w : BitVec 32) : expandC (ext_decode m w) = ext_decode m w := by
  unfold ext_decode
  simp only []
  repeat' split
  all_goals rfl

theorem ext_decode_compressed_ne_store (h : BitVec 16) imm rs2 rs1 width :
    ext_decode_compressed h ≠ .STORE imm rs2 rs1 width := by
  intro he; have := isC_ext_decode_compressed h; rw [he] at this; cases this

/-- No parcel decodes to `C_UNSUPPORTED` (since M4's C slice). -/
theorem ext_decode_compressed_ne_unsupported (h h' : BitVec 16) :
    ext_decode_compressed h ≠ .C_UNSUPPORTED h' := by
  intro he; have := isC_ext_decode_compressed h; rw [he] at this; cases this

theorem run_hart_active_mem (a : Machine) (b : Bool) (x : Nat)
    (hx : x ∉ LIFTRV32Sail.Fast_Engine.footprint a ∨ 2 ^ 32 ≤ x) :
    (run_hart_active { a with minstret_increment := b }).2.mem x = a.mem x := by
  unfold run_hart_active
  dsimp only
  split
  · rfl
  · rw [fetch_minc]
    split
    · rfl
    · rename_i hh hf
      split
      · split
        · rfl
        · apply execute_mem
          intro imm rs2 rs1 width hi
          unfold LIFTRV32Sail.Fast_Engine.footprint at hx
          simp only [hf, hi] at hx
          rcases hx with hx | hx
          · rw [notMem_range] at hx; rcases hx with hx | hx
            · exact .inl hx
            · exact .inr (.inl hx)
          · exact .inr (.inr hx)
      · rfl
    · rename_i w hf
      apply execute_mem
      intro imm rs2 rs1 width hi
      rw [ext_decode_minc, expandC_ext_decode] at hi
      unfold LIFTRV32Sail.Fast_Engine.footprint at hx
      simp only [hf, hi] at hx
      rcases hx with hx | hx
      · rw [notMem_range] at hx; rcases hx with hx | hx
        · exact .inl hx
        · exact .inr (.inl hx)
      · exact .inr (.inr hx)


/-- What a step of `try_step` that did not stop leaves: the memory of `run_hart_active`'s machine,
`nextPC = pc`, and no waiting. -/
theorem try_step_stepped (a a' : Machine) (w : Bool) (h : try_step a = .stepped w a') :
    w = false ∧ a'.nextPC = a'.pc ∧
    ∀ x, a'.mem x = (run_hart_active { a with minstret_increment := should_inc_minstret a a.priv }).2.mem x := by
  unfold try_step at h
  dsimp only at h
  rcases hr : run_hart_active { a with minstret_increment := should_inc_minstret a a.priv } with ⟨sv, m1⟩
  rw [hr] at h
  dsimp only at h
  cases sv with
  | Step_Unsupported_C hh => simp at h
  | Step_Pending_Interrupt i p =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    refine ⟨rfl, ?_, ?_⟩
    · split <;> rfl
    · intro x; split <;> exact congrFun (handle_interrupt_mem _ _ _) x
  | Step_Fetch_Failure v e =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    refine ⟨rfl, ?_, ?_⟩
    · split <;> rfl
    · intro x; split <;> exact congrFun (handle_exception_mem _ _ _) x
  | Step_Execute r ib =>
    cases r with
    | Trap p c pc =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      refine ⟨rfl, ?_, ?_⟩
      · split <;> rfl
      · intro x; split <;> exact congrFun (exception_handler_mem _ _ _ _) x
    | Memory_Exception v e =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      refine ⟨rfl, ?_, ?_⟩
      · split <;> rfl
      · intro x; split <;> exact congrFun (handle_exception_mem _ _ _) x
    | Illegal_Instruction =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      refine ⟨rfl, ?_, ?_⟩
      · split <;> rfl
      · intro x; split <;> exact congrFun (handle_exception_mem _ _ _) x
    | _ =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      refine ⟨rfl, ?_, ?_⟩
      · split <;> rfl
      · intro x; split <;> rfl

/-- `driverStep`: the memory changes only at the bytes of the step's store (below 2^32); `nextPC`
is `pc`; the count stays 0 or 1. -/
theorem driverStep_frame (a a' : Machine) (n n' : Nat) (h : driverStep a n = some (a', n')) :
    (∀ x, x ∉ LIFTRV32Sail.Fast_Engine.footprint a ∨ 2 ^ 32 ≤ x → a'.mem x = a.mem x) ∧
    a'.nextPC = a'.pc ∧ (n ≤ 1 → n' ≤ 1) := by
  unfold driverStep at h
  split at h
  · simp at h
  · rename_i w m hts
    obtain ⟨hw, hpc, hmem⟩ := try_step_stepped a m w hts
    subst hw
    simp only [Bool.false_eq_true, ↓reduceIte] at h
    split at h <;> simp only [Option.some.injEq, Prod.mk.injEq] at h <;> obtain ⟨rfl, rfl⟩ := h
    · refine ⟨fun x hx => ?_, ?_, fun _ => by omega⟩
      · rw [tick_clock_mem, hmem]; exact run_hart_active_mem a _ x hx
      · unfold tick_clock clint_dispatch; split <;> exact hpc
    · refine ⟨fun x hx => ?_, hpc, ?_⟩
      · rw [hmem]; exact run_hart_active_mem a _ x hx
      · intro hn; rename_i hne; simp [plat_insns_per_tick] at hne; omega

/-! ## No step changes the platform

`Machine.plat` (Sail's `plat_*` registers) is never assigned: each function below builds its machine
with `{ m with ... }` on other fields. The chain mirrors the memory's above. -/

@[simp] theorem setCsr_plat (m : Machine) (c : Csr) : (m.setCsr c).plat = m.plat := rfl
@[simp] theorem wX_bits_plat (m : Machine) (r v) : (wX_bits m r v).plat = m.plat := rfl
@[simp] theorem set_next_pc_plat (m : Machine) (p) : (set_next_pc m p).plat = m.plat := rfl
@[simp] theorem tick_pc_plat (m : Machine) : (tick_pc m).plat = m.plat := rfl
@[simp] theorem clint_dispatch_plat (m : Machine) : (clint_dispatch m).plat = m.plat := rfl
@[simp] theorem tick_clock_plat (m : Machine) : (tick_clock m).plat = m.plat := by
  unfold tick_clock; split <;> rfl
theorem trap_handler_plat (m : Machine) (p i c pc info) : (trap_handler m p i c pc info).2.plat = m.plat := by
  unfold trap_handler; split <;> rfl
theorem exception_handler_plat (m : Machine) (p c pc) : (exception_handler m p c pc).2.plat = m.plat := by
  unfold exception_handler; split
  · exact trap_handler_plat ..
  · rfl
  · rfl
theorem handle_exception_plat (m : Machine) (v e) : (handle_exception m v e).plat = m.plat := by
  unfold handle_exception; simp only [set_next_pc_plat]; exact exception_handler_plat ..
theorem handle_interrupt_plat (m : Machine) (i p) : (handle_interrupt m i p).plat = m.plat := by
  unfold handle_interrupt; simp only [set_next_pc_plat]; exact trap_handler_plat ..
theorem write_CSR_plat (m : Machine) (c v) : (write_CSR m c v).2.plat = m.plat := by
  unfold write_CSR; split <;> first | rfl | (simp [set_mtvec, set_xepc])
theorem doCSR_plat (m : Machine) (c v rd op w) : (doCSR m c v rd op w).2.plat = m.plat := by
  unfold doCSR; split
  · rfl
  · split <;> simp [write_CSR_plat]
theorem jump_to_plat (m : Machine) (t) : (jump_to m t).2.plat = m.plat := by
  unfold jump_to; split <;> rfl
theorem clint_store_plat (m : Machine) (p w d) : (clint_store m p w d).2.plat = m.plat := by
  unfold clint_store; dsimp only; repeat' split
  all_goals rfl
theorem htif_store_plat (m : Machine) (p w d) : (htif_store m p w d).2.plat = m.plat := by
  unfold htif_store; dsimp only; repeat' split
  all_goals rfl
theorem mmio_write_plat (m : Machine) (p w d) : (mmio_write m p w d).2.plat = m.plat := by
  unfold mmio_write; split
  · exact clint_store_plat ..
  · split
    · exact htif_store_plat ..
    · rfl
theorem checked_mem_write_plat (m : Machine) (p w d) : (checked_mem_write m p w d).2.plat = m.plat := by
  unfold checked_mem_write; split
  · exact mmio_write_plat ..
  · split <;> rfl
theorem vmem_write_plat (m : Machine) (rs : regidx) (off : BitVec 32) (width : Nat) (d) (acc) :
    (vmem_write m rs off width d acc).2.plat = m.plat := by
  unfold vmem_write; dsimp only; split
  · rfl
  · unfold vmem_write_addr; rw [translateAddr_eq]; dsimp only; unfold mem_write_value
    have hx := checked_mem_write_plat m ((ext_data_get_addr m rs off).zeroExtend 34) width d
    split <;> rename_i heq <;> rw [heq] at hx <;> exact hx

/-- `execute_plat` for an instruction that is not compressed. -/
theorem execute_plat_base (m : Machine) (i : Instr) (hc : isC i = false) : (execute m i).2.plat = m.plat := by
  cases i with
  | STORE imm rs2 rs1 width =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_plat m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write
    split <;> rename_i heq <;> rw [heq] at this <;> exact this
  | JAL imm rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_plat m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all
  | JALR imm rs1 rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_plat m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | rfl | exact jump_to_plat _ _
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> rfl
  | MRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_MRET; dsimp only
    split
    · rfl
    · simp only [set_next_pc_plat]; rw [exception_handler_plat]
  | SRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | rfl | exact exception_handler_plat _ _ _ _
  | WFI => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> rfl
  | CSRReg csr rs1 rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRReg; rw [doCSR_plat]
  | CSRImm csr imm rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRImm; rw [doCSR_plat]
  | _ => first | (cases hc; done) | (simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; rfl)

/-- **No instruction changes the platform.** -/
theorem execute_plat (m : Machine) (i : Instr) : (execute m i).2.plat = m.plat := by
  rw [execute_expandC]
  exact execute_plat_base m (expandC i) (isC_expandC i)

theorem run_hart_active_plat (a : Machine) : (run_hart_active a).2.plat = a.plat := by
  unfold run_hart_active
  dsimp only
  split
  · rfl
  · split
    · rfl
    · split
      · split
        · rfl
        · exact execute_plat _ _
      · rfl
    · exact execute_plat _ _

/-- **No step of `try_step` changes the platform.** -/
theorem try_step_plat (a a' : Machine) (w : Bool) (h : try_step a = .stepped w a') : a'.plat = a.plat := by
  unfold try_step at h
  dsimp only at h
  have hp := run_hart_active_plat { a with minstret_increment := should_inc_minstret a a.priv }
  rcases hr : run_hart_active { a with minstret_increment := should_inc_minstret a a.priv } with ⟨sv, m1⟩
  rw [hr] at h hp
  dsimp only at h hp
  cases sv with
  | Step_Unsupported_C hh => simp at h
  | Step_Pending_Interrupt i p =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    split <;> simp [handle_interrupt_plat, hp]
  | Step_Fetch_Failure v e =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    split <;> simp [handle_exception_plat, hp]
  | Step_Execute r ib =>
    cases r with
    | Trap p c pc =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [exception_handler_plat, hp]
    | Memory_Exception v e =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [handle_exception_plat, hp]
    | Illegal_Instruction =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [handle_exception_plat, hp]
    | _ =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [hp]

/-- **No driver step changes the platform.** -/
theorem driverStep_plat (a a' : Machine) (n n' : Nat) (h : driverStep a n = some (a', n')) :
    a'.plat = a.plat := by
  unfold driverStep at h
  split at h
  · simp at h
  · rename_i w m hts
    have := try_step_plat a m w hts
    obtain ⟨hw, -, -⟩ := try_step_stepped a m w hts
    subst hw
    simp only [Bool.false_eq_true, ↓reduceIte] at h
    split at h <;> simp only [Option.some.injEq, Prod.mk.injEq] at h <;> obtain ⟨rfl, rfl⟩ := h
    · rw [tick_clock_plat, this]
    · exact this

/-! ## `RV32_Arch_Model` never stops (milestone M4: C)

Before M4's C slice, a compressed instruction other than the all-zero one decoded to `C_UNSUPPORTED`
and `RV32_Arch_Model`'s step stopped there (`TryStep.unsupported`, `driverStep = none`). No parcel decodes to it
any more, so every step steps. -/

/-- `run_hart_active` never gives `Step_Unsupported_C`. -/
theorem run_hart_active_ne_unsupported (a : Machine) (h : BitVec 16) :
    (run_hart_active a).1 ≠ .Step_Unsupported_C h := by
  unfold run_hart_active
  dsimp only
  split
  · simp
  · split
    · simp
    · rename_i hh _
      split
      · split
        · rename_i h' he; exact absurd he (ext_decode_compressed_ne_unsupported hh h')
        · simp
      · simp
    · simp

/-- **`RV32_Arch_Model`'s step never stops**: `try_step` always steps (every compressed instruction is modelled). -/
theorem try_step_ne_unsupported (a : Machine) (h : BitVec 16) : try_step a ≠ .unsupported h := by
  have hne := run_hart_active_ne_unsupported { a with minstret_increment := should_inc_minstret a a.priv }
  unfold try_step
  dsimp only
  rcases hr : run_hart_active { a with minstret_increment := should_inc_minstret a a.priv } with ⟨sv, m1⟩
  rw [hr] at hne
  dsimp only
  cases sv with
  | Step_Unsupported_C hh => exact absurd rfl (hne hh)
  | Step_Execute r ib => cases r <;> simp
  | _ => simp

/-- **`RV32_Arch_Model`'s driver step never stops** (`none` was a compressed instruction `RV32_Arch_Model` did not model). -/
theorem driverStep_isSome (a : Machine) (n : Nat) : (driverStep a n).isSome = true := by
  unfold driverStep
  split
  · rename_i h hts; exact absurd hts (try_step_ne_unsupported a h)
  · split <;> (dsimp only; split <;> rfl)

end LIFTRV32Sail.Fast_Arch_Proof
