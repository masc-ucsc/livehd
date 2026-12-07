/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the relation between `Arch_Model`'s machine and Sail's state

`Rel a s` says that Sail's state `s` holds `Arch_Model`'s machine `a`:
- `x`: x1..x31 are in Sail's map, with `a`'s values;
- `o`: every other register `Arch_Model` models (`expect`) is in Sail's map with `a`'s value. That covers
  the pc, `nextPC`, the privilege, the CSRs `Arch_Model` models, `minstret_increment` and the HTIF
  state, and also the registers `Arch_Model` takes as constants (`Arch_Model/Machine.lean`): their Sail value
  is the constant;
- `mem`: every RAM byte is present in Sail's memory map and equals `a`'s byte. RAM is
  [0x80000000, 0x100000000) (`plat_ram_base`, `plat_ram_size`);
- `inv`: `Arch_Model`'s invariants (`Inv`).

Every other Sail register is a frame: `Rel` says nothing about it, and `Frame s s'` says that a
step left it unchanged (and every memory byte outside RAM too).

The lemmas below read registers under `Rel` and keep `Rel` across Sail's register writes.
-/
import LIFTRVSail.Sail_Bridge.Gen.Xregs

namespace LIFTRVSail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFTRVSail.Arch_Model (Machine)

/-! ## Conversions -/

/-- `Arch_Model`'s privilege as Sail's. -/
def privToSail : LIFTRV.Priv → Privilege
  | .user => .User
  | .supervisor => .Supervisor
  | .machine => .Machine

/-! ## `Arch_Model`'s invariants (the M2.1 report's list) -/

/-- What `Arch_Model`'s states keep: the privilege is never Supervisor, `mstatus.MPP` is 0b00 or 0b11,
`mstatus.MPRV` is 0, the trap vector's mode is direct or vectored, and the pc is even. -/
structure Inv (a : Machine) : Prop where
  priv : a.priv ≠ .supervisor
  mpp  : Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b00#2 ∨ Arch_Model._get_Mstatus_MPP a.csr.mstatus = 0b11#2
  mprv : Arch_Model._get_Mstatus_MPRV a.csr.mstatus = 0#1
  mtvec : Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b00#2 ∨ Arch_Model._get_Mtvec_Mode a.csr.mtvec = 0b01#2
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

