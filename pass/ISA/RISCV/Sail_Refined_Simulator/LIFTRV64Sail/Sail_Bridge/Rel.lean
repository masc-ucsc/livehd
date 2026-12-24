/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the relation between `RV64_Arch_Model`'s machine and Sail's state

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/Rel.lean`) at RV64, with Supervisor and User modes and Sv39. `Rel a s`
says that Sail's state `s` holds the RV64 `RV64_Arch_Model`'s machine `a`:
- `x`: x1..x31 are in Sail's map, with `a`'s values;
- `o`: every other register `RV64_Arch_Model` models (`expect`) is in Sail's map with `a`'s value: the pc, `nextPC`, the
  privilege, the machine- and supervisor-mode CSRs (the delegation registers, the counter enables, `menvcfg`,
  `senvcfg`, `stvec`, `sscratch`, `sepc`, `scause`, `stval`, `satp`), `minstret_increment`, the LR/SC reservation (the
  intake's registers `lift_reservation_valid` and `lift_reservation`), Sail's TLB (`tlb`, entry by entry:
  `tlbToSail`), the HTIF state, and the registers `RV64_Arch_Model` takes as constants (`RV64_Arch_Model/Machine.lean`: the
  CSRs of PMP, Smcntrpmf, Zicfilp at 0; the machine information CSRs at 0; the hart active; the platform's memory
  map);
- `mem`: every RAM byte ([0x80000000, 0x100000000), the configuration's RAM) is present in Sail's memory map and
  equals `a`'s byte;
- `inv`: what `RV64_Arch_Model`'s reachable states keep in this configuration (`Inv`: `mstatus.MPP` is not the reserved
  0b10, `mstatus.SXL` and `UXL` and `misa.MXL` are RV64's 2, the trap vectors are direct or vectored, `satp`'s mode
  is Bare or Sv39, the core profile is Sail's, the pc is even). `Inv` holds at reset (`Inv.init`).

Every other Sail register is a frame: `Rel` says nothing about it. The lemmas below read registers under `Rel` and
keep `Rel` across Sail's register writes.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Gen.Xregs

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFTRV64Sail.RV64_Arch_Model (Machine)

/-! ## Sail's register map -/

theorem setReg_get_same (s : St) (r : Register) (v : RegisterType r) :
    (s.setReg r v).regs.get? r = some v := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert_self]

theorem setReg_get_ne (s : St) {r k : Register} (v : RegisterType k) (h : k ≠ r) :
    (s.setReg k v).regs.get? r = s.regs.get? r := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert, h]

@[simp] theorem setReg_mem (s : St) (r : Register) (v : RegisterType r) : (s.setReg r v).mem = s.mem := rfl

/-- Two writes of one register: the second. -/
theorem St.setReg_setReg (s : St) (r : Register) (v w : RegisterType r) : (s.setReg r v).setReg r w = s.setReg r w := by
  have e : (s.regs.insert r v).insert r w = s.regs.insert r w := by
    apply Std.ExtDHashMap.ext_get?
    intro k
    by_cases hk : r = k
    · subst hk
      simp [Std.ExtDHashMap.get?_insert_self]
    · simp [Std.ExtDHashMap.get?_insert, hk]
  show { s with regs := (s.regs.insert r v).insert r w } = { s with regs := s.regs.insert r w }
  rw [e]

/-- A write of the value a register holds changes nothing. -/
theorem St.setReg_self (s : St) (r : Register) (v : RegisterType r) (h : s.regs.get? r = some v) :
    s.setReg r v = s := by
  have e : s.regs.insert r v = s.regs := by
    apply Std.ExtDHashMap.ext_get?
    intro k
    by_cases hk : r = k
    · subst hk
      simp [Std.ExtDHashMap.get?_insert_self, h]
    · simp [Std.ExtDHashMap.get?_insert, hk]
  show { s with regs := s.regs.insert r v } = s
  rw [e]

/-- `readReg r` on any state: the map's value, or Sail's `Unreachable` when the register is missing. -/
theorem readReg_eq (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => .ok v s
      | none => .error .Unreachable s := by
  cases h : s.regs.get? r <;>
    simp [PreSail.readReg, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure,
      EStateM.pure, throw, throwThe, MonadExceptOf.throw, EStateM.throw]

/-! ## `RV64_Arch_Model`'s invariants in this configuration -/

/-- What the RV64 `RV64_Arch_Model`'s reachable states keep in this configuration (S, U, Sv39; route 1's RV32 `Inv`):
`mstatus.MPP` is not the reserved 0b10 (the reset leaves 0b00; `legalize_mstatus` writes a nominal privilege, a trap
the privilege it was taken from, MRET the lowest supported one); `mstatus.SXL`, `mstatus.UXL` and `misa.MXL` are 2,
RV64 (the reset writes them; no write changes them), so Sail's `architecture` never stops; the trap vectors' modes are
direct or vectored (`legalize_tvec`); `satp`'s mode is Bare or Sv39 (`legalize_satp` keeps any other value out); the
core profile's settings are Sail's (a profile that turns one off is not Sail's model); and the pc is even. -/
structure Inv (a : Machine) : Prop where
  mpp : RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b00#2 ∨ RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b01#2 ∨
    RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b11#2
  sxl : RV64_Arch_Model._get_Mstatus_SXL a.csr.mstatus = 0b10#2
  uxl : RV64_Arch_Model._get_Mstatus_UXL a.csr.mstatus = 0b10#2
  mxl : a.csr.misa.extractLsb 63 62 = 0b10#2
  mtvec : RV64_Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b00#2 ∨ RV64_Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b01#2
  stvec : RV64_Arch_Model._get_Mtvec_Mode a.csr.stvec = 0b00#2 ∨ RV64_Arch_Model._get_Mtvec_Mode a.csr.stvec = 0b01#2
  satp : RV64_Arch_Model._get_Satp64_Mode a.csr.satp = 0x0#4 ∨ RV64_Arch_Model._get_Satp64_Mode a.csr.satp = 0x8#4
  prof : a.prof = {}
  pc0 : a.pc.getLsbD 0 = false

/-- The invariants depend only on `mstatus`, `misa`, the trap vectors, `satp`, the profile and the pc. -/
theorem Inv.congr {a a' : Machine} (h : Inv a) (hm : a'.csr.mstatus = a.csr.mstatus)
    (hmisa : a'.csr.misa = a.csr.misa) (ht : a'.csr.mtvec = a.csr.mtvec) (hst : a'.csr.stvec = a.csr.stvec)
    (hsatp : a'.csr.satp = a.csr.satp) (hp : a'.prof = a.prof) (hpc : a'.pc.getLsbD 0 = false) : Inv a' where
  mpp := hm ▸ h.mpp
  sxl := hm ▸ h.sxl
  uxl := hm ▸ h.uxl
  mxl := hmisa ▸ h.mxl
  mtvec := ht ▸ h.mtvec
  stvec := hst ▸ h.stvec
  satp := hsatp ▸ h.satp
  prof := hp ▸ h.prof
  pc0 := hpc

/-- The invariants of a machine with the same CSRs and profile, and an even pc. -/
theorem Inv.csr {a a' : Machine} (h : Inv a) (hc : a'.csr = a.csr) (hp : a'.prof = a.prof)
    (hpc : a'.pc.getLsbD 0 = false) : Inv a' :=
  h.congr (by rw [hc]) (by rw [hc]) (by rw [hc]) (by rw [hc]) (by rw [hc]) hp hpc

/-- **`Inv` at reset**: `RV64_Arch_Model.init` with Sail's profile (Machine mode; `mstatus` with SXL and UXL at 2, MPP
0b00; `misa` from `reset_misa` with MXL 2; `mtvec`, `stvec` and `satp` 0) on an even entry. -/
theorem Inv.init (entry : BitVec 64) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) (he : entry.getLsbD 0 = false) :
    Inv (RV64_Arch_Model.init entry tohost mem) where
  mpp := Or.inl (by simp only [RV64_Arch_Model.init]; decide)
  sxl := by simp only [RV64_Arch_Model.init]; decide
  uxl := by simp only [RV64_Arch_Model.init]; decide
  mxl := by simp only [RV64_Arch_Model.init]; decide
  mtvec := Or.inl (by simp only [RV64_Arch_Model.init]; decide)
  stvec := Or.inl (by simp only [RV64_Arch_Model.init]; decide)
  satp := Or.inl (by simp only [RV64_Arch_Model.init]; decide)
  prof := rfl
  pc0 := he

/-! ## The registers `Rel` fixes, besides x1..x31 -/

/-- `RV64_Arch_Model`'s TLB entry as Sail's (the same fields; the PTE's address as Sail's `physaddr`). -/
def entryToSail (e : RV64_Arch_Model.TLB_Entry) : TLB_Entry :=
  { asid := e.asid, global := e.global, vpn := e.vpn, levelMask := e.levelMask, ppn := e.ppn, pte := e.pte,
    pteAddr := .Physaddr e.pteAddr }

/-- `RV64_Arch_Model`'s TLB as Sail's register `tlb`, entry by entry. -/
def tlbToSail (t : RV64_Arch_Model.TLB) : Vector (Option TLB_Entry) 64 := t.map (Option.map entryToSail)

/-- The value `RV64_Arch_Model`'s machine gives each Sail register it models or takes as a constant; `none` for the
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
  | .medeleg => some a.csr.medeleg
  | .mideleg => some a.csr.mideleg
  | .mcounteren => some a.csr.mcounteren
  | .scounteren => some a.csr.scounteren
  | .menvcfg => some a.csr.menvcfg
  | .senvcfg => some a.csr.senvcfg
  | .stvec => some a.csr.stvec
  | .sscratch => some a.csr.sscratch
  | .sepc => some a.csr.sepc
  | .scause => some a.csr.scause
  | .stval => some a.csr.stval
  | .satp => some a.csr.satp
  | .tlb => some (tlbToSail a.tlb)
  -- the registers `RV64_Arch_Model` takes as constants (`RV64_Arch_Model/Machine.lean`)
  | .mseccfg => some 0#64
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
  | .plat_ram_base => some (BitVec.ofNat 64 RV64_Arch_Model.plat_ram_base)
  | .plat_ram_size => some (BitVec.ofNat 64 RV64_Arch_Model.plat_ram_size)
  | .plat_rom_base => some (BitVec.ofNat 64 RV64_Arch_Model.plat_rom_base)
  | .plat_rom_size => some (BitVec.ofNat 64 RV64_Arch_Model.plat_rom_size)
  | .plat_clint_base => some (BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base)
  | .plat_clint_size => some (BitVec.ofNat 64 RV64_Arch_Model.plat_clint_size)
  | _ => none

/-- A register `expect` fixes is not an integer register. -/
theorem expect_xidx {a : Machine} {r : Register} {v : RegisterType r} (h : expect a r = some v) :
    xidx r = 0 := by
  cases r <;> first | rfl | simp [expect] at h

/-- RAM, as byte addresses: [`plat_ram_base`, `plat_ram_base + plat_ram_size`) = [0x80000000, 0x100000000). -/
def inRAM (k : Nat) : Prop := RV64_Arch_Model.plat_ram_base ≤ k ∧ k < RV64_Arch_Model.plat_ram_base + RV64_Arch_Model.plat_ram_size

instance (k : Nat) : Decidable (inRAM k) := inferInstanceAs (Decidable (_ ∧ _))

/-! ## The relation -/

/-- Sail's state `s` holds `RV64_Arch_Model`'s machine `a`. -/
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

/-- Under `Rel`, `rX` on index `n` < 32 gives `RV64_Arch_Model`'s register. -/
theorem Rel.rX (h : Rel a s) (n : Nat) (hn : n < 32) :
    LeanRV64IMAC.Functions.rX (regno.Regno n) s =
      EStateM.Result.ok (if n = 0 then 0#64 else a.x ⟨n, hn⟩) s := by
  by_cases h0 : n = 0
  · subst h0; simpa using rX_zero s
  · rw [rX_eq s n hn h0 _ (h.x ⟨n, hn⟩ h0)]
    simp [h0]

/-- Under `Rel`, Sail's `rX_bits` is `RV64_Arch_Model`'s. -/
theorem Rel.rX_bits (h : Rel a s) (b : BitVec 5) :
    LeanRV64IMAC.Functions.rX_bits (regidx.Regidx b) s = EStateM.Result.ok (RV64_Arch_Model.rX_bits a b) s := by
  have := h.rX b.toNat b.isLt
  have e0 : (b.toNat = 0) = (b = 0#5) := by
    apply propext; constructor
    · intro hb; exact BitVec.eq_of_toNat_eq (by simpa using hb)
    · intro hb; subst hb; rfl
  simp only [LeanRV64IMAC.Functions.rX_bits, Sail.BitVec.toNatInt, Int.toNat_natCast, RV64_Arch_Model.rX_bits,
    RV64_Arch_Model.regFin, e0] at this ⊢
  exact this

/-! ## `sailIface64`'s reads under `Rel` -/

theorem Rel.sailPc_eq (h : Rel a s) : sailPc s = a.pc := readOr_of_ok (h.readReg .PC _ rfl)
theorem Rel.sailNpc_eq (h : Rel a s) : sailNpc s = a.nextPC := readOr_of_ok (h.readReg .nextPC _ rfl)
theorem Rel.sailRdReg_eq (h : Rel a s) (r : BitVec 5) : sailRdReg s r = RV64_Arch_Model.rX_bits a r :=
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

/-- `Rel` without its invariants: the registers `Rel` fixes and the memory. A sequence of Sail's register writes keeps
it step by step (`RelF.setReg`); `Inv` is then shown of the last machine alone (`RelF.toRel`). -/
structure RelF (a : Machine) (s : St) : Prop where
  x : ∀ i : Fin 32, i.val ≠ 0 → xget s i.val = some (a.x i)
  o : ∀ (r : Register) (v : RegisterType r), expect a r = some v → s.regs.get? r = some v
  mem : ∀ k, inRAM k → s.mem.get? k = some (a.mem k)

theorem Rel.toF (h : Rel a s) : RelF a s := ⟨h.x, h.o, h.mem⟩

theorem RelF.toRel (h : RelF a s) (hi : Inv a) : Rel a s := ⟨h.x, h.o, h.mem, hi⟩

theorem RelF.readReg (h : RelF a s) (r : Register) (v : RegisterType r) (he : expect a r = some v) :
    (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s :=
  readReg_of_get (h.o r v he)

/-- `Rel.setReg` without the invariants. -/
theorem RelF.setReg {a' : Machine} (h : RelF a s) (k : Register) (v : RegisterType k)
    (hk : expect a' k = some v) (hr : ∀ r, r ≠ k → expect a' r = expect a r)
    (hx : a'.x = a.x) (hmem : a'.mem = a.mem) : RelF a' (s.setReg k v) where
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

/-- The tactic for `Rel.setReg`'s side condition: `expect` changes only at the written register. -/
macro "expect_ne" : tactic => `(tactic| (intro r hr; cases r <;> first | rfl | exact absurd rfl hr))

