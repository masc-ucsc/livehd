/-
# lift_decode64: the RV64 `RV64_Arch_Model`'s decoder against Sail's (LIFT G5c)

    lift_decode64 [count:N] [seed:S]

The RV64 decoder (`LIFTRV64Sail/RV64_Arch_Model/Decode.lean`) is written by hand and not proved equal to Sail's
(`ext_decode`, `ext_decode_compressed`). This program compares the two:
- 32-bit words: every opcode × funct3 × funct7 with four choices of rd, rs1 and rs2 (524,288 words), then `count`
  random words (default 200,000, from `seed`), each with `misa`'s M and A on and off with S on, and with M and A
  on and S off (five settings: S decides whether SFENCE.VMA decodes);
- compressed parcels: all 65,536, with C on (`RV64_Arch_Model`'s compressed decoder is Sail's with Zca on; with C off
  Sail decodes none and `run_hart_active` makes every parcel illegal, as `RV64_Arch_Model`'s does).
Sail's instruction is mapped to `RV64_Arch_Model`'s (`ofSail`: the constructors `RV64_Arch_Model` decodes; `none` otherwise),
and the two must be equal. Prints `PASS lift_decode64: …` (exit 0) or the first differences and
`FAIL lift_decode64: …` (exit 1).
-/
import LeanRV64IMAC
import LIFTRV64Sail.Sail_Oracle.Start
import LIFTRV64Sail.RV64_Arch_Model.Decode

open PreSail Sail LeanRV64IMAC.Functions

namespace LIFTRV64Sail.Sail_Oracle

def runM (m : SailM α) (s : St) : Except String α × St :=
  match m.run s with
  | .ok a s => (.ok a, s)
  | .error e s => (.error e.print, s)

def hex (n : Nat) : String := "0x" ++ String.ofList (Nat.toDigits 16 n)

/-- Sail's `instruction` as `RV64_Arch_Model.Instr` (the constructors `RV64_Arch_Model` decodes; none otherwise). -/
def ofSail : instruction → Option RV64_Arch_Model.Instr
  | .ILLEGAL w => some (.ILLEGAL w)
  | .C_ILLEGAL h => some (.C_ILLEGAL h)
  | .UTYPE (imm, .Regidx rd, op) => some (.UTYPE imm rd (match op with | .LUI => .LUI | .AUIPC => .AUIPC))
  | .JAL (imm, .Regidx rd) => some (.JAL imm rd)
  | .JALR (imm, .Regidx rs1, .Regidx rd) => some (.JALR imm rs1 rd)
  | .BTYPE (imm, .Regidx rs2, .Regidx rs1, op) => some (.BTYPE imm rs2 rs1 (match op with
      | .BEQ => .BEQ | .BNE => .BNE | .BLT => .BLT | .BGE => .BGE | .BLTU => .BLTU | .BGEU => .BGEU))
  | .ITYPE (imm, .Regidx rs1, .Regidx rd, op) => some (.ITYPE imm rs1 rd (match op with
      | .ADDI => .ADDI | .SLTI => .SLTI | .SLTIU => .SLTIU | .XORI => .XORI | .ORI => .ORI | .ANDI => .ANDI))
  | .SHIFTIOP (sh, .Regidx rs1, .Regidx rd, op) => some (.SHIFTIOP sh rs1 rd (match op with
      | .SLLI => .SLLI | .SRLI => .SRLI | .SRAI => .SRAI))
  | .RTYPE (.Regidx rs2, .Regidx rs1, .Regidx rd, op) => some (.RTYPE rs2 rs1 rd (match op with
      | .ADD => .ADD | .SUB => .SUB | .SLL => .SLL | .SLT => .SLT | .SLTU => .SLTU | .XOR => .XOR
      | .SRL => .SRL | .SRA => .SRA | .OR => .OR | .AND => .AND))
  | .LOAD (imm, .Regidx rs1, .Regidx rd, u, w) => some (.LOAD imm rs1 rd u w.toNat)
  | .STORE (imm, .Regidx rs2, .Regidx rs1, w) => some (.STORE imm rs2 rs1 w.toNat)
  | .ADDIW (imm, .Regidx rs1, .Regidx rd) => some (.ADDIW imm rs1 rd)
  | .RTYPEW (.Regidx rs2, .Regidx rs1, .Regidx rd, op) => some (.RTYPEW rs2 rs1 rd (match op with
      | .ADDW => .ADDW | .SUBW => .SUBW | .SLLW => .SLLW | .SRLW => .SRLW | .SRAW => .SRAW))
  | .SHIFTIWOP (sh, .Regidx rs1, .Regidx rd, op) => some (.SHIFTIWOP sh rs1 rd (match op with
      | .SLLIW => .SLLIW | .SRLIW => .SRLIW | .SRAIW => .SRAIW))
  | .FENCE (p, s) => some (.FENCE p s)
  | .FENCE_TSO () => some .FENCE_TSO
  | .ECALL () => some .ECALL
  | .MRET () => some .MRET
  | .SRET () => some .SRET
  | .EBREAK () => some .EBREAK
  | .WFI () => some .WFI
  | .SFENCE_VMA (.Regidx rs1, .Regidx rs2) => some (.SFENCE_VMA rs1 rs2)
  | .FENCE_RESERVED (fm, p, s, .Regidx rs, .Regidx rd) => some (.FENCE_RESERVED fm p s rs rd)
  | .FENCEI_RESERVED (imm, .Regidx rs, .Regidx rd) => some (.FENCEI_RESERVED imm rs rd)
  | .AMO (op, aq, rl, .Regidx rs2, .Regidx rs1, w, .Regidx rd) => some (.AMO (match op with
      | .AMOSWAP => .AMOSWAP | .AMOADD => .AMOADD | .AMOXOR => .AMOXOR | .AMOAND => .AMOAND | .AMOOR => .AMOOR
      | .AMOMIN => .AMOMIN | .AMOMAX => .AMOMAX | .AMOMINU => .AMOMINU | .AMOMAXU => .AMOMAXU
      | .AMOCAS => .AMOCAS) aq rl rs2 rs1 w.toNat rd)
  | .LOADRES (aq, rl, .Regidx rs1, w, .Regidx rd) => some (.LOADRES aq rl rs1 w.toNat rd)
  | .STORECON (aq, rl, .Regidx rs2, .Regidx rs1, w, .Regidx rd) => some (.STORECON aq rl rs2 rs1 w.toNat rd)
  | .MUL (.Regidx rs2, .Regidx rs1, .Regidx rd, op) =>
    some (.MUL rs2 rs1 rd { high := op.high, signed_rs1 := op.signed_rs1, signed_rs2 := op.signed_rs2 })
  | .DIV (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.DIV rs2 rs1 rd u)
  | .REM (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.REM rs2 rs1 rd u)
  | .MULW (.Regidx rs2, .Regidx rs1, .Regidx rd) => some (.MULW rs2 rs1 rd)
  | .DIVW (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.DIVW rs2 rs1 rd u)
  | .REMW (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.REMW rs2 rs1 rd u)
  | .CSRReg (csr, .Regidx rs1, .Regidx rd, op) => some (.CSRReg csr rs1 rd (match op with
      | .CSRRW => .CSRRW | .CSRRS => .CSRRS | .CSRRC => .CSRRC))
  | .CSRImm (csr, imm, .Regidx rd, op) => some (.CSRImm csr imm rd (match op with
      | .CSRRW => .CSRRW | .CSRRS => .CSRRS | .CSRRC => .CSRRC))
  | .FENCEI () => some .FENCEI
  | .C_NOP imm => some (.C_NOP imm)
  | .C_ADDI4SPN (.Cregidx r, i) => some (.C_ADDI4SPN r i)
  | .C_LW (u, .Cregidx a, .Cregidx b) => some (.C_LW u a b)
  | .C_LD (u, .Cregidx a, .Cregidx b) => some (.C_LD u a b)
  | .C_SW (u, .Cregidx a, .Cregidx b) => some (.C_SW u a b)
  | .C_SD (u, .Cregidx a, .Cregidx b) => some (.C_SD u a b)
  | .C_ADDI (i, .Regidx r) => some (.C_ADDI i r)
  | .C_ADDIW (i, .Regidx r) => some (.C_ADDIW i r)
  | .C_LI (i, .Regidx r) => some (.C_LI i r)
  | .C_ADDI16SP i => some (.C_ADDI16SP i)
  | .C_LUI (i, .Regidx r) => some (.C_LUI i r)
  | .C_SRLI (i, .Cregidx r) => some (.C_SRLI i r)
  | .C_SRAI (i, .Cregidx r) => some (.C_SRAI i r)
  | .C_ANDI (i, .Cregidx r) => some (.C_ANDI i r)
  | .C_SUB (.Cregidx a, .Cregidx b) => some (.C_SUB a b)
  | .C_XOR (.Cregidx a, .Cregidx b) => some (.C_XOR a b)
  | .C_OR (.Cregidx a, .Cregidx b) => some (.C_OR a b)
  | .C_AND (.Cregidx a, .Cregidx b) => some (.C_AND a b)
  | .C_SUBW (.Cregidx a, .Cregidx b) => some (.C_SUBW a b)
  | .C_ADDW (.Cregidx a, .Cregidx b) => some (.C_ADDW a b)
  | .C_J i => some (.C_J i)
  | .C_BEQZ (i, .Cregidx r) => some (.C_BEQZ i r)
  | .C_BNEZ (i, .Cregidx r) => some (.C_BNEZ i r)
  | .C_SLLI (i, .Regidx r) => some (.C_SLLI i r)
  | .C_LWSP (u, .Regidx r) => some (.C_LWSP u r)
  | .C_LDSP (u, .Regidx r) => some (.C_LDSP u r)
  | .C_SWSP (u, .Regidx r) => some (.C_SWSP u r)
  | .C_SDSP (u, .Regidx r) => some (.C_SDSP u r)
  | .C_JR (.Regidx r) => some (.C_JR r)
  | .C_JALR (.Regidx r) => some (.C_JALR r)
  | .C_MV (.Regidx a, .Regidx b) => some (.C_MV a b)
  | .C_EBREAK () => some .C_EBREAK
  | .C_ADD (.Regidx a, .Regidx b) => some (.C_ADD a b)
  | _ => none

def decode (count seed : Nat) : IO UInt32 := do
  let s0 : St := { regs := initRegs, choiceState := (), mem := ∅, tags := (), cycleCount := 0, sailOutput := #[] }
  let init : SailM Unit := do
    sail_model_init ()
    set_pc_reset_address (BitVec.ofNat 64 0x80000000)
    init_model ""
  let mut st ← match runM init s0 with
    | (.ok (), s) => pure s
    | (.error e, _) => IO.println s!"FAIL lift_decode64: init: {e}"; return 1
  let m0 := RV64_Arch_Model.init 0x80000000#64 none (fun _ => 0)
  let mut words : Array Nat := #[]
  for op in [0:128] do
    for f3 in [0:8] do
      for f7 in [0:128] do
        for (rd, rs1, rs2) in [(0, 0, 0), (5, 0, 0), (0, 7, 9), (31, 17, 3)] do
          words := words.push (f7 <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| rd <<< 7 ||| op)
  let mut x : UInt64 := UInt64.ofNat (seed * 2654435761 + 1)
  for _ in [0:count] do
    x := x * 6364136223846793005 + 1442695040888963407
    words := words.push ((x >>> 32).toNat % 2 ^ 32)
  let mut bad := 0
  let mut n := 0
  for (mOn, aOn, sOn) in [(true, true, true), (false, true, true), (true, false, true), (false, false, true),
      (true, true, false)] do
    let misa := RV64_Arch_Model._update_Misa_A (RV64_Arch_Model._update_Misa_M m0.csr.misa (if mOn then 1#1 else 0#1))
      (if aOn then 1#1 else 0#1)
    let misa := RV64_Arch_Model._update_Misa_S misa (if sOn then 1#1 else 0#1)
    let (r0, s1) := runM (Sail.writeReg Register.misa misa) st
    st := s1
    if let .error e := r0 then IO.println s!"FAIL lift_decode64: {e}"; return 1
    let m := m0.setCsr { m0.csr with misa := misa }
    for w in words do
      n := n + 1
      let bv := BitVec.ofNat 32 w
      let (rs, s2) := runM (ext_decode bv) st
      st := s2
      let a := RV64_Arch_Model.ext_decode m bv
      match rs with
      | .error e =>
        bad := bad + 1
        if bad ≤ 20 then IO.println s!"  {hex w} (M={mOn} A={aOn} S={sOn}): Sail error {e}"
      | .ok i =>
        if ofSail i != some a then
          bad := bad + 1
          if bad ≤ 20 then IO.println s!"  {hex w} (M={mOn} A={aOn} S={sOn}): sail={repr i} arch={repr a}"
  -- every compressed parcel, C on (the reset misa)
  let (r1, s3) := runM (Sail.writeReg Register.misa m0.csr.misa) st
  st := s3
  if let .error e := r1 then IO.println s!"FAIL lift_decode64: {e}"; return 1
  for h in [0:65536] do
    if h % 4 == 3 then continue
    n := n + 1
    let hv := BitVec.ofNat 16 h
    let (rc, s4) := runM (ext_decode_compressed hv) st
    st := s4
    let a := RV64_Arch_Model.ext_decode_compressed hv
    match rc with
    | .error e =>
      bad := bad + 1
      if bad ≤ 20 then IO.println s!"  compressed {hex h}: Sail error {e}"
    | .ok i =>
      if ofSail i != some a then
        bad := bad + 1
        if bad ≤ 20 then IO.println s!"  compressed {hex h}: sail={repr i} arch={repr a}"
  if bad == 0 then
    IO.println s!"PASS lift_decode64: {n} decodes the same ({words.size} words with misa.M and misa.A on and off with S on, and with S off, seed {seed}; the 49152 compressed parcels with C on)"
    return 0
  IO.println s!"FAIL lift_decode64: {bad} of {n} decodes differ"
  return 1

def main (args : List String) : IO UInt32 := do
  let mut count := 200000
  let mut seed := 1
  for o in args do
    match o.splitOn ":" with
    | ["count", v] => count := v.toNat!
    | ["seed", v] => seed := v.toNat!
    | _ => IO.eprintln "usage: lift_decode64 [count:N] [seed:S]"; return 2
  decode count seed

end LIFTRV64Sail.Sail_Oracle

def main (args : List String) : IO UInt32 := LIFTRV64Sail.Sail_Oracle.main args
