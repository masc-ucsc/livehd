/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge through `ISem` (milestone G2): Sail's state as an `ISem` state

`ISem` (`pass/ISA/Shared/LIFT/ISem.lean`) runs a term on any state given by a pure interface. This
module gives Sail's state `St` one, `sailIface`, defined from Sail's own operations:
- the pc and the fall-through pc are the values of Sail's `readReg PC` and `readReg nextPC`; a pc
  update is the state of Sail's `set_next_pc` (`nextPC` written);
- registers are the value of Sail's `rX_bits` and the state of its `wX_bits` (`setX`, `wX_bits_eq`);
- a memory read is Sail's `mem_read` of a data read at the address zero-extended to 34 bits, a
  write is Sail's `mem_write_value`; a fault keeps its cause (`excOfSail`);
- CSRs are the value of Sail's `read_CSR` and the state after its `write_CSR`;
- the privilege is Sail's `privLevel_to_bits` of `cur_privilege`, the CSR access check Sail's `check_CSR` at
  `cur_privilege`, the return from a trap handler the value and state of Sail's `exception_handler … CTL_MRET`
  (as `execute_MRET` calls it). Milestone M4.

A read that fails in Sail (a register missing from the map) gives a default here: the interface is
pure, and `Rel` says that the reads the terms make succeed. `sailRun` runs a term on Sail's state
and returns Sail's own result type, so that Sail's `execute` can be compared with it
(`ISemSailTerms.lean`).

**The simulation (once, for every term).** Under `Rel` (with the frame), every operation of
`sailIface` agrees with `RV32_Arch_Model`'s interface `archIface` (`LIFTRV32Sail/ISemIface.lean`): reads give
`RV32_Arch_Model`'s values and writes keep `Rel` (`sailSim`, from the M2.4 lemmas `Rel.readReg`, `Rel.rX_bits`,
`Rel.wX`, `Rel.setNextPC`, `Rel.mem_read`, `Rel.mem_write_value`, `Rel.writeBytes`). The
ISA-independent theorem `Stmt.run_sim` (`LIFT/ISemSim.lean`), by induction on `Stmt`, then gives
`sail_sim`: a term run on `RV32_Arch_Model`'s machine and on Sail's state ends with the same outcome and in
related states, for every term that reads only `misa` and `mstatus` at a literal number, writes none at a
literal number, and whose loads and stores are `MemOK` (aligned, RAM, not a device) where `RV32_Arch_Model`'s run reaches
them. CSR reads and writes at a computed number (milestone M4) agree where `RV32_Arch_Model`'s access check passes
(`Sail_Bridge/Csr.lean`: `Rel.checkCsr` for every number, `Rel.readCsr`, `Rel.writeCsr` with the legalizations),
the privilege and the check agree everywhere, and so does MRET's return (`Rel.exception_handler_mret`).

Built by lake only: it imports the Sail model.
-/
import LIFT.ISemSim
import LIFTRV32Sail.ISemTerms
import LIFTRV32Sail.Sail_Bridge.Exec
import LIFTRV32Sail.Sail_Bridge.Csr

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (archIface toResult archRun)

/-! ## The interface -/

/-- The value a Sail action returns on `s`; `d` when it fails. -/
def readOr {α : Type} (x : SailM α) (d : α) (s : St) : α :=
  match x s with
  | .ok v _ => v
  | .error _ _ => d

theorem readOr_of_ok {α : Type} {x : SailM α} {d : α} {s s' : St} {v : α} (h : x s = .ok v s') :
    readOr x d s = v := by
  simp only [readOr, h]

