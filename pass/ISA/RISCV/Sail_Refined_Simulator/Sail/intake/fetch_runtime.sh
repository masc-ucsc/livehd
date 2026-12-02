#!/usr/bin/env bash
# fetch_runtime.sh: put lean-sail, the runtime library the generated model imports (`import Sail`),
# into ../runtime: upstream at a pinned commit, plus this folder's patches/lean-sail/*.patch.
#
# lean-sail is not vendored (its repository carries no licence file), so it is fetched, as LiveHD
# fetches its other external code with small patches. lake builds ../runtime as the library `Sail`
# (formal/lean/lakefile.toml). Run this once before `lake build LeanRV32IMC`; it does nothing when
# ../runtime already holds this commit with these patches (the stamp ../runtime/.stamp).
#
#   LEAN_SAIL_URL  where to fetch from (default the upstream repository; a local clone works offline)
#
# Exit 0 when ../runtime is ready, 1 on any failure (../runtime is then left as it was).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST="$(cd "$HERE/.." && pwd)/runtime"
URL="${LEAN_SAIL_URL:-https://github.com/rems-project/lean-sail}"
REV=79b4d08505af29d88b3918f32d29840fae1fa191   # tag v4: the API Sail 0f70ee47's Lean backend emits for

shopt -s nullglob
patches=("$HERE"/patches/lean-sail/*.patch)
stamp="$REV $(cat "${patches[@]}" | sha256sum | cut -d' ' -f1)"
if [[ -f "$DEST/.stamp" && "$(cat "$DEST/.stamp")" == "$stamp" ]]; then
  echo "lean-sail runtime up to date ($REV)"
  exit 0
fi

tmp="$DEST.tmp.$$"
trap 'rm -rf "$tmp"' EXIT
rm -rf "$tmp"
mkdir -p "$tmp/src" "$tmp/out"
git -C "$tmp/src" init -q
git -C "$tmp/src" fetch -q --depth 1 "$URL" "$REV"
git -C "$tmp/src" checkout -q FETCH_HEAD
got="$(git -C "$tmp/src" rev-parse HEAD)"
[[ "$got" == "$REV" ]] || { echo "fetch_runtime: got $got, expected $REV" >&2; exit 1; }
cp -r "$tmp/src/Sail.lean" "$tmp/src/Sail" "$tmp/out/"
for p in "${patches[@]}"; do
  patch -s -p1 -d "$tmp/out" < "$p" || { echo "fetch_runtime: $(basename "$p") does not apply" >&2; exit 1; }
done
echo "$stamp" > "$tmp/out/.stamp"
rm -rf "$DEST"
mv "$tmp/out" "$DEST"
echo "lean-sail runtime fetched: $REV + ${#patches[@]} patch(es) -> $DEST"
