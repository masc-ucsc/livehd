/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: memory

Sail keeps memory in lean-sail's byte map (`St.mem`); `RV32_Arch_Model` in a total function (`LIFT.Mem`).
`Rel.mem` says every RAM byte is in Sail's map with `RV32_Arch_Model`'s value. This module proves:
- bytes: lean-sail's `readBytes` reads `RV32_Arch_Model`'s `readBytes` when the bytes are present
  (`readBytes_eq`); lean-sail's `writeBytes` and `RV32_Arch_Model`'s `writeBytes` write the same bytes
  (`writeBytes_eq`, `sailWrite_get`, `arch_writeBytes`);
- the memory map: Sail's `within_*` tests on `Int` are `RV32_Arch_Model`'s on `Nat` (`Rel.within_phys_mem`,
  `Rel.within_clint`, `Rel.within_htif_readable`, `Rel.within_mmio_readable`, ...);
- the accesses: `mem_read`, `mem_write_value`, `vmem_read` and `vmem_write` on an aligned access
  to RAM outside the HTIF window, against `RV32_Arch_Model`'s (`Mem` part 2 below).

A note on `decide`: a test such as `decide (x ≤ y) = true` must become the proposition `x ≤ y`
before `simp` rewrites `x` or `y`, because `simp` does not rewrite the decision procedure's
arguments. The proofs below use `↓decide_eq_true_eq` (applied before the arguments) and unfold
`RV32_Arch_Model`'s tests with `unfold`, not `simp`, for that reason.
-/
import LIFTRV32Sail.Sail_Bridge.Norm

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-! ## Bytes -/

theorem readByte_eq {s : St} {k : Nat} {b : BitVec 8} (h : s.mem.get? k = some b) :
    (PreSail.readByte k : SailM (BitVec 8)) s = EStateM.Result.ok b s := by
  simp only [Std.ExtHashMap.get?_eq_getElem?] at h
  simp [PreSail.readByte, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure, EStateM.pure]

