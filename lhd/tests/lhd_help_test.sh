#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `lhd help` / `lhd <command> --help`: the help surface contract.
#   1. `lhd help X` renders identically to `lhd X --help` for every command and
#      sub-command (including the `formal lec` alias).
#   2. `lhd X Y --help` shows Y's own page, not X's generic overview.
#   3. --diag-fmt selects the rendering, in every case: pretty prints the human
#      page, jsonl prints the machine record (schema_version=1). auto == jsonl
#      here (stdout is piped), so pretty is forced where the human page is under
#      test.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_help_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# Strict JSON validation when python3 is available (a shell glob only checks the
# shape); a no-op fallback keeps the test hermetic where python3 is absent.
HAVE_PY=0
command -v python3 >/dev/null 2>&1 && HAVE_PY=1
json_ok() {  # $1 = candidate JSON text
  [ "$HAVE_PY" = 0 ] && return 0
  printf '%s' "$1" | python3 -c 'import sys,json;json.loads(sys.stdin.read())' >/dev/null 2>&1
}

# Every real command + the pass/pyrope/formal sub-commands. This is the COMMAND
# help surface — the subject of the three guarantees. Deliberately excluded:
#   * lsp / semdiff — retired top-level spellings (`lhd lsp`/`lhd semdiff` error
#     with a migration hint); kept only as `lhd help` aliases (tested in §8).
#   * emit-kinds (verilog/ln/lg/...), dump, config — these
#     are `lhd describe` items (JSON records by design, no pretty page); reaching
#     them via `lhd help X` is a describe courtesy, not a command help page.
CMDS=("" compile lec formal scan tool pyrope pass sim synth list describe version \
      "tool cat" "tool grep" "tool diff" "tool tree" "tool sta" "tool memory" "tool register" "tool pipe" \
      "pass color" "pass partition" "pass single_edge" "pass satopt" "pass abc" "pass opentimer" "pass formal" \
      "pass liberty" "pass semdiff" "pass analyze" \
      "pyrope fmt" "pyrope lsp" "formal verify" "formal lec")

# Every check below reads one of ~140 distinct help invocations, most of them
# several times. lhdc runs each distinct argument list ONCE and replays its
# combined stdout/stderr and exit status afterwards; the distinct invocations
# are prefetched in parallel. A -c dbg lhd spends ~1 s in dynamic-linker
# startup per process, so this keeps the test well inside its debug budget
# without dropping any check.
# Start empty: a reused TEST_TMPDIR must never replay another binary's output.
rm -rf "$W/cache"
mkdir -p "$W/cache"
lhdc() {
  local key tmp
  key=$(printf '%s\n' "$@" | cksum | tr -s ' ' '_')
  if [ ! -f "$W/cache/$key.rc" ]; then
    # One temporary name per writer (bash 3.2 has no $BASHPID).
    tmp=$(mktemp "$W/cache/$key.tmp.XXXXXX") || fail "mktemp"
    "$LHD" "$@" >"$tmp.out" 2>&1
    echo $? >"$tmp.rc"
    mv "$tmp.out" "$W/cache/$key.out"
    mv "$tmp.rc" "$W/cache/$key.rc"
    rm -f "$tmp"
  fi
  cat "$W/cache/$key.out"
  return "$(cat "$W/cache/$key.rc")"
}
PREFETCH=()
for mode in pretty jsonl; do
  for X in "${CMDS[@]}"; do
    PREFETCH+=("help $X --diag-fmt $mode" "$X --help --diag-fmt $mode")
  done
  for alias in lsp semdiff tools; do
    PREFETCH+=("help $alias --diag-fmt $mode")
  done
  PREFETCH+=("tools --help --diag-fmt $mode")
done
PREFETCH+=("describe sim" "describe pyrope")
running=0
for line in "${PREFETCH[@]}"; do
  # shellcheck disable=SC2086  # each line is one word-split command, like the checks
  (set -f; lhdc $line >/dev/null) &
  running=$((running + 1))
  if [ "$running" -ge 8 ]; then
    wait
    running=0
  fi
done
wait

# ---------------------------------------------------------------------------
# 1. `lhd help X` == `lhd X --help`, in BOTH render modes.
# ---------------------------------------------------------------------------
for mode in pretty jsonl; do
  for X in "${CMDS[@]}"; do
    a=$(lhdc help $X --diag-fmt $mode 2>&1); ra=$?
    b=$(lhdc $X --help --diag-fmt $mode 2>&1); rb=$?
    [ "$ra" = "$rb" ] || fail "help '$X' ($mode): exit $ra vs $rb"
    [ "$a" = "$b" ] || fail "help '$X' ($mode): 'help X' != 'X --help'"$'\n'"help X:  $a"$'\n'"X --help: $b"
    [ "$ra" = "0" ] || fail "help '$X' ($mode): non-zero exit $ra"
  done
