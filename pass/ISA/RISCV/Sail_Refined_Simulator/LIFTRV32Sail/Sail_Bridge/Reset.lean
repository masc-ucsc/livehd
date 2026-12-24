/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the start, `RV32_Arch_Model.init` and Sail's start sequence

`startSeq_rel`: Sail's start sequence (`Sail_Oracle.startSeq`, the C emulator's `init_sail`:
`sail_model_init`, `set_pc_reset_address`, `enable_htif`, `init_model`, `init_boot_requirements`), run
on a Sail state whose registers are at their reset values (`RegsAtReset`) and whose RAM holds a
memory `mem` at every byte, succeeds. It ends in a state related by `Rel` to `RV32_Arch_Model.init` at the same
entry and `tohost` with memory `mem`, and it writes no memory. The entry must be even (`Rel` keeps
the pc even).

How it is proved: one statement at a time, with `simp` and lemmas that each rewrite the first
statement of a Sail action applied to a state (`bind_writeReg`, `bind_readReg_misa`, ...). Each
start function gets a lemma where its value or its loop needs one:
- `sail_model_init_eq`: the registers it writes, in order (`afterModelInit`);
- `config_is_valid_eq`: the configuration check passes on this memory map;
- `reset_misa_eq`: `misa` becomes 0x40001104 (RV32, I, M, C);
- `reset_pmp_eq`: the loop over the 64 PMP entries writes only `pmpcfg_n` (`intRange_loop`, by
  induction on Sail's integer-range loop);
- small values by kernel evaluation of closed terms (`decide +kernel`), one term at a time.
Then the registers of `Rel` are looked up through the sequence's writes, one register at a time.

Why not `bind` and `EStateM.bind` unfolded, as the step lemmas do: the kernel then checks each step
by evaluating it, and for a chain of register writes it computes hash-map inserts. Twenty writes took
a minute. The lemmas here are proved by rewriting, so the kernel only matches terms.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Norm
import LIFTRV32Sail.Sail_Oracle.Start

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-! ## Small steps -/

/-- Two writes to one register: the second one wins. -/
theorem setReg_setReg (s : St) (r : Register) (a b : RegisterType r) :
    (s.setReg r a).setReg r b = s.setReg r b := by
  simp only [St.setReg]
  congr 1
  apply Std.ExtDHashMap.ext_get?
  intro k
  simp only [Std.ExtDHashMap.get?_insert]
  split <;> simp

/-- Writing a register the value it holds changes nothing. -/
theorem setReg_self (s : St) (r : Register) (v : RegisterType r) (h : s.regs.get? r = some v) :
    s.setReg r v = s := by
  cases s with
  | mk regs cs mem tags cc out =>
    simp only [St.setReg, SequentialState.mk.injEq, and_true]
    apply Std.ExtDHashMap.ext_get?
    intro k
    simp only [Std.ExtDHashMap.get?_insert]
    split
    · rename_i hk
      have := eq_of_beq hk; subst this
      simp at h ⊢; rw [h]
    · rfl

/-- `readReg r` as the lookup of `r` in the map. -/
theorem readReg_get (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => EStateM.Result.ok v s
      | none => EStateM.Result.error .Unreachable s := by
  cases h : s.regs.get? r with
  | some v => exact readReg_of_get h
  | none =>
    simp [PreSail.readReg, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, throw, throwThe,
      MonadExceptOf.throw, EStateM.throw]

/-- A read of a register the map holds succeeds. -/
theorem readReg_isSome {r : Register} {s : St} (h : (s.regs.get? r).isSome) :
    ∃ v, (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s ∧ s.regs.get? r = some v := by
  obtain ⟨v, hv⟩ := Option.isSome_iff_exists.mp h
  exact ⟨v, readReg_of_get hv, hv⟩

/-! ### Sail's monad, one statement at a time

Each lemma below rewrites the first statement of a Sail action applied to a state, and is proved by
rewriting, not by `rfl`. `simp` with them (`start_simp`) steps through a start function and leaves
proof terms the kernel checks quickly: the kernel then never has to evaluate a step by unfolding
the monad (which made it compute hash-map inserts, about a minute for 20 writes). -/

theorem bind_writeReg {α : Type} (r : Register) (v : RegisterType r) (f : PUnit → SailM α) (s : St) :
    (Sail.writeReg r v >>= f) s = f () (s.setReg r v) := by
  show EStateM.bind _ f s = _
  simp only [EStateM.bind, Sail.writeReg, writeReg_eq]

theorem writeReg_apply (r : Register) (v : RegisterType r) (s : St) :
    (Sail.writeReg r v : SailM PUnit) s = .ok () (s.setReg r v) := by
  simp only [Sail.writeReg, writeReg_eq]

/-- A first statement that succeeds, with the state and value it gives. -/
theorem bind_of {α β : Type} {x : SailM α} {s : St} {a : α} {s' : St} (h : x s = .ok a s') (f : α → SailM β) :
    (x >>= f) s = f a s' := by
  show EStateM.bind x f s = _
  simp only [EStateM.bind, h]

/-- A read of a register the map holds, as the first statement. -/
theorem bind_readReg_of {α : Type} {r : Register} {s : St} (h : (s.regs.get? r).isSome) (d : RegisterType r)
    (f : RegisterType r → SailM α) : (Sail.readReg r >>= f) s = f ((s.regs.get? r).getD d) s := by
  obtain ⟨v, hv⟩ := Option.isSome_iff_exists.mp h
  rw [hv]
  exact bind_of (readReg_of_get hv) f

/-- `bind_readReg_of` for each register the start sequence reads, with the value as `getD` of the
lookup. `simp` needs them one per register, with the read's type written out (`BitVec 32`, not
`RegisterType .misa`): `simp`'s index sees a goal's `RegisterType .misa` reduced to `BitVec 32`. -/
theorem bind_readReg_misa {α : Type} (f : BitVec 32 → SailM α) (s : St)
    (h : (s.regs.get? .misa).isSome) :
    (@bind SailM _ (BitVec 32) α (Sail.readReg .misa) f) s =
      f ((s.regs.get? .misa).getD 0#32) s :=
  bind_readReg_of h _ f
theorem bind_readReg_mstatus {α : Type} (f : BitVec 64 → SailM α) (s : St)
    (h : (s.regs.get? .mstatus).isSome) :
    (@bind SailM _ (BitVec 64) α (Sail.readReg .mstatus) f) s =
      f ((s.regs.get? .mstatus).getD 0#64) s :=
  bind_readReg_of h _ f
theorem bind_readReg_pc_reset_address {α : Type} (f : BitVec 32 → SailM α) (s : St)
    (h : (s.regs.get? .pc_reset_address).isSome) :
    (@bind SailM _ (BitVec 32) α (Sail.readReg .pc_reset_address) f) s =
      f ((s.regs.get? .pc_reset_address).getD 0#32) s :=
  bind_readReg_of h _ f
theorem bind_readReg_mcause {α : Type} (f : BitVec 32 → SailM α) (s : St)
    (h : (s.regs.get? .mcause).isSome) :
    (@bind SailM _ (BitVec 32) α (Sail.readReg .mcause) f) s =
      f ((s.regs.get? .mcause).getD 0#32) s :=
  bind_readReg_of h _ f
theorem bind_readReg_mseccfg {α : Type} (f : BitVec 64 → SailM α) (s : St)
    (h : (s.regs.get? .mseccfg).isSome) :
    (@bind SailM _ (BitVec 64) α (Sail.readReg .mseccfg) f) s =
      f ((s.regs.get? .mseccfg).getD 0#64) s :=
  bind_readReg_of h _ f
theorem bind_readReg_vcsr {α : Type} (f : BitVec 3 → SailM α) (s : St)
    (h : (s.regs.get? .vcsr).isSome) :
    (@bind SailM _ (BitVec 3) α (Sail.readReg .vcsr) f) s =
      f ((s.regs.get? .vcsr).getD 0#3) s :=
  bind_readReg_of h _ f
theorem bind_readReg_vtype {α : Type} (f : BitVec 32 → SailM α) (s : St)
    (h : (s.regs.get? .vtype).isSome) :
    (@bind SailM _ (BitVec 32) α (Sail.readReg .vtype) f) s =
      f ((s.regs.get? .vtype).getD 0#32) s :=
  bind_readReg_of h _ f
theorem bind_readReg_mhartid {α : Type} (f : BitVec 32 → SailM α) (s : St)
    (h : (s.regs.get? .mhartid).isSome) :
    (@bind SailM _ (BitVec 32) α (Sail.readReg .mhartid) f) s =
      f ((s.regs.get? .mhartid).getD 0#32) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_ram_base {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_ram_base).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_ram_base) f) s =
      f ((s.regs.get? .plat_ram_base).getD 0#34) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_ram_size {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_ram_size).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_ram_size) f) s =
      f ((s.regs.get? .plat_ram_size).getD 0#34) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_rom_base {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_rom_base).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_rom_base) f) s =
      f ((s.regs.get? .plat_rom_base).getD 0#34) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_rom_size {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_rom_size).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_rom_size) f) s =
      f ((s.regs.get? .plat_rom_size).getD 0#34) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_clint_base {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_clint_base).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_clint_base) f) s =
      f ((s.regs.get? .plat_clint_base).getD 0#34) s :=
  bind_readReg_of h _ f
theorem bind_readReg_plat_clint_size {α : Type} (f : BitVec 34 → SailM α) (s : St)
    (h : (s.regs.get? .plat_clint_size).isSome) :
    (@bind SailM _ (BitVec (if decide (32 = 32) = true then 34 else 64)) α (Sail.readReg .plat_clint_size) f) s =
      f ((s.regs.get? .plat_clint_size).getD 0#34) s :=
  bind_readReg_of h _ f

theorem bind_pure_apply {α β : Type} (a : α) (f : α → SailM β) (s : St) : (pure a >>= f) s = f a s := by
  rw [pure_bind]

theorem pure_apply {α : Type} (a : α) (s : St) : (pure a : SailM α) s = .ok a s := by
  show EStateM.pure a s = _
  simp only [EStateM.pure]

/-! ### The values `sail_model_init` computes: extensions this configuration lacks, the legal
values of the configuration CSRs, and the integers it converts to bits -/

theorem cE_Zicboz (s : St) : currentlyEnabled .Ext_Zicboz s = .ok false s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]
theorem cE_Zicbom (s : St) : currentlyEnabled .Ext_Zicbom s = .ok false s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]
theorem cE_Sstc (s : St) : currentlyEnabled .Ext_Sstc s = .ok false s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]
theorem cE_Zkr (s : St) : currentlyEnabled .Ext_Zkr s = .ok false s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]

/-- S is off: `currentlyEnabled` reads `misa` and says false. -/
theorem cE_S_of (s : St) (h : (s.regs.get? .misa).isSome) : currentlyEnabled .Ext_S s = .ok false s := by
  obtain ⟨m, -, hm⟩ := readReg_isSome h
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure, bind, EStateM.bind, readReg_of_get hm, Sail.readReg]

/-- U is off: `currentlyEnabled` reads `misa` and says false. -/
theorem cE_U_of (s : St) (h : (s.regs.get? .misa).isSome) : currentlyEnabled .Ext_U s = .ok false s := by
  obtain ⟨m, -, hm⟩ := readReg_isSome h
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure, bind, EStateM.bind, readReg_of_get hm, Sail.readReg]

theorem legalize_senvcfg_zero (s : St) : legalize_senvcfg (Mk_SEnvcfg zeros) zeros s = .ok 0#32 s := by
  simp [legalize_senvcfg, cE_Zicboz, cE_Zicbom, bind, EStateM.bind, pure, EStateM.pure]
  decide +kernel

theorem legalize_menvcfg_zero (s : St) : legalize_menvcfg (Mk_MEnvcfg zeros) zeros s = .ok 0#64 s := by
  simp [legalize_menvcfg, cE_Zicboz, cE_Zicbom, cE_Sstc, bind, EStateM.bind, pure, EStateM.pure]
  decide +kernel

theorem legalize_mseccfg_zero (s : St) (h : (s.regs.get? .misa).isSome) :
    legalize_mseccfg (Mk_Seccfg zeros) zeros s = .ok 0#64 s := by
  simp [legalize_mseccfg, cE_S_of s h, cE_U_of s h, cE_Zkr, bind, EStateM.bind, pure, EStateM.pure,
    LeanRV32IMC.Functions.not]
  decide +kernel

/-- Sail's `to_bits_checked` on an integer that fits: the bits, with its assertion passed. -/
theorem to_bits_checked_eq (l : Nat) (n : Int) (v : BitVec l) (hv : Sail.get_slice_int l n 0 = v)
    (hn : Sail.BitVec.toNatInt v = n) (s : St) :
    (to_bits_checked (l := l) n : SailM (BitVec l)) s = .ok v s := by
  simp [to_bits_checked, hv, hn, PreSail.assert, bind, EStateM.bind, pure, EStateM.pure]

theorem tbc_0_32 (s : St) :
    (to_bits_checked (l := 32) (0 : Int) : SailM (BitVec 32)) s = .ok 0#32 s :=
  to_bits_checked_eq 32 0 0#32 (by decide +kernel) (by decide +kernel) s
theorem tbc_4096_32 (s : St) :
    (to_bits_checked (l := 32) (4096 : Int) : SailM (BitVec 32)) s = .ok 4096#32 s :=
  to_bits_checked_eq 32 4096 4096#32 (by decide +kernel) (by decide +kernel) s
theorem tbc_ram (s : St) :
    (to_bits_checked (l := 34) (2147483648 : Int) : SailM (BitVec 34)) s = .ok 0x80000000#34 s :=
  to_bits_checked_eq 34 2147483648 0x80000000#34 (by decide +kernel) (by decide +kernel) s
theorem tbc_rom (s : St) :
    (to_bits_checked (l := 34) (4096 : Int) : SailM (BitVec 34)) s = .ok 0x1000#34 s :=
  to_bits_checked_eq 34 4096 0x1000#34 (by decide +kernel) (by decide +kernel) s
theorem tbc_clint_base (s : St) :
    (to_bits_checked (l := 34) (33554432 : Int) : SailM (BitVec 34)) s = .ok 0x2000000#34 s :=
  to_bits_checked_eq 34 33554432 0x2000000#34 (by decide +kernel) (by decide +kernel) s
theorem tbc_clint_size (s : St) :
    (to_bits_checked (l := 34) (786432 : Int) : SailM (BitVec 34)) s = .ok 0xC0000#34 s :=
  to_bits_checked_eq 34 786432 0xC0000#34 (by decide +kernel) (by decide +kernel) s

theorem legalize_senvcfg_bind {β : Type} (f : BitVec 32 → SailM β) (s : St) :
    (legalize_senvcfg (Mk_SEnvcfg zeros) zeros >>= f) s = f 0#32 s := bind_of (legalize_senvcfg_zero s) f
theorem legalize_menvcfg_bind {β : Type} (f : BitVec 64 → SailM β) (s : St) :
    (legalize_menvcfg (Mk_MEnvcfg zeros) zeros >>= f) s = f 0#64 s := bind_of (legalize_menvcfg_zero s) f
theorem legalize_mseccfg_bind {β : Type} (f : BitVec 64 → SailM β) (s : St) (h : (s.regs.get? .misa).isSome) :
    (legalize_mseccfg (Mk_Seccfg zeros) zeros >>= f) s = f 0#64 s := bind_of (legalize_mseccfg_zero s h) f
theorem tbc_0_32_bind {β : Type} (f : BitVec 32 → SailM β) (s : St) :
    (to_bits_checked (l := 32) (0 : Int) >>= f) s = f 0#32 s := bind_of (tbc_0_32 s) f
theorem tbc_4096_32_bind {β : Type} (f : BitVec 32 → SailM β) (s : St) :
    (to_bits_checked (l := 32) (4096 : Int) >>= f) s = f 4096#32 s := bind_of (tbc_4096_32 s) f
theorem tbc_ram_bind {β : Type} (f : BitVec 34 → SailM β) (s : St) :
    (to_bits_checked (l := 34) (2147483648 : Int) >>= f) s = f 0x80000000#34 s := bind_of (tbc_ram s) f
theorem tbc_rom_bind {β : Type} (f : BitVec 34 → SailM β) (s : St) :
    (to_bits_checked (l := 34) (4096 : Int) >>= f) s = f 0x1000#34 s := bind_of (tbc_rom s) f
theorem tbc_clint_base_bind {β : Type} (f : BitVec 34 → SailM β) (s : St) :
    (to_bits_checked (l := 34) (33554432 : Int) >>= f) s = f 0x2000000#34 s := bind_of (tbc_clint_base s) f
theorem tbc_clint_size_bind {β : Type} (f : BitVec 34 → SailM β) (s : St) :
    (to_bits_checked (l := 34) (786432 : Int) >>= f) s = f 0xC0000#34 s := bind_of (tbc_clint_size s) f

/-- `simp` with the step lemmas every start function uses (`bind_writeReg`, the reads, `pure`, the
register lookups through a chain of writes), with `decide`. Extra lemmas go in the brackets. -/
syntax "start_simp" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| start_simp [$args,*]) => `(tactic| simp (config := { decide := true }) [-bind_pure_comp,
      bind_writeReg, writeReg_apply, bind_pure_apply, pure_apply, bind_assoc,
      bind_readReg_misa, bind_readReg_mstatus, bind_readReg_pc_reset_address, bind_readReg_mcause,
      bind_readReg_mseccfg, bind_readReg_vcsr, bind_readReg_vtype, bind_readReg_mhartid,
      bind_readReg_plat_ram_base, bind_readReg_plat_ram_size, bind_readReg_plat_rom_base, bind_readReg_plat_rom_size,
      bind_readReg_plat_clint_base, bind_readReg_plat_clint_size,
      setReg_get_same, setReg_get_ne, setReg_setReg, Option.isSome_some, Option.getD_some,
      ite_true, ite_false, Bool.false_eq_true, ne_eq, not_false_eq_true, reduceCtorEq, $args,*])

/-! ## `sail_model_init` -/

/-- `misa` as `sail_model_init` writes it: MXL = 0b01 (RV32), every other bit 0. -/
def misaInit : BitVec 32 := _update_Misa_MXL (Mk_Misa zeros) (architecture_bits_forwards .RV32)

/-- Sail's state after `sail_model_init`: the registers it writes, in order. -/
def afterModelInit (s : St) : St :=
  s |>.setReg .misa misaInit
    |>.setReg .mstatus (_update_Mstatus_UXL (_update_Mstatus_SXL (Mk_Mstatus zeros) zeros) zeros)
    |>.setReg .senvcfg 0#32 |>.setReg .mseccfg 0#64 |>.setReg .menvcfg 0#64
    |>.setReg .mvendorid 0#32 |>.setReg .mimpid 0#32 |>.setReg .marchid 0#32 |>.setReg .mhartid 0#32
    |>.setReg .mconfigptr zeros |>.setReg .pc_reset_address zeros
    |>.setReg .plat_ram_base (0x80000000#34 : BitVec 34) |>.setReg .plat_ram_size (0x80000000#34 : BitVec 34)
    |>.setReg .plat_rom_base (0x1000#34 : BitVec 34) |>.setReg .plat_rom_size (0x1000#34 : BitVec 34)
    |>.setReg .plat_clint_base (0x2000000#34 : BitVec 34) |>.setReg .plat_clint_size (0xC0000#34 : BitVec 34)
    |>.setReg .htif_tohost_base none |>.setReg .tlb (Sail.vectorInit none) |>.setReg .hart_state (.HART_ACTIVE ())

theorem sail_model_init_eq (s : St) : sail_model_init () s = .ok () (afterModelInit s) := by
  start_simp [sail_model_init, afterModelInit, misaInit, legalize_senvcfg_bind, legalize_menvcfg_bind,
    legalize_mseccfg_bind, tbc_0_32_bind, tbc_ram_bind, tbc_rom_bind, tbc_clint_base_bind, tbc_clint_size_bind,
    initialize_registers]

/-! ## `reset_pmp`, a loop over the 64 PMP entries -/

/-- A Sail `for` loop over an integer range with step 1 whose body keeps `P` keeps `P`. -/
theorem intRange_loop {β : Type} (range : IntRange) (hstep : range.step = 1)
    (f : (i : Int) → i ∈ range → β → SailM (ForInStep β)) (P : St → Prop)
    (hf : ∀ i h b s, P s → ∃ b' s', f i h b s = .ok (.yield b') s' ∧ P s') :
    ∀ (N : Nat) (b : β) (i : Int) (hs) (s : St), (range.stop - i + 1).toNat ≤ N → P s →
      ∃ b' s', IntRange.forIn'.loop range f b i hs s = .ok b' s' ∧ P s'
  | N, b, i, hs, s, hN, hP => by
    rw [IntRange.forIn'.loop]
    by_cases hi : i ∈ range
    · obtain ⟨b1, s1, hf1, hP1⟩ := hf i hi b s hP
      simp only [hi, dite_true, bind, EStateM.bind, hf1]
      have hle : i ≤ range.stop := by
        have := hi.1; simp only [hstep] at this; split at this <;> omega
      cases N with
      | zero => omega
      | succ N => exact intRange_loop range hstep f P hf N b1 _ _ s1 (by rw [hstep]; omega) hP1
    · simp only [hi, dite_false, pure, EStateM.pure]
      exact ⟨b, s, rfl, hP⟩

/-- A Sail `for` loop over an integer range with step 1 whose body changes only register `r`
(which is present) leaves the state as `s` with `r` set to some value. -/
theorem forIn'_setReg (range : IntRange) (hstep : range.step = 1) (s : St) (r : Register)
    (f : (i : Int) → i ∈ range → Unit → SailM (ForInStep Unit))
    (hf : ∀ i h v, ∃ v', f i h () (s.setReg r v) = .ok (.yield ()) (s.setReg r v'))
    (hs : (s.regs.get? r).isSome) :
    ∃ v, (IntRange.forIn' range () f >>= fun x => pure x) s = .ok () (s.setReg r v) := by
  obtain ⟨v0, hv0⟩ := Option.isSome_iff_exists.mp hs
  obtain ⟨b', s', hl, v, rfl⟩ := intRange_loop range hstep f (fun s' => ∃ v, s' = s.setReg r v)
    (fun i h b s1 ⟨v, hv⟩ => by
      subst hv
      obtain ⟨v', hv'⟩ := hf i h v
      exact ⟨(), _, hv', v', rfl⟩)
    _ () range.start (by simp) s (Nat.le_refl _) ⟨v0, (setReg_self s _ v0 hv0).symm⟩
  exact ⟨v, by simp only [IntRange.forIn', bind, EStateM.bind, hl, pure, EStateM.pure]⟩

/-- `reset_pmp` writes only `pmpcfg_n`. -/
theorem reset_pmp_ex (s : St) (h : (s.regs.get? .pmpcfg_n).isSome) :
    ∃ v, reset_pmp () s = .ok () (s.setReg .pmpcfg_n v) := by
  simp only [reset_pmp, forIn, ForIn'.forIn']
  apply forIn'_setReg _ rfl _ _ _ _ h
  intro i _ v
  apply Exists.intro
  simp only [Sail.readReg, Sail.writeReg, readReg_of_get (setReg_get_same s .pmpcfg_n v), writeReg_eq,
    bind, EStateM.bind, pure, EStateM.pure, setReg_setReg]
  rfl

/-! ## `init_model`: the configuration check, `reset_misa`, `reset_pmp` -/

theorem csr_misa (s : St) : csr_name_map_backwards "misa" s = .ok 0x301#12 s := by rfl
theorem csr_mcause (s : St) : csr_name_map_backwards "mcause" s = .ok 0x342#12 s := by rfl
theorem csr_mstatus (s : St) : csr_name_map_backwards "mstatus" s = .ok 0x300#12 s := by rfl
theorem csr_mstatush (s : St) : csr_name_map_backwards "mstatush" s = .ok 0x310#12 s := by rfl
theorem csr_misa_bind {β : Type} (f : BitVec 12 → SailM β) (s : St) :
    (csr_name_map_backwards "misa" >>= f) s = f 0x301#12 s := bind_of (csr_misa s) f
theorem csr_mcause_bind {β : Type} (f : BitVec 12 → SailM β) (s : St) :
    (csr_name_map_backwards "mcause" >>= f) s = f 0x342#12 s := bind_of (csr_mcause s) f
theorem csr_mstatus_bind {β : Type} (f : BitVec 12 → SailM β) (s : St) :
    (csr_name_map_backwards "mstatus" >>= f) s = f 0x300#12 s := bind_of (csr_mstatus s) f
theorem csr_mstatush_bind {β : Type} (f : BitVec 12 → SailM β) (s : St) :
    (csr_name_map_backwards "mstatush" >>= f) s = f 0x310#12 s := bind_of (csr_mstatush s) f

/-- The configuration check passes on this configuration's memory map. -/
theorem config_is_valid_eq (s : St)
    (h1 : s.regs.get? .plat_ram_base = some (0x80000000#34 : BitVec 34))
    (h2 : s.regs.get? .plat_ram_size = some (0x80000000#34 : BitVec 34))
    (h3 : s.regs.get? .plat_rom_base = some (0x1000#34 : BitVec 34))
    (h4 : s.regs.get? .plat_rom_size = some (0x1000#34 : BitVec 34))
    (h5 : s.regs.get? .plat_clint_base = some (0x2000000#34 : BitVec 34))
    (h6 : s.regs.get? .plat_clint_size = some (0xC0000#34 : BitVec 34)) :
    config_is_valid () s = .ok true s := by
  start_simp [config_is_valid, check_privs, check_mmu_config, check_mem_layout, check_vlen_elen, check_pmp,
    check_misc_extension_dependencies, hartSupports, LeanRV32IMC.Functions.xlen, h1, h2, h3, h4, h5, h6,
    has_overlap, Sail.BitVec.toNatInt, LeanRV32IMC.Functions.vlen_exp, LeanRV32IMC.Functions.elen_exp,
    PreSail.assert, Sail.assert, LeanRV32IMC.Functions.not, Int.max_def]

theorem config_is_valid_bind {β : Type} (f : Bool → SailM β) (s : St)
    (h1 : s.regs.get? .plat_ram_base = some (0x80000000#34 : BitVec 34))
    (h2 : s.regs.get? .plat_ram_size = some (0x80000000#34 : BitVec 34))
    (h3 : s.regs.get? .plat_rom_base = some (0x1000#34 : BitVec 34))
    (h4 : s.regs.get? .plat_rom_size = some (0x1000#34 : BitVec 34))
    (h5 : s.regs.get? .plat_clint_base = some (0x2000000#34 : BitVec 34))
    (h6 : s.regs.get? .plat_clint_size = some (0xC0000#34 : BitVec 34)) :
    (config_is_valid () >>= f) s = f true s := bind_of (config_is_valid_eq s h1 h2 h3 h4 h5 h6) f

/-- `misa` after `reset_misa`: MXL = 0b01, and the bits of the extensions this configuration
supports, I, M and C (0x40001104). -/
def misaReset : BitVec 32 := 0x40001104#32

theorem reset_misa_eq (s : St) (h : s.regs.get? .misa = some misaInit) :
    reset_misa () s = .ok () (s.setReg .misa misaReset) := by
  start_simp [reset_misa, h, hartSupports, csr_name_write_callback, csr_misa_bind,
    LeanRV32IMC.Functions.base_E_enabled, LeanRV32IMC.Functions.not, LeanRV32IMC.Functions.xlen]
  exact congrArg (St.setReg s .misa) (by decide +kernel)

theorem reset_misa_bind {β : Type} (f : Unit → SailM β) (s : St) (h : s.regs.get? .misa = some misaInit) :
    (reset_misa () >>= f) s = f () (s.setReg .misa misaReset) := bind_of (reset_misa_eq s h) f

/-- `pmpcfg_n` after `reset_pmp` from `s` (each entry's A and L fields cleared): the loop's
result, named by `reset_pmp_eq`. A frame register: no theorem looks at its value. -/
noncomputable def pmpAfter (s : St) : RegisterType .pmpcfg_n :=
  if h : (s.regs.get? .pmpcfg_n).isSome then Classical.choose (reset_pmp_ex s h) else default

theorem reset_pmp_eq (s : St) (h : (s.regs.get? .pmpcfg_n).isSome) :
    reset_pmp () s = .ok () (s.setReg .pmpcfg_n (pmpAfter s)) := by
  unfold pmpAfter
  simp only [h, ↓reduceDIte]
  exact Classical.choose_spec (reset_pmp_ex s h)

theorem reset_pmp_bind {β : Type} (f : Unit → SailM β) (s : St) (h : (s.regs.get? .pmpcfg_n).isSome) :
    (reset_pmp () >>= f) s = f () (s.setReg .pmpcfg_n (pmpAfter s)) := bind_of (reset_pmp_eq s h) f

theorem sail_model_init_bind {β : Type} (f : Unit → SailM β) (s : St) :
    (sail_model_init () >>= f) s = f () (afterModelInit s) := bind_of (sail_model_init_eq s) f

theorem wX_bind {β : Type} (n : Nat) (hn : n < 32) (v : BitVec 32) (f : Unit → SailM β) (s : St) :
    (wX (regno.Regno n) v >>= f) s = f () (setX s n v) := bind_of (wX_eq s n hn v) f

/-! ## The start sequence, and the relation at the start -/

/-- The value a register must hold before the start sequence, where the start theorem needs one:
x1..x31 and the registers `RV32_Arch_Model` models that the sequence does not write hold 0 (or `false`), and
the three registers the sequence reads before it writes them (`pmpcfg_n`, `vcsr`, `vtype`) hold their
default. `none` for every other register: the theorem does not look at it. -/
def resetVal : (r : Register) → Option (RegisterType r)
  | .x1 => some 0#32
  | .x2 => some 0#32
  | .x3 => some 0#32
  | .x4 => some 0#32
  | .x5 => some 0#32
  | .x6 => some 0#32
  | .x7 => some 0#32
  | .x8 => some 0#32
  | .x9 => some 0#32
  | .x10 => some 0#32
  | .x11 => some 0#32
  | .x12 => some 0#32
  | .x13 => some 0#32
  | .x14 => some 0#32
  | .x15 => some 0#32
  | .x16 => some 0#32
  | .x17 => some 0#32
  | .x18 => some 0#32
  | .x19 => some 0#32
  | .x20 => some 0#32
  | .x21 => some 0#32
  | .x22 => some 0#32
  | .x23 => some 0#32
  | .x24 => some 0#32
  | .x25 => some 0#32
  | .x26 => some 0#32
  | .x27 => some 0#32
  | .x28 => some 0#32
  | .x29 => some 0#32
  | .x30 => some 0#32
  | .x31 => some 0#32
  | .mie => some 0#32
  | .mip => some 0#32
  | .mtvec => some 0#32
  | .mscratch => some 0#32
  | .mepc => some 0#32
  | .mtval => some 0#32
  | .mcountinhibit => some 0#32
  | .mcycle => some 0#64
  | .minstret => some 0#64
  | .mtime => some 0#64
  | .mtimecmp => some 0#64
  | .tselect => some 0#32
  | .minstret_increment => some false
  | .medeleg => some 0#64
  | .mideleg => some 0#32
  | .mcounteren => some 0#32
  | .scounteren => some 0#32
  | .satp => some 0#32
  | .mcyclecfg => some 0#64
  | .minstretcfg => some 0#64
  | .pmpcfg_n => some default
  | .vcsr => some 0#3
  | .vtype => some 0#32
  | _ => none

/-- Sail's registers before the start sequence: every register `resetVal` names holds that value. -/
def RegsAtReset (s : St) : Prop := ∀ r, resetVal r ≠ none → s.regs.get? r = resetVal r

theorem trunc_entry (e : Nat) : trunc (m := 32) (BitVec.ofNat 64 e) = (UInt32.ofNat e).toBitVec := by
  apply BitVec.eq_of_toNat_eq
  simp [trunc, Sail.BitVec.truncate]

theorem trunc_tohost (t : Nat) :
    trunc (m := 34) (BitVec.ofNat 64 t) = (UInt64.ofNat t).toBitVec.truncate 34 := by
  apply BitVec.eq_of_toNat_eq
  simp [trunc, Sail.BitVec.truncate]

/-- An even entry gives an even pc. -/
theorem pc_even (e : Nat) (h : e % 2 = 0) : (UInt32.ofNat e).toBitVec[0] = false := by
  have h1 : (UInt32.ofNat e).toBitVec = BitVec.ofNat 32 e := rfl
  rw [h1, ← BitVec.getLsbD_eq_getElem, BitVec.getLsbD_ofNat]
  simp [Nat.testBit_zero, h]

theorem writeX_csr (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).csr = s.csr := by
  unfold LIFTRV.State.writeX; split <;> rfl
theorem writeX_pc (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).pc = s.pc := by
  unfold LIFTRV.State.writeX; split <;> rfl
theorem writeX_priv (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).priv = s.priv := by
  unfold LIFTRV.State.writeX; split <;> rfl

/-- The tactic for one integer register of the relation at the start: the register through the
sequence's writes to `s0`, and `RV32_Arch_Model.init`'s value. -/
macro "rel_x_simp" : tactic => `(tactic| (simp [xget_1, xget_2, xget_3, xget_4, xget_5, xget_6, xget_7, xget_8,
  xget_9, xget_10, xget_11, xget_12, xget_13, xget_14, xget_15, xget_16, xget_17, xget_18, xget_19, xget_20, xget_21,
  xget_22, xget_23, xget_24, xget_25, xget_26, xget_27, xget_28, xget_29, xget_30, xget_31, setReg_get_same,
  setReg_get_ne, *, resetVal, RV32_Arch_Model.init, LIFTRV.State.writeX]))

/-- The tactic for one other register of the relation at the start. -/
macro "rel_o_simp" : tactic => `(tactic| (simp [setReg_get_same, setReg_get_ne, *, resetVal, RV32_Arch_Model.init, privToSail,
  trunc_entry, trunc_tohost, writeX_csr, writeX_pc, writeX_priv, RV32_Arch_Model.Platform.lift]) <;> (try decide +kernel))

set_option maxHeartbeats 4000000 in
/-- **The start.** Sail's start sequence, run on a state whose registers are at their reset values
(`RegsAtReset`) and whose RAM holds `mem` at every byte, succeeds; it ends in a state related by
`Rel` to `RV32_Arch_Model.init` at the same entry and `tohost` with memory `mem`, and it writes no memory. -/
theorem startSeq_rel (entry : Nat) (tohost : Option Nat) (mem : LIFT.Mem) (s0 : St) (hregs : RegsAtReset s0)
    (hmem : ∀ k, inRAM RV32_Arch_Model.Platform.lift k → s0.mem.get? k = some (mem k)) (heven : entry % 2 = 0) :
    ∃ s1, Sail_Oracle.startSeq entry tohost s0 = .ok () s1 ∧
      Rel (RV32_Arch_Model.init entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) mem) s1 ∧
      s1.mem = s0.mem := by
  have hr : ∀ r, resetVal r ≠ none → s0.regs.get? r = resetVal r := hregs
  have h_x1 : s0.regs.get? .x1 = some 0#32 := hr .x1 (by simp [resetVal])
  have h_x2 : s0.regs.get? .x2 = some 0#32 := hr .x2 (by simp [resetVal])
  have h_x3 : s0.regs.get? .x3 = some 0#32 := hr .x3 (by simp [resetVal])
  have h_x4 : s0.regs.get? .x4 = some 0#32 := hr .x4 (by simp [resetVal])
  have h_x5 : s0.regs.get? .x5 = some 0#32 := hr .x5 (by simp [resetVal])
  have h_x6 : s0.regs.get? .x6 = some 0#32 := hr .x6 (by simp [resetVal])
  have h_x7 : s0.regs.get? .x7 = some 0#32 := hr .x7 (by simp [resetVal])
  have h_x8 : s0.regs.get? .x8 = some 0#32 := hr .x8 (by simp [resetVal])
  have h_x9 : s0.regs.get? .x9 = some 0#32 := hr .x9 (by simp [resetVal])
  have h_x10 : s0.regs.get? .x10 = some 0#32 := hr .x10 (by simp [resetVal])
  have h_x11 : s0.regs.get? .x11 = some 0#32 := hr .x11 (by simp [resetVal])
  have h_x12 : s0.regs.get? .x12 = some 0#32 := hr .x12 (by simp [resetVal])
  have h_x13 : s0.regs.get? .x13 = some 0#32 := hr .x13 (by simp [resetVal])
  have h_x14 : s0.regs.get? .x14 = some 0#32 := hr .x14 (by simp [resetVal])
  have h_x15 : s0.regs.get? .x15 = some 0#32 := hr .x15 (by simp [resetVal])
  have h_x16 : s0.regs.get? .x16 = some 0#32 := hr .x16 (by simp [resetVal])
  have h_x17 : s0.regs.get? .x17 = some 0#32 := hr .x17 (by simp [resetVal])
  have h_x18 : s0.regs.get? .x18 = some 0#32 := hr .x18 (by simp [resetVal])
  have h_x19 : s0.regs.get? .x19 = some 0#32 := hr .x19 (by simp [resetVal])
  have h_x20 : s0.regs.get? .x20 = some 0#32 := hr .x20 (by simp [resetVal])
  have h_x21 : s0.regs.get? .x21 = some 0#32 := hr .x21 (by simp [resetVal])
  have h_x22 : s0.regs.get? .x22 = some 0#32 := hr .x22 (by simp [resetVal])
  have h_x23 : s0.regs.get? .x23 = some 0#32 := hr .x23 (by simp [resetVal])
  have h_x24 : s0.regs.get? .x24 = some 0#32 := hr .x24 (by simp [resetVal])
  have h_x25 : s0.regs.get? .x25 = some 0#32 := hr .x25 (by simp [resetVal])
  have h_x26 : s0.regs.get? .x26 = some 0#32 := hr .x26 (by simp [resetVal])
  have h_x27 : s0.regs.get? .x27 = some 0#32 := hr .x27 (by simp [resetVal])
  have h_x28 : s0.regs.get? .x28 = some 0#32 := hr .x28 (by simp [resetVal])
  have h_x29 : s0.regs.get? .x29 = some 0#32 := hr .x29 (by simp [resetVal])
  have h_x30 : s0.regs.get? .x30 = some 0#32 := hr .x30 (by simp [resetVal])
  have h_x31 : s0.regs.get? .x31 = some 0#32 := hr .x31 (by simp [resetVal])
  have h_mie : s0.regs.get? .mie = some 0#32 := hr .mie (by simp [resetVal])
  have h_mip : s0.regs.get? .mip = some 0#32 := hr .mip (by simp [resetVal])
  have h_mtvec : s0.regs.get? .mtvec = some 0#32 := hr .mtvec (by simp [resetVal])
  have h_mscratch : s0.regs.get? .mscratch = some 0#32 := hr .mscratch (by simp [resetVal])
  have h_mepc : s0.regs.get? .mepc = some 0#32 := hr .mepc (by simp [resetVal])
  have h_mtval : s0.regs.get? .mtval = some 0#32 := hr .mtval (by simp [resetVal])
  have h_mcountinhibit : s0.regs.get? .mcountinhibit = some 0#32 := hr .mcountinhibit (by simp [resetVal])
  have h_mcycle : s0.regs.get? .mcycle = some 0#64 := hr .mcycle (by simp [resetVal])
  have h_minstret : s0.regs.get? .minstret = some 0#64 := hr .minstret (by simp [resetVal])
  have h_mtime : s0.regs.get? .mtime = some 0#64 := hr .mtime (by simp [resetVal])
  have h_mtimecmp : s0.regs.get? .mtimecmp = some 0#64 := hr .mtimecmp (by simp [resetVal])
  have h_tselect : s0.regs.get? .tselect = some 0#32 := hr .tselect (by simp [resetVal])
  have h_minstret_increment : s0.regs.get? .minstret_increment = some false :=
    hr .minstret_increment (by simp [resetVal])
  have h_medeleg : s0.regs.get? .medeleg = some 0#64 := hr .medeleg (by simp [resetVal])
  have h_mideleg : s0.regs.get? .mideleg = some 0#32 := hr .mideleg (by simp [resetVal])
  have h_mcounteren : s0.regs.get? .mcounteren = some 0#32 := hr .mcounteren (by simp [resetVal])
  have h_scounteren : s0.regs.get? .scounteren = some 0#32 := hr .scounteren (by simp [resetVal])
  have h_satp : s0.regs.get? .satp = some 0#32 := hr .satp (by simp [resetVal])
  have h_mcyclecfg : s0.regs.get? .mcyclecfg = some 0#64 := hr .mcyclecfg (by simp [resetVal])
  have h_minstretcfg : s0.regs.get? .minstretcfg = some 0#64 := hr .minstretcfg (by simp [resetVal])
  have hpmp : (s0.regs.get? .pmpcfg_n).isSome := by rw [hregs .pmpcfg_n (by simp [resetVal])]; rfl
  have hvcsr : s0.regs.get? .vcsr = some 0#3 := hregs .vcsr (by simp [resetVal])
  have hvtype : s0.regs.get? .vtype = some 0#32 := hregs .vtype (by simp [resetVal])
  cases tohost <;>
  · start_simp [Sail_Oracle.startSeq, sail_model_init_bind, afterModelInit, set_pc_reset_address, enable_htif, init_model,
      config_is_valid_bind, init_platform, LeanRV32IMC.Functions.reset, reset_sys, long_csr_write_callback,
      csr_name_write_callback, csr_mstatus_bind, csr_mstatush_bind, csr_mcause_bind, reset_misa_bind,
      cancel_reservation, reset_pmp_bind, hartSupports, reset_vmem, reset_TLB, reset_elp, ext_reset,
      init_boot_requirements, wX_bind, wX_eq, tbc_4096_32_bind, setX_10, setX_11, PreSail.assert, Sail.assert,
      hpmp, hvcsr, hvtype]
    refine ⟨fun i hi => ?_, fun r v hv => ?_, fun k hk => ?_, ?_⟩
    · match i, hi with
      | ⟨0, _⟩, h => exact absurd rfl h
      | ⟨1, _⟩, _ => rel_x_simp
      | ⟨2, _⟩, _ => rel_x_simp
      | ⟨3, _⟩, _ => rel_x_simp
      | ⟨4, _⟩, _ => rel_x_simp
      | ⟨5, _⟩, _ => rel_x_simp
      | ⟨6, _⟩, _ => rel_x_simp
      | ⟨7, _⟩, _ => rel_x_simp
      | ⟨8, _⟩, _ => rel_x_simp
      | ⟨9, _⟩, _ => rel_x_simp
      | ⟨10, _⟩, _ => rel_x_simp
      | ⟨11, _⟩, _ => rel_x_simp
      | ⟨12, _⟩, _ => rel_x_simp
      | ⟨13, _⟩, _ => rel_x_simp
      | ⟨14, _⟩, _ => rel_x_simp
      | ⟨15, _⟩, _ => rel_x_simp
      | ⟨16, _⟩, _ => rel_x_simp
      | ⟨17, _⟩, _ => rel_x_simp
      | ⟨18, _⟩, _ => rel_x_simp
      | ⟨19, _⟩, _ => rel_x_simp
      | ⟨20, _⟩, _ => rel_x_simp
      | ⟨21, _⟩, _ => rel_x_simp
      | ⟨22, _⟩, _ => rel_x_simp
      | ⟨23, _⟩, _ => rel_x_simp
      | ⟨24, _⟩, _ => rel_x_simp
      | ⟨25, _⟩, _ => rel_x_simp
      | ⟨26, _⟩, _ => rel_x_simp
      | ⟨27, _⟩, _ => rel_x_simp
      | ⟨28, _⟩, _ => rel_x_simp
      | ⟨29, _⟩, _ => rel_x_simp
      | ⟨30, _⟩, _ => rel_x_simp
      | ⟨31, _⟩, _ => rel_x_simp
      | ⟨n + 32, h⟩, _ => exact absurd h (by omega)
    · cases r <;> simp only [expect, reduceCtorEq, Option.some.injEq] at hv <;> subst hv <;> rel_o_simp
    · simp only [setReg_mem]
      exact hmem k hk
    · refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp only [RV32_Arch_Model.init, writeX_csr, writeX_pc, writeX_priv]
      · simp
      · left; decide +kernel
      · decide +kernel
      · left; decide +kernel
      · exact pc_even entry heven

end LIFTRV32Sail.Sail_Bridge