/-- The value `Arch_Model`'s machine gives each Sail register it models or takes as a constant; `none`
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
  -- the registers `Arch_Model` takes as constants (`Arch_Model/Machine.lean`)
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
  | .plat_ram_base => some (0x80000000#34 : BitVec 34)
  | .plat_ram_size => some (0x80000000#34 : BitVec 34)
  | .plat_rom_base => some (0x1000#34 : BitVec 34)
  | .plat_rom_size => some (0x1000#34 : BitVec 34)
  | .plat_clint_base => some (0x2000000#34 : BitVec 34)
  | .plat_clint_size => some (0xC0000#34 : BitVec 34)
  | _ => none

/-- A register `expect` fixes is not an integer register. -/
theorem expect_xidx {a : Machine} {r : Register} {v : RegisterType r} (h : expect a r = some v) :
    xidx r = 0 := by
  cases r <;> first | rfl | simp [expect] at h

/-- `expect` does not look at the integer registers. -/
theorem expect_x {a a' : Machine} (h : a'.toState = { a.toState with x := a'.x }) (hn : a'.nextPC = a.nextPC)
    (hi : a'.minstret_increment = a.minstret_increment) (hh : a'.htif = a.htif) (r : Register) :
    expect a' r = expect a r := by
  obtain ⟨⟨pc, x, csr, priv⟩, nextPC, mi, htif, mem⟩ := a
  obtain ⟨⟨pc', x', csr', priv'⟩, nextPC', mi', htif', mem'⟩ := a'
  simp only [LIFTRV.State.mk.injEq] at h
  obtain ⟨rfl, -, rfl, rfl⟩ := h
  simp only at hn hi hh
  subst hn hi hh
  cases r <;> rfl

/-- RAM, as byte addresses: [0x80000000, 0x100000000). -/
def inRAM (k : Nat) : Prop := Arch_Model.plat_ram_base ≤ k ∧ k < Arch_Model.plat_ram_base + Arch_Model.plat_ram_size

instance (k : Nat) : Decidable (inRAM k) := inferInstanceAs (Decidable (_ ∧ _))

/-! ## The relation -/

/-- Sail's state `s` holds `Arch_Model`'s machine `a`. -/
structure Rel (a : Machine) (s : St) : Prop where
  x : ∀ i : Fin 32, i.val ≠ 0 → xget s i.val = some (a.x i)
  o : ∀ (r : Register) (v : RegisterType r), expect a r = some v → s.regs.get? r = some v
  mem : ∀ k, inRAM k → s.mem.get? k = some (a.mem k)
  inv : Inv a

/-- `s'` changes no Sail register outside those `Arch_Model` models (x1..x31 and `expect`'s), and no
memory byte outside RAM. -/
def Frame (s s' : St) : Prop :=
  (∀ r : Register, xidx r = 0 → (∀ a, expect a r = none) → s'.regs.get? r = s.regs.get? r) ∧
  (∀ k, ¬ inRAM k → s'.mem.get? k = s.mem.get? k)

theorem Frame.refl (s : St) : Frame s s := ⟨fun _ _ _ => rfl, fun _ _ => rfl⟩

theorem Frame.trans {s1 s2 s3 : St} (h1 : Frame s1 s2) (h2 : Frame s2 s3) : Frame s1 s3 :=
  ⟨fun r hx he => (h2.1 r hx he).trans (h1.1 r hx he), fun k hk => (h2.2 k hk).trans (h1.2 k hk)⟩

/-- Writing a register `Arch_Model` models keeps the frame. -/
theorem Frame.setReg (s : St) (k : Register) (v : RegisterType k) (hk : xidx k ≠ 0 ∨ ∃ a, expect a k ≠ none) :
    Frame s (s.setReg k v) := by
  refine ⟨fun r hx he => setReg_get_ne s v ?_, fun _ _ => rfl⟩
  rintro rfl
  rcases hk with hk | ⟨a, ha⟩
  · exact hk hx
  · exact ha (he a)

/-! ## Reads under `Rel` -/

/-- Under `Rel`, reading a register `expect` fixes gives `expect`'s value. -/
theorem Rel.readReg {a : Machine} {s : St} (h : Rel a s) (r : Register) (v : RegisterType r)
    (he : expect a r = some v) : (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s :=
  readReg_of_get (h.o r v he)

/-- Under `Rel`, `rX` on index `n` < 32 gives `Arch_Model`'s register. -/
theorem Rel.rX {a : Machine} {s : St} (h : Rel a s) (n : Nat) (hn : n < 32) :
    LeanRV32IMC.Functions.rX (regno.Regno n) s = EStateM.Result.ok (a.toState.readX ⟨n, hn⟩) s := by
  by_cases h0 : n = 0
  · subst h0; simpa [LIFTRV.State.readX] using rX_zero s
  · have := h.x ⟨n, hn⟩ h0
    rw [rX_eq s n hn h0 _ this]
    simp [LIFTRV.State.readX, h0]

/-- Under `Rel`, Sail's `rX_bits` is `Arch_Model`'s. -/
theorem Rel.rX_bits {a : Machine} {s : St} (h : Rel a s) (b : BitVec 5) :
    LeanRV32IMC.Functions.rX_bits (regidx.Regidx b) s = EStateM.Result.ok (Arch_Model.rX_bits a b) s := by
  have := h.rX b.toNat b.isLt
  simpa [LeanRV32IMC.Functions.rX_bits, Arch_Model.rX_bits, Arch_Model.regFin, Sail.BitVec.toNatInt] using this

/-! ## Writes under `Rel` -/

/-- Writing a register `expect` fixes, with the value of the new machine `a'`, keeps `Rel` when
`a'` differs from `a` only there (and keeps the invariants). -/
theorem Rel.setReg {a a' : Machine} {s : St} (h : Rel a s) (k : Register) (v : RegisterType k)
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
      rw [← hw]
      exact setReg_get_same s r _
    · rw [setReg_get_ne s v (Ne.symm hrk)]
      exact h.o r w (by rw [← hr r hrk]; exact hw)
  mem k hk := by rw [hmem]; exact h.mem k hk
  inv := hinv

/-- Sail's `wX` on index `b` keeps `Rel` with `Arch_Model`'s `wX_bits`. -/
theorem Rel.wX {a : Machine} {s : St} (h : Rel a s) (b : BitVec 5) (v : BitVec 32) :
    Rel (Arch_Model.wX_bits a b v) (setX s b.toNat v) where
  x i hi := by
    show xget (setX s b.toNat v) i.val = some ((a.toState.writeX (Arch_Model.regFin b) v).x i)
    simp only [LIFTRV.State.writeX]
    by_cases hz : Arch_Model.regFin b = 0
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
    have he : expect (Arch_Model.wX_bits a b v) r = expect a r := by
      apply expect_x
      · simp only [Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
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
    have : (Arch_Model.wX_bits a b v).mem = a.mem := rfl
    have hs : (setX s b.toNat v).mem = s.mem := by unfold setX; split <;> rfl
    rw [this, hs]; exact h.mem k hk
  inv := by
    apply h.inv.congr
    · simp only [Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · simp only [Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · simp only [Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
    · have : (Arch_Model.wX_bits a b v).pc = a.pc := by
        simp only [Arch_Model.wX_bits, LIFTRV.State.writeX]; split <;> rfl
      rw [this]; exact h.inv.pc0

/-- Sail's `wX` on index `b` keeps the frame. -/
theorem Frame.wX (s : St) (b : BitVec 5) (v : BitVec 32) : Frame s (setX s b.toNat v) := by
  unfold setX
  split
  · exact Frame.refl s
  · next hb =>
    apply Frame.setReg
    left
    rw [xidx_xregN b.toNat b.isLt]
    exact hb

/-! ## The register writes of a step -/

/-- The tactic for `Rel.setReg`'s side condition: `expect` changes only at the written register. -/
macro "expect_ne" : tactic => `(tactic| (intro r hr; cases r <;> first | rfl | exact absurd rfl hr))

theorem Rel.setNextPC {a : Machine} {s : St} (h : Rel a s) (t : BitVec 32) :
    Rel (Arch_Model.set_next_pc a t) (s.setReg .nextPC t) :=
  h.setReg .nextPC t rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

theorem Rel.setMinstretIncrement {a : Machine} {s : St} (h : Rel a s) (b : Bool) :
    Rel { a with minstret_increment := b } (s.setReg .minstret_increment b) :=
  h.setReg .minstret_increment b rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl h.inv.pc0)

/-- `tick_pc`: the pc takes `nextPC`; the invariant needs `nextPC` even. -/
theorem Rel.tickPC {a : Machine} {s : St} (h : Rel a s) (hn : a.nextPC.getLsbD 0 = false) :
    Rel (Arch_Model.tick_pc a) (s.setReg .PC a.nextPC) :=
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

/-- The registers a step writes are all ones `Arch_Model` models: the frame is kept. -/
theorem Frame.setModeled (s : St) (k : Register) (v : RegisterType k)
    (hk : k = .nextPC ∨ k = .PC ∨ k = .minstret_increment ∨ k = .minstret ∨ k = .mcycle ∨ k = .mtime ∨
      k = .mip) : Frame s (s.setReg k v) := by
  apply Frame.setReg
  right
  refine ⟨Arch_Model.init 0 none (fun _ => 0), ?_⟩
  rcases hk with rfl | rfl | rfl | rfl | rfl | rfl | rfl <;> simp [expect]

end LIFTRVSail.Sail_Bridge