done

# ---------------------------------------------------------------------------
# 2. --diag-fmt selects the format in every case.
#    pretty  -> human page (does NOT start with '{'; a command page has "usage:")
#    jsonl   -> one JSON object with schema_version=1
# ---------------------------------------------------------------------------
for X in "${CMDS[@]}"; do
  p=$(lhdc help $X --diag-fmt pretty 2>&1)
  j=$(lhdc help $X --diag-fmt jsonl 2>&1)
  case "$p" in
    '{'*) fail "help '$X' --diag-fmt pretty leaked JSON: $p" ;;
  esac
  case "$j" in
    '{'*'"schema_version":1'*'}') ;;
    *) fail "help '$X' --diag-fmt jsonl is not a schema_version=1 record: $j" ;;
  esac
  json_ok "$j" || fail "help '$X' --diag-fmt jsonl is not valid JSON: $j"
done

# A command page (pretty) carries its OWN "usage: lhd <command>" line — grepping
# the full topic (not a bare "usage:") so a page that collapsed to the general
# overview (whose usage line is "usage: lhd [flags] <command>") is caught.
for X in compile lec formal scan tool sim "pass abc" "pyrope fmt"; do
  lhdc help $X --diag-fmt pretty 2>&1 | grep -qF "usage: lhd $X" \
    || fail "help '$X' pretty is missing its own 'usage: lhd $X ...' line"
done

# ---------------------------------------------------------------------------
# 3. Sub-command help is SPECIFIC: `lhd pass abc --help` is the abc page, not
#    the generic `lhd pass` overview.
# ---------------------------------------------------------------------------
for pair in "tool cat" "tool grep" "tool diff" "tool tree" "tool sta" "tool memory" "tool register" "tool pipe" \
            "pass color" "pass partition" "pass single_edge" "pass satopt" "pass abc" "pass opentimer" "pass formal" \
            "pass liberty" "pass semdiff" "pass analyze" \
            "pyrope fmt" "pyrope lsp" "formal verify"; do
  # jsonl: the record's "name" is the two-word sub-command.
  lhdc $pair --help --diag-fmt jsonl 2>&1 | grep -qF "\"name\":\"$pair\"" \
    || fail "'$pair --help' (jsonl) name is not '$pair'"
  # and it differs from the parent overview.
  parent=${pair%% *}
  s=$(lhdc $pair --help --diag-fmt jsonl 2>&1)
  p=$(lhdc $parent --help --diag-fmt jsonl 2>&1)
  [ "$s" != "$p" ] || fail "'$pair --help' is identical to the '$parent' overview (not specific)"
done

# The abc pretty page names abc, not just the pass overview.
lhdc pass abc --help --diag-fmt pretty 2>&1 | grep -q 'lhd pass abc' \
  || fail "pass abc --help pretty is not the abc page"

# Every runnable leaf has usage/flags/examples. A leaf with registered --set
# options also has an options section, capped at five inline entries; leaves
# with no --set namespace do not print an empty options section.
OPTION_LEAVES=(compile lec "formal verify" "formal lec" sim \
               "pass color" "pass partition" "pass abc" \
               "pass opentimer" "pass formal" "pass liberty" "pass semdiff" "pass analyze" "pass satopt")
NO_OPTION_LEAVES=("pass single_edge" scan "tool cat" "tool grep" "tool diff" "tool tree" "tool sta" "tool memory" "tool register" "tool pipe" \
                  "pyrope fmt" "pyrope lsp" list describe version)
for X in "${OPTION_LEAVES[@]}"; do
  page=$(lhdc help $X --diag-fmt pretty 2>&1)
  for sec in 'usage:' 'flags:' 'examples:' 'options ('; do
    echo "$page" | grep -qF "$sec" || fail "help '$X' is missing the '$sec' section"
  done
  shown=$(echo "$page" | grep -cE '^  [[:alnum:]_.-]+=[^ ]* +# ')
  [ "$shown" -ge 1 ] || fail "help '$X' options section lists no options"
  [ "$shown" -le 5 ] || fail "help '$X' options section lists $shown options (maximum 5)"
done
for X in "${NO_OPTION_LEAVES[@]}"; do
  page=$(lhdc help $X --diag-fmt pretty 2>&1)
  for sec in 'usage:' 'flags:' 'examples:'; do
    echo "$page" | grep -qF "$sec" || fail "help '$X' is missing the '$sec' section"
  done
  echo "$page" | grep -qF 'options (' && fail "help '$X' has an options section but no --set options"
done

