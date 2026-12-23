# `tests/style/` — style-hint tests

Pins `lhd pyrope style` (analyzer: [`inou/prp/pyrope_style.cpp`](../../pyrope_style.cpp),
CLI: `lhd/lhd_pyrope.cpp`). The counterpart of [`tests/warnings/`](../warnings/) for
source-only style hints: every `*.prp` here auto-generates a `prp-style-<name>`
`bazel test` target (see `inou/prp/BUILD`), driven by `tests/pyrope_test.py` and
`PrpRunner.run_style`. Without these a regression in a rule would pass silently.

## Header

```
/*
:name: <test name>
:type: style
:style: <rule code> [<rule code> ...]     (or `none` for a clean file)
:style_args: <extra CLI args>             optional, e.g. --min-repeats 3
:message: <regex on the finding message(s)>   optional
:help:    <regex on the finding hint(s)>      optional
*/
```

- `lhd pyrope style FILE --diag-fmt json` must report **exactly** the listed rule
  codes (no more, no fewer) and exit 2 (0 for `none`). A partial parse, an
  error, or any other warning fails the test: a fixture only has to *parse*,
  nothing is compiled. The port-type rules (`clock-port-type`, `reset-port-type`)
  and `unneeded-backtick` are warning-severity findings and count as rule codes.
- Every hint must name its silencing tag, `// prp-style-allow <code>`.
- `locate_style_<code>` in a comment pins the line where that rule's finding
  starts (same idea as `locate_error_here` / `locate_warning_here`).

## What is covered

One fixture per rule (`repeated-code`, `likely-unrolled-loop`, `whole-tuple-copy`,
`flattened-bundle-arguments`, `single-destination-conditional`, `hardcoded-reset`,
`reset-port-type`, `clock-port-type`, `unneeded-backtick`, `narrow-scoped-mut`, `redundant-alias`, `compact-bit-packing`), the
forwarded clock/reset shape (`clock_reset_forwarded`) and its near-misses
(`clock_reset_clean`), the `match` form of `single-destination-conditional`
(`single_destination_match`), plus the reset near-miss (`reset_clean`), the active-low hint, the "all three hints" shape
(`reset_hand_written_u1`, the twin of `tests/equiv/struct_top_port.prp`), and the
`prp-style-allow` scoping rules (`allow_scope`, `allow_file_scope`).

The remaining negatives are pinned in `lhd/tests/lhd_style_test.py` instead of as
fixtures here: the `match` near-misses, the reset negatives (a port that also feeds
data, a later write beating the clear, a whole-array clear, a latch), and the
const/packing near-misses and complete-array form. The same file covers the CLI
regressions: def/use escapes, retained bits, widths, ordering, side effects,
silencing and partial parses.

To add a rule: add a positive fixture, a near-miss `none` fixture, and extend
`lhd/tests/lhd_style_test.py` for the detailed corner cases.

The opt-in `--register-order` check reports a later read of the same register
or overlapping field. Its notes point to the write and declaration. A same-cycle
read may be intentional. The check uses lexical order and skips separate arms of
a conditional. The default style checks remain enabled.

For `whole-tuple-copy`, the checker compares locally resolved port shapes and
requires coverage of their leaves. If it cannot resolve a shape (for example,
an imported type), the report requests a manual check. The CLI tests cover
partial and mismatched shapes as well as the optional register report.
