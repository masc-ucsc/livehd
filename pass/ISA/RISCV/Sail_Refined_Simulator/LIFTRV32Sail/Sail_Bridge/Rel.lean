/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the relation between `RV32_Arch_Model`'s machine and Sail's state

`Rel a s` says that Sail's state `s` holds `RV32_Arch_Model`'s machine `a`:
- `x`: x1..x31 are in Sail's map, with `a`'s values;
- `o`: every other register `RV32_Arch_Model` models (`expect`) is in Sail's map with `a`'s value. That covers
  the pc, `nextPC`, the privilege, the CSRs `RV32_Arch_Model` models, `minstret_increment` and the HTIF
  state, and also the registers `RV32_Arch_Model` takes as constants (`RV32_Arch_Model/Machine.lean`): their Sail value
  is the constant;
- `mem`: every RAM byte is present in Sail's memory map and equals `a`'s byte. RAM is the
  machine's platform's (`inRAM a.plat`: [0x80000000, 0x100000000) on the LIFT platform, [0, 2^32)
  on a platform whose RAM is the whole 32-bit space), which Sail's registers `plat_ram_base` and
  `plat_ram_size` hold (`o`);
- `inv`: `RV32_Arch_Model`'s invariants (`Inv`).

Every other Sail register is a frame: `Rel` says nothing about it, and `Frame s s'` says that a
step left it unchanged (and every memory byte outside RAM too, RAM as `s`'s registers
`plat_ram_base` and `plat_ram_size` give it, which the step also keeps).

The lemmas below read registers under `Rel` and keep `Rel` across Sail's register writes.
-/
import LIFTRV32Sail.Sail_Bridge.Gen.Xregs

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFTRV32Sail.RV32_Arch_Model (Machine)

/-! ## Conversions -/

/-- `RV32_Arch_Model`'s privilege as Sail's. -/
def privToSail : LIFTRV.Priv → Privilege
  | .user => .User
  | .supervisor => .Supervisor
  | .machine => .Machine

/-! ## `RV32_Arch_Model`'s invariants (the M2.1 report's list) -/

/-- What `RV32_Arch_Model`'s states keep: the privilege is never Supervisor, `mstatus.MPP` is 0b00 or 0b11,
`mstatus.MPRV` is 0, the trap vector's mode is direct or vectored, and the pc is even. -/
structure Inv (a : Machine) : Prop where
  priv : a.priv ≠ .supervisor
  mpp  : RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b00#2 ∨ RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b11#2
  mprv : RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus = 0#1
  mtvec : RV32_Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b00#2 ∨ RV32_Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b01#2
  pc0  : a.pc.getLsbD 0 = false