# `tool` is a dispatcher like `formal`; each verb has a focused page and JSON
# record, with no flags leaking from sibling verbs.
TOOLS=$({ lhdc tool --help --diag-fmt pretty; } 2>&1)
echo "$TOOLS" | grep -q '^subcommands:' || fail "tool family page must list its subcommands"
for verb in cat grep diff tree sta memory register pipe; do
  echo "$TOOLS" | grep -qE "^  $verb " || fail "tool family page omits '$verb'"
done
CAT=$({ lhdc tool cat --help --diag-fmt pretty; } 2>&1)
GREP=$({ lhdc tool grep --help --diag-fmt pretty; } 2>&1)
DIFF=$({ lhdc tool diff --help --diag-fmt pretty; } 2>&1)
TREE=$({ lhdc tool tree --help --diag-fmt pretty; } 2>&1)
echo "$CAT"  | grep -q -- '--invert-match' && fail "tool cat help leaked grep's --invert-match"
echo "$CAT"  | grep -q -- '--match'        && fail "tool cat help leaked diff's --match"
echo "$GREP" | grep -q -- '--invert-match' || fail "tool grep help omits --invert-match"
echo "$DIFF" | grep -q -- '--match'        || fail "tool diff help omits --match"
echo "$DIFF" | grep -q -- '--structural'   || fail "tool diff help omits --structural"
echo "$TREE" | grep -q -- 'kind:<X>'       || fail "tool tree help omits kind selectors"
GREPJ=$({ lhdc tool grep --help --diag-fmt jsonl; } 2>&1)
DIFFJ=$({ lhdc tool diff --help --diag-fmt jsonl; } 2>&1)
TREEJ=$({ lhdc tool tree --help --diag-fmt jsonl; } 2>&1)
echo "$GREPJ" | grep -q '"name":"invert-match"' || fail "tool grep JSON omits the pretty page's --invert-match"
echo "$DIFFJ" | grep -q '"name":"match"'        || fail "tool diff JSON omits the pretty page's --match"
echo "$DIFFJ" | grep -q '"name":"structural"'   || fail "tool diff JSON omits the pretty page's --structural"
echo "$TREEJ" | grep -q '"name":"target".*"repeatable":true' \
  || fail "tool tree JSON omits the pretty page's repeatable kind selector"

# ---------------------------------------------------------------------------
# 4. `formal lec` is a behavior-preserving alias of `lec`: its help IS lec help.
# ---------------------------------------------------------------------------
for mode in pretty jsonl; do
  a=$(lhdc formal lec --help --diag-fmt $mode 2>&1)
  b=$(lhdc lec --help --diag-fmt $mode 2>&1)
  [ "$a" = "$b" ] || fail "formal lec --help ($mode) != lec --help ($mode)"
  c=$(lhdc help formal lec --diag-fmt $mode 2>&1)
  [ "$c" = "$b" ] || fail "help formal lec ($mode) != lec --help ($mode)"
done

# `formal` is a FAMILY: its page lists the subcommands and stays short, while each
# subcommand page is its own. `formal --help` used to print the verify page
# verbatim, so neither `verify` nor `lec` had a page of its own.
FAM=$(lhdc formal --help --diag-fmt pretty 2>&1)
VER=$(lhdc formal verify --help --diag-fmt pretty 2>&1)
LEC=$(lhdc formal lec --help --diag-fmt pretty 2>&1)
[ "$FAM" != "$VER" ] || fail "formal --help must not be the verify page"
[ "$FAM" != "$LEC" ] || fail "formal --help must not be the lec page"
[ "$VER" != "$LEC" ] || fail "formal verify --help must not be the lec page"
echo "$FAM" | grep -q 'subcommands:'          || fail "the formal family page must list its subcommands: $FAM"
echo "$FAM" | grep -q 'lhd formal verify'     || fail "the formal family page must name verify: $FAM"
echo "$FAM" | grep -q 'lhd formal lec'        || fail "the formal family page must name lec: $FAM"
# ...and it is SHORT: the family page is a signpost, not a copy of a subcommand page
[ "$(echo "$FAM" | wc -l)" -lt "$(echo "$VER" | wc -l)" ] \
  || fail "the formal family page must be shorter than the verify page"
# each runnable page carries the four common sections
for sec in 'usage:' 'flags:' 'examples:' 'options ('; do
  echo "$VER" | grep -qF "$sec" || fail "formal verify --help is missing the '$sec' section"
  echo "$LEC" | grep -qF "$sec" || fail "formal lec --help is missing the '$sec' section"