theorem eqRec_bitvec {w w' : Nat} (h : w = w') (x : BitVec w) : (h ▸ x : BitVec w') = x.cast h := by
  subst h; rfl

/-- lean-sail's `readBytes` reads `RV32_Arch_Model`'s bytes when they are all present. -/
theorem readBytes_eq (s : St) (mem : LIFT.Mem) :
    ∀ (n addr : Nat), (∀ k, k < n → s.mem.get? (addr + k) = some (mem (addr + k))) →
      (PreSail.readBytes n addr : SailM _) s = EStateM.Result.ok (RV32_Arch_Model.readBytes mem n addr, none) s
  | 0, addr, _ => by
    simp [PreSail.readBytes, pure, EStateM.pure, RV32_Arch_Model.readBytes]
    exact BitVec.eq_nil _
  | 1, addr, hb => by
    have h0 := hb 0 (by omega)
    simp only [Nat.add_zero] at h0
    simp only [PreSail.readBytes, bind, EStateM.bind, readByte_eq h0, pure, EStateM.pure]
    simp [RV32_Arch_Model.readBytes]
    apply BitVec.eq_of_toNat_eq
    simp [BitVec.toNat_append]
  | n + 2, addr, hb => by
    have h0 := hb 0 (by omega)
    simp only [Nat.add_zero] at h0
    have ih := readBytes_eq s mem (n + 1) (addr + 1) (fun k hk => by
      have := hb (k + 1) (by omega); rwa [show addr + (k + 1) = addr + 1 + k by omega] at this)
    simp only [PreSail.readBytes, bind, EStateM.bind, readByte_eq h0, ih, pure, EStateM.pure]
    simp [RV32_Arch_Model.readBytes]

theorem extractLsb'_extractLsb' {w : Nat} (x : BitVec w) (a b c d : Nat) (h : c + d ≤ b) :
    (x.extractLsb' a b).extractLsb' c d = x.extractLsb' (a + c) d := by
  ext k hk
  have : c + k < b := by omega
  simp [this, Nat.add_assoc]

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
    · rw [ite_pos' h1, ite_pos' (by omega)]
      congr 2; omega
    · rw [ite_neg' h1]
      simp only [Std.ExtHashMap.get?_eq_getElem?, St.setByte, Std.ExtHashMap.getElem?_insert, beq_iff_eq]
      by_cases h2 : addr = k
      · subst h2; simp
      · simp [h2]; omega

theorem arch_writeBytes : ∀ (n : Nat) (mem : LIFT.Mem) (addr : Nat) (v : BitVec (8 * n)) (k : Nat),
    RV32_Arch_Model.writeBytes mem addr n v k = if addr ≤ k ∧ k < addr + n then v.extractLsb' (8 * (k - addr)) 8 else mem k
  | 0, mem, addr, v, k => by simp [RV32_Arch_Model.writeBytes]; omega
  | n + 1, mem, addr, v, k => by
    rw [RV32_Arch_Model.writeBytes, arch_writeBytes n]
    by_cases h1 : addr + 1 ≤ k ∧ k < addr + 1 + n
    · rw [ite_pos' h1, ite_pos' (by omega), extractLsb'_extractLsb' _ _ _ _ _ (by omega)]
      congr 1; omega
    · rw [ite_neg' h1]
      simp only [LIFT.Mem.write]
      by_cases h2 : k = addr
      · subst h2; simp
      · simp [h2]; omega

/-! ## The memory map -/

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000 in
theorem Rel.within_phys_mem (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_phys_mem (.Physaddr p) (w : Int) s = EStateM.Result.ok (RV32_Arch_Model.within_phys_mem a.plat p w) s := by
  sail_simp [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq, LeanRV32IMC.Functions.within_phys_mem, h.readReg .plat_ram_base _ rfl, h.readReg .plat_ram_size _ rfl,
    h.readReg .plat_rom_base _ rfl, h.readReg .plat_rom_size _ rfl, Sail.BitVec.toNatInt, get_config_print_platform]
  split <;> (try split) <;> simp only [EStateM.pure, EStateM.Result.ok.injEq, and_true] <;> rw [eq_comm, Bool.eq_iff_iff] <;> unfold RV32_Arch_Model.within_phys_mem <;>
    simp [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq] <;> omega

set_option maxHeartbeats 4000000 in
theorem Rel.within_clint (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_clint (.Physaddr p) w s = EStateM.Result.ok (RV32_Arch_Model.within_clint a.plat p w) s := by
  dsimp only [LeanRV32IMC.Functions.within_clint, Sail.BitVec.toNatInt]
  sail_simp [LeanRV32IMC.Functions.within_clint, h.readReg .plat_clint_base _ rfl, h.readReg .plat_clint_size _ rfl,
    Sail.BitVec.toNatInt, RV32_Arch_Model.within_clint]
  rw [Bool.eq_iff_iff]; simp; omega

set_option maxHeartbeats 4000000 in
theorem Rel.within_htif_readable (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_htif_readable (.Physaddr p) w s = EStateM.Result.ok (RV32_Arch_Model.within_htif_readable a p w) s := by
  have hb := h.readReg .htif_tohost_base _ rfl
  cases hbase : a.htif.tohost_base <;> simp only [expect, hbase] at hb <;>
  sail_simp [LeanRV32IMC.Functions.within_htif_readable, LeanRV32IMC.Functions.within_htif_writable, hb,
    RV32_Arch_Model.within_htif_readable, RV32_Arch_Model.within_htif_writable, hbase, zopz0zI_u_eq, zopz0zKzJ_u_eq, Sail.BitVec.addInt,
    htif_tohost_size, RV32_Arch_Model.htif_tohost_size]

/-! ## The accesses -/

set_option maxHeartbeats 4000000

theorem Rel.within_mmio_readable (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_mmio_readable (.Physaddr p) w s =
      EStateM.Result.ok (RV32_Arch_Model.within_mmio_readable a p w) s := by
  sail_simp [LeanRV32IMC.Functions.within_mmio_readable, get_config_rvfi, h.within_clint, h.within_htif_readable,
    RV32_Arch_Model.within_mmio_readable]

theorem Rel.within_htif_writable (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_htif_writable (.Physaddr p) w s = EStateM.Result.ok (RV32_Arch_Model.within_htif_writable a p w) s := by
  have := h.within_htif_readable p w
  simpa [LeanRV32IMC.Functions.within_htif_readable, RV32_Arch_Model.within_htif_readable] using this

theorem Rel.within_mmio_writable (h : Rel a s) (p : BitVec 34) (w : Nat) :
    LeanRV32IMC.Functions.within_mmio_writable (.Physaddr p) w s =
      EStateM.Result.ok (RV32_Arch_Model.within_mmio_writable a p w) s := by
  sail_simp [LeanRV32IMC.Functions.within_mmio_writable, get_config_rvfi, h.within_clint, h.within_htif_writable,
    RV32_Arch_Model.within_mmio_writable]

/-- Data accesses use the current privilege: `mstatus.MPRV` is 0 (`Inv.mprv`). -/
theorem Rel.effectivePrivilege (h : Rel a s) (t : AccessType Unit) :
    LeanRV32IMC.Functions.effectivePrivilege t a.csr.mstatus (privToSail a.priv) s =
      EStateM.Result.ok (privToSail a.priv) s := by
  have hm := h.inv.mprv
  simp only [RV32_Arch_Model._get_Mstatus_MPRV] at hm
  sail_simp [LeanRV32IMC.Functions.effectivePrivilege, _get_Mstatus_MPRV, Sail.BitVec.extractLsb, hm]

theorem satp_beq_bare : (SATPMode.Bare == SATPMode.Bare) = true := rfl

/-- Translation is Bare: `satp` is 0, and Machine mode never translates. -/
theorem Rel.translateAddr (h : Rel a s) (v : BitVec 32) (t : AccessType Unit) :
    LeanRV32IMC.Functions.translateAddr (.Virtaddr v) t s =
      EStateM.Result.ok (Sail.Result.Ok (physaddr.Physaddr (v.zeroExtend 34), ())) s := by
  have hp := h.readReg .cur_privilege _ rfl
  have he := h.effectivePrivilege t
  cases hpa : a.priv
  case supervisor => exact absurd hpa h.inv.priv
  all_goals simp only [hpa, privToSail, expect] at hp he
  all_goals sail_simp [satp_beq_bare, LeanRV32IMC.Functions.translateAddr, h.readReg .mstatus _ rfl, hp, he, translationMode,
    architecture, Sail.SailME.throw, PreSail.PreSailME.throw, h.readReg .satp _ rfl, satpMode_of_bits,
    _get_Satp32_Mode, Mk_Satp32, Sail.BitVec.extractLsb, bits_of_virtaddr, init_ext_ptw, zero_extend,
    Sail.BitVec.zeroExtend, MonadExceptOf.throw, throwThe, ExceptT.instMonad]

/-- A read of `w` bytes from RAM (outside the CLINT and the HTIF window) returns `RV32_Arch_Model`'s bytes. -/
theorem Rel.mem_read (h : Rel a s) (t : AccessType Unit) (p : BitVec 34) (w : Nat)
    (hm : RV32_Arch_Model.within_mmio_readable a p w = false) (hp : RV32_Arch_Model.within_phys_mem a.plat p w = true)
    (hb : ∀ k, k < w → inRAM a.plat (p.toNat + k)) :
    LeanRV32IMC.Functions.mem_read t (.Physaddr p) w false false false s =
      EStateM.Result.ok (Sail.Result.Ok (RV32_Arch_Model.readBytes a.mem w p.toNat)) s := by
  have hr := readBytes_eq s a.mem w p.toNat (fun k hk => h.mem _ (hb k hk))
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  sail_simp [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hw, phys_mem_read, read_kind_of_flags,
    LeanRV32IMC.Functions.read_ram, Sail.ConcurrencyInterfaceV1.sail_mem_read,
    PreSail.ConcurrencyInterfaceV1.sail_mem_read, hr, MemoryOpResult_drop_meta, default_meta, mem_read_callback,
    mem_exception_callback]

/-- A write of `w` bytes to RAM (outside the CLINT and the HTIF window) writes `RV32_Arch_Model`'s bytes. -/
theorem Rel.mem_write_value (h : Rel a s) (p : BitVec 34) (w : Nat) (v : BitVec (8 * w))
    (hm : RV32_Arch_Model.within_mmio_writable a p w = false) (hp : RV32_Arch_Model.within_phys_mem a.plat p w = true) :
    LeanRV32IMC.Functions.mem_write_value (.Physaddr p) w v false false false s =
      EStateM.Result.ok (Sail.Result.Ok true) (sailWrite s p.toNat w (fun i => v.extractLsb' (8 * i) 8)) := by
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  sail_simp [LeanRV32IMC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_writable, hm, hw, write_kind_of_flags,
    phys_mem_write, LeanRV32IMC.Functions.write_ram, Sail.ConcurrencyInterfaceV1.sail_mem_write,
    PreSail.ConcurrencyInterfaceV1.sail_mem_write, writeBytes_eq, mem_write_callback, mem_exception_callback,
    default_meta, __WriteRAM_Meta]

theorem sailWrite_regs : ∀ (n : Nat) (s : St) (addr : Nat) (g : Nat → BitVec 8),
    (sailWrite s addr n g).regs = s.regs
  | 0, s, addr, g => rfl
  | n + 1, s, addr, g => by rw [sailWrite, sailWrite_regs n]; rfl

/-- After a write of RAM bytes, `Rel` holds with `RV32_Arch_Model`'s `writeBytes`. -/
theorem Rel.writeBytes (h : Rel a s) (addr w : Nat) (v : BitVec (8 * w)) :
    Rel { a with mem := RV32_Arch_Model.writeBytes a.mem addr w v } (sailWrite s addr w (fun i => v.extractLsb' (8 * i) 8)) where
  x i hi := by
    have := h.x i hi
    simp only [xget, sailWrite_regs] at this ⊢
    exact this
  o r v' he := by
    rw [sailWrite_regs]
    exact h.o r v' (by rw [← he]; cases r <;> rfl)
  mem k hk := by
    show _ = some (RV32_Arch_Model.writeBytes a.mem addr w v k)
    rw [sailWrite_get, arch_writeBytes]
    split
    · rfl
    · exact h.mem k hk
  inv := h.inv.congr rfl rfl rfl h.inv.pc0

/-- A write of RAM bytes (RAM of the machine `s` holds) keeps the frame. -/
theorem Frame.writeBytes (h : Rel a s) (addr w : Nat) (g : Nat → BitVec 8) (hb : ∀ k, k < w → inRAM a.plat (addr + k)) :
    Frame s (sailWrite s addr w g) := by
  refine ⟨fun r _ _ => by rw [sailWrite_regs], fun k hk => ?_, by rw [sailWrite_regs], by rw [sailWrite_regs]⟩
  rw [sailWrite_get, ite_neg']
  intro ⟨h1, h2⟩
  apply hk
  have := hb (k - addr) (by omega)
  rw [show addr + (k - addr) = k by omega] at this
  exact (h.inRAMs_iff k).2 this

theorem phys_of_ram {pl : RV32_Arch_Model.Platform} (p : BitVec 34) (w : Nat) (hw : 0 < w)
    (hb : ∀ k, k < w → inRAM pl (p.toNat + k)) : RV32_Arch_Model.within_phys_mem pl p w = true := by
  have h0 := hb 0 hw
  have h1 := hb (w - 1) (by omega)
  simp only [inRAM] at h0 h1
  unfold RV32_Arch_Model.within_phys_mem
  simp [↓Bool.and_eq_true, ↓Bool.or_eq_true, ↓decide_eq_true_eq]
  omega

theorem tmod_nat (m n : Nat) : Int.tmod (m : Int) (n : Int) = ((m % n : Nat) : Int) := rfl

theorem Rel.vmem_read (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v)
    (w : Nat) (hw : w = 1 ∨ w = 2 ∨ w = 4) (hal : v.toNat % w = 0)
    (hm : RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w = false)
    (hb : ∀ k, k < w → inRAM a.plat (v.toNat + k)) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok (RV32_Arch_Model.readBytes a.mem w v.toNat)) s := by
  have hp : (v.zeroExtend 34).toNat = v.toNat := by simp; omega
  have hal' : Int.tmod (v.toNat : Int) (w : Int) = 0 := by rw [← Int.ofNat_tmod]; simp [hal]
  have hr := h.mem_read (AccessType.Read Data) (v.zeroExtend 34) w hm
    (phys_of_ram _ w (by omega) (by rw [hp]; exact hb)) (by rw [hp]; exact hb)
  rw [hp] at hr
  rcases hw with rfl | rfl | rfl <;> simp at hal' <;>
  sail_simp [LeanRV32IMC.Functions.vmem_read, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, hal', tmod_nat,
    sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.BitVec.updateSubrange,
    Sail.BitVec.updateSubrange', Sail.SailME.throw, PreSail.PreSailME.throw]

theorem Rel.vmem_write (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v)
    (w : Nat) (hw : w = 1 ∨ w = 2 ∨ w = 4) (hal : v.toNat % w = 0)
    (hm : RV32_Arch_Model.within_mmio_writable a (v.zeroExtend 34) w = false)
    (hb : ∀ k, k < w → inRAM a.plat (v.toNat + k)) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok true) (sailWrite s v.toNat w (fun i => data.extractLsb' (8 * i) 8)) := by
  have hp : (v.zeroExtend 34).toNat = v.toNat := by simp; omega
  have hal' : Int.tmod (v.toNat : Int) (w : Int) = 0 := by rw [← Int.ofNat_tmod]; simp [hal]
  have hph := phys_of_ram (v.zeroExtend 34) w (by omega) (by rw [hp]; exact hb)
  have hr := fun d => h.mem_write_value (v.zeroExtend 34) w d hm hph
  rw [hp] at hr
  rcases hw with rfl | rfl | rfl <;> simp at hal' <;>
  sail_simp [LeanRV32IMC.Functions.vmem_write, vmem_write_addr, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, hal', tmod_nat,
    sys_misaligned_order_decreasing, Sail.BitVec.addInt, Sail.SailME.throw, PreSail.PreSailME.throw,
    mem_write_ea, write_kind_of_flags, write_ram_ea, match_reservation]
  all_goals
    congr 1; funext i; congr 1
    apply BitVec.eq_of_toNat_eq
    have := data.isLt
    simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
    omega

end LIFTRV32Sail.Sail_Bridge
