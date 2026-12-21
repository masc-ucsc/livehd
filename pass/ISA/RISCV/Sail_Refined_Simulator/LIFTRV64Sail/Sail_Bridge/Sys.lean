/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the six CSR instructions and MRET are their terms run on Sail's state

`Read.lean` reads Sail's `execute` on CSRRW, CSRRS, CSRRC, their immediate forms and MRET into `ISem` terms and checks
the generated module against the reading. This module proves Sail's `execute` on each equal to its term run on Sail's
state (`sail_read64.<NAME>`, the statements of the tables), as route 1's RV32 bridge does by hand
(`LIFTRV32Sail/Sail_Bridge/ISemSailSys.lean`). The bridge's proof (`isem_read_bridge sailReadProof64`) is given the
equations it rewrites with:
- **where Sail's access check passes**: Sail's CSR read (`SailPrim.rdCsr`: the value `sailIface64` reads, the state
  unchanged), its legalized write (`SailPrim.wrCsr`, as `write_CSR_eq`: `Ok` of the value Sail reads back, in the
  state `sailIface64` writes) and its two callbacks, which look the CSR's name up and change nothing
  (`csr_id_read_callback_ok`, `csr_id_write_callback_ok`: the checked CSR is one of the 60 numbers Sail's
  `is_CSR_accessible` names, `sail_check_mem`); where the check fails both sides are an illegal instruction;
- the CSRRS and CSRRC forms write only when their source is not x0 (or their immediate not 0): the proofs case on it
  first, as Sail's `doCSR` takes the check's write flag from it;
- **MRET**: Sail's handler `exception_handler … CTL_MRET` (`SailPrim.mret`: it does not fail) and `sailIface64`'s trap
  return, which runs the same handler (`sail_xret_of`); the proof cases on the privilege, since only Machine mode
  reaches the handler.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Read

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxRecDepth 4000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem

/-! ## Sail's access check names 60 numbers -/

/-- The CSR numbers Sail's `is_CSR_accessible` names: its 35 first cases and the 25 after the PMP ranges. Every
other number is not accessible. -/
def csrNamed64 : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x310#12, 0x747#12, 0x757#12, 0x30A#12, 0x31A#12, 0x10A#12, 0x304#12, 0x344#12, 0x302#12,
   0x312#12, 0x303#12, 0x342#12, 0x343#12, 0x340#12, 0x106#12, 0x306#12, 0x320#12, 0xF11#12, 0xF12#12, 0xF13#12,
   0xF14#12, 0xF15#12, 0x100#12, 0x144#12, 0x104#12, 0x140#12, 0x142#12, 0x143#12, 0x7A0#12, 0x105#12, 0x141#12,
   0x305#12, 0x341#12,
   0x001#12, 0x002#12, 0x003#12, 0x008#12, 0x009#12, 0x00A#12, 0x00F#12, 0xC20#12, 0xC21#12, 0xC22#12, 0x321#12,
   0x721#12, 0x322#12, 0x722#12, 0x180#12, 0xC00#12, 0xC01#12, 0xC02#12, 0xC80#12, 0xC81#12, 0xC82#12, 0xB00#12,
   0xB02#12, 0xB80#12, 0xB82#12]

/-- Outside the named numbers Sail's `is_CSR_accessible` is `pure false`, whatever the state: its literal cases do
not apply, the PMP ranges ask for more than `sys_pmp_count` = 0 entries, and the last case is `false`. -/
theorem sail_is_CSR_accessible_off (c : BitVec 12) (p : Privilege) (w : Bool) (hc : c ∉ csrNamed64) :
    LeanRV64IMAC.Functions.is_CSR_accessible c p w = pure false := by
  unfold LeanRV64IMAC.Functions.is_CSR_accessible
  dsimp only
  split
  case h_36 =>
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    simp only [sys_pmp_count, LeanRV64IMAC.Functions.xlen]
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    case h_26 => rfl
    all_goals
      rename_i heq
      simp only [Prod.mk.injEq] at heq
      obtain ⟨rfl, -, -⟩ := heq
      exact absurd (by decide) hc
  all_goals
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    exact absurd (by decide) hc

