/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the relation between `Arch_Model`'s machine and Sail's state

Route 1's RV32 bridge (`LIFTRVSail/Sail_Bridge/Rel.lean`) at RV64. `Rel a s` says that Sail's state `s` holds the
RV64 `Arch_Model`'s machine `a`:
- `x`: x1..x31 are in Sail's map, with `a`'s values;
- `o`: every other register `Arch_Model` models (`expect`) is in Sail's map with `a`'s value: the pc, `nextPC`, the
  privilege, the machine-mode CSRs, `minstret_increment`, the LR/SC reservation (the intake's registers
  `lift_reservation_valid` and `lift_reservation`), the HTIF state, and the registers `Arch_Model` takes as constants
  (`Arch_Model/Machine.lean`: the CSRs of S, U, PMP, Smcntrpmf, Zicfilp at 0; the machine information CSRs at 0; the
  hart active; the platform's memory map);
- `mem`: every RAM byte ([0x80000000, 0x100000000), the configuration's RAM) is present in Sail's memory map and
  equals `a`'s byte;
- `inv`: what `Arch_Model`'s reachable states keep in this configuration (`Inv`: the privilege is not Supervisor,
  `mstatus.MPP` is 0b00 or 0b11, `MPRV` 0, a direct or vectored trap vector, an even pc). The reset leaves `mstatus`
  at 0 (MPP User) in both models, and a first MRET from reset enters User mode in both; `Inv` holds at reset
  (`Inv.init`).

Every other Sail register is a frame: `Rel` says nothing about it. The lemmas below read registers under `Rel` and
keep `Rel` across Sail's register writes.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Gen.Xregs

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFTRV64Sail.Arch_Model (Machine)

/-! ## Sail's register map -/

theorem setReg_get_same (s : St) (r : Register) (v : RegisterType r) :
    (s.setReg r v).regs.get? r = some v := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert_self]

theorem setReg_get_ne (s : St) {r k : Register} (v : RegisterType k) (h : k ≠ r) :
    (s.setReg k v).regs.get? r = s.regs.get? r := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert, h]

@[simp] theorem setReg_mem (s : St) (r : Register) (v : RegisterType r) : (s.setReg r v).mem = s.mem := rfl

