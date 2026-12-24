# LIFT commit log (`lift_run <elf> log:commits:<file>`)

The commit log has one line per retired instruction, in the syntax of Spike's `--log-commits`, so
that a log of LIFT, of Spike and of Sail's C emulator can be compared line by line
(`tests/commit_diff.py`).

Every engine writes the same log (`lift_run <elf> engine:<name> log:commits:<file>`, `<name>` one of `arch`,
`fast`, `generated`, `fast+cache`, `generated+cache`, `fast+block`, `generated+block`): each line
is `Fast_Engine.commitLineOf` on `RV32_Arch_Model`'s state before the step, the engine's view
(`pass/ISA/formats/isa_engine.md`). `tests/engine_riscv_tests.sh` compares each engine's log with `fast`'s.

## A line

```
core   0: <priv> 0x<pc> (0x<insn>)[ x<rd> 0x<value>][ c<number>_<name> 0x<value>]...[ mem 0x<addr>[ 0x<value>]]
```

- `core   0: ` is fixed (one hart).
- `<priv>` is the privilege the instruction ran in: 3 for Machine, 0 for User.
- `<pc>` has 8 hex digits. `<insn>` has 8 hex digits, or 4 for a compressed instruction (its 16-bit
  parcel, as Spike prints it). A compressed instruction's items are those of the instruction it
  executes as (its base instruction, `RV32_Arch_Model.expandC`): C.LW and C.LWSP a load, C.SW and C.SWSP a store
  of 4 bytes, C.JAL and C.JALR `x1`, C.MV, C.LI, C.LUI, C.ADDI and the other arithmetic their register
  (none for x0), C.NOP, C.J, C.JR and the branches none.
- ` x<rd> 0x<value>`: the register the instruction writes, unless it is x0, with its new value (8
  digits). The register name is padded to 3 characters (`x5  0x…`, `x11 0x…`), as Spike pads it.
- ` c<number>_<name> 0x<value>`: a CSR the instruction writes, by its number in decimal and its name:
  - a CSR instruction that writes its CSR (CSRRW, or CSRRS/CSRRC with a source other than x0 or 0),
    with the value Sail's `write_CSR` returns, which is the value stored (as Sail's trace prints it;
    for `tselect` this is the value written, not its complement, which a read gives);
  - MRET: `c768_mstatus` and `c784_mstatush`, as they read after it.
- ` mem 0x<addr>`: the address of a load.
- ` mem 0x<addr> 0x<value>`: the address and value of a store; the value has 2 hex digits per byte
  stored (2, 4 or 8).
- Hex digits are lower case.

## What has no line

- A step that takes an interrupt.
- An instruction that traps (an illegal instruction, ECALL, EBREAK, a misaligned or faulting
  access). Its trap writes `mepc`, `mcause`, `mtval` and `mstatus`; these writes are not logged, as
  in Spike.

## Example (rv32ui-p-add)

```
core   0: 3 0x80000000 (0x0500006f)
core   0: 3 0x80000050 (0x00000093) x1  0x00000000
core   0: 3 0x800000dc (0x30529073) c773_mtvec 0x800000e4
core   0: 3 0x80000188 (0x30200073) c768_mstatus 0x00001880 c784_mstatush 0x00000000
core   0: 3 0x80000040 (0xfc3f2223) mem 0x80001000 0x00000001
```

## Comparing with Spike and Sail (`tests/commit_diff.py`, `tests/fast_diff_test.sh`)

- **Spike** runs as `spike --isa=rv32imc_zicsr_zifencei_zicntr --priv=m --pmpregions=0 --triggers=0
  --log-commits <elf>`: Machine mode only, no PMP entries and no debug triggers, as in the
  configuration (`Sail/intake/configs/rv32imc_lift.json`). Its log is on stderr.
- **sail_riscv_sim** runs as `sail_riscv_sim --config Sail/intake/configs/rv32imc_lift.json
  --trace-instr --trace-reg --trace-mem --trace-platform --trace-output <file> <elf>`.
  `commit_diff.py` turns its trace into commits: each `[n] [M]: <pc> (<insn>)` line starts one;
  `xN <- v`, `CSR name (0xNNN) <- v`, `mem[W,a] <- v` and `mem[R,a] -> v` give its items; an
  instruction followed by `trapping from` did not retire and is dropped.
- The commits are compared one by one: privilege, pc, instruction word, and the set of items.

