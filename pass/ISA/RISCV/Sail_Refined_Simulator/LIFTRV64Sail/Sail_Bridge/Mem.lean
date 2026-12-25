/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: memory under `Rel`

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/Mem.lean`) at RV64. Sail keeps memory in lean-sail's byte map
(`St.mem`); `RV64_Arch_Model` in a total function (`LIFT.Mem`). `Rel.mem` says every RAM byte is in Sail's map with
`RV64_Arch_Model`'s value. This module proves:
- bytes: lean-sail's `readBytes` reads `RV64_Arch_Model`'s `readBytes` when the bytes are present (`readBytes_eq`);
  lean-sail's `writeBytes` and `RV64_Arch_Model`'s `writeBytes` write the same bytes (`writeBytes_eq`, `sailWrite_get`,
  `arch_writeBytes`), and `Rel` holds after a write (`Rel.writeBytes`);
- the memory map: Sail's `within_*` tests (on `Int`, from the platform registers) are `RV64_Arch_Model`'s (on `Nat`, from
  the configuration's constants);
- the effective privilege of a data access (`Rel.effectivePrivilege`: `mstatus.MPRV` redirects it to `mstatus.MPP`,
  never the reserved 0b10 under `Inv`) and the translation mode (`Rel.translationMode`: Bare in Machine mode, else
  `satp`'s mode, Bare or Sv39 under `Inv`; Sail's `architecture` reads `mstatus.SXL`, 2 under `Inv`); translation
  is the identity, the state unchanged, where `RV64_Arch_Model`'s translation mode is Bare (`Rel.translateAddr_bare`);
- the accesses: `mem_read` and `mem_write_value` on an access to RAM outside the CLINT and the HTIF window, and
  `vmem_read` and `vmem_write` on an aligned one whose translation is Bare, against `RV64_Arch_Model`'s.

Sail's monad is stepped by `simp` with `sail_simp64`'s unfoldings (RV32's `sail_simp`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Rel
import LIFTRV64Sail.Sail_Bridge.ReadCfg

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## Sail's monad, by `simp` -/

/-- An `if` between two actions, applied to a state. -/
theorem mem_ite_app {ε σ α : Type} (c : Prop) [Decidable c] (f g : EStateM ε σ α) (x : σ) :
    (if c then f else g) x = if c then f x else g x := by
  split <;> rfl

/-- `pure` then `bind`, for actions not yet applied to a state. -/
theorem mem_estate_pure_bind {ε σ α β : Type} (x : α) (f : α → EStateM ε σ β) : (EStateM.pure x).bind f = f x := rfl

/-- `simp` with the unfoldings Sail's actions need: the state monad, the exception transformer Sail's early returns
use (`SailME`), lifts, `assert`, `writeReg`, Sail's `not` and privilege comparisons. Extra lemmas in the brackets. -/
syntax "sail_simp64" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| sail_simp64 [$args,*]) => `(tactic| simp [bind, EStateM.bind, pure, EStateM.pure,
      Sail.SailME.run, PreSail.PreSailME.run, ExceptT.run, ExceptT.bind, ExceptT.mk, ExceptT.pure,
      ExceptT.bindCont, ExceptT.lift, liftM, monadLift, MonadLift.monadLift, MonadLiftT.monadLift,
      Functor.map, EStateM.map, PreSail.assert, Sail.readReg, Sail.writeReg, writeReg_eq,
      LeanRV64IMAC.Functions.not, bit_to_bool, Sail.BitVec.access, mem_estate_pure_bind, mem_ite_app, priv_beq, privNat,
      $args,*])

/-! ## Bytes -/

theorem readByte_eq {s : St} {k : Nat} {b : BitVec 8} (h : s.mem.get? k = some b) :
    (PreSail.readByte k : SailM (BitVec 8)) s = EStateM.Result.ok b s := by
  simp only [Std.ExtHashMap.get?_eq_getElem?] at h
  simp [PreSail.readByte, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure, EStateM.pure]