/-- `readReg r` on any state: the map's value, or Sail's `Unreachable` when the register is missing. -/
theorem readReg_eq (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => .ok v s
      | none => .error .Unreachable s := by
  cases h : s.regs.get? r <;>
    simp [PreSail.readReg, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure,
      EStateM.pure, throw, throwThe, MonadExceptOf.throw, EStateM.throw]

/-! ## `Arch_Model`'s invariants in this configuration -/

/-- What the RV64 `Arch_Model`'s reachable states keep in stage 1's configuration (S and U off; route 1's RV32 `Inv`):
the privilege is not Supervisor (it is Machine, or User after an MRET while `mstatus.MPP` still holds its reset value
0b00), `mstatus.MPP` is 0b00 or 0b11 (the reset leaves 0b00; `legalize_mstatus` and MRET write 0b11; a trap writes the
privilege it was taken from), `mstatus.MPRV` is 0 (`legalize_mstatus` keeps it so), the trap vector's mode is direct
or vectored (`legalize_tvec`), and the pc is even. -/
structure Inv (a : Machine) : Prop where
  priv : a.priv ≠ .supervisor
  mpp : Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b00#2 ∨ Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b11#2
  mprv : Arch_Model._get_Mstatus_MPRV a.csr.mstatus = 0#1
  mtvec : Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b00#2 ∨ Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b01#2
  pc0 : a.pc.getLsbD 0 = false

/-- The invariants depend only on the privilege, `mstatus`, `mtvec` and the pc. -/
theorem Inv.congr {a a' : Machine} (h : Inv a) (hp : a'.priv = a.priv) (hm : a'.csr.mstatus = a.csr.mstatus)
    (ht : a'.csr.mtvec = a.csr.mtvec) (hpc : a'.pc.getLsbD 0 = false) : Inv a' where
  priv := hp ▸ h.priv
  mpp := hm ▸ h.mpp
  mprv := hm ▸ h.mprv
  mtvec := ht ▸ h.mtvec
  pc0 := hpc

theorem machine_ne_supervisor : (LIFTRV.Priv.machine) ≠ .supervisor := by decide
theorem user_ne_supervisor : (LIFTRV.Priv.user) ≠ .supervisor := by decide

/-- **`Inv` at reset**: `Arch_Model.init` (Machine mode, `mstatus` 0 so MPP 0b00 and MPRV 0, `mtvec` 0) on an even
entry. -/
theorem Inv.init (entry : BitVec 64) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) (he : entry.getLsbD 0 = false) :
    Inv (Arch_Model.init entry tohost mem) where
  priv := machine_ne_supervisor
  mpp := Or.inl (by simp only [Arch_Model.init]; decide)
  mprv := by simp only [Arch_Model.init]; decide
  mtvec := Or.inl (by simp only [Arch_Model.init]; decide)
  pc0 := he

/-! ## The registers `Rel` fixes, besides x1..x31 -/

/-- The value `Arch_Model`'s machine gives each Sail register it models or takes as a constant; `none` for the
other registers (the frame) and for x1..x31 (`Rel.x`). -/
def expect (a : Machine) : (r : Register) → Option (RegisterType r)
  | .PC => some a.pc
  | .nextPC => some a.nextPC
  | .cur_privilege => some (privToSail a.priv)
  | .mstatus => some a.csr.mstatus
  | .misa => some a.csr.misa
  | .mie => some a.csr.mie
  | .mip => some a.csr.mip
  | .mtvec => some a.csr.mtvec
  | .mscratch => some a.csr.mscratch
  | .mepc => some a.csr.mepc
  | .mcause => some a.csr.mcause
  | .mtval => some a.csr.mtval
  | .mcountinhibit => some a.csr.mcountinhibit
  | .mcycle => some a.csr.mcycle
  | .minstret => some a.csr.minstret
  | .mtime => some a.csr.mtime
  | .mtimecmp => some a.csr.mtimecmp
  | .tselect => some a.csr.tselect
  | .minstret_increment => some a.minstret_increment
  | .lift_reservation_valid => some a.res_valid
  | .lift_reservation => some a.res_addr
  | .htif_tohost_base => some a.htif.tohost_base
  | .htif_tohost => some a.htif.tohost
  | .htif_done => some a.htif.done
  | .htif_exit_code => some a.htif.exit_code
  | .htif_cmd_write => some a.htif.cmd_write
  | .htif_payload_writes => some a.htif.payload_writes
  -- the registers `Arch_Model` takes as constants (`Arch_Model/Machine.lean`)
  | .medeleg => some 0#64
  | .mideleg => some 0#64
  | .mcounteren => some 0#32
  | .scounteren => some 0#32
  | .menvcfg => some 0#64
  | .senvcfg => some 0#64
  | .mseccfg => some 0#64
  | .satp => some 0#64
  | .mcyclecfg => some 0#64
  | .minstretcfg => some 0#64
  | .elp => some 0#1
  | .mvendorid => some 0#32
  | .marchid => some 0#64
  | .mimpid => some 0#64
  | .mhartid => some 0#64
  | .mconfigptr => some 0#64
  | .hart_state => some (.HART_ACTIVE ())
  -- the platform's memory map (`rv64imac_lift.json`)
  | .plat_ram_base => some (BitVec.ofNat 64 Arch_Model.plat_ram_base)
  | .plat_ram_size => some (BitVec.ofNat 64 Arch_Model.plat_ram_size)
  | .plat_rom_base => some (BitVec.ofNat 64 Arch_Model.plat_rom_base)
  | .plat_rom_size => some (BitVec.ofNat 64 Arch_Model.plat_rom_size)
  | .plat_clint_base => some (BitVec.ofNat 64 Arch_Model.plat_clint_base)
  | .plat_clint_size => some (BitVec.ofNat 64 Arch_Model.plat_clint_size)
  | _ => none

/-- A register `expect` fixes is not an integer register. -/
theorem expect_xidx {a : Machine} {r : Register} {v : RegisterType r} (h : expect a r = some v) :
    xidx r = 0 := by
  cases r <;> first | rfl | simp [expect] at h

/-- RAM, as byte addresses: [`plat_ram_base`, `plat_ram_base + plat_ram_size`) = [0x80000000, 0x100000000). -/
def inRAM (k : Nat) : Prop := Arch_Model.plat_ram_base ≤ k ∧ k < Arch_Model.plat_ram_base + Arch_Model.plat_ram_size

instance (k : Nat) : Decidable (inRAM k) := inferInstanceAs (Decidable (_ ∧ _))

/-! ## The relation -/

/-- Sail's state `s` holds `Arch_Model`'s machine `a`. -/
structure Rel (a : Machine) (s : St) : Prop where
  x : ∀ i : Fin 32, i.val ≠ 0 → xget s i.val = some (a.x i)
  o : ∀ (r : Register) (v : RegisterType r), expect a r = some v → s.regs.get? r = some v
  mem : ∀ k, inRAM k → s.mem.get? k = some (a.mem k)
  inv : Inv a

variable {a : Machine} {s : St}

/-! ## Reads under `Rel` -/

/-- Under `Rel`, reading a register `expect` fixes gives `expect`'s value. -/
theorem Rel.readReg (h : Rel a s) (r : Register) (v : RegisterType r) (he : expect a r = some v) :
    (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s :=
  readReg_of_get (h.o r v he)

/-- Under `Rel`, Sail's map holds `expect`'s value at every register `expect` fixes (a rewrite rule whose side
condition `simp` decides on a named register). -/
theorem Rel.get (h : Rel a s) (r : Register) (hr : (expect a r).isSome = true) :
    s.regs.get? r = expect a r := by
  cases he : expect a r with
  | none => rw [he] at hr; simp at hr
  | some v => exact h.o r v he

/-- Under `Rel`, `rX` on index `n` < 32 gives `Arch_Model`'s register. -/
theorem Rel.rX (h : Rel a s) (n : Nat) (hn : n < 32) :
    LeanRV64IMAC.Functions.rX (regno.Regno n) s =
      EStateM.Result.ok (if n = 0 then 0#64 else a.x ⟨n, hn⟩) s := by
  by_cases h0 : n = 0
  · subst h0; simpa using rX_zero s
  · rw [rX_eq s n hn h0 _ (h.x ⟨n, hn⟩ h0)]
    simp [h0]

/-- Under `Rel`, Sail's `rX_bits` is `Arch_Model`'s. -/
theorem Rel.rX_bits (h : Rel a s) (b : BitVec 5) :
    LeanRV64IMAC.Functions.rX_bits (regidx.Regidx b) s = EStateM.Result.ok (Arch_Model.rX_bits a b) s := by
  have := h.rX b.toNat b.isLt
  have e0 : (b.toNat = 0) = (b = 0#5) := by
    apply propext; constructor
    · intro hb; exact BitVec.eq_of_toNat_eq (by simpa using hb)
    · intro hb; subst hb; rfl
  simp only [LeanRV64IMAC.Functions.rX_bits, Sail.BitVec.toNatInt, Int.toNat_natCast, Arch_Model.rX_bits,
    Arch_Model.regFin, e0] at this ⊢
  exact this

/-! ## `sailIface64`'s reads under `Rel` -/

theorem Rel.sailPc_eq (h : Rel a s) : sailPc s = a.pc := readOr_of_ok (h.readReg .PC _ rfl)
theorem Rel.sailNpc_eq (h : Rel a s) : sailNpc s = a.nextPC := readOr_of_ok (h.readReg .nextPC _ rfl)
theorem Rel.sailRdReg_eq (h : Rel a s) (r : BitVec 5) : sailRdReg s r = Arch_Model.rX_bits a r :=
  readOr_of_ok (h.rX_bits r)

theorem Rel.sailPriv_eq (h : Rel a s) : sailPriv s = a.priv := by
  simp only [LIFTRV64Sail.Sail_Bridge.sailPriv, readOr_of_ok (h.readReg .cur_privilege _ rfl)]
  cases a.priv <;> rfl

/-! ## Writes under `Rel` -/

/-- Writing a register `expect` fixes, with the value of the new machine `a'`, keeps `Rel` when `a'` differs from
`a` only there (and keeps the invariants). -/
theorem Rel.setReg {a' : Machine} (h : Rel a s) (k : Register) (v : RegisterType k)
    (hk : expect a' k = some v) (hr : ∀ r, r ≠ k → expect a' r = expect a r)
    (hx : a'.x = a.x) (hmem : a'.mem = a.mem) (hinv : Inv a') : Rel a' (s.setReg k v) where
  x i hi := by
    have hxk : xidx k = 0 := expect_xidx hk
    have hne : k ≠ xregN i.val := by
      intro he
      have := xidx_xregN i.val i.isLt
      rw [← he, hxk] at this
      exact hi this.symm
    simp only [xget, setReg_get_ne s v hne]
    rw [hx]
    exact h.x i hi
  o r w hw := by
    by_cases hrk : r = k
    · subst hrk
      rw [hk] at hw
      rw [← Option.some.inj hw]
      exact setReg_get_same s r _
    · rw [setReg_get_ne s v (Ne.symm hrk)]
      exact h.o r w (by rw [← hr r hrk]; exact hw)
  mem j hj := by rw [hmem]; exact h.mem j hj
  inv := hinv

/-- The tactic for `Rel.setReg`'s side condition: `expect` changes only at the written register. -/
macro "expect_ne" : tactic => `(tactic| (intro r hr; cases r <;> first | rfl | exact absurd rfl hr))

/-- `expect` does not look at the integer registers or the memory. -/
theorem expect_wX (b : BitVec 5) (v : BitVec 64) (r : Register) :
    expect (Arch_Model.wX_bits a b v) r = expect a r := by
  unfold Arch_Model.wX_bits
  split
  · rfl
  · cases r <;> rfl

/-- Sail's `wX` on index `b` keeps `Rel` with `Arch_Model`'s `wX_bits`. -/
theorem Rel.wX (h : Rel a s) (b : BitVec 5) (v : BitVec 64) :
    Rel (Arch_Model.wX_bits a b v) (setX s b.toNat v) where
  x i hi := by
    by_cases hz : b = 0#5
    · have hb : b.toNat = 0 := by subst hz; rfl
      have e : Arch_Model.wX_bits a b v = a := by simp [Arch_Model.wX_bits, hz]
      rw [e]
      simp only [setX, hb, ite_true]
      exact h.x i hi
    · have hb : b.toNat ≠ 0 := fun h0 => hz (BitVec.eq_of_toNat_eq (by simpa using h0))
      have hs : setX s b.toNat v = s.setReg (xregN b.toNat) (cast (xregN_ty b.toNat).symm v) := by
        simp [setX, hb]
      rw [hs]
      have hw : Arch_Model.wX_bits a b v =
          { a with x := fun j => if j = Arch_Model.regFin b then v else a.x j } := by
        unfold Arch_Model.wX_bits; exact if_neg hz
      rw [hw]
      by_cases hib : i.val = b.toNat
      · have hi' : i = Arch_Model.regFin b := Fin.ext hib
        subst hi'
        show Option.map (cast (xregN_ty b.toNat))
          ((s.setReg (xregN b.toNat) (cast (xregN_ty b.toNat).symm v)).regs.get? (xregN b.toNat)) = _
        rw [setReg_get_same]
        simp
      · have hne : xregN b.toNat ≠ xregN i.val := by
          intro he
          have h1 := xidx_xregN i.val i.isLt
          have h2 := xidx_xregN b.toNat b.isLt
          rw [← he, h2] at h1
          exact hib h1.symm
        have hi' : i ≠ Arch_Model.regFin b := fun he => hib (congrArg Fin.val he)
        simp only [xget, setReg_get_ne s _ hne, hi', ite_false]
        exact h.x i hi
  o r w hw := by
    rw [expect_wX] at hw
    by_cases hb : b.toNat = 0
    · simp only [setX, hb, ite_true]; exact h.o r w hw
    · simp only [setX, hb, ite_false]
      have hne : xregN b.toNat ≠ r := by
        intro he
        have h1 := expect_xidx hw
        rw [← he, xidx_xregN b.toNat b.isLt] at h1
        exact hb h1
      rw [setReg_get_ne s _ hne]
      exact h.o r w hw
  mem k hk := by
    have e : (Arch_Model.wX_bits a b v).mem = a.mem := by unfold Arch_Model.wX_bits; split <;> rfl
    have hs : (setX s b.toNat v).mem = s.mem := by unfold setX; split <;> rfl
    rw [e, hs]; exact h.mem k hk
  inv := by
    have e : ∀ {β : Type} (f : Machine → β), (∀ m : Machine, ∀ x, f { m with x := x } = f m) →
        f (Arch_Model.wX_bits a b v) = f a := by
      intro β f hf; unfold Arch_Model.wX_bits; split
      · rfl
      · exact hf a _
    apply h.inv.congr (e (fun m => m.priv) (fun _ _ => rfl)) (e (fun m => m.csr.mstatus) (fun _ _ => rfl))
      (e (fun m => m.csr.mtvec) (fun _ _ => rfl))
    rw [e (fun m => m.pc) (fun _ _ => rfl)]; exact h.inv.pc0

/-- `sailIface64`'s register write under `Rel`: Sail's `wX_bits`, in `setX`'s state. -/
theorem sailIface64_wrReg_eq (s : St) (r : BitVec 5) (v : BitVec 64) :
    sailIface64.wrReg s r v = setX s r.toNat v := by
  show stateOf (wX_bits (regidx.Regidx r) v) s = _
  simp [stateOf, wX_bits, Sail.BitVec.toNatInt, wX_eq s r.toNat r.isLt v]

/-! ## The register writes of a step -/

theorem Rel.setNextPC (h : Rel a s) (t : BitVec 64) :
    Rel (Arch_Model.set_next_pc a t) (s.setReg .nextPC t) :=
  h.setReg .nextPC t rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMinstretIncrement (h : Rel a s) (b : Bool) :
    Rel { a with minstret_increment := b } (s.setReg .minstret_increment b) :=
  h.setReg .minstret_increment b rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- `tick_pc`: the pc takes `nextPC`; the invariant needs `nextPC` even. -/
theorem Rel.tickPC (h : Rel a s) (hn : a.nextPC.getLsbD 0 = false) :
    Rel (Arch_Model.tick_pc a) (s.setReg .PC a.nextPC) :=
  h.setReg .PC a.nextPC rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl hn)

theorem Rel.setMinstret (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with minstret := v }) (s.setReg .minstret v) :=
  h.setReg .minstret v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMcycle (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mcycle := v }) (s.setReg .mcycle v) :=
  h.setReg .mcycle v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMtime (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mtime := v }) (s.setReg .mtime v) :=
  h.setReg .mtime v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMip (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mip := v }) (s.setReg .mip v) :=
  h.setReg .mip v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- The reservation's valid bit and address (LR/SC). -/
theorem Rel.setResValid (h : Rel a s) (b : Bool) :
    Rel { a with res_valid := b } (s.setReg .lift_reservation_valid b) :=
  h.setReg .lift_reservation_valid b rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setResAddr (h : Rel a s) (v : BitVec 64) :
    Rel { a with res_addr := v } (s.setReg .lift_reservation v) :=
  h.setReg .lift_reservation v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

end LIFTRV64Sail.Sail_Bridge