/-- **A CSR Sail's check accepts is one of the named numbers** (for every state, privilege and write flag). -/
theorem sail_check_mem {s : St} {c : BitVec 12} {p : LIFTRV.Priv} {w : Bool} (h : sailCheck s c p w = true) :
    c ∈ csrNamed64 := by
  by_cases hn : c ∈ csrNamed64
  · exact hn
  exfalso
  have e : LeanRV64IMAC.Functions.check_CSR c (privToSail p) w s = .ok false s := by
    simp only [LeanRV64IMAC.Functions.check_CSR, sail_is_CSR_accessible_off c _ w hn, sail_bind_apply,
      sail_pure_apply, Bool.and_false]
  simp only [sailCheck, readOr, e] at h
  exact Bool.false_ne_true h

/-! ## The CSR callbacks -/

/-- Sail's callback after a CSR read looks a named CSR's name up and changes nothing. -/
theorem csr_id_read_callback_ok {c : BitVec 12} (hc : c ∈ csrNamed64) (v : BitVec 64) (s : St) :
    csr_id_read_callback c v s = .ok () s := by
  simp only [csrNamed64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals rfl

/-- Sail's callback after a CSR write looks a named CSR's name up and changes nothing. -/
theorem csr_id_write_callback_ok {c : BitVec 12} (hc : c ∈ csrNamed64) (v : BitVec 64) (s : St) :
    csr_id_write_callback c v s = .ok () s := by
  simp only [csrNamed64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals rfl

/-! ## The CSR write, as the proofs rewrite with it -/

/-- The value Sail's `write_CSR` returns (the CSR instructions pass it to the callback only). -/
def csrWriteVal (s : St) (c : BitVec 12) (v : BitVec 64) : BitVec 64 :=
  match LeanRV64IMAC.Functions.write_CSR c v s with
  | .ok (.Ok fv) _ => fv
  | _ => 0#64

/-- Sail's `write_CSR` on a CSR its check accepts for a write: `Ok` of `csrWriteVal`, in `sailIface64`'s state after
the write. -/
theorem SailPrim.write_CSR_eq {s : St} (hp : SailPrim s) {c : BitVec 12} (hc : sailCheck s c (sailPriv s) true = true)
    (v : BitVec 64) :
    LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok (csrWriteVal s c v)) (sailIface64.wrCsr s c v) := by
  obtain ⟨fv, e⟩ := hp.wrCsr c v hc
  simp only [csrWriteVal, e]
  rfl

/-! ## The six CSR instructions

The proofs case on the privilege first (the bridge's proof would split on it after unfolding `privToSail`, where
`SailPrim.check` no longer applies), with Sail's check at that privilege (`ck`), then on the check. -/

set_option hygiene false in
/-- The proof of a CSR kind whose access writes (`w` true): the privilege, then the check; where it passes the
bridge gets Sail's read, write and callbacks. -/
macro "csr_proof_w" : tactic => `(tactic| (
  cases hpv : sailPriv s
  all_goals
    have ck : ∀ c w, LeanRV64IMAC.Functions.check_CSR c (privToSail (sailPriv s)) w s =
        .ok (sailCheck s c (sailPriv s) w) s := fun c w => hp.check c _ w
    rw [hpv] at ck
    simp only [privToSail] at ck
    by_cases hck : sailCheck s csr (sailPriv s) true = true
    · have hm := sail_check_mem hck
      have er := hp.rdCsr csr true hck
      have ew := hp.write_CSR_eq hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      rw [hpv] at hck
      isem_read_bridge sailReadProof64
    · have hck' : sailCheck s csr (sailPriv s) true = false := by simpa using hck
      rw [hpv] at hck'
      isem_read_bridge sailReadProof64))

set_option hygiene false in
/-- The proof of a CSR kind whose access only reads (`w` false: CSRRS or CSRRC from x0, or with immediate 0). -/
macro "csr_proof_r" : tactic => `(tactic| (
  cases hpv : sailPriv s
  all_goals
    have ck : ∀ c w, LeanRV64IMAC.Functions.check_CSR c (privToSail (sailPriv s)) w s =
        .ok (sailCheck s c (sailPriv s) w) s := fun c w => hp.check c _ w
    rw [hpv] at ck
    simp only [privToSail] at ck
    by_cases hck : sailCheck s csr (sailPriv s) false = true
    · have hm := sail_check_mem hck
      have er := hp.rdCsr csr false hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      rw [hpv] at hck
      isem_read_bridge sailReadProof64
    · have hck' : sailCheck s csr (sailPriv s) false = false := by simpa using hck
      rw [hpv] at hck'
      isem_read_bridge sailReadProof64))

theorem sail_read64.CSRRW (csr : BitVec 12) (rs1 rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRReg csr rs1 rd .CSRRW)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRW)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRW (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  csr_proof_w

theorem sail_read64.CSRRWI (csr : BitVec 12) (imm rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRImm csr imm rd .CSRRW)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRW)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRWI (.cons csr (.cons imm (.cons rd .nil))) s := by
  csr_proof_w

