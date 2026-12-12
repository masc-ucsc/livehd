/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the start on the pico platform (milestone M3b)

`Pico_Arch.lean` defines `Arch_Model`'s start on the pico platform, `Pico.archStart img`: pc 0, every
register 0, `misa` RV32I (`Pico.misaPico`), the platform `Arch_Model.Platform.pico` (RAM the whole
32-bit space) and the image's memory (`Pico.imageByte`). This module proves that Sail's model, started
by its own start sequence for that platform (`Sail_Oracle.startSeqPico`), ends in a state related to it:

- `initMemAt_pico`: with the fill from 0 over the whole RAM (`ramKiBPico` = 2^32 / 1024 KiB), every
  byte below 2^32 of the oracle's start memory (`initMemAt 0`) is present and holds the image's byte
  (`Pico.imageByte`: the last segment covering it, its file byte or 0 past the file; else the fill's 0);
- `config_is_valid_bind_pico`: Sail's configuration check passes on the pico platform's memory map (RAM,
  ROM and CLINT do not overlap);
- `startSeqPico_rel`: the start sequence, run on a state whose registers are at their reset values and
  whose RAM holds `mem`, succeeds and ends in a state related by `Rel` to `Arch_Model.initOn` on the pico
  platform with `misaPico`, pc 0, no HTIF and `mem`; it writes no memory;
- `oracle_start_rel_pico`: so from the oracle's start state with the fill from 0
  (`startStateAt 0 img ramKiBPico`) the sequence ends in a state related to `Pico.archStart img`.

The proof follows `startSeq_rel` (`Reset.lean`): it rewrites the sequence one statement at a time, so
the kernel never evaluates a chain of hash-map inserts.

Built by lake only: it imports the Sail model.
-/
import LIFTRVSail.Sail_Bridge.OracleStart
import LIFTRVSail.Pico_Arch

set_option linter.unusedSimpArgs false

namespace LIFTRVSail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFTRVSail.Fast_Arch_Proof (segStep segByte covers imageByte? foldl_segStep ite_t ite_f)

/-! ## The memory -/

/-- The number of KiB of RAM on the pico platform (4 GiB, the whole 32-bit space): the fill
`ramKiBPico` from 0 makes every RAM byte present. -/
def ramKiBPico : Nat := 2 ^ 32 / 1024

/-- The pico profile's image byte is the loader's (`imageByte?`, 0 where no segment covers `k`). -/
theorem pico_imageByte_eq (img : HDLProof.Run.Image) (k : Nat) :
    Pico.imageByte img k = ((imageByte? img k).getD 0).toBitVec := rfl

/-- **The oracle's start memory on the pico platform.** With the fill from 0 over the whole RAM, every
byte below 2^32 is present and holds the image's byte (`Pico.imageByte`). -/
theorem initMemAt_pico (img : HDLProof.Run.Image) (k : Nat) (hk : k < 2 ^ 32) :
    (LIFTRVSail.Sail_Oracle.initMemAt 0 img ramKiBPico).get? k = some (Pico.imageByte img k) := by
  rw [initMemAt_eq, segsInsert_get, foldl_insert_range 0 (fun _ => 0), pico_imageByte_eq]
  have hk3 : 0 ≤ k ∧ k < 0 + ramKiBPico * 1024 := by unfold ramKiBPico; omega
  unfold imageByte?
  rw [← Array.foldl_toList]
  cases img.segments.toList.foldl (segStep k) none with
  | some b => rfl
  | none => rw [ite_t hk3]; rfl

/-! ## The configuration check on the pico platform -/

theorem pico_ram_base : Arch_Model.Platform.pico.ram_base = (0#34 : BitVec 34) := rfl
theorem pico_ram_size : Arch_Model.Platform.pico.ram_size = (0x100000000#34 : BitVec 34) := rfl
theorem pico_rom_base : Arch_Model.Platform.pico.rom_base = (0x100001000#34 : BitVec 34) := rfl
theorem pico_rom_size : Arch_Model.Platform.pico.rom_size = (0x1000#34 : BitVec 34) := rfl
theorem pico_clint_base : Arch_Model.Platform.pico.clint_base = (0x102000000#34 : BitVec 34) := rfl
theorem pico_clint_size : Arch_Model.Platform.pico.clint_size = (0xC0000#34 : BitVec 34) := rfl

/-- The configuration check passes on the pico platform's memory map: RAM [0, 2^32), the ROM at
2^32 + 0x1000 and the CLINT at 2^32 + 0x2000000 do not overlap. -/
theorem config_is_valid_eq_pico (s : St)
    (h1 : s.regs.get? .plat_ram_base = some Arch_Model.Platform.pico.ram_base)
    (h2 : s.regs.get? .plat_ram_size = some Arch_Model.Platform.pico.ram_size)
    (h3 : s.regs.get? .plat_rom_base = some Arch_Model.Platform.pico.rom_base)
    (h4 : s.regs.get? .plat_rom_size = some Arch_Model.Platform.pico.rom_size)
    (h5 : s.regs.get? .plat_clint_base = some Arch_Model.Platform.pico.clint_base)
    (h6 : s.regs.get? .plat_clint_size = some Arch_Model.Platform.pico.clint_size) :
    config_is_valid () s = .ok true s := by
  rw [pico_ram_base] at h1
  rw [pico_ram_size] at h2
  rw [pico_rom_base] at h3
  rw [pico_rom_size] at h4
  rw [pico_clint_base] at h5
  rw [pico_clint_size] at h6
  start_simp [config_is_valid, check_privs, check_mmu_config, check_mem_layout, check_vlen_elen, check_pmp,
    check_misc_extension_dependencies, hartSupports, LeanRV32IMC.Functions.xlen, h1, h2, h3, h4, h5, h6,
    has_overlap, Sail.BitVec.toNatInt, LeanRV32IMC.Functions.vlen_exp, LeanRV32IMC.Functions.elen_exp,
    PreSail.assert, Sail.assert, LeanRV32IMC.Functions.not, Int.max_def]

theorem config_is_valid_bind_pico {β : Type} (f : Bool → SailM β) (s : St)
    (h1 : s.regs.get? .plat_ram_base = some Arch_Model.Platform.pico.ram_base)
    (h2 : s.regs.get? .plat_ram_size = some Arch_Model.Platform.pico.ram_size)
    (h3 : s.regs.get? .plat_rom_base = some Arch_Model.Platform.pico.rom_base)
    (h4 : s.regs.get? .plat_rom_size = some Arch_Model.Platform.pico.rom_size)
    (h5 : s.regs.get? .plat_clint_base = some Arch_Model.Platform.pico.clint_base)
    (h6 : s.regs.get? .plat_clint_size = some Arch_Model.Platform.pico.clint_size) :
    (config_is_valid () >>= f) s = f true s := bind_of (config_is_valid_eq_pico s h1 h2 h3 h4 h5 h6) f

/-- The start sequence's `misa` and the pico profile's are the same value. -/
theorem misaPico_eq : LIFTRVSail.Sail_Oracle.misaPico = Pico.misaPico := rfl

/-! ## The start sequence -/

/-- The tactic for one integer register of the relation at the pico start. -/
macro "rel_x_simp_pico" : tactic => `(tactic| (simp [xget_1, xget_2, xget_3, xget_4, xget_5, xget_6, xget_7,
  xget_8, xget_9, xget_10, xget_11, xget_12, xget_13, xget_14, xget_15, xget_16, xget_17, xget_18, xget_19, xget_20,
  xget_21, xget_22, xget_23, xget_24, xget_25, xget_26, xget_27, xget_28, xget_29, xget_30, xget_31,
  setReg_get_same, setReg_get_ne, *, resetVal, Arch_Model.initOn, Arch_Model.init]))

/-- The tactic for one other register of the relation at the pico start. -/
macro "rel_o_simp_pico" : tactic => `(tactic| (simp [setReg_get_same, setReg_get_ne, *, resetVal, Arch_Model.initOn,
  Arch_Model.init, privToSail, writeX_csr, writeX_pc, writeX_priv, misaPico_eq]) <;> (try decide +kernel))

set_option maxHeartbeats 4000000 in
/-- **The start on the pico platform.** Sail's start sequence for the pico platform
(`Sail_Oracle.startSeqPico`), run on a state whose registers are at their reset values (`RegsAtReset`)
and whose RAM (the whole 32-bit space) holds `mem` at every byte, succeeds. It ends in a state related by
`Rel` to `Arch_Model.initOn` on the pico platform with `misaPico`, entry 0, no HTIF and memory `mem`,
and it writes no memory. -/
theorem startSeqPico_rel (mem : LIFT.Mem) (s0 : St) (hregs : RegsAtReset s0)
    (hmem : ∀ k, inRAM Arch_Model.Platform.pico k → s0.mem.get? k = some (mem k)) :
    ∃ s1, Sail_Oracle.startSeqPico s0 = .ok () s1 ∧
      Rel (Arch_Model.initOn Arch_Model.Platform.pico Pico.misaPico 0#32 none mem) s1 ∧ s1.mem = s0.mem := by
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
  start_simp [Sail_Oracle.startSeqPico, sail_model_init_bind, afterModelInit, set_pc_reset_address, init_model,
    config_is_valid_bind_pico, init_platform, LeanRV32IMC.Functions.reset, reset_sys, long_csr_write_callback,
    csr_name_write_callback, csr_mstatus_bind, csr_mstatush_bind, csr_mcause_bind, reset_misa_bind,
    cancel_reservation, reset_pmp_bind, hartSupports, reset_vmem, reset_TLB, reset_elp, ext_reset,
    PreSail.assert, Sail.assert, hpmp, hvcsr, hvtype]
  refine ⟨fun i hi => ?_, fun r v hv => ?_, fun k hk => ?_, ?_⟩
  · match i, hi with
    | ⟨0, _⟩, h => exact absurd rfl h
    | ⟨1, _⟩, _ => rel_x_simp_pico
    | ⟨2, _⟩, _ => rel_x_simp_pico
    | ⟨3, _⟩, _ => rel_x_simp_pico
    | ⟨4, _⟩, _ => rel_x_simp_pico
    | ⟨5, _⟩, _ => rel_x_simp_pico
    | ⟨6, _⟩, _ => rel_x_simp_pico
    | ⟨7, _⟩, _ => rel_x_simp_pico
    | ⟨8, _⟩, _ => rel_x_simp_pico
    | ⟨9, _⟩, _ => rel_x_simp_pico
    | ⟨10, _⟩, _ => rel_x_simp_pico
    | ⟨11, _⟩, _ => rel_x_simp_pico
    | ⟨12, _⟩, _ => rel_x_simp_pico
    | ⟨13, _⟩, _ => rel_x_simp_pico
    | ⟨14, _⟩, _ => rel_x_simp_pico
    | ⟨15, _⟩, _ => rel_x_simp_pico
    | ⟨16, _⟩, _ => rel_x_simp_pico
    | ⟨17, _⟩, _ => rel_x_simp_pico
    | ⟨18, _⟩, _ => rel_x_simp_pico
    | ⟨19, _⟩, _ => rel_x_simp_pico
    | ⟨20, _⟩, _ => rel_x_simp_pico
    | ⟨21, _⟩, _ => rel_x_simp_pico
    | ⟨22, _⟩, _ => rel_x_simp_pico
    | ⟨23, _⟩, _ => rel_x_simp_pico
    | ⟨24, _⟩, _ => rel_x_simp_pico
    | ⟨25, _⟩, _ => rel_x_simp_pico
    | ⟨26, _⟩, _ => rel_x_simp_pico
    | ⟨27, _⟩, _ => rel_x_simp_pico
    | ⟨28, _⟩, _ => rel_x_simp_pico
    | ⟨29, _⟩, _ => rel_x_simp_pico
    | ⟨30, _⟩, _ => rel_x_simp_pico
    | ⟨31, _⟩, _ => rel_x_simp_pico
    | ⟨n + 32, h⟩, _ => exact absurd h (by omega)
  · cases r <;> simp only [expect, reduceCtorEq, Option.some.injEq] at hv <;> subst hv <;> rel_o_simp_pico
  · simp only [setReg_mem]
    exact hmem k hk
  · refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp only [Arch_Model.initOn, Arch_Model.init, writeX_csr, writeX_pc, writeX_priv]
    · simp
    · left; decide +kernel
    · decide +kernel
    · left; decide +kernel
    · decide +kernel

/-- **The oracle's start on the pico platform, related to `Arch_Model`'s.** Sail's start sequence for
the pico platform, run on the oracle's start state with the fill from 0 over the whole RAM
(`startStateAt 0 img ramKiBPico`), succeeds and ends in a state related by `Rel` to `Pico.archStart img`. -/
theorem oracle_start_rel_pico (img : HDLProof.Run.Image) :
    ∃ s1, LIFTRVSail.Sail_Oracle.startSeqPico (LIFTRVSail.Sail_Oracle.startStateAt 0 img ramKiBPico) = .ok () s1 ∧
      Rel (Pico.archStart img) s1 := by
  obtain ⟨s1, h1, h2, -⟩ := startSeqPico_rel (Pico.imageByte img) _ (initRegs_atReset_at 0 img ramKiBPico)
    (fun k hk => initMemAt_pico img k hk.lt)
  exact ⟨s1, h1, h2⟩

end LIFTRVSail.Sail_Bridge