/-- `expect` does not look at the integer registers or the memory. -/
theorem expect_wX (b : BitVec 5) (v : BitVec 64) (r : Register) :
    expect (RV64_Arch_Model.wX_bits a b v) r = expect a r := by
  unfold RV64_Arch_Model.wX_bits
  split
  · rfl
  · cases r <;> rfl

/-- Sail's `wX` on index `b` keeps `Rel` with `RV64_Arch_Model`'s `wX_bits`. -/
theorem Rel.wX (h : Rel a s) (b : BitVec 5) (v : BitVec 64) :
    Rel (RV64_Arch_Model.wX_bits a b v) (setX s b.toNat v) where
  x i hi := by
    by_cases hz : b = 0#5
    · have hb : b.toNat = 0 := by subst hz; rfl
      have e : RV64_Arch_Model.wX_bits a b v = a := by simp [RV64_Arch_Model.wX_bits, hz]
      rw [e]
      simp only [setX, hb, ite_true]
      exact h.x i hi
    · have hb : b.toNat ≠ 0 := fun h0 => hz (BitVec.eq_of_toNat_eq (by simpa using h0))
      have hs : setX s b.toNat v = s.setReg (xregN b.toNat) (cast (xregN_ty b.toNat).symm v) := by
        simp [setX, hb]
      rw [hs]
      have hw : RV64_Arch_Model.wX_bits a b v =
          { a with x := fun j => if j = RV64_Arch_Model.regFin b then v else a.x j } := by
        unfold RV64_Arch_Model.wX_bits; exact if_neg hz
      rw [hw]
      by_cases hib : i.val = b.toNat
      · have hi' : i = RV64_Arch_Model.regFin b := Fin.ext hib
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
        have hi' : i ≠ RV64_Arch_Model.regFin b := fun he => hib (congrArg Fin.val he)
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
    have e : (RV64_Arch_Model.wX_bits a b v).mem = a.mem := by unfold RV64_Arch_Model.wX_bits; split <;> rfl
    have hs : (setX s b.toNat v).mem = s.mem := by unfold setX; split <;> rfl
    rw [e, hs]; exact h.mem k hk
  inv := by
    have e : ∀ {β : Type} (f : Machine → β), (∀ m : Machine, ∀ x, f { m with x := x } = f m) →
        f (RV64_Arch_Model.wX_bits a b v) = f a := by
      intro β f hf; unfold RV64_Arch_Model.wX_bits; split
      · rfl
      · exact hf a _
    apply h.inv.csr (e (fun m => m.csr) (fun _ _ => rfl)) (e (fun m => m.prof) (fun _ _ => rfl))
    rw [e (fun m => m.pc) (fun _ _ => rfl)]; exact h.inv.pc0

