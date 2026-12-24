/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# `isem_random`: the `ISem` terms against `RV32_Arch_Model`'s hand-written bodies, run as compiled code on random states

Since milestone G5a the 62 instruction kinds of `archTable` (RV32I and M, and since milestone M4 the CSR and
system instructions) have terms read off Sail's own `execute` (`LIFTRV32Sail/ISemTerms.lean`, generated), and
`RV32_Arch_Model.execute` runs them. `LIFTRV32Sail.ISem.execute_hand_eq_isem` proves that M2.1's hand-written bodies
(`RV32_Arch_Model.execute_hand`, the cross-check) equal those terms. This program checks the executable path: it
runs both, compiled, on random machines and random fields, and compares the results.

- **Machines.** Random registers, half of them near interesting addresses (RAM, the HTIF window at
  `tohost`, the CLINT's `mtimecmp` and `mtime`, the ROM, unmapped space, misaligned by 0 to 3);
  a random pc with random low bits; `misa.C` on or off; random CSRs, HTIF state and memory bytes; the
  privilege Machine (mostly), User, or rarely Supervisor (which `RV32_Arch_Model` never reaches, but its terms
  cover); `mstatus` with random MIE, MPIE, MPP, TW and TSR bits.
- **Fields.** Random, of each field's width; for the CSR instructions the CSR number is one `RV32_Arch_Model` has
  (accessible or not) half the time.
- **Compared:** the result (as printed), the pc, `nextPC`, `x1..x31`, every CSR, the privilege,
  `minstret_increment`, the HTIF state, and memory at every address `x[r] + field + k` (every
  register `r`, every field, `k` in 0..7) and at the devices' addresses.
- **The dispatch:** `semOf` of each row's instruction runs the row's term (compared the same way).
- **The control:** six wrong pairs (SLT's hand-written body against SLTU's term, ADD against SUB, BEQ against
  BNE, LW against LH, CSRRS against CSRRC, MRET against SRET) must each differ on some state.

`isem_random [trials:N] [seed:S]` prints `PASS isem_random: ...` (exit 0) or one `DIFF` line per
difference and `FAIL isem_random: ...` (exit 1).
-/
import LIFTRV32Sail.RV32_Arch_Model.Exec

open LIFT LIFT.ISem LIFTRV32Sail.RV32_Arch_Model LIFTRV32Sail.ISem LIFTRV

namespace IsemRandom

/-! ## Random numbers (SplitMix64) -/

abbrev R := StateM UInt64

def next : R UInt64 := do
  let s := (← get) + 0x9E3779B97F4A7C15
  set s
  let z := (s ^^^ (s >>> 30)) * 0xBF58476D1CE4E5B9
  let z := (z ^^^ (z >>> 27)) * 0x94D049BB133111EB
  return z ^^^ (z >>> 31)

def below (n : Nat) : R Nat := do return (← next).toNat % n

def bv (w : Nat) : R (BitVec w) := do
  let mut acc : Nat := 0
  for _ in [0:(w + 63) / 64] do acc := acc * 2 ^ 64 + (← next).toNat
  return BitVec.ofNat w acc

def env : (Γ : List Ty) → R (Env Γ)
  | [] => return .nil
  | .bv w :: Γ => do let v ← bv w; return .cons v (← env Γ)
  | .bool :: Γ => do let v := (← next) % 2 == 1; return .cons v (← env Γ)

/-- CSR numbers `RV32_Arch_Model` names: the 27 accessible here, and some it refuses (S-mode, PMP, F, debug). -/
def csrNums : Array Nat :=
  #[0x301, 0x300, 0x310, 0x304, 0x344, 0x342, 0x343, 0x340, 0x320, 0xF11, 0xF12, 0xF13, 0xF14, 0xF15, 0x7A0,
    0x305, 0x341, 0xC00, 0xC01, 0xC02, 0xC80, 0xC81, 0xC82, 0xB00, 0xB02, 0xB80, 0xB82,
    0x100, 0x180, 0x3A0, 0x3B0, 0x001, 0x7A1, 0x302]

/-- The fields of a CSR instruction: its first field (the CSR number) one of `csrNums` half the time. -/
def envCsr : (Γ : List Ty) → R (Env Γ)
  | .bv w :: Γ => do
    let v ← if (← below 2) == 0 then pure (BitVec.ofNat w csrNums[← below csrNums.size]!) else bv w
    return .cons v (← env Γ)
  | Γ => env Γ

/-! ## Random machines -/

/-- `tohost` of the random machines. -/
def tohost : BitVec 32 := 0x80001000#32