theorem sail_read64.CSRRS (csr : BitVec 12) (rs1 rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRReg csr rs1 rd .CSRRS)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRS)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRS (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  by_cases hz : rs1 = 0#5
  · subst hz
    csr_proof_r
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    csr_proof_w

theorem sail_read64.CSRRC (csr : BitVec 12) (rs1 rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRReg csr rs1 rd .CSRRC)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRC)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRC (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  by_cases hz : rs1 = 0#5
  · subst hz
    csr_proof_r
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    csr_proof_w

theorem sail_read64.CSRRSI (csr : BitVec 12) (imm rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRImm csr imm rd .CSRRS)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRS)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRSI (.cons csr (.cons imm (.cons rd .nil))) s := by
  by_cases hz : imm = 0#5
  · subst hz
    csr_proof_r
  · have hz' : (imm == 0#5) = false := by simpa using hz
    csr_proof_w

theorem sail_read64.CSRRCI (csr : BitVec 12) (imm rd : BitVec 5) (s : St) (hp : SailPrim s)
    (_ : ReadSide s (.CSRImm csr imm rd .CSRRC)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRC)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_CSRRCI (.cons csr (.cons imm (.cons rd .nil))) s := by
  by_cases hz : imm = 0#5
  · subst hz
    csr_proof_r
  · have hz' : (imm == 0#5) = false := by simpa using hz
    csr_proof_w

/-! ## MRET -/

/-- `sailIface64`'s trap return runs Sail's MRET handler at the state's privilege and pc: in Machine mode, with the
handler's result `e`, it is that result. -/
theorem sail_xret_of {s s' : St} {v : BitVec 64} (hp : SailPrim s) (hm : sailPriv s = .machine)
    (e : LeanRV64IMAC.Functions.exception_handler .Machine (ctl_result.CTL_MRET ()) (sailPc s) s = .ok v s') :
    sailIface64.xret s = (v, s') := by
  simp only [sailIface64, sail_bind_apply, hp.priv, hp.readPC, hm, privToSail_machine, e]

theorem sail_read64.MRET (s : St) (hp : SailPrim s) (_ : ReadSide s .MRET) :
    LeanRV64IMAC.Functions.execute (Instr.toSail .MRET) s = sailRun64 LIFTRV64Sail.ISem.sem_MRET .nil s := by
  cases hpv : sailPriv s
  · isem_read_bridge sailReadProof64
  · isem_read_bridge sailReadProof64
  · obtain ⟨v, s', e⟩ := hp.mret
    have hx := sail_xret_of hp hpv e
    isem_read_bridge sailReadProof64

end LIFTRV64Sail.Sail_Bridge