/-- `sailIface64`'s register write under `Rel`: Sail's `wX_bits`, in `setX`'s state. -/
theorem sailIface64_wrReg_eq (s : St) (r : BitVec 5) (v : BitVec 64) :
    sailIface64.wrReg s r v = setX s r.toNat v := by
  show stateOf (wX_bits (regidx.Regidx r) v) s = _
  simp [stateOf, wX_bits, Sail.BitVec.toNatInt, wX_eq s r.toNat r.isLt v]

/-! ## The register writes of a step -/

theorem Rel.setNextPC (h : Rel a s) (t : BitVec 64) :
    Rel (RV64_Arch_Model.set_next_pc a t) (s.setReg .nextPC t) :=
  h.setReg .nextPC t rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

theorem Rel.setMinstretIncrement (h : Rel a s) (b : Bool) :
    Rel { a with minstret_increment := b } (s.setReg .minstret_increment b) :=
  h.setReg .minstret_increment b rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

/-- `tick_pc`: the pc takes `nextPC`; the invariant needs `nextPC` even. -/
theorem Rel.tickPC (h : Rel a s) (hn : a.nextPC.getLsbD 0 = false) :
    Rel (RV64_Arch_Model.tick_pc a) (s.setReg .PC a.nextPC) :=
  h.setReg .PC a.nextPC rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl hn)

theorem Rel.setMinstret (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with minstret := v }) (s.setReg .minstret v) :=
  h.setReg .minstret v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0)

theorem Rel.setMcycle (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mcycle := v }) (s.setReg .mcycle v) :=
  h.setReg .mcycle v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0)

theorem Rel.setMtime (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mtime := v }) (s.setReg .mtime v) :=
  h.setReg .mtime v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0)

theorem Rel.setMip (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mip := v }) (s.setReg .mip v) :=
  h.setReg .mip v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0)

/-- The reservation's valid bit and address (LR/SC). -/
theorem Rel.setResValid (h : Rel a s) (b : Bool) :
    Rel { a with res_valid := b } (s.setReg .lift_reservation_valid b) :=
  h.setReg .lift_reservation_valid b rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

theorem Rel.setResAddr (h : Rel a s) (v : BitVec 64) :
    Rel { a with res_addr := v } (s.setReg .lift_reservation v) :=
  h.setReg .lift_reservation v rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

end LIFTRV64Sail.Sail_Bridge