/-- lean-sail's `readBytes` reads `RV64_Arch_Model`'s bytes when they are all present. -/
theorem readBytes_eq (s : St) (mem : LIFT.Mem) :
    ∀ (n addr : Nat), (∀ k, k < n → s.mem.get? (addr + k) = some (mem (addr + k))) →
      (PreSail.readBytes n addr : SailM _) s = EStateM.Result.ok (RV64_Arch_Model.readBytes mem n addr, none) s
  | 0, addr, _ => by
    simp [PreSail.readBytes, pure, EStateM.pure, RV64_Arch_Model.readBytes]
    exact BitVec.eq_nil _
  | 1, addr, hb => by
    have h0 := hb 0 (by omega)
    simp only [Nat.add_zero] at h0
    simp only [PreSail.readBytes, bind, EStateM.bind, readByte_eq h0, pure, EStateM.pure]
    simp [RV64_Arch_Model.readBytes]
    apply BitVec.eq_of_toNat_eq
    simp [BitVec.toNat_append]
  | n + 2, addr, hb => by
    have h0 := hb 0 (by omega)
    simp only [Nat.add_zero] at h0
    have ih := readBytes_eq s mem (n + 1) (addr + 1) (fun k hk => by
      have := hb (k + 1) (by omega); rwa [show addr + (k + 1) = addr + 1 + k by omega] at this)
    simp only [PreSail.readBytes, bind, EStateM.bind, readByte_eq h0, ih, pure, EStateM.pure]
    simp [RV64_Arch_Model.readBytes]

