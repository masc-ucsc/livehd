# pass/memport

The port structure of the clocked `Memory` cells of one definition. The kernel
runs `livehd::memport::run` on every graph it compiled, after the optional
`pass.satopt` and before `pass.formal` (`graph_pipeline_and_emits` in
`lhd/lhd_kernel_compile.cpp`). There is no `lhd pass` entry: the step is part of
every compile, and `compile.memory_ports=error|warn` sets the severity of its
reports.

## Every clocked memory

Two writes at one address become one masked write port. The match is structural
(`graph/same_value.hpp`), with no solver. The later write wins a lane both
enable. The merge is exact: the writes need the same clock and the same `fwd`
and `undef` columns, and a write between the two must have another constant
address or other lanes.

A write at a constant address is the logic of one entry, not a port (a flush, or
a register file written entry by entry). Two of them that share a lane merge only
for a declared port count, or when one of them always writes (an `if` and its
`else`) and the entry then needs no enable. Any other merge puts a data mux
before the entry and saves nothing.

## A declared port spec

`upass/tolg` stores `ports`, `wensize` and `lat` of a `reg` array in the
`memory_spec` attribute, and the source of every access in `memory_port_src`
(`graph/memory_view.hpp`). The pass checks each part:

| Part | Holds when | Code |
|---|---|---|
| `ports` | the accesses can be assigned to the declared ports | `memory-port-limit` |
| `wensize` | every partial write covers whole lanes | `memory-port-mask` |
| `lat` | every read has at least that many registers directly at its address plus directly after its data, all on the clock edge of the memory (`stage[N]` and `pipe[N]` count N) | `memory-port-lat` |

Two reads, or two writes, can use one port when they are never active at
different addresses (`Prover::equal_when` under both enables). A read and a
write can use one port when they are never active together
(`Prover::are_exclusive`). The hypotheses are the `assume` statements of the
definition, which `pass.formal` checks on its own. An `assume` that reads the
memory under check is not used, and a contradictory set is dropped. A condition
computed by an instance is followed into its body, and the callee's name is
added to `legalize_inlined`, so the compile cache rebuilds this graph when that
body changes. Register values are free: an exclusion that only holds in the
reachable states needs an `assume`. The inputs of a definition are free too. For
the body of a rolled loop, `pass/cprop/loop_hoist` therefore keeps the enables of
such a memory in the body.

A backtracking search assigns the accesses to the read, write and read-write
ports. It rejects an assignment where the data of a port reaches the address of
the same port in one cycle. When an assignment exists, the cell is rebuilt with
it:

- the address and data of a shared port are multiplexed by the enables;
- a read-write port is a read block and a write block with one address pin;
- the block order keeps the write priority, and a write that has to move past a
  later one gives up the lanes that one takes;
- a port whose accesses see different writes of the cycle reads the stored entry,
  and each access gets its own bypass.

The spec is then marked `checked`: a graph read back from a library is not
proven again, and `pass/satopt` does not merge its ports.

A report names the accesses that do not fit, reduced to a set where every one is
needed, with the source line of each. A question the prover does not settle
within its limits is reported as unproven, not as a conflict. The limits in
`Options` are counts, so a design always gives the same answer. With
`compile.memory_ports=warn` the cell keeps the ports its accesses need.

The whole-array read (`x = mem`) and store (`mem = x`) fit no port. The declared
reset value is the reset of the cell, not a port.

## Tests

`memport_test.cpp` builds cells by hand. The Pyrope cases are in
`inou/prp/tests` (`memory_port*`), and `lhd/tests/lhd_memory_ports_smoke.py` checks
the emitted ports, the reports and the compile cache.