/-- Addresses where the platform does something: RAM (its start, its end, near `tohost`), the
CLINT (`msip`, `mtimecmp`, `mtime`), the ROM, unmapped space, the top of memory. -/
def bases : Array (BitVec 32) :=
  #[0x80000000#32, 0x80000100#32, 0xFFFFFFF8#32, tohost - 8#32, tohost, tohost + 4#32, 0x02000000#32,
    0x02004000#32, 0x02004004#32, 0x0200BFF8#32, 0x0200BFFC#32, 0x00001000#32, 0x10000000#32, 0#32,
    0x7FFFFFFC#32, 0x00000FFC#32]

def reg : R (BitVec 32) := do
  match ← below 4 with
  | 0 => bv 32
  | 1 => do
    -- near an interesting address; a load or store adds its 12-bit offset
    let b := bases[← below bases.size]!
    let off ← bv 12
    return b - off.signExtend 32 + BitVec.ofNat 32 (← below 4)
  | 2 => return BitVec.ofNat 32 (← below 64)
  | _ => do let b := bases[← below bases.size]!; return b + BitVec.ofNat 32 (← below 8)

/-- A byte of memory: a hash of the address and a seed. -/
def byteAt (seed : UInt64) (a : Nat) : BitVec 8 :=
  let z := seed ^^^ (a.toUInt64 * 0x9E3779B97F4A7C15)
  let z := (z ^^^ (z >>> 29)) * 0xBF58476D1CE4E5B9
  BitVec.ofNat 8 (z ^^^ (z >>> 32)).toNat

