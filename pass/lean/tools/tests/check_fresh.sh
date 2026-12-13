#!/usr/bin/env bash
# check_fresh.sh <repository root> [<natives directory> <driver>...]: the build a test runs on was
# built from the current sources. Without a natives directory: formal/lean/.olean-dev, whose
# SOURCES.sha256 .build-proj.sh writes (every module it built). With one: each named driver's
# <driver>.sources.sha256 there, which build-opt.sh writes (every module linked into it, and its
# own source), and each driver links exactly its own import closure (lean_modules.py on its
# source alone): no module it does not import, so its binary does not depend on what else was
# built with it. Prints one FAIL line and the changed files (or the modules that differ), and
# exits 1, on a source that changed since the build, a file it lists that is gone, no list at all,
# or a link list other than the closure; prints nothing and exits 0 otherwise. The self-tests call
# it before their first driver run, so a stale build fails the test instead of passing on old code.
set -uo pipefail
R=$1; shift
check() { # <list> <what>
  local list=$1 what=$2 bad
  [[ -s "$list" ]] || { echo "FAIL: stale $what: $list is missing (rebuild: formal/lean/.build-proj.sh or build-opt.sh)"; return 1; }
  bad=$(cd "$R" && sha256sum --quiet -c "$list" 2>&1) \
    || { echo "FAIL: stale $what: sources changed since it was built (rebuild it):"; echo "$bad" | head -10; return 1; }
}
# own <list> <what>: the modules the list names (every line but the last, the driver's source) are
# the driver's own import closure
own() {
  local list=$1 what=$2 bad
  bad=$(python3 - "$R" "$list" <<'PY'
import os, subprocess, sys
repo, lst = sys.argv[1], sys.argv[2]
lines = [l.split(None, 1)[1].strip() for l in open(lst) if l.strip()]
listed, drv = set(lines[:-1]), os.path.normpath(os.path.join(repo, lines[-1]))
tsv = os.path.join(repo, 'formal/lean/Futamura_Projection_Scripts/source_roots.tsv')
roots = dict(l.rstrip('\n').split('\t') for l in open(tsv) if l.strip() and not l.startswith('#'))
r = subprocess.run([sys.executable, os.path.join(repo, 'formal/lean/Futamura_Projection_Scripts/lean_modules.py'), drv],
                   capture_output=True, text=True)
if r.returncode:
    print(f'lean_modules.py failed on {lines[-1]}: {r.stderr.strip()}'); sys.exit(1)
def src(m):
    if m.startswith('LeanSemanticPrimitives/'): return f'formal/lean/{m}.lean'
    if m.startswith('HDLProof/'): return f'pass/lean/tools/{m}.lean'
    return f"{roots[m.split('/')[0]]}/{m}.lean"
closure = {src(m) for m in r.stdout.split()}
extra, missing = sorted(listed - closure), sorted(closure - listed)
if extra or missing:
    for f in extra[:10]: print(f'  linked, not imported: {f}')
    for f in missing[:10]: print(f'  imported, not linked: {f}')
    print(f'  ({len(extra)} linked but not imported, {len(missing)} imported but not linked)')
    sys.exit(1)
PY
) || { echo "FAIL: $what does not link exactly its own import closure (rebuild it with build-opt.sh):"; echo "$bad"; return 1; }
}
if [[ $# -eq 0 ]]; then
  check "$R/formal/lean/.olean-dev/SOURCES.sha256" ".olean-dev"
else
  NATD=$1; shift
  for d in "$@"; do
    check "$NATD/$d.sources.sha256" "native $d in $NATD" || exit 1
    own "$NATD/$d.sources.sha256" "native $d in $NATD" || exit 1
  done
fi
