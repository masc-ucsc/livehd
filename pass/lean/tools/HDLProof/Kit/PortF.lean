/-
`Kit.PortF` -- formulas over a design's ports at a cycle and at the cycle before.

Decision 2 of the AXI plan's X2: an assumption is a formula over ports, with a previous-cycle form,
so that a neighbour's guarantee (a formula over ITS ports) discharges it through the wiring, with
no reference to a monitor's internal state. The handshake rules need the previous cycle ("valid
held until ready, payload stable": `prev valid & !prev ready -> valid & payload == prev payload`).

- `PortP`: an input or an output, at the cycle or at the previous cycle (`prev`).
- `PortsP`: the arrays of a cycle and of the cycle before (at cycle 0, the cycle itself: a
  previous-cycle read then reads the cycle's own value, so a handshake rule holds vacuously).
- `PF`: a Boolean over those ports: nonzero, equal to a constant, two ports equal (by value), and
  the connectives.
- `PF.sym` and `PF.sym_sound`: its symbolic value, sound under `PortsPRel`.
- `PF.ren` and `PF.bit_ren`: a formula read through a renaming of ports (the wiring: one design's
  input is its neighbour's output) has the same value, when every port it reads agrees.

Mathlib-free.
-/
import HDLProof.Kit.BitE

open Projection
namespace HDLProof.Kit
open HDLProof.Sym Std.Tactic.BVDecide Compiler

/-- A port of two consecutive cycles: input `k` or output `o`, at the cycle or the one before. -/
inductive PortP where
  | inp (k : Nat) (prev : Bool := false)
  | out (o : Nat) (prev : Bool := false)
  deriving Repr, Inhabited, DecidableEq

/-- The arrays of a cycle and of the cycle before. -/
structure PortsP where
  ins   : RuntimeInput
  outs  : Array BV
  insP  : RuntimeInput
  outsP : Array BV

structure SPortsP where
  ins   : SVal
  outs  : SVal
  insP  : SVal
  outsP : SVal

def PortsPRel (σ : Asg) (P : SPortsP) (C : PortsP) : Prop :=
  SRel σ P.ins (encBVs C.ins) ∧ SRel σ P.outs (encBVs C.outs)
    ∧ SRel σ P.insP (encBVs C.insP) ∧ SRel σ P.outsP (encBVs C.outsP)

def PortP.val (C : PortsP) : PortP → Option BV
  | .inp k false => C.ins[k]?
  | .inp k true  => C.insP[k]?
  | .out o false => C.outs[o]?
  | .out o true  => C.outsP[o]?

def PortP.sym (P : SPortsP) : PortP → Option Leaf
  | .inp k false => sNth P.ins k >>= bvOfS
  | .inp k true  => sNth P.insP k >>= bvOfS
  | .out o false => sNth P.outs o >>= bvOfS
  | .out o true  => sNth P.outsP o >>= bvOfS

theorem PortP.sym_sound {σ : Asg} {P : SPortsP} {C : PortsP} (hP : PortsPRel σ P C) :
    ∀ (p : PortP) (l : Leaf), p.sym P = some l → ∃ b, p.val C = some b ∧ LeafRel σ l b
  | .inp _ false, _, h => nth_sym_sound hP.1 h
  | .inp _ true, _, h => nth_sym_sound hP.2.2.1 h
  | .out _ false, _, h => nth_sym_sound hP.2.1 h
  | .out _ true, _, h => nth_sym_sound hP.2.2.2 h

/-- A formula over the ports of a cycle and of the cycle before. -/
inductive PF where
  | tt
  | ff
  | nz  (p : PortP)
  | eqc (p : PortP) (v : Nat)
  | eqp (p q : PortP)
  | not (a : PF)
  | and (a b : PF)
  | or  (a b : PF)
  deriving Repr, Inhabited, DecidableEq

def PF.bit (C : PortsP) : PF → Bool
  | .tt => true
  | .ff => false
  | .nz p => match p.val C with | some b => bv_nonzero b | none => false
  | .eqc p v => match p.val C with | some b => decide (bv_uint b = v) | none => false
  | .eqp p q => match p.val C, q.val C with
    | some a, some b => decide (bv_uint a = bv_uint b)
    | _, _ => false
  | .not a => !a.bit C
  | .and a b => a.bit C && b.bit C
  | .or a b => a.bit C || b.bit C

/-- `x = y` by value, as a bit, for any two widths. -/
def eqLeafBit {w v : Nat} (x : BVExpr w) (y : BVExpr v) : BVExpr 1 :=
  SInt.eq (SInt.ofUint x) (SInt.ofUint y)

theorem bit_eqLeafBit {σ : Asg} {w v : Nat} {x : BVExpr w} {y : BVExpr v} {a b : BV}
    (ha : bv_uint a = ((x.eval σ).toNat : Int)) (hb : bv_uint b = ((y.eval σ).toNat : Int)) :
    bitOf ((eqLeafBit x y).eval σ) = decide (bv_uint a = bv_uint b) := by
  simp only [eqLeafBit, SInt.bit_eq, SInt.val_ofUint, ha, hb]

def PF.sym (P : SPortsP) : PF → Option (BVExpr 1)
  | .tt => some trueE
  | .ff => some falseE
  | .nz p => (p.sym P).map fun l => nzBit l.2
  | .eqc p v => (p.sym P).map fun l => eqConstBit l.2 v
  | .eqp p q => do let x ← p.sym P; let y ← q.sym P; pure (eqLeafBit x.2 y.2)
  | .not a => (a.sym P).map notE
  | .and a b => do let x ← a.sym P; let y ← b.sym P; pure (andE x y)
  | .or a b => do let x ← a.sym P; let y ← b.sym P; pure (orE x y)

theorem PF.sym_sound {σ : Asg} {P : SPortsP} {C : PortsP} (hP : PortsPRel σ P C) :
    ∀ (f : PF) (e : BVExpr 1), f.sym P = some e → bitOf (e.eval σ) = f.bit C
  | .tt, e, h => by simp [PF.sym] at h; subst h; simp [PF.bit, trueE, bitOf]
  | .ff, e, h => by simp [PF.sym] at h; subst h; simp [PF.bit, falseE, bitOf]
  | .nz p, e, h => by
      simp only [PF.sym, Option.map_eq_some_iff] at h
      obtain ⟨l, hl, rfl⟩ := h
      obtain ⟨b, hb, hr⟩ := p.sym_sound hP l hl
      simp only [PF.bit, hb]
      exact bit_nzBit hr.2
  | .eqc p v, e, h => by
      simp only [PF.sym, Option.map_eq_some_iff] at h
      obtain ⟨l, hl, rfl⟩ := h
      obtain ⟨b, hb, hr⟩ := p.sym_sound hP l hl
      simp only [PF.bit, hb]
      exact bit_eqConstBit v hr.2
  | .eqp p q, e, h => by
      simp only [PF.sym, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨x, hx, y, hy, rfl⟩ := h
      obtain ⟨a, ha, hra⟩ := p.sym_sound hP x hx
      obtain ⟨b, hb, hrb⟩ := q.sym_sound hP y hy
      simp only [PF.bit, ha, hb]
      exact bit_eqLeafBit hra.2 hrb.2
  | .not a, e, h => by
      simp only [PF.sym, Option.map_eq_some_iff] at h
      obtain ⟨x, hx, rfl⟩ := h
      simp only [bit_notE, PF.bit, PF.sym_sound hP a x hx]
  | .and a b, e, h => by
      simp only [PF.sym, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨x, hx, y, hy, rfl⟩ := h
      simp only [bit_andE, PF.bit, PF.sym_sound hP a x hx, PF.sym_sound hP b y hy]
  | .or a b, e, h => by
      simp only [PF.sym, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨x, hx, y, hy, rfl⟩ := h
      simp only [bit_orE, PF.bit, PF.sym_sound hP a x hx, PF.sym_sound hP b y hy]

/-! ## Renaming ports: a formula read through the wiring -/

/-- The ports a formula reads. -/
def PF.ports : PF → List PortP
  | .tt | .ff => []
  | .nz p | .eqc p _ => [p]
  | .eqp p q => [p, q]
  | .not a => a.ports
  | .and a b | .or a b => a.ports ++ b.ports

/-- The formula with every port renamed. -/
def PF.ren (ρ : PortP → PortP) : PF → PF
  | .tt => .tt
  | .ff => .ff
  | .nz p => .nz (ρ p)
  | .eqc p v => .eqc (ρ p) v
  | .eqp p q => .eqp (ρ p) (ρ q)
  | .not a => .not (a.ren ρ)
  | .and a b => .and (a.ren ρ) (b.ren ρ)
  | .or a b => .or (a.ren ρ) (b.ren ρ)

/-- **A renamed formula has the same value**, when each port it reads, renamed, reads on `C'` what
it reads on `C`. -/
theorem PF.bit_ren {C C' : PortsP} {ρ : PortP → PortP} :
    ∀ (f : PF), (∀ p ∈ f.ports, (ρ p).val C' = p.val C) → (f.ren ρ).bit C' = f.bit C
  | .tt, _ => rfl
  | .ff, _ => rfl
  | .nz p, h => by simp only [PF.ren, PF.bit, h p (by simp [PF.ports])]
  | .eqc p v, h => by simp only [PF.ren, PF.bit, h p (by simp [PF.ports])]
  | .eqp p q, h => by
      simp only [PF.ren, PF.bit, h p (by simp [PF.ports]), h q (by simp [PF.ports])]
  | .not a, h => by simp only [PF.ren, PF.bit, PF.bit_ren a h]
  | .and a b, h => by
      simp only [PF.ren, PF.bit]
      rw [PF.bit_ren a (fun p hp => h p (by simp [PF.ports, hp])),
        PF.bit_ren b (fun p hp => h p (by simp [PF.ports, hp]))]
  | .or a b, h => by
      simp only [PF.ren, PF.bit]
      rw [PF.bit_ren a (fun p hp => h p (by simp [PF.ports, hp])),
        PF.bit_ren b (fun p hp => h p (by simp [PF.ports, hp]))]

/-- The conjunction of a list of formulas. -/
def PF.all : List PF → PF
  | [] => .tt
  | f :: fs => .and f (PF.all fs)

theorem PF.bit_all (C : PortsP) : ∀ (fs : List PF), (PF.all fs).bit C = fs.all (·.bit C)
  | [] => rfl
  | f :: fs => by simp only [PF.all, PF.bit, PF.bit_all C fs, List.all_cons]

/-! ## A renaming given as a list of port pairs, checked by evaluation -/

/-- A port map: pairs (port of one design, the port of another that the wiring makes equal). -/
abbrev PortMapP := List (PortP × PortP)

def PortMapP.img (W : PortMapP) (p : PortP) : Option PortP := (W.find? (·.1 == p)).map (·.2)

theorem PortMapP.img_mem {W : PortMapP} {p q : PortP} (h : W.img p = some q) : (p, q) ∈ W := by
  unfold PortMapP.img at h
  simp only [Option.map_eq_some_iff] at h
  obtain ⟨pq, hf, rfl⟩ := h
  have hm := List.mem_of_find?_eq_some hf
  have he := List.find?_some hf
  simp only [beq_iff_eq] at he
  rw [← he]; exact hm

/-- `b` is `a` with every port read through `W` (a Bool, decided by evaluation). -/
def PF.renEq (W : PortMapP) : PF → PF → Bool
  | .tt, .tt => true
  | .ff, .ff => true
  | .nz p, .nz q => W.img p == some q
  | .eqc p v, .eqc q w => W.img p == some q && v == w
  | .eqp p p', .eqp q q' => W.img p == some q && W.img p' == some q'
  | .not a, .not b => PF.renEq W a b
  | .and a b, .and c d => PF.renEq W a c && PF.renEq W b d
  | .or a b, .or c d => PF.renEq W a c && PF.renEq W b d
  | _, _ => false

/-- **A formula read through a port map has the same value**, when each pair's two ports read the
same word. -/
theorem PF.renEq_bit {W : PortMapP} {C C' : PortsP} (hW : ∀ pq ∈ W, pq.2.val C' = pq.1.val C) :
    ∀ (a b : PF), PF.renEq W a b = true → b.bit C' = a.bit C
  | .tt, .tt, _ => rfl
  | .ff, .ff, _ => rfl
  | .nz p, .nz q, h => by
      simp only [PF.renEq, beq_iff_eq] at h
      simp only [PF.bit, hW _ (PortMapP.img_mem h)]
  | .eqc p v, .eqc q w, h => by
      simp only [PF.renEq, Bool.and_eq_true, beq_iff_eq] at h
      obtain ⟨h1, rfl⟩ := h
      simp only [PF.bit, hW _ (PortMapP.img_mem h1)]
  | .eqp p p', .eqp q q', h => by
      simp only [PF.renEq, Bool.and_eq_true, beq_iff_eq] at h
      simp only [PF.bit, hW _ (PortMapP.img_mem h.1), hW _ (PortMapP.img_mem h.2)]
  | .not a, .not b, h => by
      simp only [PF.renEq] at h
      simp only [PF.bit, PF.renEq_bit hW a b h]
  | .and a b, .and c d, h => by
      simp only [PF.renEq, Bool.and_eq_true] at h
      simp only [PF.bit, PF.renEq_bit hW a c h.1, PF.renEq_bit hW b d h.2]
  | .or a b, .or c d, h => by
      simp only [PF.renEq, Bool.and_eq_true] at h
      simp only [PF.bit, PF.renEq_bit hW a c h.1, PF.renEq_bit hW b d h.2]
  | .tt, .ff, h | .tt, .nz _, h | .tt, .eqc _ _, h | .tt, .eqp _ _, h | .tt, .not _, h
  | .tt, .and _ _, h | .tt, .or _ _, h => by simp [PF.renEq] at h
  | .ff, .tt, h | .ff, .nz _, h | .ff, .eqc _ _, h | .ff, .eqp _ _, h | .ff, .not _, h
  | .ff, .and _ _, h | .ff, .or _ _, h => by simp [PF.renEq] at h
  | .nz _, .tt, h | .nz _, .ff, h | .nz _, .eqc _ _, h | .nz _, .eqp _ _, h | .nz _, .not _, h
  | .nz _, .and _ _, h | .nz _, .or _ _, h => by simp [PF.renEq] at h
  | .eqc _ _, .tt, h | .eqc _ _, .ff, h | .eqc _ _, .nz _, h | .eqc _ _, .eqp _ _, h
  | .eqc _ _, .not _, h | .eqc _ _, .and _ _, h | .eqc _ _, .or _ _, h => by simp [PF.renEq] at h
  | .eqp _ _, .tt, h | .eqp _ _, .ff, h | .eqp _ _, .nz _, h | .eqp _ _, .eqc _ _, h
  | .eqp _ _, .not _, h | .eqp _ _, .and _ _, h | .eqp _ _, .or _ _, h => by simp [PF.renEq] at h
  | .not _, .tt, h | .not _, .ff, h | .not _, .nz _, h | .not _, .eqc _ _, h | .not _, .eqp _ _, h
  | .not _, .and _ _, h | .not _, .or _ _, h => by simp [PF.renEq] at h
  | .and _ _, .tt, h | .and _ _, .ff, h | .and _ _, .nz _, h | .and _ _, .eqc _ _, h
  | .and _ _, .eqp _ _, h | .and _ _, .not _, h | .and _ _, .or _ _, h => by simp [PF.renEq] at h
  | .or _ _, .tt, h | .or _ _, .ff, h | .or _ _, .nz _, h | .or _ _, .eqc _ _, h
  | .or _ _, .eqp _ _, h | .or _ _, .not _, h | .or _ _, .and _ _, h => by simp [PF.renEq] at h

end HDLProof.Kit