/-- Sail's exception as `RV32_Arch_Model`'s (`excToSail` backwards). The causes `RV32_Arch_Model` has no constructor for
(page faults, the reserved ones, `E_Software_Check`, `E_Extension`) never arise in this
configuration; they map to an access fault. -/
def excOfSail : ExceptionType → RV32_Arch_Model.ExceptionType
  | .E_Fetch_Addr_Align () => .E_Fetch_Addr_Align
  | .E_Fetch_Access_Fault () => .E_Fetch_Access_Fault
  | .E_Illegal_Instr () => .E_Illegal_Instr
  | .E_Breakpoint () => .E_Breakpoint
  | .E_Load_Addr_Align () => .E_Load_Addr_Align
  | .E_Load_Access_Fault () => .E_Load_Access_Fault
  | .E_SAMO_Addr_Align () => .E_SAMO_Addr_Align
  | .E_SAMO_Access_Fault () => .E_SAMO_Access_Fault
  | .E_U_EnvCall () => .E_U_EnvCall
  | .E_S_EnvCall () => .E_S_EnvCall
  | .E_M_EnvCall () => .E_M_EnvCall
  | _ => .E_Load_Access_Fault

/-- Sail's state, seen through `ISem`'s interface, from Sail's own operations. -/
def sailIface : Iface LIFTRV.isemSig RV32_Arch_Model.ExceptionType St where
  pc s := readOr (PreSail.readReg Register.PC : SailM (BitVec 32)) 0#32 s
  npc s := readOr (PreSail.readReg Register.nextPC : SailM (BitVec 32)) 0#32 s
  setPc s v := s.setReg .nextPC v
  rdReg s r := readOr (rX_bits (regidx.Regidx r)) 0#32 s
  wrReg s r v := setX s r.toNat v
  rdMem s n a := match mem_read (AccessType.Read Data) (.Physaddr (a.setWidth 34)) n false false false s with
    | .ok (.Ok v) _ => .ok v
    | .ok (.Err e) _ => .error (excOfSail e)
    | .error _ _ => .error .E_Load_Access_Fault
  wrMem s n a v := match mem_write_value (.Physaddr (a.setWidth 34)) n v false false false s with
    | .ok (.Ok _) s' => (none, s')
    | .ok (.Err e) s' => (some (excOfSail e), s')
    | .error _ s' => (some .E_SAMO_Access_Fault, s')
  rdCsr s c := readOr (read_CSR c) 0#32 s
  wrCsr s c v := match write_CSR c v s with
    | .ok _ s' => s'
    | .error _ s' => s'
  priv s := (LeanRV32IMC.Functions.privLevel_to_bits
    (readOr (PreSail.readReg Register.cur_privilege : SailM Privilege) .Machine s)).setWidth 32
  csrOK s c w := readOr ((PreSail.readReg Register.cur_privilege : SailM Privilege) >>= fun p =>
    LeanRV32IMC.Functions.check_CSR c p w) false s
  xret s := match ((PreSail.readReg Register.cur_privilege : SailM Privilege) >>= fun p =>
      (PreSail.readReg Register.PC : SailM (BitVec 32)) >>= fun pc =>
      LeanRV32IMC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc) s with
    | .ok v s' => (v, s')
    | .error _ s' => (0#32, s')

/-- An `ISem` term run on Sail's state, as a Sail action's result: the outcome as Sail's
`ExecutionResult` (retiring, or `Memory_Exception` with the value and the cause) and the state. -/
def sailRun {Γ : List Ty} (t : Stmt LIFTRV.isemSig RV32_Arch_Model.ExceptionType Γ) (env : Env Γ) (s : St) :
    EStateM.Result (Sail.Error exception) St ExecutionResult :=
  let r := t.run sailIface env s
  .ok (resToSail (toResult r.1)) r.2

/-! ## The operations under `Rel` -/

variable {a : RV32_Arch_Model.Machine} {s : St}

theorem Rel.sail_pc (h : Rel a s) : sailIface.pc s = a.pc := readOr_of_ok (h.readReg .PC a.pc rfl)

theorem Rel.sail_npc (h : Rel a s) : sailIface.npc s = a.nextPC := readOr_of_ok (h.readReg .nextPC a.nextPC rfl)

theorem Rel.sail_rdReg (h : Rel a s) (r : BitVec 5) : sailIface.rdReg s r = RV32_Arch_Model.rX_bits a r :=
  readOr_of_ok (h.rX_bits r)

/-- Sail's `read_CSR` on `misa` (0x301) is the register `misa`. -/
theorem read_CSR_misa : read_CSR 769#12 = (PreSail.readReg Register.misa : SailM (BitVec 32)) := rfl