theorem extractLsb'_extractLsb' {w : Nat} (x : BitVec w) (a b c d : Nat) (h : c + d ≤ b) :
    (x.extractLsb' a b).extractLsb' c d = x.extractLsb' (a + c) d := by
  ext k hk
  have : c + k < b := by omega
  simp [this, Nat.add_assoc]

/-- The state after one byte write (lean-sail's `writeByte`). -/
def St.setByte (s : St) (a : Nat) (b : BitVec 8) : St := { s with mem := s.mem.insert a b }

/-- The state after writing `n` bytes `g 0`, ..., `g (n-1)` from `addr`, lowest address first. -/
def sailWrite (s : St) (addr : Nat) : Nat → (Nat → BitVec 8) → St
  | 0, _ => s
  | n + 1, g => sailWrite (s.setByte addr (g 0)) (addr + 1) n (fun i => g (i + 1))

theorem writeByte_eq (s : St) (k : Nat) (b : BitVec 8) :
    (PreSail.writeByte k b : SailM PUnit) s = EStateM.Result.ok () (s.setByte k b) := by
  simp [PreSail.writeByte, St.setByte, modify, modifyGet, MonadStateOf.modifyGet, EStateM.modifyGet,
    bind, EStateM.bind, pure, EStateM.pure]

theorem forM_writeBytes : ∀ (n : Nat) (s : St) (addr : Nat) (g : Nat → BitVec 8),
    (List.forM (List.ofFn (fun i : Fin n => (addr + i.val, g i.val)))
      (fun (p : Nat × BitVec 8) => (PreSail.writeByte p.1 p.2 : SailM PUnit))) s =
    EStateM.Result.ok () (sailWrite s addr n g)
  | 0, s, addr, g => by simp [sailWrite, pure, EStateM.pure]
  | n + 1, s, addr, g => by
    rw [List.ofFn_succ]
    have := forM_writeBytes n (s.setByte addr (g 0)) (addr + 1) (fun i => g (i + 1))
    simp only [show ∀ i : Nat, addr + 1 + i = addr + (i + 1) by omega] at this
    simp only [List.forM, bind, EStateM.bind, writeByte_eq, Fin.val_zero, Nat.add_zero, Fin.val_succ, this]
    rfl

theorem writeBytes_eq (s : St) (addr n : Nat) (v : BitVec (8 * n)) :
    (PreSail.writeBytes addr v : SailM Bool) s =
      EStateM.Result.ok true (sailWrite s addr n (fun i => v.extractLsb' (8 * i) 8)) := by
  have := forM_writeBytes n s addr (fun i => v.extractLsb' (8 * i) 8)
  simp only [PreSail.writeBytes, bind, EStateM.bind, this]
  rfl

theorem sailWrite_get : ∀ (n : Nat) (s : St) (addr : Nat) (g : Nat → BitVec 8) (k : Nat),
    (sailWrite s addr n g).mem.get? k = if addr ≤ k ∧ k < addr + n then some (g (k - addr)) else s.mem.get? k
  | 0, s, addr, g, k => by simp [sailWrite]; omega
  | n + 1, s, addr, g, k => by
    rw [sailWrite, sailWrite_get n]
    by_cases h1 : addr + 1 ≤ k ∧ k < addr + 1 + n
    · rw [if_pos h1, if_pos (by omega)]
      congr 2; omega
    · rw [if_neg h1]
      simp only [Std.ExtHashMap.get?_eq_getElem?, St.setByte, Std.ExtHashMap.getElem?_insert, beq_iff_eq]
      by_cases h2 : addr = k
      · subst h2; simp
      · simp [h2]; omega

theorem arch_writeBytes : ∀ (n : Nat) (mem : LIFT.Mem) (addr : Nat) (v : BitVec (8 * n)) (k : Nat),
    RV64_Arch_Model.writeBytes mem addr n v k = if addr ≤ k ∧ k < addr + n then v.extractLsb' (8 * (k - addr)) 8 else mem k
  | 0, mem, addr, v, k => by simp [RV64_Arch_Model.writeBytes]; omega
  | n + 1, mem, addr, v, k => by
    rw [RV64_Arch_Model.writeBytes, arch_writeBytes n]
    by_cases h1 : addr + 1 ≤ k ∧ k < addr + 1 + n
    · rw [if_pos h1, if_pos (by omega), extractLsb'_extractLsb' _ _ _ _ _ (by omega)]
      congr 1; omega
    · rw [if_neg h1]
      simp only [LIFT.Mem.write]
      by_cases h2 : k = addr
      · subst h2; simp
      · simp [h2]; omega

theorem sailWrite_regs : ∀ (n : Nat) (s : St) (addr : Nat) (g : Nat → BitVec 8),
    (sailWrite s addr n g).regs = s.regs
  | 0, s, addr, g => rfl
  | n + 1, s, addr, g => by rw [sailWrite, sailWrite_regs n]; rfl

variable {a : RV64_Arch_Model.Machine} {s : St}

/-- After a write of bytes, `Rel` holds with `RV64_Arch_Model`'s `writeBytes`. -/
theorem Rel.writeBytes (h : Rel a s) (addr w : Nat) (v : BitVec (8 * w)) :
    Rel { a with mem := RV64_Arch_Model.writeBytes a.mem addr w v } (sailWrite s addr w (fun i => v.extractLsb' (8 * i) 8)) where
  x i hi := by
    have := h.x i hi
    simp only [xget, sailWrite_regs] at this ⊢
    exact this
  o r v' he := by
    rw [sailWrite_regs]
    exact h.o r v' (by rw [← he]; cases r <;> rfl)
  mem k hk := by
    show _ = some (RV64_Arch_Model.writeBytes a.mem addr w v k)
    rw [sailWrite_get, arch_writeBytes]
    split
    · rfl
    · exact h.mem k hk
  inv := h.inv.csr rfl rfl h.inv.pc0

/-! ## The memory map -/

theorem toNatInt_ofNat64 (n : Nat) (hn : n < 2 ^ 64) : Sail.BitVec.toNatInt (BitVec.ofNat 64 n) = (n : Int) := by
  simp [Sail.BitVec.toNatInt, Nat.mod_eq_of_lt hn]

set_option maxHeartbeats 4000000 in
theorem Rel.within_phys_mem (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_phys_mem (.Physaddr p) (w : Int) s =
      EStateM.Result.ok (RV64_Arch_Model.within_phys_mem p w) s := by
  sail_simp64 [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq, LeanRV64IMAC.Functions.within_phys_mem,
    h.readReg .plat_ram_base _ rfl, h.readReg .plat_ram_size _ rfl, h.readReg .plat_rom_base _ rfl,
    h.readReg .plat_rom_size _ rfl, Sail.BitVec.toNatInt, get_config_print_platform, RV64_Arch_Model.plat_ram_base,
    RV64_Arch_Model.plat_ram_size, RV64_Arch_Model.plat_rom_base, RV64_Arch_Model.plat_rom_size]
  split <;> (try split) <;> simp only [EStateM.Result.ok.injEq, and_true] <;> rw [eq_comm, Bool.eq_iff_iff] <;>
    unfold RV64_Arch_Model.within_phys_mem <;>
    simp [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq, RV64_Arch_Model.plat_ram_base, RV64_Arch_Model.plat_ram_size,
      RV64_Arch_Model.plat_rom_base, RV64_Arch_Model.plat_rom_size] <;> omega

set_option maxHeartbeats 4000000 in
theorem Rel.within_clint (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_clint (.Physaddr p) w s = EStateM.Result.ok (RV64_Arch_Model.within_clint p w) s := by
  sail_simp64 [LeanRV64IMAC.Functions.within_clint, h.readReg .plat_clint_base _ rfl, h.readReg .plat_clint_size _ rfl,
    Sail.BitVec.toNatInt, RV64_Arch_Model.plat_clint_base, RV64_Arch_Model.plat_clint_size]
  rw [eq_comm, Bool.eq_iff_iff]
  unfold RV64_Arch_Model.within_clint
  simp [↓Bool.and_eq_true, ↓decide_eq_true_eq, RV64_Arch_Model.plat_clint_base, RV64_Arch_Model.plat_clint_size]
  omega

set_option maxHeartbeats 4000000 in
theorem Rel.within_htif_writable (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_htif_writable (.Physaddr p) w s =
      EStateM.Result.ok (RV64_Arch_Model.within_htif_writable a p w) s := by
  have hb := h.readReg .htif_tohost_base _ rfl
  cases hbase : a.htif.tohost_base <;> simp only [expect, hbase] at hb <;>
  sail_simp64 [LeanRV64IMAC.Functions.within_htif_writable, hb, RV64_Arch_Model.within_htif_writable, hbase,
    zopz0zI_u_eq, zopz0zKzJ_u_eq, Sail.BitVec.addInt, htif_tohost_size, RV64_Arch_Model.htif_tohost_size]

theorem Rel.within_htif_readable (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_htif_readable (.Physaddr p) w s =
      EStateM.Result.ok (RV64_Arch_Model.within_htif_readable a p w) s := by
  simpa [LeanRV64IMAC.Functions.within_htif_readable, RV64_Arch_Model.within_htif_readable] using h.within_htif_writable p w

set_option maxHeartbeats 4000000

theorem Rel.within_mmio_readable (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_mmio_readable (.Physaddr p) w s =
      EStateM.Result.ok (RV64_Arch_Model.within_mmio_readable a p w) s := by
  sail_simp64 [LeanRV64IMAC.Functions.within_mmio_readable, get_config_rvfi, h.within_clint, h.within_htif_readable,
    RV64_Arch_Model.within_mmio_readable]

theorem Rel.within_mmio_writable (h : Rel a s) (p : BitVec 64) (w : Nat) :
    LeanRV64IMAC.Functions.within_mmio_writable (.Physaddr p) w s =
      EStateM.Result.ok (RV64_Arch_Model.within_mmio_writable a p w) s := by
  sail_simp64 [LeanRV64IMAC.Functions.within_mmio_writable, get_config_rvfi, h.within_clint, h.within_htif_writable,
    RV64_Arch_Model.within_mmio_writable]

/-! ## The effective privilege and the translation mode -/

/-- `RV64_Arch_Model`'s effective privilege of an access of Sail's type `t` (Sail's `effectivePrivilege`: `mstatus.MPRV`
redirects a data access to `mstatus.MPP`). -/
def effPrivA (t : AccessType Unit) (a : RV64_Arch_Model.Machine) : LIFTRV.Priv :=
  if (t != AccessType.InstructionFetch ()) && RV64_Arch_Model._get_Mstatus_MPRV a.csr.mstatus == 1#1 then
    RV64_Arch_Model.privLevel_of_bits (RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus)
  else a.priv

/-- Sail's `effectivePrivilege` under `Rel`: `RV64_Arch_Model`'s (`effPrivA`); `mstatus.MPP` is never the reserved 0b10
(`Inv.mpp`), where Sail stops with an internal error. -/
theorem Rel.effectivePrivilege (h : Rel a s) (t : AccessType Unit) :
    LeanRV64IMAC.Functions.effectivePrivilege t a.csr.mstatus (privToSail a.priv) s =
      EStateM.Result.ok (privToSail (effPrivA t a)) s := by
  have hm := h.inv.mpp
  have e1 : LeanRV64IMAC.Functions._get_Mstatus_MPRV a.csr.mstatus = RV64_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    simp [LeanRV64IMAC.Functions._get_Mstatus_MPRV, RV64_Arch_Model._get_Mstatus_MPRV, Sail.BitVec.extractLsb]
  have e2 : LeanRV64IMAC.Functions._get_Mstatus_MPP a.csr.mstatus = RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    simp [LeanRV64IMAC.Functions._get_Mstatus_MPP, RV64_Arch_Model._get_Mstatus_MPP, Sail.BitVec.extractLsb]
  unfold effPrivA
  simp only [LeanRV64IMAC.Functions.effectivePrivilege, e1, e2]
  split
  · rcases hm with hm | hm | hm <;>
      simp [hm, privLevel_bits_forwards, RV64_Arch_Model.privLevel_of_bits, privToSail, pure, EStateM.pure]
  · rfl

theorem satp_beq_bare : (SATPMode.Bare == SATPMode.Bare) = true := rfl

/-- `RV64_Arch_Model`'s translation mode as Sail's. -/
def modeToSail : RV64_Arch_Model.SATPMode → SATPMode
  | .Bare => .Bare | .Sv32 => .Sv32 | .Sv39 => .Sv39 | .Sv48 => .Sv48 | .Sv57 => .Sv57

/-- Sail's `architecture` of Supervisor under `Rel`: RV64 (`mstatus.SXL` is 2, `Inv.sxl`). -/
theorem Rel.architecture_S (h : Rel a s) : LeanRV64IMAC.Functions.architecture .Supervisor s = .ok .RV64 s := by
  have hx := h.inv.sxl
  simp only [RV64_Arch_Model._get_Mstatus_SXL] at hx
  sail_simp64 [LeanRV64IMAC.Functions.architecture, h.readReg .mstatus _ rfl, _get_Mstatus_SXL, Sail.BitVec.extractLsb, hx,
    architecture_bits_backwards]

/-- Sail's `architecture` of `RV64_Arch_Model`'s privilege under `Rel`: RV64 (`misa.MXL`, `mstatus.SXL`, `mstatus.UXL`
are 2, `Inv`). -/
theorem Rel.architecture (h : Rel a s) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.architecture (privToSail p) s = .ok .RV64 s := by
  have hx := h.inv.sxl
  have hu := h.inv.uxl
  have hm := h.inv.mxl
  simp only [RV64_Arch_Model._get_Mstatus_SXL, RV64_Arch_Model._get_Mstatus_UXL] at hx hu
  cases p <;>
  sail_simp64 [LeanRV64IMAC.Functions.architecture, privToSail, h.readReg .mstatus _ rfl, h.readReg .misa _ rfl, _get_Mstatus_SXL,
    _get_Mstatus_UXL, _get_Misa_MXL, Sail.BitVec.extractLsb, hx, hu, hm, architecture_bits_backwards]

theorem bv4_cases (b : BitVec 4) : b = 0#4 ∨ b = 1#4 ∨ b = 2#4 ∨ b = 3#4 ∨ b = 4#4 ∨ b = 5#4 ∨ b = 6#4 ∨
    b = 7#4 ∨ b = 8#4 ∨ b = 9#4 ∨ b = 10#4 ∨ b = 11#4 ∨ b = 12#4 ∨ b = 13#4 ∨ b = 14#4 ∨ b = 15#4 := by
  revert b; decide

/-- Sail's `satpMode_of_bits` at RV64 is `RV64_Arch_Model`'s. -/
theorem satpMode_of_bits_eq (m : BitVec 4) :
    LeanRV64IMAC.Functions.satpMode_of_bits .RV64 m = (RV64_Arch_Model.satpMode_of_bits m).map modeToSail := by
  rcases bv4_cases m with rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl <;>
    rfl

/-- Sail's `translationMode` under `Rel`: `RV64_Arch_Model`'s, for every privilege (`satp`'s mode is Bare or Sv39 under
`Inv`, never the value Sail stops on). -/
theorem Rel.translationMode (h : Rel a s) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.translationMode (privToSail p) s =
      EStateM.Result.ok (modeToSail (RV64_Arch_Model.translationMode a p)) s := by
  have hs := h.inv.satp
  simp only [RV64_Arch_Model._get_Satp64_Mode] at hs
  cases p
  case machine => sail_simp64 [LeanRV64IMAC.Functions.translationMode, privToSail, RV64_Arch_Model.translationMode, modeToSail]
  all_goals
    rcases hs with hs | hs <;>
    sail_simp64 [LeanRV64IMAC.Functions.translationMode, privToSail, h.architecture_S, h.readReg .satp _ rfl,
      LeanRV64IMAC.Functions.xlen, Mk_Satp64, _get_Satp64_Mode, Sail.BitVec.extractLsb, hs, satpMode_of_bits_eq, RV64_Arch_Model.translationMode,
      RV64_Arch_Model._get_Satp64_Mode, RV64_Arch_Model.satpMode_of_bits, modeToSail]

/-- **Translation is the identity where `RV64_Arch_Model`'s translation mode is Bare** (Machine mode with `MPRV` 0, or
`satp`'s mode Bare): the physical address is the virtual one and the state is unchanged. -/
theorem Rel.translateAddr_bare (h : Rel a s) (t : AccessType Unit) (v : BitVec 64)
    (hb : RV64_Arch_Model.translationMode a (effPrivA t a) = .Bare) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) t s =
      EStateM.Result.ok (Sail.Result.Ok (physaddr.Physaddr v, ())) s := by
  have hp := h.readReg .cur_privilege _ rfl
  have he := h.effectivePrivilege t
  have hm := h.translationMode (effPrivA t a)
  rw [hb] at hm
  sail_simp64 [LeanRV64IMAC.Functions.translateAddr, h.readReg .mstatus _ rfl, hp, he, hm, modeToSail,
    bits_of_virtaddr, init_ext_ptw, zero_extend, Sail.BitVec.zeroExtend, satp_beq_bare]

/-! ## The accesses -/

/-- A read of `w` bytes from RAM (outside the CLINT and the HTIF window) returns `RV64_Arch_Model`'s bytes. -/
theorem Rel.mem_read (h : Rel a s) (t : AccessType Unit) (p : BitVec 64) (w : Nat)
    (hm : RV64_Arch_Model.within_mmio_readable a p w = false) (hp : RV64_Arch_Model.within_phys_mem p w = true)
    (hb : ∀ k, k < w → inRAM (p.toNat + k)) :
    LeanRV64IMAC.Functions.mem_read t (.Physaddr p) w false false false s =
      EStateM.Result.ok (Sail.Result.Ok (RV64_Arch_Model.readBytes a.mem w p.toNat)) s := by
  have hr := readBytes_eq s a.mem w p.toNat (fun k hk => h.mem _ (hb k hk))
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  sail_simp64 [LeanRV64IMAC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hw, phys_mem_read, read_kind_of_flags,
    LeanRV64IMAC.Functions.read_ram, Sail.ConcurrencyInterfaceV1.sail_mem_read,
    PreSail.ConcurrencyInterfaceV1.sail_mem_read, hr, MemoryOpResult_drop_meta, default_meta, mem_read_callback,
    mem_exception_callback]

/-- A write of `w` bytes to RAM (outside the CLINT and the HTIF window) writes `RV64_Arch_Model`'s bytes. -/
theorem Rel.mem_write_value (h : Rel a s) (p : BitVec 64) (w : Nat) (v : BitVec (8 * w))
    (hm : RV64_Arch_Model.within_mmio_writable a p w = false) (hp : RV64_Arch_Model.within_phys_mem p w = true) :
    LeanRV64IMAC.Functions.mem_write_value (.Physaddr p) w v false false false s =
      EStateM.Result.ok (Sail.Result.Ok true) (sailWrite s p.toNat w (fun i => v.extractLsb' (8 * i) 8)) := by
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  sail_simp64 [LeanRV64IMAC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_writable, hm, hw, write_kind_of_flags,
    phys_mem_write, LeanRV64IMAC.Functions.write_ram, Sail.ConcurrencyInterfaceV1.sail_mem_write,
    PreSail.ConcurrencyInterfaceV1.sail_mem_write, writeBytes_eq, mem_write_callback, mem_exception_callback,
    default_meta, __WriteRAM_Meta]

theorem phys_of_ram (p : BitVec 64) (w : Nat) (hw : 0 < w)
    (hb : ∀ k, k < w → inRAM (p.toNat + k)) : RV64_Arch_Model.within_phys_mem p w = true := by
  have h0 := hb 0 hw
  have h1 := hb (w - 1) (by omega)
  simp only [inRAM] at h0 h1
  unfold RV64_Arch_Model.within_phys_mem
  simp [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq]
  omega

theorem tmod_nat (m n : Nat) : Int.tmod (m : Int) (n : Int) = ((m % n : Nat) : Int) := rfl

theorem Rel.vmem_read (h : Rel a s) (hpm : RV64_Arch_Model.translationMode a (effPrivA (AccessType.Read Data) a) = .Bare) (rs : BitVec 5) (off v : BitVec 64) (hv : RV64_Arch_Model.rX_bits a rs + off = v)
    (w : Nat) (hw : w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) (hal : v.toNat % w = 0)
    (hm : RV64_Arch_Model.within_mmio_readable a v w = false) (hb : ∀ k, k < w → inRAM (v.toNat + k)) :
    LeanRV64IMAC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok (RV64_Arch_Model.readBytes a.mem w v.toNat)) s := by
  have hal' : Int.tmod (v.toNat : Int) (w : Int) = 0 := by rw [← Int.ofNat_tmod]; simp [hal]
  have hr := h.mem_read (AccessType.Read Data) v w hm (phys_of_ram _ w (by omega) hb) hb
  rcases hw with rfl | rfl | rfl | rfl <;> simp at hal' <;>
  sail_simp64 [LeanRV64IMAC.Functions.vmem_read, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV64IMAC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr_bare _ _ hpm, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, hal', tmod_nat,
    sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.BitVec.updateSubrange,
    Sail.BitVec.updateSubrange', Sail.SailME.throw, PreSail.PreSailME.throw]

theorem Rel.vmem_write (h : Rel a s) (hpm : RV64_Arch_Model.translationMode a (effPrivA (AccessType.Write Data) a) = .Bare) (rs : BitVec 5) (off v : BitVec 64) (hv : RV64_Arch_Model.rX_bits a rs + off = v)
    (w : Nat) (hw : w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) (hal : v.toNat % w = 0)
    (hm : RV64_Arch_Model.within_mmio_writable a v w = false) (hb : ∀ k, k < w → inRAM (v.toNat + k))
    (data : BitVec (8 * w)) :
    LeanRV64IMAC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok true) (sailWrite s v.toNat w (fun i => data.extractLsb' (8 * i) 8)) := by
  have hal' : Int.tmod (v.toNat : Int) (w : Int) = 0 := by rw [← Int.ofNat_tmod]; simp [hal]
  have hph := phys_of_ram v w (by omega) hb
  have hr := fun d => h.mem_write_value v w d hm hph
  rcases hw with rfl | rfl | rfl | rfl <;> simp at hal' <;>
  sail_simp64 [LeanRV64IMAC.Functions.vmem_write, vmem_write_addr, ext_data_get_addr, h.rX_bits, hv,
    check_misaligned, LeanRV64IMAC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned,
    misaligned_order, untilFuelM, untilFuelM.go, h.translateAddr_bare _ _ hpm, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, hal',
    tmod_nat, sys_misaligned_order_decreasing, Sail.BitVec.addInt, Sail.SailME.throw, PreSail.PreSailME.throw,
    mem_write_ea, write_kind_of_flags, write_ram_ea, match_reservation, h.readReg .lift_reservation_valid _ rfl,
    h.readReg .lift_reservation _ rfl]
  all_goals
    congr 1; funext i; congr 1
    apply BitVec.eq_of_toNat_eq
    have := data.isLt
    simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
    omega

end LIFTRV64Sail.Sail_Bridge
