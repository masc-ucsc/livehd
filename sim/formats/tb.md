# `drv.tb.json`: the testbench manifest

`lhd sim` compiles the selected Pyrope tests into one native object, `drv.tb.o`, and writes this
manifest beside it in the simulator directory (`<workdir>/sim/`). The manifest names each test's
function and parameters, its state and frame sizes, and the DUT instances it binds. It also holds
the tables the runtime needs to report asserts, to print, to build strings and to draw unknown
literals. With observation options the setup also writes `drv.tb.trace.o`, the object a replay
runs. A replay's VCD records the inputs a test drives at every cycle, which is how they reach a
Lean run as `stim v1` ([vcd.md](vcd.md#the-inputs-of-a-native-vcd-as-a-stimulus)); the runtime has
no option of its own for it.

This page is written from the code. When the two disagree, the code is right: fix this page.

## Code

| Role | Code |
| --- | --- |
| Writer | `emit_elaborated` in [`sim/tb_llvm/elaborated.cpp`](../tb_llvm/elaborated.cpp): each test by `Test::emit`, its parameters by `Test::params`, the print and string tables by `write_format_sites`. `lhd sim` calls it (`sim_command` in [`lhd/lhd_kernel_sim.cpp`](../../lhd/lhd_kernel_sim.cpp)). |
| ABI | [`sim/runtime/tb_abi.hpp`](../runtime/tb_abi.hpp): the file names (`prp_tb::kManifest`, `kObject`, `kTraceObject`), the version constant `kNullableCheckpointSchema`, and the `Rt` struct the test functions take. |
| Reader | `lhd_simrt`'s `main` in [`sim/runtime/lhd_sim_llvm_rt.cpp`](../runtime/lhd_sim_llvm_rt.cpp), and `make_catalog` for observation (`instances`). |
| Other readers | `sim::run` in [`sim/driver/run.cpp`](../driver/run.cpp) reads `file`. `sim_command` checks that `eval_word` is present when `--run-only` asks for `sim.eval_counts`. `lhd_ckpt import-lhd` (`readSnapState` in [`pass/lean/tools/sim/lhd_ckpt.lean`](../../pass/lean/tools/sim/lhd_ckpt.lean)) reads each test's `instances` (`var`, `stem`, `base`) to import a native checkpoint ([ckpt.md](ckpt.md)). |
| Tests | [`sim/tb_llvm/elaborated_test.cpp`](../tb_llvm/elaborated_test.cpp); several `lhd/tests/lhd_sim_*_test.sh` scripts grep the manifest. |

## Version

`emit_elaborated` writes `schema_version` 4 (`prp_tb::kNullableCheckpointSchema`) and `kind`
`"sim_tb"`. The runtime does not check `kind`. It reads `schema_version` this way:

- absent: version 0; present but not an unsigned number: refused;
- below 2 (legacy): checkpoints without `tick_index`, `period` and `strings` are accepted, the
  checkpoint design identity covers the manifest only, and observation is refused ([ckpt.md](ckpt.md));
- 4 or more: when checkpoints are off, the test runs with no checkpoint callback at all (older
  objects assume a callable poll).

## Writing

`emit_elaborated` builds the manifest while it emits `drv.tb.o`. With trace output it emits
`drv.tb.trace.o` from a second build, whose manifest is not kept. The manifest is compact JSON,
written atomically (`file_utils::write_file_atomic`). With a cache salt, a file that already holds
the same bytes is left untouched.

## Top-level keys

| Key | Type | Meaning |
| --- | --- | --- |
| `schema_version` | number | 4. |
| `kind` | string | `"sim_tb"`. |
| `file` | string | The testbench's source file. |
| `tests` | objects | One per selected test, in order (below). |
| `duts` | strings | The stems of the DUTs the tests use, sorted. Each names a `<stem>.dut.json` ([dut.md](dut.md)). |

## A test

Keys in the order `Test::emit` writes them.

| Key | Type | Meaning |
| --- | --- | --- |
| `name` | string | The test's name. |
| `symbol` | string | Its function in `drv.tb.o`: `tb_<index>`. |
| `params` | objects | Its parameters, in order (below). |
| `state_words` | number | Size of the test's state, in 64-bit words: every DUT instance's words, end to end. |
| `frame_words` | number | Size of the frame the test spills its locals into (`Rt::frame`), in 64-bit words. |
| `instances` | objects | The DUT instances it binds, in order (below). |
| `asserts` | objects | One per assert site (below). `Rt::assert_fail` gets an index into it. |
| `prints` | objects | One per print site (below). `Rt::print` gets an index into it. |
| `strings` | objects | One per formatted string value, same shape as `prints`. `Rt::str` gets an index into it. |
| `unknowns` | objects | One per literal with `?` bits (below). `Rt::unknown` gets an index into it. |

The function is `int64_t tb_<n>(Rt* rt, uint64_t* state, const int64_t* args)` and returns the
number of failed asserts (`tb_abi.hpp`). Once `Rt::period` reaches `Rt::stop_period` it returns
instead of taking another DUT step, and leaves `prp_tb::kStopped` there: the runtime sets that
limit `sim.stop_after_fail` steps after the first failure.

### `params`

| Key | Type | Meaning |
| --- | --- | --- |
| `name` | string | The parameter's name. |
| `type` | string | `String`, `Bool`, `U<n>` or `S<n>`. |
| `required` | bool | It has no default. |
| `default` | string | The default's source text. Empty when `required`, or when `dynamic`. |
| `string` | bool | A `String` parameter. |
| `dynamic` | bool | The default is an expression the test computes at run time (into `Rt::resolved_params`). |
| `bits` | number | Its width in the argument ABI. An unsigned integer carries one more bit, a zero sign bit. |
| `string_default` | string or null | A `String` parameter's constant default, as a string. `null` otherwise. |

A run supplies parameters as `+name=value` arguments.

### `instances`

| Key | Type | Meaning |
| --- | --- | --- |
| `var` | string | The testbench's name for the instance. |
| `stem` | string | Its DUT's descriptor stem. |
| `base` | number | Its first word in the test's state. |
| `eval_word` | number | With `sim.eval_counts` only: its first counter word, `base` + the DUT's `words` + 1. |
| `eval_kernel_count` | number | With `sim.eval_counts` only: the number of its DUT's kernels. |

Each instance takes its DUT's `words` plus one word (`Test::instance`). With `sim.eval_counts`,
2 + 2 × (number of kernels) more words follow, starting at `eval_word`.

### `asserts`

| Key | Type | Meaning |
| --- | --- | --- |
| `line` | number | The source line. |
| `loc` | string | `file:line`, the file name without its directory. |
| `cond` | string | The condition's source text. |
| `msg` | string | The assert's message. |
| `lhs`, `rhs` | string | The two operands' source text, for a top-level comparison. |
| `op` | string | The comparison's operator. Empty for a plain condition. |
| `cmp` | bool | The condition is a top-level comparison. |
| `lhs_lit`, `rhs_lit` | bool | The operand is a literal: only its source is printed. |
| `lhs_bits`, `rhs_bits` | number | The operands' widths. |

`Rt::assert_fail` passes a comparison's two operands as signed 64-bit words; this table gives their
widths.

### `prints` and `strings`

| Key | Type | Meaning |
| --- | --- | --- |
| `prefix` | string | Text written before the formatted value. For a print, its location `file:line:<kind>:`. |
| `newline` | bool | The output ends the line. |
| `segs` | objects | The pieces, in order (below). |

A piece (`segs`):

| Key | Type | Meaning |
| --- | --- | --- |
| `hole` | bool | `true`: a value; `false`: literal text. |
| `text` | string | The literal text. |
| `base` | string | One letter, the radix of a value (`d` unless the format asks for another). |
| `bits` | number | The value's width. 0 for text. |
| `width` | number | The number of digits. |
| `sep` | bool | Digit separators. |

`Rt::print` and `Rt::str` pass each hole's value as whole 64-bit words, in order.

### `unknowns`

| Key | Type | Meaning |
| --- | --- | --- |
| `bits` | number | The literal's width. |
| `sign` | bool | A signed pattern. |
| `key` | number | A hash of the literal's source text. With the run's seed it picks the drawn value. |
| `known` | string | The literal's known bits: hex 64-bit words, low word first, separated by commas. |
| `mask` | string | Which bits are known, in the same form. |

`unknown_cb` writes `known` and, unless `sim.unknown_zero`, draws every bit outside `mask` from the
seed and `key`: once per run, never per use.