theorem Rel.sail_rdCsr_misa (h : Rel a s) : sailIface.rdCsr s 769#12 = a.csr.misa := by
  show readOr (read_CSR 769#12) 0#32 s = _
  rw [read_CSR_misa]
  exact readOr_of_ok (h.readReg .misa a.csr.misa rfl)

/-- Sail's `read_CSR` on `mstatus` (0x300) is its low half (WFI's TW bit). -/
theorem Rel.sail_rdCsr_mstatus (h : Rel a s) : sailIface.rdCsr s 768#12 = a.csr.mstatus.extractLsb 31 0 :=
  readOr_of_ok (h.readCsr (by decide))

/-! ### The system part (milestone M4) -/

/-- The privilege, under `Rel`: `RV32_Arch_Model`'s, as a number. -/
theorem Rel.sail_priv (h : Rel a s) : sailIface.priv s = archIface.priv a := by
  show (LeanRV32IMC.Functions.privLevel_to_bits (readOr (PreSail.readReg Register.cur_privilege : SailM Privilege)
    .Machine s)).setWidth 32 = (RV32_Arch_Model.privLevel_to_bits a.priv).setWidth 32
  rw [readOr_of_ok (h.readReg .cur_privilege _ rfl), privLevel_to_bits_privToSail]

/-- The CSR access check, under `Rel`: `RV32_Arch_Model`'s, for every CSR number and write flag (`Rel.checkCsr`). -/
theorem Rel.sail_csrOK (h : Rel a s) (c : BitVec 12) (w : Bool) : sailIface.csrOK s c w = archIface.csrOK a c w := by
  show readOr (do LeanRV32IMC.Functions.check_CSR c (← PreSail.readReg Register.cur_privilege) w) false s =
    RV32_Arch_Model.check_CSR a c a.priv w
  refine readOr_of_ok (s' := s) ?_
  csr_rw [h.readReg .cur_privilege _ rfl, h.checkCsr]

/-- A CSR read where `RV32_Arch_Model`'s check passes, under `Rel`: `RV32_Arch_Model`'s value (`Rel.readCsr`). -/
theorem Rel.sail_rdCsr_chk (h : Rel a s) {c : BitVec 12} {w : Bool} (hc : archIface.csrOK a c w = true) :
    sailIface.rdCsr s c = archIface.rdCsr a c :=
  readOr_of_ok (h.readCsr (check_CSR_mem hc))

/-- A CSR write where `RV32_Arch_Model`'s write check passes, under `Rel`: Sail's state after it is related to `RV32_Arch_Model`'s
machine after it, frame kept (`Rel.writeCsr`). -/
theorem Rel.sail_wrCsr_chk (h : Rel a s) {c : BitVec 12} (hc : archIface.csrOK a c true = true) (v : BitVec 32) :
    Rel (archIface.wrCsr a c v) (sailIface.wrCsr s c v) ∧ Frame s (sailIface.wrCsr s c v) := by
  obtain ⟨fv, s', e, hr, hf⟩ := h.writeCsr (check_CSR_write_mem hc) v
  have : sailIface.wrCsr s c v = s' := by simp only [sailIface, e]
  rw [this]
  exact ⟨hr, hf⟩

/-- Sail's interface's trap return, given the equation of Sail's MRET handler on the state (every privilege and
pc argument, as `Rel.exception_handler_mret` gives it). -/
theorem Rel.sail_xret_of (h : Rel a s) {s' : St}
    (e : ∀ (p : Privilege) (pc : BitVec 32), LeanRV32IMC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc s =
      .ok (RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1 s') :
    sailIface.xret s = ((RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1, s') := by
  simp only [sailIface]
  rw [show ((PreSail.readReg Register.cur_privilege : SailM Privilege) >>= fun p =>
      (PreSail.readReg Register.PC : SailM (BitVec 32)) >>= fun pc =>
      LeanRV32IMC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc) s =
      .ok (RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1 s' by
    csr_rw [h.readReg .cur_privilege _ rfl, h.readReg .PC _ rfl, e (privToSail a.priv) a.pc]]

/-- MRET's return, under `Rel`: the same pc, and Sail's state after it related to `RV32_Arch_Model`'s machine after it,
frame kept (`Rel.exception_handler_mret`). -/
theorem Rel.sail_xret (h : Rel a s) :
    (sailIface.xret s).1 = (archIface.xret a).1 ∧ Rel (archIface.xret a).2 (sailIface.xret s).2 ∧
      Frame s (sailIface.xret s).2 := by
  obtain ⟨s', e, hr, hf⟩ := h.exception_handler_mret
  rw [h.sail_xret_of e]
  exact ⟨rfl, hr, hf⟩

@[simp] theorem sailIface_setPc (v : BitVec 32) : sailIface.setPc s v = s.setReg .nextPC v := rfl

@[simp] theorem sailIface_wrReg (r : BitVec 5) (v : BitVec 32) : sailIface.wrReg s r v = setX s r.toNat v := rfl

theorem setWidth34_toNat (x : BitVec 32) : (x.setWidth 34).toNat = x.toNat := by
  simp only [BitVec.toNat_setWidth]
  exact Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le x.isLt (by decide))

theorem Rel.sail_rdMem (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : MemOK a x n) :
    sailIface.rdMem s n x = .ok (RV32_Arch_Model.readBytes a.mem n x.toNat) := by
  have hr := h.mem_read (AccessType.Read Data) (x.setWidth 34) n hm.mmio_r hm.phys
    (by rw [setWidth34_toNat]; exact hm.ram)
  rw [setWidth34_toNat] at hr
  simp only [sailIface, hr]

theorem Rel.sail_wrMem (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : MemOK a x n) (v : BitVec (8 * n)) :
    sailIface.wrMem s n x v = (none, sailWrite s x.toNat n (fun i => v.extractLsb' (8 * i) 8)) := by
  have hr := h.mem_write_value (x.setWidth 34) n v hm.mmio_w hm.phys
  rw [setWidth34_toNat] at hr
  simp only [sailIface, hr]

/-! ## `RV32_Arch_Model`'s memory operations on an accepted access -/

theorem arch_rdMem {n : Nat} {x : BitVec 32} (hm : MemOK a x n) :
    archIface.rdMem a n x = .ok (RV32_Arch_Model.readBytes a.mem n x.toNat) := by
  have hr : RV32_Arch_Model.within_mmio_readable a (x.setWidth 34) n = false := hm.mmio_r
  have hp : RV32_Arch_Model.within_phys_mem a.plat (x.setWidth 34) n = true := hm.phys
  simp only [archIface, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hr, hp, RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram,
    setWidth34_toNat, Bool.false_eq_true, ite_false, ite_true]

theorem arch_wrMem {n : Nat} {x : BitVec 32} (hm : MemOK a x n) (v : BitVec (8 * n)) :
    archIface.wrMem a n x v = (none, { a with mem := RV32_Arch_Model.writeBytes a.mem x.toNat n v }) := by
  have hw : RV32_Arch_Model.within_mmio_writable a (x.setWidth 34) n = false := hm.mmio_w
  have hp : RV32_Arch_Model.within_phys_mem a.plat (x.setWidth 34) n = true := hm.phys
  simp only [archIface, RV32_Arch_Model.mem_write_value, RV32_Arch_Model.checked_mem_write, hw, hp, RV32_Arch_Model.write_ram,
    setWidth34_toNat, Bool.false_eq_true, ite_false, ite_true]

/-! ## The simulation -/

/-- The accesses the simulation covers: `MemOK` (a width of 1, 2 or 4 bytes, aligned, in RAM, not
the CLINT or HTIF). -/
def memOK (a : RV32_Arch_Model.Machine) (n : Nat) (x : BitVec 32) : Prop := MemOK a x n

/-- The CSRs the simulation reads at a literal number: `misa` (what the jumps read for C) and `mstatus`
(WFI's TW bit, milestone M4). The reads at a computed number are checked by `AccessOK` instead. -/
def csrRd (c : BitVec 12) : Bool := c == 769#12 || c == 768#12

/-- The CSRs the simulation writes at a literal number: none (the CSR instructions write at a computed number,
checked by `AccessOK`). -/
def csrWr (_ : BitVec 12) : Bool := false

/-- `Rel` with the frame from `s₀` is a simulation between `RV32_Arch_Model`'s interface and Sail's. -/
theorem sailSim (s₀ : St) :
    Sim archIface sailIface (fun a s => Rel a s ∧ Frame s₀ s) memOK csrRd csrWr where
  pc h := h.1.sail_pc
  npc h := h.1.sail_npc
  rdReg r h := h.1.sail_rdReg r
  rdCsr c h hc := by
    have hc' : c = 769#12 ∨ c = 768#12 := by simpa [csrRd] using hc
    rcases hc' with rfl | rfl
    · exact h.1.sail_rdCsr_misa
    · exact (h.1.sail_rdCsr_mstatus).trans rfl
  setPc v h := ⟨h.1.setNextPC v, h.2.trans (Frame.setModeled _ .nextPC v (Or.inl rfl))⟩
  wrReg r v h := ⟨h.1.wX r v, h.2.trans (Frame.wX _ r v)⟩
  wrCsr c v h hc := by simp [csrWr] at hc
  rdMem n x h hm := (h.1.sail_rdMem hm).trans (arch_rdMem hm).symm
  wrMem n x v h hm := by
    rw [h.1.sail_wrMem hm, arch_wrMem hm]
    exact ⟨rfl, h.1.writeBytes x.toNat n v, h.2.trans (Frame.writeBytes h.1 _ n _ hm.ram)⟩
  priv h := h.1.sail_priv
  csrOK c w h := h.1.sail_csrOK c w
  rdCsrChk c w h hc := h.1.sail_rdCsr_chk hc
  wrCsrChk c v h hc := ⟨(h.1.sail_wrCsr_chk hc v).1, h.2.trans (h.1.sail_wrCsr_chk hc v).2⟩
  xret h := ⟨h.1.sail_xret.1, h.1.sail_xret.2.1, h.2.trans h.1.sail_xret.2.2⟩

/-- **The simulation theorem, for RISC-V** (milestone G2, once for every term). From `Rel a s`, a
term that reads only `misa` and `mstatus` at a literal CSR number and writes none at a literal number
(`csrsIn`), and whose every load and store on `RV32_Arch_Model`'s run is `MemOK` (and every CSR read and write at a
computed number passes `RV32_Arch_Model`'s check: `AccessOK`), run on `RV32_Arch_Model`'s machine and on Sail's state, ends with
the same outcome, in states related by `Rel`, with Sail's frame unchanged. -/
theorem sail_sim (h : Rel a s) {Γ : List Ty} (t : Stmt LIFTRV.isemSig RV32_Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd csrWr = true) (hok : t.AccessOK archIface memOK a env a) :
    (t.run sailIface env s).1 = (t.run archIface env a).1 ∧
      Rel (t.run archIface env a).2 (t.run sailIface env s).2 ∧ Frame s (t.run sailIface env s).2 := by
  obtain ⟨h1, h2, h3⟩ := Stmt.run_sim (sailSim s) t env ⟨h, Frame.refl s⟩ hc hok
  exact ⟨h1, h2, h3⟩

/-- The same in the form of `RV32_Arch_Model.execute`'s and Sail's results: `archRun` (G1's right side) and
`sailRun` give the same outcome (as Sail's result) and related states. -/
theorem sail_sim_run (h : Rel a s) {Γ : List Ty} (t : Stmt LIFTRV.isemSig RV32_Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd csrWr = true) (hok : t.AccessOK archIface memOK a env a) :
    sailRun t env s = .ok (resToSail (archRun t env a).1) (t.run sailIface env s).2 ∧
      Rel (archRun t env a).2 (t.run sailIface env s).2 ∧ Frame s (t.run sailIface env s).2 := by
  obtain ⟨h1, h2, h3⟩ := sail_sim h t env hc hok
  refine ⟨?_, h2, h3⟩
  simp only [sailRun, archRun, h1]

end LIFTRV32Sail.Sail_Bridge