Known differences with Spike, each counted by `commit_diff.py` and not reported as a failure:

| class | why |
|---|---|
| `spike_bootrom` | Spike starts in its boot ROM at 0x1000: 5 instructions, then a jump to the ELF's entry |
| `spike_htif_tail` | Spike's HTIF answers `tohost` later, so the program repeats its exit loop |
| `spike_tcontrol` | Spike's MRET writes the debug CSR `tcontrol`, which this configuration does not have (none with `--triggers=0`) |
| `spike_tselect` | after a write, `tselect` reads back complemented in Sail and LIFT (no such trigger), as written in Spike; `rv32mi-p-breakpoint` then takes another path on Spike, so the comparison ends at that read |
| `spike_misa_refused` | a CSR instruction on `misa` whose write leaves it unchanged (`rv32mi-p-ma_fetch`: clearing C while the next instruction's address is not 4-aligned, refused by all three) is logged by Sail and LIFT as a write of the unchanged value, and not at all by Spike; dropped only when it is the commit's one difference and its value is `misa`'s last logged value |
| `counter` | counter CSRs (cycle, time, instret, and their machine and high-half forms): Spike counts cycles as instructions and runs its own timer, Sail and LIFT tick `mcycle` and `mtime` every second instruction; the values read, and the values computed from them, are not compared |
| `id_csr` | machine information CSRs: 0 in the configuration, Spike's `marchid` is 5 |
| `lift_stops_at_C` | retired: before milestone M4's C slice, LIFT stopped at a compressed instruction and the others' logs were compared up to it (also with Sail); LIFT runs them since, and no run is compared that way |

With Sail's C emulator no class applies: the logs are the same (compressed instructions included,
since M4's C slice).

## RV64 (`lift_run64 <elf> log:commits:<file>`, LIFT G5c)

The RV64 simulator (`README_RV64.md`) writes the same syntax at 64 bits, plus a line for each trap, so that a core's
RVFI trace, which reports traps, can be compared with it, and, with translation on, what the comparison with Sail's
trace needs (the physical addresses and the page walks):

```
core   0: <priv> 0x<pc16> (0x<insn>)[ x<rd> 0x<value16>][ c<number>_<name> 0x<value16>][ mem 0x<addr16>[ 0x<value>]]...[ va 0x<addr16>][ pte 0x<addr16>]...
core   0: <priv> 0x<pc16> (0x<insn>) exception <cause>
core   0: <priv> 0x<pc16> exception <cause>
core   0: <priv> 0x<pc16> interrupt <cause>
```

- `<priv>` is the privilege the instruction runs at (0 User, 1 Supervisor, 3 Machine); `<pc16>`, `<value16>` and
  `<addr16>` have 16 hex digits; a store's value has 2 digits per byte stored (2, 4, 8 or 16).
- A retired instruction's items are those of the RV32 log, with RV64's instructions: a word operation, `LD`, `LWU`
  and `SD` and their compressed forms as the others; an AMO writes its register, then ` mem 0x<addr>` (its read) and
  ` mem 0x<addr> 0x<value>` (the value it left in memory); LR ` mem 0x<addr>`; an SC that succeeds ` mem 0x<addr>
  0x<value>`, one that fails no memory item (both write their register). MRET and SRET write `c768_mstatus` (RV64
  has no `mstatush`).
- ` mem 0x<addr>` is the access's **physical** address. When the access is translated to another address, ` va
  0x<addr>` gives its virtual address. ` pte 0x<addr>` is one PTE a page walk of the step reads (the walks of the
  instruction's fetch, then of its data access; none on a TLB hit or without translation), so that the log shows
  the TLB's hits and misses.
- `exception <cause>`: an instruction that trapped (an illegal instruction, ECALL, EBREAK, a misaligned or faulting
  access, a page fault), with Sail's cause code in decimal; with no instruction word, a fetch that failed.
  `interrupt <cause>`: a step that took an interrupt. None of them retires; their CSR writes (`mepc`/`sepc`,
  `mcause`/`scause`, `mtval`/`stval`, `mstatus`) are not logged.
- `tests/commit_diff64.py` compares this log with sail_riscv_sim's trace (`--trace-step`: one block per step; a
  step whose instruction trapped, a fetch fault and an interrupt are dropped, as LIFT's trap lines are; Sail's page
  walk reads are its `mem[R,...]` lines): the same on all 192 RV64 riscv-tests of `tests/oracle_riscv_tests_rv64.tsv`.