/-- The invariants depend only on the privilege, `mstatus`, `mtvec` and the pc. -/
theorem Inv.congr {a a' : Machine} (h : Inv a) (hp : a'.priv = a.priv) (hm : a'.csr.mstatus = a.csr.mstatus)
    (ht : a'.csr.mtvec = a.csr.mtvec) (hpc : a'.pc.getLsbD 0 = false) : Inv a' where
  priv := hp ▸ h.priv
  mpp := hm ▸ h.mpp
  mprv := hm ▸ h.mprv
  mtvec := ht ▸ h.mtvec
  pc0 := hpc

/-! ## The registers `Rel` fixes, besides x1..x31 -/

/-- The value `RV32_Arch_Model`'s machine gives each Sail register it models or takes as a constant; `none`
for the other registers (the frame) and for x1..x31 (`Rel.x`). -/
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
  | .htif_tohost_base => some a.htif.tohost_base
  | .htif_tohost => some a.htif.tohost
  | .htif_done => some a.htif.done
  | .htif_exit_code => some a.htif.exit_code
  | .htif_cmd_write => some a.htif.cmd_write
  | .htif_payload_writes => some a.htif.payload_writes
  -- the registers `RV32_Arch_Model` takes as constants (`RV32_Arch_Model/Machine.lean`)
  | .medeleg => some 0#64
  | .mideleg => some 0#32
  | .mcounteren => some 0#32
  | .scounteren => some 0#32
  | .menvcfg => some 0#64
  | .senvcfg => some 0#32
  | .mseccfg => some 0#64
  | .satp => some 0#32
  | .mcyclecfg => some 0#64
  | .minstretcfg => some 0#64
  | .elp => some 0#1
  | .mvendorid => some 0#32
  | .marchid => some 0#32
  | .mimpid => some 0#32
  | .mhartid => some 0#32
  | .mconfigptr => some 0#32
  | .hart_state => some (.HART_ACTIVE ())
  -- the platform's memory map (`Machine.plat`)
  | .plat_ram_base => some a.plat.ram_base
  | .plat_ram_size => some a.plat.ram_size
  | .plat_rom_base => some a.plat.rom_base
  | .plat_rom_size => some a.plat.rom_size
  | .plat_clint_base => some a.plat.clint_base
  | .plat_clint_size => some a.plat.clint_size
  | _ => none

/-- A register `expect` fixes is not an integer register. -/
theorem expect_xidx {a : Machine} {r : Register} {v : RegisterType r} (h : expect a r = some v) :
    xidx r = 0 := by
  cases r <;> first | rfl | simp [expect] at h

/-- `expect` does not look at the integer registers. -/
theorem expect_x {a a' : Machine} (h : a'.toState = { a.toState with x := a'.x }) (hn : a'.nextPC = a.nextPC)
    (hi : a'.minstret_increment = a.minstret_increment) (hh : a'.htif = a.htif) (hp : a'.plat = a.plat)
    (r : Register) : expect a' r = expect a r := by
  obtain ⟨⟨pc, x, csr, priv⟩, nextPC, mi, htif, mem, plat⟩ := a
  obtain ⟨⟨pc', x', csr', priv'⟩, nextPC', mi', htif', mem', plat'⟩ := a'
  simp only [LIFTRV.State.mk.injEq] at h
  obtain ⟨rfl, -, rfl, rfl⟩ := h
  simp only at hn hi hh hp
  subst hn hi hh hp
  cases r <;> rfl

/-- The RAM of the platform `pl`, as byte addresses: [`ram_base`, `ram_base + ram_size`). On the
LIFT platform it is [0x80000000, 0x100000000); on a platform whose RAM is the whole 32-bit space
[0, 0x100000000). Every
platform's RAM ends at or below 2^32 (`Platform.ram_fits`). -/
def inRAM (pl : RV32_Arch_Model.Platform) (k : Nat) : Prop :=
  pl.ram_base.toNat ≤ k ∧ k < pl.ram_base.toNat + pl.ram_size.toNat

instance (pl : RV32_Arch_Model.Platform) (k : Nat) : Decidable (inRAM pl k) := inferInstanceAs (Decidable (_ ∧ _))

/-- A RAM byte's address is below 2^32. -/
theorem inRAM.lt {pl : RV32_Arch_Model.Platform} {k : Nat} (h : inRAM pl k) : k < 2 ^ 32 := by
  have := pl.ram_fits; unfold inRAM at h; omega

/-- RAM as Sail's state `s` gives it: the registers `plat_ram_base` and `plat_ram_size` are present,
and `k` is in [base, base + size). The frame's memory clause uses it: `Frame` names no machine. -/
def inRAMs (s : St) (k : Nat) : Prop :=
  ∃ b z : BitVec 34, s.regs.get? .plat_ram_base = some b ∧ s.regs.get? .plat_ram_size = some z ∧
    b.toNat ≤ k ∧ k < b.toNat + z.toNat

/-! ## The relation -/

/-- Sail's state `s` holds `RV32_Arch_Model`'s machine `a`. -/
structure Rel (a : Machine) (s : St) : Prop where
  x : ∀ i : Fin 32, i.val ≠ 0 → xget s i.val = some (a.x i)
  o : ∀ (r : Register) (v : RegisterType r), expect a r = some v → s.regs.get? r = some v
  mem : ∀ k, inRAM a.plat k → s.mem.get? k = some (a.mem k)
  inv : Inv a

/-- Under `Rel`, RAM as Sail's registers give it is the machine's RAM. -/
theorem Rel.inRAMs_iff {a : Machine} {s : St} (h : Rel a s) (k : Nat) : inRAMs s k ↔ inRAM a.plat k := by
  have hb := h.o .plat_ram_base a.plat.ram_base rfl
  have hz := h.o .plat_ram_size a.plat.ram_size rfl
  constructor
  · rintro ⟨b, z, h1, h2, h3, h4⟩
    rw [hb, Option.some.injEq] at h1
    rw [hz, Option.some.injEq] at h2
    subst h1 h2
    exact ⟨h3, h4⟩
  · intro hk
    exact ⟨a.plat.ram_base, a.plat.ram_size, hb, hz, hk.1, hk.2⟩

/-- `s'` changes no Sail register outside those `RV32_Arch_Model` models (x1..x31 and `expect`'s), no memory
byte outside RAM (`inRAMs s`, RAM as `s`'s registers give it), and not the registers `plat_ram_base`
and `plat_ram_size` (so RAM is the same in `s'`). -/
def Frame (s s' : St) : Prop :=
  (∀ r : Register, xidx r = 0 → (∀ a, expect a r = none) → s'.regs.get? r = s.regs.get? r) ∧
  (∀ k, ¬ inRAMs s k → s'.mem.get? k = s.mem.get? k) ∧
  s'.regs.get? .plat_ram_base = s.regs.get? .plat_ram_base ∧
  s'.regs.get? .plat_ram_size = s.regs.get? .plat_ram_size

theorem Frame.refl (s : St) : Frame s s := ⟨fun _ _ _ => rfl, fun _ _ => rfl, rfl, rfl⟩

/-- Under the frame, RAM is the same in both states. -/
theorem Frame.inRAMs_iff {s s' : St} (h : Frame s s') (k : Nat) : inRAMs s' k ↔ inRAMs s k := by
  unfold inRAMs
  rw [h.2.2.1, h.2.2.2]

theorem Frame.trans {s1 s2 s3 : St} (h1 : Frame s1 s2) (h2 : Frame s2 s3) : Frame s1 s3 :=
  ⟨fun r hx he => (h2.1 r hx he).trans (h1.1 r hx he),
   fun k hk => (h2.2.1 k (by rwa [h1.inRAMs_iff k])).trans (h1.2.1 k hk),
   h2.2.2.1.trans h1.2.2.1, h2.2.2.2.trans h1.2.2.2⟩

/-- An integer register is neither `plat_ram_base` nor `plat_ram_size`. -/
theorem not_plat_of_xidx {k : Register} (hk : xidx k ≠ 0) : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size :=
  ⟨by rintro rfl; exact hk rfl, by rintro rfl; exact hk rfl⟩

/-- Writing a register `RV32_Arch_Model` models, other than RAM's two (`plat_ram_base`, `plat_ram_size`;
no step writes them, and the side condition holds by `decide` on a concrete register), keeps the
frame. -/
theorem Frame.setReg (s : St) (k : Register) (v : RegisterType k) (hk : xidx k ≠ 0 ∨ ∃ a, expect a k ≠ none)
    (hp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by decide) :
    Frame s (s.setReg k v) := by
  refine ⟨fun r hx he => setReg_get_ne s v ?_, fun _ _ => rfl, setReg_get_ne s v hp.1, setReg_get_ne s v hp.2⟩
  rintro rfl
  rcases hk with hk | ⟨a, ha⟩
  · exact hk hx
  · exact ha (he a)

/-! ## Reads under `Rel` -/

/-- Under `Rel`, reading a register `expect` fixes gives `expect`'s value. -/
theorem Rel.readReg {a : Machine} {s : St} (h : Rel a s) (r : Register) (v : RegisterType r)
    (he : expect a r = some v) : (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s :=
  readReg_of_get (h.o r v he)

/-- Under `Rel`, `rX` on index `n` < 32 gives `RV32_Arch_Model`'s register. -/
theorem Rel.rX {a : Machine} {s : St} (h : Rel a s) (n : Nat) (hn : n < 32) :
    LeanRV32IMC.Functions.rX (regno.Regno n) s = EStateM.Result.ok (a.toState.readX ⟨n, hn⟩) s := by
  by_cases h0 : n = 0
  · subst h0; simpa [LIFTRV.State.readX] using rX_zero s
  · have := h.x ⟨n, hn⟩ h0
    rw [rX_eq s n hn h0 _ this]
    simp [LIFTRV.State.readX, h0]

/-- Under `Rel`, Sail's `rX_bits` is `RV32_Arch_Model`'s. -/
theorem Rel.rX_bits {a : Machine} {s : St} (h : Rel a s) (b : BitVec 5) :
    LeanRV32IMC.Functions.rX_bits (regidx.Regidx b) s = EStateM.Result.ok (RV32_Arch_Model.rX_bits a b) s := by
  have := h.rX b.toNat b.isLt
  simpa [LeanRV32IMC.Functions.rX_bits, RV32_Arch_Model.rX_bits, RV32_Arch_Model.regFin, Sail.BitVec.toNatInt] using this

/-! ## Writes under `Rel` -/

/-- Writing a register `expect` fixes, with the value of the new machine `a'`, keeps `Rel` when
`a'` differs from `a` only there (and keeps the invariants). The register is not one of RAM's two
(`plat_ram_base`, `plat_ram_size`), whose change would move RAM: the side condition holds by `decide`
on a concrete register. -/
theorem Rel.setReg {a a' : Machine} {s : St} (h : Rel a s) (k : Register) (v : RegisterType k)
    (hk : expect a' k = some v) (hr : ∀ r, r ≠ k → expect a' r = expect a r)
    (hx : a'.x = a.x) (hmem : a'.mem = a.mem) (hinv : Inv a')
    (hkp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by decide) : Rel a' (s.setReg k v) where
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
      rw [← hw]
      exact setReg_get_same s r _
    · rw [setReg_get_ne s v (Ne.symm hrk)]
      exact h.o r w (by rw [← hr r hrk]; exact hw)
  mem j hj := by
    have e1 := hr .plat_ram_base (Ne.symm hkp.1)
    have e2 := hr .plat_ram_size (Ne.symm hkp.2)
    simp only [expect, Option.some.injEq] at e1 e2
    rw [hmem]
    exact h.mem j (by unfold inRAM at hj ⊢; rw [← e1, ← e2]; exact hj)
  inv := hinv

/-- Sail's `wX` on index `b` keeps `Rel` with `RV32_Arch_Model`'s `wX_bits`. -/
theorem Rel.wX {a : Machine} {s : St} (h : Rel a s) (b : BitVec 5) (v : BitVec 32) :
    Rel (RV32_Arch_Model.wX_bits a b v) (setX s b.toNat v) where
  x i hi := by
    show xget (setX s b.toNat v) i.val = some ((a.toState.writeX (RV32_Arch_Model.regFin b) v).x i)
    simp only [LIFTRV.State.writeX]
    by_cases hz : RV32_Arch_Model.regFin b = 0
    · have hb : b.toNat = 0 := congrArg Fin.val hz
      rw [ite_pos' hz]
      simp only [setX, hb, ite_true]
      exact h.x i hi
    · have hb : b.toNat ≠ 0 := fun h0 => hz (Fin.ext h0)
      rw [ite_neg' hz]
      have hs : setX s b.toNat v = s.setReg (xregN b.toNat) (cast (xregN_ty b.toNat).symm v) := by
        simp [setX, hb]
      rw [hs]
      by_cases hib : i.val = b.toNat
      · have hi' : i = RV32_Arch_Model.regFin b := Fin.ext hib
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
        have hi' : i ≠ RV32_Arch_Model.regFin b := fun he => hib (congrArg Fin.val he)
        simp only [xget, setReg_get_ne s _ hne, hi', ite_false]
        exact h.x i hi
  o r w hw := by
    have he : expect (RV32_Arch_Model.wX_bits a b v) r = expect a r := by
      apply expect_x
      · simp only [RV32_Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
      · rfl
      · rfl
      · rfl
      · rfl
    rw [he] at hw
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
    have : (RV32_Arch_Model.wX_bits a b v).mem = a.mem := rfl
    have hs : (setX s b.toNat v).mem = s.mem := by unfold setX; split <;> rfl
    rw [this, hs]; exact h.mem k hk
  inv := by
    apply h.inv.congr
    · simp only [RV32_Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · simp only [RV32_Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · simp only [RV32_Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · have : (RV32_Arch_Model.wX_bits a b v).pc = a.pc := by
        simp only [RV32_Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
      rw [this]; exact h.inv.pc0

/-- Sail's `wX` on index `b` keeps the frame. -/
theorem Frame.wX (s : St) (b : BitVec 5) (v : BitVec 32) : Frame s (setX s b.toNat v) := by
  unfold setX
  split
  · exact Frame.refl s
  · next hb =>
    have hx : xidx (xregN b.toNat) ≠ 0 := by rw [xidx_xregN b.toNat b.isLt]; exact hb
    exact Frame.setReg _ _ _ (Or.inl hx) (not_plat_of_xidx hx)

/-! ## The register writes of a step -/

/-- The tactic for `Rel.setReg`'s side condition: `expect` changes only at the written register. -/
macro "expect_ne" : tactic => `(tactic| (intro r hr; cases r <;> first | rfl | exact absurd rfl hr))

theorem Rel.setNextPC {a : Machine} {s : St} (h : Rel a s) (t : BitVec 32) :
    Rel (RV32_Arch_Model.set_next_pc a t) (s.setReg .nextPC t) :=
  h.setReg .nextPC t rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMinstretIncrement {a : Machine} {s : St} (h : Rel a s) (b : Bool) :
    Rel { a with minstret_increment := b } (s.setReg .minstret_increment b) :=
  h.setReg .minstret_increment b rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- `tick_pc`: the pc takes `nextPC`; the invariant needs `nextPC` even. -/
theorem Rel.tickPC {a : Machine} {s : St} (h : Rel a s) (hn : a.nextPC.getLsbD 0 = false) :
    Rel (RV32_Arch_Model.tick_pc a) (s.setReg .PC a.nextPC) :=
  h.setReg .PC a.nextPC rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl hn)

theorem Rel.setMinstret {a : Machine} {s : St} (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with minstret := v }) (s.setReg .minstret v) :=
  h.setReg .minstret v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMcycle {a : Machine} {s : St} (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mcycle := v }) (s.setReg .mcycle v) :=
  h.setReg .mcycle v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMtime {a : Machine} {s : St} (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mtime := v }) (s.setReg .mtime v) :=
  h.setReg .mtime v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMip {a : Machine} {s : St} (h : Rel a s) (v : BitVec 32) :
    Rel (a.setCsr { a.csr with mip := v }) (s.setReg .mip v) :=
  h.setReg .mip v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- The registers a step writes are all ones `RV32_Arch_Model` models: the frame is kept. -/
theorem Frame.setModeled (s : St) (k : Register) (v : RegisterType k)
    (hk : k = .nextPC ∨ k = .PC ∨ k = .minstret_increment ∨ k = .minstret ∨ k = .mcycle ∨ k = .mtime ∨
      k = .mip) : Frame s (s.setReg k v) := by
  have hp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by
    rcases hk with rfl | rfl | rfl | rfl | rfl | rfl | rfl <;> decide
  refine Frame.setReg s k v (Or.inr ⟨RV32_Arch_Model.init 0 none (fun _ => 0), ?_⟩) hp
  rcases hk with rfl | rfl | rfl | rfl | rfl | rfl | rfl <;> simp [expect]

end LIFTRV32Sail.Sail_Bridge