def machine : R Machine := do
  let xs ← (List.range 32).mapM fun _ => reg
  let xa := xs.toArray
  let pcKind ← below 3
  let pcWord ← below 0x100000
  let pcLow ← below 4
  let pcRand ← bv 32
  let pc := if pcKind == 0 then pcRand
    else 0x80000000#32 + BitVec.ofNat 32 (4 * pcWord) + BitVec.ofNat 32 pcLow
  let misaC ← below 2
  let misa : BitVec 32 := (0x40001104#32 &&& ~~~4#32) ||| BitVec.ofNat 32 (4 * misaC)
  let csr : LIFTRV.Csr :=
    { mstatus := (← bv 64) &&& 0x601888#64, misa := misa, mie := ← bv 32, mip := ← bv 32,
      mtvec := (← bv 32) &&& ~~~2#32, mscratch := ← bv 32, mepc := ← bv 32, mcause := ← bv 32,
      mtval := ← bv 32, mcountinhibit := (← bv 32) &&& 5#32, mcycle := ← bv 64, minstret := ← bv 64,
      mtime := ← bv 64, mtimecmp := ← bv 64, tselect := ← bv 32 }
  let htif : Htif :=
    { tohost_base := some (tohost.setWidth 34), tohost := ← bv 64, done := false, exit_code := 0,
      cmd_write := ← bv 1, payload_writes := BitVec.ofNat 4 (← below 3) }
  let seed ← next
  let pk ← below 8
  let ps ← below 4
  let priv : Priv := if pk < 2 then .user else if pk == 2 && ps == 0 then .supervisor else .machine
  return { pc := pc, x := fun i => xa[i.val]!, csr := csr, priv := priv,
           nextPC := pc + 4#32, minstret_increment := (← below 2) == 1, htif := htif,
           mem := byteAt seed }

/-! ## Comparison -/

/-- The field values of an environment, as 32-bit offsets. -/
def offsets : {Γ : List Ty} → Env Γ → List (BitVec 32)
  | _, .nil => []
  | .bv _ :: _, .cons v e => (v : BitVec _).signExtend 32 :: offsets e
  | .bool :: _, .cons _ e => offsets e

/-- The addresses whose bytes are compared. -/
def probes (m : Machine) (offs : List (BitVec 32)) : List Nat := Id.run do
  let mut out : List Nat := []
  for r in List.range 32 do
    for o in (0#32 :: offs) do
      for k in List.range 8 do
        out := (m.toState.readX ⟨r % 32, Nat.mod_lt _ (by decide)⟩ + o + BitVec.ofNat 32 k).toNat :: out
  for b in bases.toList do
    for k in List.range 8 do out := (b + BitVec.ofNat 32 k).toNat :: out
  return out

/-- The first field where two results differ, if any. -/
def diff (m0 : Machine) (offs : List (BitVec 32)) (a b : ExecutionResult × Machine) : Option String := Id.run do
  let (ra, ma) := a
  let (rb, mb) := b
  if reprStr ra != reprStr rb then return some s!"result {reprStr ra} vs {reprStr rb}"
  if ma.pc != mb.pc then return some s!"pc {ma.pc} vs {mb.pc}"
  if ma.nextPC != mb.nextPC then return some s!"nextPC {ma.nextPC} vs {mb.nextPC}"
  for i in List.range 32 do
    let a := ma.toState.readX ⟨i % 32, Nat.mod_lt _ (by decide)⟩
    let b := mb.toState.readX ⟨i % 32, Nat.mod_lt _ (by decide)⟩
    if a != b then return some s!"x{i} {a} vs {b}"
  if ma.csr != mb.csr then return some "a CSR"
  if ma.priv != mb.priv then return some "the privilege"
  if ma.minstret_increment != mb.minstret_increment then return some "minstret_increment"
  if ma.htif != mb.htif then return some "the HTIF state"
  for p in probes m0 offs do
    if ma.mem p != mb.mem p then return some s!"memory at {p}: {ma.mem p} vs {mb.mem p}"
  return none

/-- The outcome class of a result, for the coverage counts. -/
def isRetire (r : ExecutionResult) : Bool :=
  match r with
  | .Retire_Success => true
  | _ => false

/-! ## The runs -/

structure Stats where
  runs : Nat := 0
  retires : Nat := 0
  traps : Nat := 0
  diffs : Nat := 0

/-- Row `e` on `trials` random states: its hand-written `RV32_Arch_Model` instruction (`execute_hand`) against its
term, and against the term `semOf` finds. -/
def checkRow (e : Entry execute archRun) (trials : Nat) : R (Stats × List String) := do
  let mut st : Stats := {}
  let mut msgs : List String := []
  for t in List.range trials do
    let m ← machine
    let fs ← if e.name.startsWith "CSRR" then envCsr e.Γ else env e.Γ
    let i := e.instr fs
    let a := execute_hand m i
    let b := archRun e.t fs m
    st := { st with runs := st.runs + 1 }
    if isRetire a.1 then st := { st with retires := st.retires + 1 } else st := { st with traps := st.traps + 1 }
    if let some d := diff m (offsets fs) a b then
      st := { st with diffs := st.diffs + 1 }
      msgs := s!"DIFF {e.name} trial {t}: {d}" :: msgs
    match semOf i with
    | none =>
      st := { st with diffs := st.diffs + 1 }
      msgs := s!"DIFF {e.name} trial {t}: semOf finds no term" :: msgs
    | some x =>
      if let some d := diff m (offsets fs) a (archRun x.t x.env m) then
        st := { st with diffs := st.diffs + 1 }
        msgs := s!"DIFF {e.name} trial {t}: semOf's term: {d}" :: msgs
  return (st, msgs)

/-- A wrong pair: the hand-written `RV32_Arch_Model` on row `a`'s instruction against row `b`'s term, with the same fields
(the two rows have the same field sorts). True when some state shows a difference. -/
def caught (a b : Entry execute archRun) (trials : Nat) : R Bool := do
  if h : b.Γ = a.Γ then
    for _ in List.range trials do
      let m ← machine
      let fs ← if a.name.startsWith "CSRR" then envCsr a.Γ else env a.Γ
      let fb : Env b.Γ := h ▸ fs
      if (diff m (offsets fs) (execute_hand m (a.instr fs)) (archRun b.t fb m)).isSome then return true
    return false
  else return false

def row? (n : String) : Option (Entry execute archRun) := archTable.find? (·.name == n)

def main (args : List String) : IO UInt32 := do
  let mut trials := 500
  let mut seed : UInt64 := 1
  for a in args do
    if a.startsWith "trials:" then trials := (a.drop 7).toNat!
    else if a.startsWith "seed:" then seed := (a.drop 5).toNat!.toUInt64
    else
      IO.eprintln s!"isem_random: unknown argument {a}"
      return 2
  let mut s := seed
  let mut total : Stats := {}
  let mut bad := false
  let mut trapRows := 0
  for e in archTable do
    let ((st, msgs), s') := (checkRow e trials).run s
    s := s'
    for msg in msgs.reverse.take 5 do IO.println msg
    if st.diffs > 0 then bad := true
    if st.traps > 0 then trapRows := trapRows + 1
    total := { runs := total.runs + st.runs, retires := total.retires + st.retires,
               traps := total.traps + st.traps, diffs := total.diffs + st.diffs }
  -- the control
  let pairs := [("SLT", "SLTU"), ("ADD", "SUB"), ("BEQ", "BNE"), ("LW", "LH"), ("CSRRS", "CSRRC"), ("MRET", "SRET")]
  let mut ok := 0
  for (a, b) in pairs do
    match row? a, row? b with
    | some ra, some rb =>
      let (c, s') := (caught ra rb trials).run s
      s := s'
      if c then ok := ok + 1 else IO.println s!"MISSED control {a} against {b}'s term"
    | _, _ => IO.println s!"MISSED control {a}/{b}: no such row"
  let line := s!"rows={archTable.size} trials={trials} runs={total.runs} retired={total.retires} " ++
    s!"trapped={total.traps} rows_with_traps={trapRows} diffs={total.diffs} control={ok}/{pairs.length}"
  if bad || ok != pairs.length then
    IO.println s!"FAIL isem_random: {line}"
    return 1
  IO.println s!"PASS isem_random: {line}"
  return 0

end IsemRandom

def main (args : List String) : IO UInt32 := IsemRandom.main args