done
# the verify page documents its test-unit face; the lec page must not claim it
echo "$VER" | grep -q -- '--list-tests' || fail "formal verify --help must document --list-tests"
echo "$LEC" | grep -q -- '--list-tests' && fail "lec has no test blocks; its page must not document --list-tests"
# an unknown subcommand is named, not silently rendered as the family page
lhdc help formal bogus --diag-fmt pretty >/dev/null 2>&1 \
  && fail "help formal bogus must fail"

# ---------------------------------------------------------------------------
# 5. `help sim` is the sim COMMAND, distinct from the `sim` emit-kind describe
#    returns (the collision the jsonl help path must resolve correctly).
# ---------------------------------------------------------------------------
simj=$(lhdc help sim --diag-fmt jsonl 2>&1)
echo "$simj" | grep -q 'test` blocks' || fail "help sim (jsonl) is not the sim command record"
# The machine record must document the same probe flags as the pretty page /
# parse_args (the jsonl record was once missing probe-from/probe-to).
for f in probe-from probe-to vcd-from vcd-to; do
  echo "$simj" | grep -qF "\"name\":\"$f\"" || fail "sim record (jsonl) missing the --$f flag"
done
lhdc describe sim 2>&1 | grep -q 'The simulator directory' \
  || fail "describe sim should still be the sim emit-kind record"
# Same collision for `pyrope` (command family vs emit-kind).
lhdc help pyrope --diag-fmt jsonl 2>&1 | grep -q 'developer tools' \
  || fail "help pyrope (jsonl) is not the pyrope overview record"
lhdc describe pyrope 2>&1 | grep -q 'Pyrope source' \
  || fail "describe pyrope should still be the pyrope emit-kind record"

# ---------------------------------------------------------------------------
# 6. The general page: pretty lists commands, jsonl carries a commands array,
#    and neither face omits a real command (pretty & jsonl must not diverge on
#    the command set — e.g. `formal` must appear on BOTH).
# ---------------------------------------------------------------------------
gp=$(lhdc help --diag-fmt pretty 2>&1)
gj=$(lhdc help --diag-fmt jsonl 2>&1)
echo "$gp" | grep -q '^commands:' || fail "general help (pretty) is missing the 'commands:' section"
echo "$gj" | grep -q '"commands":\[' || fail "general help (jsonl) is missing the commands array"
for c in compile sim lec formal scan tool pyrope pass list describe version; do
  echo "$gp" | grep -qE "^  $c " || fail "general help (pretty) omits the '$c' command"
  echo "$gj" | grep -qF "\"name\":\"$c\"" || fail "general help (jsonl) omits the '$c' command"
done
# `lhd help` and `lhd --help` are the same general page.
[ "$(lhdc --help --diag-fmt pretty 2>&1)" = "$gp" ] || fail "lhd --help != lhd help (general page)"

# ---------------------------------------------------------------------------
# 7. An unknown sub-command is a clean error in both modes (non-zero, hint).
# ---------------------------------------------------------------------------
lhdc pass bogus --help --diag-fmt jsonl >"$W/o7" 2>&1 && fail "pass bogus --help must be non-zero"
grep -q "unknown pass subcommand 'bogus'" "$W/o7" || fail "pass bogus --help: hint missing -> $(cat "$W/o7")"

# ---------------------------------------------------------------------------
# 8. Help aliases route to the canonical page in BOTH modes.
#    lsp -> `pyrope lsp`, semdiff -> `pass semdiff`, tools -> `tool`.
# ---------------------------------------------------------------------------
for mode in pretty jsonl; do
  [ "$(lhdc help lsp --diag-fmt $mode 2>&1)" = "$(lhdc help pyrope lsp --diag-fmt $mode 2>&1)" ] \
    || fail "help lsp ($mode) != help pyrope lsp"
  [ "$(lhdc help semdiff --diag-fmt $mode 2>&1)" = "$(lhdc help pass semdiff --diag-fmt $mode 2>&1)" ] \
    || fail "help semdiff ($mode) != help pass semdiff"
  # `tools` is the accepted alias for `tool`: help parity must hold on both
  # spellings, and `lhd help tools` must match `lhd tools --help`.
  [ "$(lhdc help tools --diag-fmt $mode 2>&1)" = "$(lhdc help tool --diag-fmt $mode 2>&1)" ] \
    || fail "help tools ($mode) != help tool"
  a=$(lhdc help tools --diag-fmt $mode 2>&1); ra=$?
  b=$(lhdc tools --help --diag-fmt $mode 2>&1); rb=$?
  { [ "$a" = "$b" ] && [ "$ra" = "$rb" ] && [ "$ra" = "0" ]; } \
    || fail "help tools ($mode) != tools --help (rc $ra/$rb)"
done

echo "PASS: lhd help / --help parity, sub-command specificity, aliases, --diag-fmt pretty|jsonl"
