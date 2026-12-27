# The ISA description format, version 0: the text form

An ISA description is one deep Lean term, `LIFT.Desc.IsaDesc` (`../Shared/LIFT/Desc/Parts.lean`).
Its meaning is a Lean function, the reference step (`IsaDesc.step`, `../Shared/LIFT/Desc/Meaning.lean`).
This document describes the text form: an S-expression rendering of the deep term, for tools written
outside Lean. Lean reads a text into the deep term (`IsaDesc.parse`, `Module.parse`) and writes one
(`IsaDesc.render`, `Module.render`). **The text has no meaning of its own:** only the term it reads
to has one. A reader bug can only give a wrong description, which the round trip and the tests catch.

The round trip `parse? (render x) = some x` is decided in the kernel on the fixtures
(`LIFT.Desc.Fixture.toy_text`, `toyMac_text`, `toyClash_text`). The fixtures' text is in
`../Shared/tests/fixtures/isa_desc/` (`toy_isa.sexp`, `toy_mac.sexp`, `toy_clash.sexp`).

## Lexical rules

- `(` and `)` delimit lists. Atoms are the runs of other characters between blanks.
- A number is decimal (`16`) or hexadecimal with `0x` (`0xf007`). `render` writes masks, fixed bits,
  addresses and sizes in hexadecimal, everything else in decimal.
- A name is an atom of letters, digits, `_`, `.` and `-` (the check refuses any other: `badName`).
- A string is in double quotes, with `\"` and `\\` (only the assembly syntax is a string).
- `;` starts a comment to the end of the line. `render` writes none; a reader skips them.
- Every list starts with a keyword. Lists have a fixed shape: the elements below, in this order.

## The description

```
(isa CONFIG STATE DECODE SEMANTICS CONTROL PLATFORM HINTS)
```

| part | shape |
|---|---|
| configuration | `(config (name N) (reg-width W) (addr-width W) (exts N ...) (params (param N WIDTH VALUE) ...))` |
| state | `(state (files FILE ...) (scalars SCALAR ...) (spaces (space N ADDR-WIDTH) ...) (effects EFFECT ...))` |
| a register file | `(file N (width W) (index-width W) (size S) (shared B) (map ENTRY ...))`, an entry `(slot K)` or `(fixed V)`, one per index from 0 |
| a state element | `(scalar N SORT (reset V) (shared B))` |
| an effect | `(effect N (args SORT ...) (res SORT) (result EXPR) (upds UPD ...) (shared B))` |
| decode | `(decode (parcel BITS) (length (rule MASK BITS PARCELS) ...) (length-default PARCELS) (patterns PATTERN ...) (illegal (enc PARCELS MASK BITS) ...))` |
| a pattern | `(pattern KIND (parcels P) (mask M) (bits B) (prio P) (fields (field N (HI LO) ...) ...) (asm) or (asm "TEXT"))` |
| semantics | `(semantics (kinds KIND ...) (fns FN ...))` |
| a kind | `(kind N (fields (N WIDTH) ...) (body STMT))` |
| a helper | `(fn N (args SORT ...) (res SORT) (body EXPR))` |
| control | `(control (fetch SPACE) (commit sequential) (cause-width W) (causes (cause N CODE) ...) (illegal CAUSE) (faults (ACCESS CAUSE) ...) (vector EXPR) (entry UPD ...) (ret) or (ret EFFECT) (hooks HOOK ...))` |
| an interrupt hook | `(hook N (cond EXPR) (cause CAUSE) (ack UPD ...))` |
| platform | `(platform (regions (region N SPACE BASE SIZE DEV) ...) (reset-pc PC))`, `DEV` one of `ram`, `exit`, `counter` |
| hints | `(hints (hot N ...) (plain-ram REGION ...) (block-ends KIND ...) (invalidates KIND ...))` |

A sort is `(bv W)` or `bool`. `B` is `true` or `false`. An access type is `read`, `write`, `rmw` or `fetch`.

## Extension modules

```
(module N (params PARAM ...) (files FILE ...) (scalars SCALAR ...) (effects EFFECT ...)
  (patterns PATTERN ...) (illegal ENC ...) (kinds KIND ...) (fns FN ...) (causes CAUSE ...) (hooks HOOK ...))
```

`compose` appends each list to the base's (`LIFT/Desc/Parts.lean`). `composeChecked` refuses a module
that clashes with its base (a name the base declares, a pattern that takes base words at the same
priority, a write to base state the base does not share) or whose composition is not well-formed.

## Terms (ISem+)

Expressions (`LIFT.Desc.PExpr`): `(var I)` (a bound value, the latest first), `(fld N)` (a field),
`(lit W V)`, `(blit B)`, `(param N)`, `pc`, `npc`, `(sreg N)`, `(reg FILE EXPR)`,
`(bin OP A B)` with `OP` one of `add sub mul and or xor udiv urem sdiv srem mulhss mulhsu mulhuu`,
`(sh OP A B)` with `shl lshr ashr`, `(cmp OP A B)` with `eq ult slt`, `(not A)`, `(zext W A)`,
`(sext W A)`, `(extract START LEN A)`, `(concat A B)`, `(ofBool A)`, `(bit I A)`,
`(log OP A B)` with `and or`, `(bnot A)`, `(ite C A B)`, `(call N ARG ...)`.

Statements (`LIFT.Desc.PStmt`), each but the ends naming the rest `K`: `ret`, `illegal`, `wait`,
`(trap CAUSE EXPR)`, `(trapAt CAUSE EXPR)`, `(setpc EXPR K)`, `(wsreg N EXPR K)`,
`(wreg FILE IDX EXPR K)`, `(ite C K1 K2)`, `(load SPACE ACCESS N ADDR K)`,
`(store SPACE ACCESS N ADDR EXPR K)`, `(rdsreg N K)`, `(rdreg FILE IDX K)`, `(eff N (ARG ...) K)`.
A load, `rdsreg`, `rdreg` and `eff` bind their value as `(var 0)` in `K`.

Updates (of an effect, the trap entry, a hook's acknowledge): `(sreg N EXPR)`, `(reg FILE IDX EXPR)`.
The trap entry's expressions see `(var 0)` the cause's code, `(var 1)` the trap's value, `(var 2)` the
pc the trap is taken at.

## An example: the toy's ADD

```
(pattern ADD (parcels 1) (mask 0xf007) (bits 0x1000) (prio 0) (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3))) (asm))
(kind ADD (fields (rd 3) (rs1 3) (rs2 3))
  (body (wreg r (fld rd) (extract 0 16 (bin add (zext 17 (reg r (fld rs1))) (zext 17 (reg r (fld rs2)))))
          (wsreg f (call flags (extract 0 16 (bin add ...)) (bit 16 (bin add ...))) ret))))
```

## The reference simulator

```
isa_ref_run <description> [<module>...] <program> [fuel:N] [set:<name>=<value>]...
```

`../Shared/sim/isa_ref_run.lean`: composes the modules, runs the program (`.hex` words of one parcel,
`.bin`, or ELF) on the description's meaning, and prints one commit-log line per step and a stop line:

```
0x0004 0x1650 ADD r[3]=0x000c f=0x0
0x000a 0x6118 ST exit=12
stop done exit=12
```

A line is the pc, the word and the kind (or `irq HOOK`, `fetch-fault`, `WORD illegal`), the writes
in order (`FILE[INDEX]=V`, `NAME=V`, `SPACE[ADDR]:BYTES=V`, `exit=CODE`) and the trap taken
(`trap CAUSE VALUE`).
