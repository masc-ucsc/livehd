/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: loads and stores at a device (milestone M4: device accesses)

The memory lemmas of M2.4 (`Mem.lean`) cover RAM. This module covers the two devices of the
platform, the CLINT and the HTIF window (`RV32_Arch_Model/Mem.lean`: `within_mmio_readable`,
`within_mmio_writable`): under `Rel`, Sail's own device code (`clint_load`, `clint_store`,
`htif_load`, `htif_store`, `mmio_read`, `mmio_write`, reached through `mem_read`,
`mem_write_value`, `vmem_read`, `vmem_write`) gives `RV32_Arch_Model`'s result and a state related to `RV32_Arch_Model`'s
new machine. That includes HTIF's commands: the write that ends the program (`done`, `exit_code`)
and the console's reset.

- **The accesses that succeed** (`DevOK`, next to `MemOK`): 4 bytes, aligned, at one of the 7
  registers a 32-bit load or store reaches (`devReg`): `msip`, `mtimecmp` and its high half, `mtime`
  and its high half (offsets from the CLINT's base), `tohost`'s low and high halves. Every other
  access to a device faults (a width of 1 or 2 bytes, another offset; the traps are M4's next part).
  `DevOK.read_ok` and `DevOK.write_ok` prove, against `RV32_Arch_Model`'s own code, that these accesses succeed.
- **Sail's device code under `Rel`**, for every 4-byte data access in a device's region (faults
  too): `Rel.mem_read_mmio` (a read gives `RV32_Arch_Model.mmio_read`'s result and leaves the state alone) and
  `Rel.mem_write_value_mmio` (a write gives `RV32_Arch_Model.mmio_write`'s result, and a state related to
  `RV32_Arch_Model.mmio_write`'s machine, frame kept). A write touches only registers `Rel` relates (`mip`,
  `mtimecmp`, `mtime`, the HTIF registers) and no memory byte, so `Rel` and `Frame` need no change.
- **The virtual accesses**: Sail's `vmem_read`/`vmem_write` on an aligned 4-byte access are its one
  physical access, whatever it returns (`vmem_read_of_mem_read`, `vmem_write_of_mem_write_value`);
  so under `DevOK` they give the device's value (`Rel.vmem_read_dev`) and Sail's own state after
  the write (`Rel.vmem_write_dev`).

Sail's monad is stepped by rewriting: `bind_apply` (a `bind` applied to a state is `bindRes`, a named
`match`, so that a `bind` can move into the branches of an `if`, `bindRes_ite`), `map_apply`, G2's
`sail_pure_apply`, core's `ExceptT.run_*` lemmas for the early returns (`SailME`), `writeReg_eq` and
the `Rel` read lemmas. `bind_apply` is proved once by unfolding `EStateM.bind` on an abstract action
(as G2's `sail_bind_apply`); no other proof here unfolds `bind` or `EStateM.bind`, and the kernel
computes no hash-map operation.

The ROM is not covered: `RV32_Arch_Model` reads a ROM byte from its total memory (0 where the image has no
byte), while Sail's memory faults on a byte never written and the oracle writes no ROM byte; `Rel`
relates RAM bytes only.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ISemSailReify
import LIFTRV32Sail.Sail_Bridge.StepBase

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-! ## Sail's monad, by rewriting -/

/-- What Sail's `bind` does with the first action's result: go on with `f`, or keep the error. A
named function (G2's `sail_bind_apply` gives the same `match`, unnamed), so that simp can move a
`bind` into the branches of an `if` (`bindRes_ite`). -/
def bindRes {α β : Type} (r : EStateM.Result (Sail.Error exception) St α) (f : α → SailM β) :
    EStateM.Result (Sail.Error exception) St β :=
  match r with
  | .ok a s' => f a s'
  | .error e s' => .error e s'

/-- A `bind` applied to a state (proved once, as `sail_bind_apply`; the proofs below rewrite with it
and never unfold the monad). -/
theorem bind_apply {α β : Type} (x : SailM α) (f : α → SailM β) (s : St) : (x >>= f) s = bindRes (x s) f := by
  show EStateM.bind x f s = _
  cases h : x s <;> simp only [EStateM.bind, h, bindRes]

theorem bindRes_ok {α β : Type} (a : α) (s : St) (f : α → SailM β) : bindRes (.ok a s) f = f a s := rfl

theorem bindRes_error {α β : Type} (e : Sail.Error exception) (s : St) (f : α → SailM β) :
    bindRes (.error e s) f = .error e s := rfl

theorem bindRes_ite {α β : Type} {c : Prop} {inst : Decidable c} (x y : EStateM.Result (Sail.Error exception) St α)
    (f : α → SailM β) : bindRes (@ite _ c inst x y) f = @ite _ c inst (bindRes x f) (bindRes y f) := by
  cases inst <;> rfl

/-- A `map` applied to a state is a `bind` with `pure` (the monad law, by rewriting). -/
theorem map_apply {α β : Type} (f : α → β) (x : SailM α) (s : St) :
    (f <$> x) s = bindRes (x s) (fun a => pure (f a)) := by
  rw [← bind_apply]
  exact congrFun (map_eq_pure_bind f x) s

/-- An `if` between two actions, applied to a state, whatever the decision procedure (as `ite_app`,
which needs the instance to be the one type-class search finds). -/
theorem ite_apply {ε σ α : Type} {c : Prop} {inst : Decidable c} (f g : EStateM ε σ α) (x : σ) :
    (@ite _ c inst f g) x = @ite _ c inst (f x) (g x) := by
  cases inst <;> rfl

/-- `ExceptT.run` of an `if` (Sail's early returns, `SailME`). -/
theorem ite_run {ε : Type} {m : Type → Type} {α : Type} {c : Prop} {inst : Decidable c} (x y : ExceptT ε m α) :
    (@ite _ c inst x y).run = @ite _ c inst x.run y.run := by
  cases inst <;> rfl

/-- `simp only` with the rewriting lemmas for Sail's monad and its early returns (`SailME`), and the
platform's printing switch (off). Extra lemmas go in the brackets. -/
syntax "sail_rw" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| sail_rw [$args,*]) => `(tactic| simp only [bind_apply, bindRes_ok, bindRes_error, bindRes_ite,
      map_apply, sail_pure_apply, Sail.readReg, Sail.writeReg, writeReg_eq, Sail.SailME.run, PreSail.PreSailME.run,
      ExceptT.run_bind, ExceptT.run_pure, ExceptT.run_mk, ExceptT.run_throw, liftM, monadLift, MonadLift.monadLift,
      MonadLiftT.monadLift, ExceptT.lift, ↓ite_apply, ↓ite_run, get_config_print_platform, get_config_rvfi,
      Bool.false_eq_true, ite_false, ite_true, ↓reduceIte, $args,*])

/-! ## Results -/

/-- `RV32_Arch_Model`'s result of a memory access as Sail's (its exception through `excToSail`). -/
def resultToSail {α : Type} : RV32_Arch_Model.Result α RV32_Arch_Model.ExceptionType → Sail.Result α ExceptionType
  | .Ok v => .Ok v
  | .Err e => .Err (excToSail e)

/-- `excOfSail` undoes `excToSail`. -/
theorem excOfSail_excToSail (e : RV32_Arch_Model.ExceptionType) : excOfSail (excToSail e) = e := by
  cases e <;> rfl

/-- The CLINT's register offsets: Sail's and `RV32_Arch_Model`'s. -/
theorem clint_offsets : LeanRV32IMC.Functions.MSIP_BASE = RV32_Arch_Model.MSIP_BASE ∧
    LeanRV32IMC.Functions.MTIMECMP_BASE = RV32_Arch_Model.MTIMECMP_BASE ∧
    LeanRV32IMC.Functions.MTIMECMP_BASE_HI = RV32_Arch_Model.MTIMECMP_BASE_HI ∧
    LeanRV32IMC.Functions.MTIME_BASE = RV32_Arch_Model.MTIME_BASE ∧ LeanRV32IMC.Functions.MTIME_BASE_HI = RV32_Arch_Model.MTIME_BASE_HI := by
  refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> decide

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## Reads -/

/-- Sail's `clint_load` of a 4-byte data read is `RV32_Arch_Model`'s, for every address. -/
theorem Rel.clint_load (h : Rel a s) (p : BitVec 34) :
    LeanRV32IMC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) 4 s =
      .ok (resultToSail (RV32_Arch_Model.clint_load a .Read p 4)) s := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_offsets
  sail_rw [LeanRV32IMC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5]
  unfold RV32_Arch_Model.clint_load
  simp only [zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb,
    _get_Minterrupts_MSI, RV32_Arch_Model._get_Minterrupts_MSI]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem addInt_four (b : BitVec 34) : Sail.BitVec.addInt b 4 = b + 4#34 := rfl

/-- Sail's `htif_load` of a 4-byte data read is `RV32_Arch_Model`'s, for every address, once HTIF is enabled. -/
theorem Rel.htif_load (h : Rel a s) (p base : BitVec 34) (hb : a.htif.tohost_base = some base) :
    LeanRV32IMC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) 4 s =
      .ok (resultToSail (RV32_Arch_Model.htif_load a .Read p 4)) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  sail_rw [LeanRV32IMC.Functions.htif_load, hbr, h.readReg .htif_tohost _ rfl]
  simp only [addInt_four]
  unfold RV32_Arch_Model.htif_load
  simp only [hb, Option.getD_some, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

/-- In HTIF's window, HTIF is enabled. -/
theorem htif_base_of {p : BitVec 34} {w : Nat} (hw : RV32_Arch_Model.within_htif_writable a p w = true) :
    ∃ base, a.htif.tohost_base = some base := by
  unfold RV32_Arch_Model.within_htif_writable at hw
  cases hb : a.htif.tohost_base with
  | none => rw [hb] at hw; simp at hw
  | some base => exact ⟨base, rfl⟩

/-- Sail's `mmio_read` of a 4-byte data read in a device's region is `RV32_Arch_Model`'s. -/
theorem Rel.mmio_read (h : Rel a s) (p : BitVec 34) (hm : RV32_Arch_Model.within_mmio_readable a p 4 = true) :
    LeanRV32IMC.Functions.mmio_read (AccessType.Read Data) (.Physaddr p) 4 s =
      .ok (resultToSail (RV32_Arch_Model.mmio_read a .Read p 4)) s := by
  unfold RV32_Arch_Model.mmio_read
  cases hc : RV32_Arch_Model.within_clint a.plat p 4
  · have hh : RV32_Arch_Model.within_htif_readable a p 4 = true := by
      simpa [RV32_Arch_Model.within_mmio_readable, hc] using hm
    obtain ⟨base, hb⟩ := htif_base_of (a := a) (p := p) (w := 4) hh
    sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.within_htif_readable, hh,
      h.htif_load p base hb]
  · sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.clint_load]

/-- **A 4-byte data read in a device's region** (the CLINT or HTIF's window): Sail's `mem_read`
gives `RV32_Arch_Model.mmio_read`'s result (a value, or an access fault) and leaves the state alone. -/
theorem Rel.mem_read_mmio (h : Rel a s) (p : BitVec 34) (hm : RV32_Arch_Model.within_mmio_readable a p 4 = true) :
    LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr p) 4 false false false s =
      .ok (resultToSail (RV32_Arch_Model.mmio_read a .Read p 4)) s := by
  sail_rw [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, h.mmio_read p hm, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]
  cases RV32_Arch_Model.mmio_read a .Read p 4 <;> rfl

/-! ## Writes: the CLINT -/

theorem Rel.setMtimecmp (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mtimecmp := v }) (s.setReg .mtimecmp v) :=
  h.setReg .mtimecmp v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- A write of one register `RV32_Arch_Model` models keeps the frame. -/
theorem Frame.setExpect (s : St) (k : Register) (v : RegisterType k) (hk : expect (RV32_Arch_Model.init 0 none (fun _ => 0)) k ≠ none)
    (hp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by decide) : Frame s (s.setReg k v) :=
  Frame.setReg s k v (Or.inr ⟨_, hk⟩) hp

/-- `clint_dispatch` after a CLINT register write: `RV32_Arch_Model.clint_dispatch`'s machine, frame kept. -/
theorem Rel.clint_dispatch_frame {a1 : RV32_Arch_Model.Machine} {s1 : St} (h1 : Rel a1 s1) :
    ∃ s2, LeanRV32IMC.Functions.clint_dispatch () s1 = .ok () s2 ∧ Rel (RV32_Arch_Model.clint_dispatch a1) s2 ∧ Frame s1 s2 :=
  ⟨_, h1.clint_dispatch, h1.setMip (clintMip a1), Frame.setExpect _ .mip _ (by simp [expect])⟩

theorem beq_four_eight : ((4 : Nat) == 8) = false := rfl

theorem join1_access {w : Nat} (d : BitVec w) (i : Nat) :
    Sail.BitVec.join1 [Sail.BitVec.access d i] = RV32_Arch_Model.access d i := by
  simp only [Sail.BitVec.access, RV32_Arch_Model.access]
  cases d[i]! <;> rfl

/-- One CLINT register write (`k`, `v`), related to `RV32_Arch_Model`'s machine `a1`, then `clint_dispatch`. -/
theorem clint_write_rel {k : Register} {v : RegisterType k} {a1 : RV32_Arch_Model.Machine} (h1 : Rel a1 (s.setReg k v))
    (hk : expect (RV32_Arch_Model.init 0 none (fun _ => 0)) k ≠ none)
    (hp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by decide) :
    Rel (RV32_Arch_Model.clint_dispatch a1) ((s.setReg k v).setReg .mip (clintMip a1)) ∧
      Frame s ((s.setReg k v).setReg .mip (clintMip a1)) :=
  ⟨h1.setMip (clintMip a1), (Frame.setExpect s k v hk hp).trans (Frame.setExpect _ .mip _ (by simp [expect]))⟩

/-- Sail's `clint_store` of 4 bytes is `RV32_Arch_Model`'s, for every address: the result, and a state related
to `RV32_Arch_Model`'s machine (the register written, then `clint_dispatch`; nothing on a fault), frame kept. -/
theorem Rel.clint_store (h : Rel a s) (p : BitVec 34) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV32IMC.Functions.clint_store (.Physaddr p) 4 d s = .ok (resultToSail (RV32_Arch_Model.clint_store a p 4 d).1) s' ∧
      Rel (RV32_Arch_Model.clint_store a p 4 d).2 s' ∧ Frame s s' := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_offsets
  -- the five registers a 4-byte store can write, each related to `RV32_Arch_Model`'s machine after the write
  have hu : ∀ {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)),
      Sail.BitVec.updateSubrange x hi lo y = RV32_Arch_Model.updateSubrange x hi lo y := updateSubrange_eq
  have hmsip := h.setReg .mip (Sail.BitVec.updateSubrange a.csr.mip 3 3 (Sail.BitVec.join1 [Sail.BitVec.access d 0]))
    (a' := a.setCsr { a.csr with mip := RV32_Arch_Model.updateSubrange a.csr.mip 3 3 (RV32_Arch_Model.access d 0) })
    (by simp only [expect, RV32_Arch_Model.Machine.setCsr, hu, join1_access]) (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)
  have hcl := h.setReg .mtimecmp (Sail.BitVec.updateSubrange a.csr.mtimecmp 31 0 (zero_extend d))
    (a' := a.setCsr { a.csr with mtimecmp := RV32_Arch_Model.updateSubrange a.csr.mtimecmp 31 0 (d.zeroExtend 32) })
    (by simp only [expect, RV32_Arch_Model.Machine.setCsr, hu, zero_extend, Sail.BitVec.zeroExtend]) (by expect_ne) rfl rfl
    (h.inv.congr rfl rfl rfl h.inv.pc0)
  have hch := h.setReg .mtimecmp (Sail.BitVec.updateSubrange a.csr.mtimecmp 63 32 (zero_extend d))
    (a' := a.setCsr { a.csr with mtimecmp := RV32_Arch_Model.updateSubrange a.csr.mtimecmp 63 32 (d.zeroExtend 32) })
    (by simp only [expect, RV32_Arch_Model.Machine.setCsr, hu, zero_extend, Sail.BitVec.zeroExtend]) (by expect_ne) rfl rfl
    (h.inv.congr rfl rfl rfl h.inv.pc0)
  have htl := h.setReg .mtime (Sail.BitVec.updateSubrange a.csr.mtime 31 0 (BitVec.setWidth (31 - 0 + 1) d))
    (a' := a.setCsr { a.csr with mtime := RV32_Arch_Model.updateSubrange a.csr.mtime 31 0 (d.setWidth 32) })
    (by simp only [expect, RV32_Arch_Model.Machine.setCsr, hu]) (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)
  have hth := h.setReg .mtime (Sail.BitVec.updateSubrange a.csr.mtime 63 32 (BitVec.setWidth (63 - 32 + 1) d))
    (a' := a.setCsr { a.csr with mtime := RV32_Arch_Model.updateSubrange a.csr.mtime 63 32 (d.setWidth 32) })
    (by simp only [expect, RV32_Arch_Model.Machine.setCsr, hu]) (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)
  sail_rw [LeanRV32IMC.Functions.clint_store, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5, hmsip.clint_dispatch,
    hcl.clint_dispatch, hch.clint_dispatch, htl.clint_dispatch, hth.clint_dispatch]
  unfold RV32_Arch_Model.clint_store
  simp only [beq_four_eight, Bool.false_or, Bool.or_false, Bool.and_false, Bool.false_eq_true,
    ↓reduceIte]
  repeat' (first
    | (exact ⟨s, rfl, h, Frame.refl s⟩)
    | (exact ⟨_, rfl, clint_write_rel hmsip (by simp [expect])⟩)
    | (exact ⟨_, rfl, clint_write_rel hcl (by simp [expect])⟩)
    | (exact ⟨_, rfl, clint_write_rel hch (by simp [expect])⟩)
    | (exact ⟨_, rfl, clint_write_rel htl (by simp [expect])⟩)
    | (exact ⟨_, rfl, clint_write_rel hth (by simp [expect])⟩)
    | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte]))

/-! ## Writes: HTIF -/

/-- A register `expect` fixes (here: an HTIF one) is not an integer register. -/
theorem xregN_ne_of_xidx {r : Register} (hr : xidx r = 0) (i : Fin 32) (hi : i.val ≠ 0) : xregN i.val ≠ r := by
  intro he
  have := xidx_xregN i.val i.isLt
  rw [he, hr] at this
  exact hi this.symm

/-- `expect` after an HTIF update differs only at the five HTIF registers a store writes (`tohost_base`
is kept). -/
theorem expect_setHtif (a : RV32_Arch_Model.Machine) (h' : RV32_Arch_Model.Htif) (hb : h'.tohost_base = a.htif.tohost_base) (r : Register)
    (h1 : r ≠ .htif_tohost) (h2 : r ≠ .htif_done) (h3 : r ≠ .htif_exit_code) (h4 : r ≠ .htif_cmd_write)
    (h5 : r ≠ .htif_payload_writes) : expect { a with htif := h' } r = expect a r := by
  cases r <;> first | rfl | contradiction | (simp only [expect, hb])

/-- **An HTIF update keeps `Rel`.** If `s'` differs from `s` only in the five HTIF registers a store
writes, which hold the new record `h'` (its `tohost_base` unchanged), and not in memory, then `s'`
holds `RV32_Arch_Model`'s machine with HTIF `h'`, and the frame is kept. -/
theorem Rel.setHtif (h : Rel a s) (h' : RV32_Arch_Model.Htif) (s' : St) (hb : h'.tohost_base = a.htif.tohost_base)
    (hm : s'.mem = s.mem)
    (hfr : ∀ r, r ≠ .htif_tohost → r ≠ .htif_done → r ≠ .htif_exit_code → r ≠ .htif_cmd_write →
      r ≠ .htif_payload_writes → s'.regs.get? r = s.regs.get? r)
    (h1 : s'.regs.get? .htif_tohost = some h'.tohost) (h2 : s'.regs.get? .htif_done = some h'.done)
    (h3 : s'.regs.get? .htif_exit_code = some h'.exit_code) (h4 : s'.regs.get? .htif_cmd_write = some h'.cmd_write)
    (h5 : s'.regs.get? .htif_payload_writes = some h'.payload_writes) :
    Rel { a with htif := h' } s' ∧ Frame s s' := by
  have hx : ∀ r : Register, xidx r ≠ 0 → s'.regs.get? r = s.regs.get? r := fun r hr =>
    hfr r (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl)
      (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl)
  refine ⟨⟨fun i hi => ?_, fun r v hv => ?_, fun k hk => ?_, h.inv.congr rfl rfl rfl h.inv.pc0⟩, ?_, ?_,
    hfr _ (by decide) (by decide) (by decide) (by decide) (by decide),
    hfr _ (by decide) (by decide) (by decide) (by decide) (by decide)⟩
  · have := h.x i hi
    simp only [xget] at this ⊢
    rw [hx _ (by rw [xidx_xregN i.val i.isLt]; exact hi)]
    exact this
  · by_cases e1 : r = .htif_tohost
    · subst e1; simp only [expect, Option.some.injEq] at hv; rw [h1, hv]
    by_cases e2 : r = .htif_done
    · subst e2; simp only [expect, Option.some.injEq] at hv; rw [h2, hv]
    by_cases e3 : r = .htif_exit_code
    · subst e3; simp only [expect, Option.some.injEq] at hv; rw [h3, hv]
    by_cases e4 : r = .htif_cmd_write
    · subst e4; simp only [expect, Option.some.injEq] at hv; rw [h4, hv]
    by_cases e5 : r = .htif_payload_writes
    · subst e5; simp only [expect, Option.some.injEq] at hv; rw [h5, hv]
    rw [hfr r e1 e2 e3 e4 e5]
    exact h.o r v (by rw [← hv, expect_setHtif a h' hb r e1 e2 e3 e4 e5])
  · rw [hm]; exact h.mem k hk
  · intro r _ hr
    apply hfr r <;> (rintro rfl; have := hr (RV32_Arch_Model.init 0 none (fun _ => 0)); simp [expect] at this)
  · intro k _; rw [hm]

/-- `get` applied to a state. -/
theorem get_apply (s : St) : (get : SailM St) s = .ok s s := rfl

/-- `throw` applied to a state. -/
theorem throw_apply {α : Type} (e : Sail.Error exception) (s : St) : (throw e : SailM α) s = .error e s := rfl

/-- `readReg r` reads the map: the value if present, an error otherwise (by rewriting). -/
theorem readReg_apply (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => .ok v s
      | none => .error Sail.Error.Unreachable s := by
  simp only [PreSail.readReg, bind_apply, get_apply, bindRes_ok]
  cases s.regs.get? r <;> rfl

theorem beq_four_four : ((4 : Nat) == 4) = true := by decide
theorem addInt_four' (b : BitVec 34) : Sail.BitVec.addInt b 4 = b + 4#34 := by
  simp only [Sail.BitVec.addInt]; rfl
theorem addInt_one (b : BitVec 4) : Sail.BitVec.addInt b 1 = b + 1#4 := by
  simp only [Sail.BitVec.addInt]; rfl
theorem toNatInt_gt0 {n : Nat} (x : BitVec n) : (decide (Sail.BitVec.toNatInt x > 0)) = decide (x.toNat > 0) := by
  simp only [Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, gt_iff_lt, decide_eq_decide]; omega
theorem toNatInt_gt2 {n : Nat} (x : BitVec n) : (decide (Sail.BitVec.toNatInt x > 2)) = decide (x.toNat > 2) := by
  simp only [Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, gt_iff_lt, decide_eq_decide]; omega
theorem one_beq_one : ((1#1 : BitVec 1) == 1#1) = true := by decide
theorem one_ne_zero8 : ((1#8 : BitVec 8) = 0#8) = False := by decide

/-- Sail's `htif_store` of 4 bytes is `RV32_Arch_Model`'s, for every address, once HTIF is enabled: the result,
and a state related to `RV32_Arch_Model`'s machine, frame kept. That covers the low and high halves of
`tohost`, the command a complete write runs (device 0 with payload bit 0: `done` and `exit_code`;
device 1, the console: `reset_htif`; any other: nothing) and the fault elsewhere in the window. -/
theorem Rel.htif_store (h : Rel a s) (p base : BitVec 34) (hb : a.htif.tohost_base = some base) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV32IMC.Functions.htif_store (.Physaddr p) 4 d s = .ok (resultToSail (RV32_Arch_Model.htif_store a p 4 d).1) s' ∧
      Rel (RV32_Arch_Model.htif_store a p 4 d).2 s' ∧ Frame s s' := by
  have g0 := h.o .htif_tohost_base _ rfl
  have g1 := h.o .htif_tohost _ rfl
  have g2 := h.o .htif_done _ rfl
  have g3 := h.o .htif_exit_code _ rfl
  have g4 := h.o .htif_cmd_write _ rfl
  have g5 := h.o .htif_payload_writes _ rfl
  simp only [expect, hb] at g0 g1 g2 g3 g4 g5
  -- Sail's side, stepped by rewriting; its reads after its own writes through `get?` on the writes
  sail_rw [LeanRV32IMC.Functions.htif_store, readReg_apply, g0, g1, g2, g3, g4, g5, setReg_get_same,
    setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, LeanRV32IMC.Functions.reset_htif, plat_term_write,
    Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe]
  repeat' (split <;> try sail_rw [readReg_apply, g0, g1, g2, g3, g4, g5, setReg_get_same,
    setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, LeanRV32IMC.Functions.reset_htif, plat_term_write,
    Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe])
  -- each branch: Sail's tests in `RV32_Arch_Model`'s spelling, then `RV32_Arch_Model`'s side computed from them
  all_goals (simp only [beq_four_eight, beq_four_four, Bool.false_and, Bool.true_and, Bool.false_eq_true,
    addInt_four', addInt_one, one_beq_one, _get_htif_cmd_device, _get_htif_cmd_payload, _get_htif_cmd_cmd,
    Mk_htif_cmd, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb, Sail.BitVec.access, Sail.shiftr,
    updateSubrange_eq, Nat.reduceSub, Nat.reduceAdd, beq_iff_eq, toNatInt_gt0, toNatInt_gt2] at *)
  all_goals subst_vars
  all_goals (simp only [RV32_Arch_Model.htif_store, hb, Option.getD_some, beq_four_eight, beq_four_four, Bool.false_and,
    Bool.true_and, Bool.false_eq_true, beq_iff_eq, resultToSail, ↓reduceIte, RV32_Arch_Model.access, RV32_Arch_Model.reset_htif,
    one_ne_zero8, BitVec.reduceEq, *])
  all_goals (repeat' (split <;> first | contradiction | (simp only [↓reduceIte, *] at *) | skip))
  all_goals first
    | exact ⟨s, rfl, h, Frame.refl s⟩
    | (refine ⟨_, rfl, Rel.setHtif h _ _ (by simp only [hb]) rfl ?_ ?_ ?_ ?_ ?_ ?_⟩
       · intro r e1 e2 e3 e4 e5
         simp only [setReg_get_ne, e1.symm, e2.symm, e3.symm, e4.symm, e5.symm, ne_eq, not_false_eq_true]
       all_goals (simp only [setReg_get_same, setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, g1, g2, g3,
         g4, g5] <;> rfl))

/-! ## Writes: the device dispatch -/

/-- Sail's `mmio_write` of 4 bytes in a device's region is `RV32_Arch_Model`'s. -/
theorem Rel.mmio_write (h : Rel a s) (p : BitVec 34) (d : BitVec (8 * 4))
    (hm : RV32_Arch_Model.within_mmio_writable a p 4 = true) :
    ∃ s', LeanRV32IMC.Functions.mmio_write (.Physaddr p) 4 d s = .ok (resultToSail (RV32_Arch_Model.mmio_write a p 4 d).1) s' ∧
      Rel (RV32_Arch_Model.mmio_write a p 4 d).2 s' ∧ Frame s s' := by
  unfold RV32_Arch_Model.mmio_write
  cases hc : RV32_Arch_Model.within_clint a.plat p 4
  · have hh : RV32_Arch_Model.within_htif_writable a p 4 = true := by
      simpa [RV32_Arch_Model.within_mmio_writable, hc] using hm
    obtain ⟨base, hb⟩ := htif_base_of (a := a) (p := p) (w := 4) hh
    obtain ⟨s', e, hr, hf⟩ := h.htif_store p base hb d
    refine ⟨s', ?_, by simpa [hh] using hr, hf⟩
    sail_rw [LeanRV32IMC.Functions.mmio_write, h.within_clint, hc, h.within_htif_writable, hh, e]
  · obtain ⟨s', e, hr, hf⟩ := h.clint_store p d
    refine ⟨s', ?_, by simpa using hr, hf⟩
    sail_rw [LeanRV32IMC.Functions.mmio_write, h.within_clint, hc, e]

/-- **A 4-byte data write in a device's region** (the CLINT or HTIF's window): Sail's
`mem_write_value` gives `RV32_Arch_Model.mmio_write`'s result (success, or an access fault) and a state related to
`RV32_Arch_Model.mmio_write`'s machine, frame kept (no memory byte changes). -/
theorem Rel.mem_write_value_mmio (h : Rel a s) (p : BitVec 34) (d : BitVec (8 * 4))
    (hm : RV32_Arch_Model.within_mmio_writable a p 4 = true) :
    ∃ s', LeanRV32IMC.Functions.mem_write_value (.Physaddr p) 4 d false false false s =
        .ok (resultToSail (RV32_Arch_Model.mmio_write a p 4 d).1) s' ∧
      Rel (RV32_Arch_Model.mmio_write a p 4 d).2 s' ∧ Frame s s' := by
  obtain ⟨s', e, hr, hf⟩ := h.mmio_write p d hm
  refine ⟨s', ?_, hr, hf⟩
  sail_rw [LeanRV32IMC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_writable, hm, e, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

/-! ## The virtual accesses: one physical access -/

theorem ofInt_zero' (w : Nat) : BitVec.ofInt w 0 = 0#w := by simp [BitVec.ofInt]

/-- The low 32 bits of a word, as the word: what Sail's store loop writes in its one access. -/
theorem extractLsb_all (d : BitVec (8 * 4)) : BitVec.setWidth 32 (Sail.BitVec.extractLsb d 31 0) = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

/-- An aligned address, in the form Sail's alignment test has. -/
theorem tmod_four {v : BitVec 32} (hal : v.toNat % 4 = 0) : Int.tmod (v.toNat : Int) 4 = 0 := by
  have := tmod_nat v.toNat 4
  simp only [Int.cast_ofNat_Int] at this
  rw [this, hal]; rfl

/-- Sail's `vmem_read` of an aligned 4-byte data load is its one physical read (`mem_read`): the
misaligned split loop runs once. Whatever device or memory returns the value `x`. -/
theorem vmem_read_of_mem_read (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v)
    (hal : v.toNat % 4 = 0) (x : BitVec (8 * 4))
    (hr : LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr (v.zeroExtend 34)) 4 false false false s =
      .ok (Sail.Result.Ok x) s) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off 4 (AccessType.Read Data) false false false s =
      .ok (Sail.Result.Ok x) s := by
  have hal' := tmod_four hal
  sail_rw [LeanRV32IMC.Functions.vmem_read, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    hal', sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.BitVec.updateSubrange,
    Sail.BitVec.updateSubrange', LeanRV32IMC.Functions.not, assert_true, Int.natCast_zero, beq_self_eq_true,
    Bool.not_true, Bool.true_or, Bool.or_true, Int.reduceToNat, Int.cast_ofNat_Int, Int.zero_mul, BitVec.add_zero,
    ofInt_zero', Int.toNat_natCast, Int.reduceAdd, Int.reduceSub, Int.reduceMul, Nat.reduceAdd, Nat.reduceSub,
    Nat.reduceMul, Nat.reduceBEq, BitVec.shiftLeft_zero, BitVec.setWidth_eq]
  congr 2
  apply BitVec.eq_of_toNat_eq
  simp

/-- Sail's `vmem_write` of an aligned 4-byte data store is its one physical write (`mem_write_value`),
whatever device or memory takes it. -/
theorem vmem_write_of_mem_write_value (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32)
    (hv : RV32_Arch_Model.rX_bits a rs + off = v) (hal : v.toNat % 4 = 0) (d : BitVec (8 * 4)) (s' : St)
    (hw : LeanRV32IMC.Functions.mem_write_value (.Physaddr (v.zeroExtend 34)) 4 d false false false s =
      .ok (Sail.Result.Ok true) s') :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off 4 d (AccessType.Write Data) false false false s =
      .ok (Sail.Result.Ok true) s' := by
  have hal' := tmod_four hal
  sail_rw [LeanRV32IMC.Functions.vmem_write, vmem_write_addr, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, bits_of_virtaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, hal',
    sys_misaligned_order_decreasing, Sail.BitVec.addInt, LeanRV32IMC.Functions.not, assert_true, Int.natCast_zero,
    beq_self_eq_true, Bool.not_true, Bool.true_or, Bool.or_true, Int.reduceToNat, Int.cast_ofNat_Int,
    Int.zero_mul, BitVec.add_zero, ofInt_zero', Int.toNat_natCast, Int.reduceAdd, Int.reduceSub, Int.reduceMul,
    Nat.reduceAdd, Nat.reduceSub, Nat.reduceMul, Nat.reduceBEq, mem_write_ea, write_kind_of_flags, write_ram_ea,
    match_reservation, Bool.false_and, Bool.false_or, extractLsb_all, hw, Bool.true_and]

/-! ## The accesses that succeed on a device -/

/-- The device registers a 4-byte access reaches (`RV32_Arch_Model/Mem.lean`'s `clint_load`/`clint_store`,
`htif_load`/`htif_store`): in the CLINT, `msip`, `mtimecmp` and its high half, `mtime` and its high
half (offsets from the CLINT's base); otherwise, in HTIF's window, `tohost` and `tohost + 4`. -/
def devReg (a : RV32_Arch_Model.Machine) (p : BitVec 34) : Bool :=
  if RV32_Arch_Model.within_clint a.plat p 4 then
    let o := p - a.plat.clint_base
    o == RV32_Arch_Model.MSIP_BASE || o == RV32_Arch_Model.MTIMECMP_BASE || o == RV32_Arch_Model.MTIMECMP_BASE_HI || o == RV32_Arch_Model.MTIME_BASE ||
      o == RV32_Arch_Model.MTIME_BASE_HI
  else
    match a.htif.tohost_base with
    | some b => p == b || p == b + 4#34
    | none => false

/-- **The side condition of a load or store that succeeds on a device** (next to `MemOK`): 4 bytes
(a device register's width that a 32-bit load or store has), aligned, in a device's region (the
CLINT or HTIF's window), at one of the registers `devReg` lists. Such an access succeeds in `RV32_Arch_Model`
(`DevOK.read_ok`, `DevOK.write_ok`) and in Sail. -/
structure DevOK (a : RV32_Arch_Model.Machine) (v : BitVec 32) (w : Nat) : Prop where
  width : w = 4
  aligned : v.toNat % 4 = 0
  mmio : RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) 4 = true
  reg : devReg a (v.zeroExtend 34) = true

/-- The value a device read gives (`RV32_Arch_Model.mmio_read`; 0 if it faults, which `DevOK` excludes). -/
def devRead (a : RV32_Arch_Model.Machine) (v : BitVec 32) (w : Nat) : BitVec (8 * w) :=
  match RV32_Arch_Model.mmio_read a .Read (v.zeroExtend 34) w with
  | .Ok x => x
  | .Err _ => 0

/-- Sail's state after its own device write (`mem_write_value`). -/
def devWrite (s : St) (v : BitVec 32) (w : Nat) (d : BitVec (8 * w)) : St :=
  match LeanRV32IMC.Functions.mem_write_value (.Physaddr (v.zeroExtend 34)) w d false false false s with
  | .ok _ s' => s'
  | .error _ s' => s'

theorem DevOK.mmio_w {v : BitVec 32} {w : Nat} (hm : DevOK a v w) :
    RV32_Arch_Model.within_mmio_writable a (v.zeroExtend 34) 4 = true := by
  have := hm.mmio
  simp only [RV32_Arch_Model.within_mmio_readable, RV32_Arch_Model.within_htif_readable, RV32_Arch_Model.within_mmio_writable] at this ⊢
  simpa using this

theorem DevOK.congr {a' : RV32_Arch_Model.Machine} {v : BitVec 32} {w : Nat} (hm : DevOK a v w) (hh : a'.htif = a.htif)
    (hp : a'.plat = a.plat := by rfl) : DevOK a' v w where
  width := hm.width
  aligned := hm.aligned
  mmio := by
    have := hm.mmio
    unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢
    rw [hh, hp]; exact this
  reg := by have := hm.reg; unfold devReg at this ⊢; rw [hh, hp]; exact this

theorem htif_window_base {p : BitVec 34} {w : Nat} (hc : RV32_Arch_Model.within_clint a.plat p w = false)
    (hm : RV32_Arch_Model.within_mmio_readable a p w = true) : ∃ b, a.htif.tohost_base = some b := by
  have hh : RV32_Arch_Model.within_htif_writable a p w = true := by
    simp only [RV32_Arch_Model.within_mmio_readable, RV32_Arch_Model.within_htif_readable, hc, Bool.false_or, Bool.and_eq_true] at hm
    exact hm.1
  exact htif_base_of hh

/-- A `DevOK` read succeeds in `RV32_Arch_Model`. -/
theorem DevOK.read_ok {v : BitVec 32} {w : Nat} (hm : DevOK a v w) :
    RV32_Arch_Model.mmio_read a .Read (v.zeroExtend 34) w = .Ok (devRead a v w) := by
  obtain rfl := hm.width
  suffices ∃ x, RV32_Arch_Model.mmio_read a .Read (v.zeroExtend 34) 4 = .Ok x by
    obtain ⟨x, hx⟩ := this
    simp only [devRead, hx]
  have hr := hm.reg
  unfold devReg at hr
  unfold RV32_Arch_Model.mmio_read
  cases hc : RV32_Arch_Model.within_clint a.plat (v.zeroExtend 34) 4
  · obtain ⟨b, hb⟩ := htif_window_base hc hm.mmio
    have hh : RV32_Arch_Model.within_htif_readable a (v.zeroExtend 34) 4 = true := by
      simpa [RV32_Arch_Model.within_mmio_readable, hc] using hm.mmio
    simp only [hc, hb, Bool.false_eq_true, ↓reduceIte, Bool.or_eq_true, beq_iff_eq] at hr
    simp only [hh, ↓reduceIte, Bool.false_eq_true, RV32_Arch_Model.htif_load, hb, Option.getD_some]
    rcases hr with hr | hr <;> simp [hr]
  · simp only [hc, ↓reduceIte, Bool.or_eq_true, beq_iff_eq] at hr
    simp only [RV32_Arch_Model.clint_load]
    rcases hr with (((hr | hr) | hr) | hr) | hr <;> simp [hr, RV32_Arch_Model.MSIP_BASE, RV32_Arch_Model.MTIMECMP_BASE,
      RV32_Arch_Model.MTIMECMP_BASE_HI, RV32_Arch_Model.MTIME_BASE, RV32_Arch_Model.MTIME_BASE_HI]

/-- A `DevOK` write succeeds in `RV32_Arch_Model`, whatever the data. -/
theorem DevOK.write_ok {v : BitVec 32} {w : Nat} (hm : DevOK a v w) (d : BitVec (8 * w)) :
    (RV32_Arch_Model.mmio_write a (v.zeroExtend 34) w d).1 = .Ok true := by
  obtain rfl := hm.width
  have hr := hm.reg
  unfold devReg at hr
  unfold RV32_Arch_Model.mmio_write
  cases hc : RV32_Arch_Model.within_clint a.plat (v.zeroExtend 34) 4
  · obtain ⟨b, hb⟩ := htif_window_base hc hm.mmio
    have hh : RV32_Arch_Model.within_htif_writable a (v.zeroExtend 34) 4 = true := by
      simpa [RV32_Arch_Model.within_mmio_readable, RV32_Arch_Model.within_htif_readable, hc] using hm.mmio
    simp only [hc, hb, Bool.false_eq_true, ↓reduceIte, Bool.or_eq_true, beq_iff_eq] at hr
    simp only [hh, ↓reduceIte, Bool.false_eq_true, RV32_Arch_Model.htif_store, hb, Option.getD_some]
    rcases hr with hr | hr <;> simp [hr]
  · simp only [hc, ↓reduceIte, Bool.or_eq_true, beq_iff_eq] at hr
    simp only [RV32_Arch_Model.clint_store]
    rcases hr with (((hr | hr) | hr) | hr) | hr <;> simp [hr, RV32_Arch_Model.MSIP_BASE, RV32_Arch_Model.MTIMECMP_BASE,
      RV32_Arch_Model.MTIMECMP_BASE_HI, RV32_Arch_Model.MTIME_BASE, RV32_Arch_Model.MTIME_BASE_HI]

/-- A `DevOK` access, aligned in the form the `ISem` terms test it (`MemOK.urem_beq`). -/
theorem DevOK.urem_beq {v : BitVec 32} {w : Nat} (hm : DevOK a v w) : (v % BitVec.ofNat 32 w == 0#32) = true := by
  obtain rfl := hm.width
  rw [← LIFT.ISem.toNat_mod_beq_zero v 4 (by decide), hm.aligned]
  rfl

/-- **A load that succeeds on a device**: Sail's `vmem_read` gives the device's value (`RV32_Arch_Model`'s
`devRead`) and leaves the state alone. -/
theorem Rel.vmem_read_dev {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : DevOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (Sail.Result.Ok (devRead a (RV32_Arch_Model.rX_bits a rs + off) w)) s := by
  obtain rfl := hm.width
  apply vmem_read_of_mem_read h rs off _ rfl hm.aligned
  rw [h.mem_read_mmio _ hm.mmio, hm.read_ok]
  rfl

/-- Sail's device write, with a related state: `devWrite` is the state of Sail's own `mem_write_value`,
which `Rel` relates to `RV32_Arch_Model.mmio_write`'s machine. -/
theorem Rel.mem_write_value_dev {x : BitVec 32} {n : Nat} (h : Rel a s) (hm : DevOK a x n) (d : BitVec (8 * n)) :
    LeanRV32IMC.Functions.mem_write_value (.Physaddr (x.zeroExtend 34)) n d false false false s =
        .ok (Sail.Result.Ok true) (devWrite s x n d) ∧
      Rel (RV32_Arch_Model.mmio_write a (x.zeroExtend 34) n d).2 (devWrite s x n d) ∧ Frame s (devWrite s x n d) := by
  obtain rfl := hm.width
  obtain ⟨s', e, hr, hf⟩ := h.mem_write_value_mmio _ d hm.mmio_w
  rw [hm.write_ok d] at e
  have hd : devWrite s x 4 d = s' := by simp only [devWrite, e]
  rw [hd]
  exact ⟨e, hr, hf⟩

/-- **A store that succeeds on a device**: Sail's `vmem_write` succeeds, in Sail's own state after the
device write (`devWrite`). -/
theorem Rel.vmem_write_dev {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : DevOK a (RV32_Arch_Model.rX_bits a rs + off) w) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      .ok (Sail.Result.Ok true) (devWrite s (RV32_Arch_Model.rX_bits a rs + off) w data) := by
  obtain rfl := hm.width
  exact vmem_write_of_mem_write_value h rs off _ rfl hm.aligned data _ (h.mem_write_value_dev hm data).1

end LIFTRV32Sail.Sail_Bridge
