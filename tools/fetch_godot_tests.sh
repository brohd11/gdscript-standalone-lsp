#!/usr/bin/env sh
# Fetch Godot's GDScript integration-test corpus for each version pinned in
# tests/conformance/versions.json. Each corpus is a sparse, shallow checkout of
# modules/gdscript/tests/scripts at the pinned commit, plus the Godot sources the
# runners read (the warning name table and the test runner itself).
#
# usage: tools/fetch_godot_tests.sh [OUT_DIR] [MINOR|all]
set -eu

script_dir="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
root="$(dirname "$script_dir")"
out_dir="${1:-$root/build/godot-tests}"
selection="${2:-all}"
manifest="$root/tests/conformance/versions.json"

# Emits "minor ref commit" lines for the selected versions.
entries="$(python3 - "$manifest" "$selection" <<'PY'
import json, sys
manifest = json.load(open(sys.argv[1], encoding='utf-8'))
selection = sys.argv[2]
versions = manifest['versions']
if selection != 'all' and selection not in versions:
    sys.exit(f'unknown version {selection!r}; known: {", ".join(versions)}')
for minor, entry in versions.items():
    if selection in ('all', minor):
        print(minor, entry['ref'], entry['commit'])
PY
)"
repository="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["repository"])' "$manifest")"
sparse_paths="$(python3 -c 'import json,sys; m=json.load(open(sys.argv[1])); print(" ".join("/" + p for p in [m["corpus_path"] + "/", *m["reference_files"]]))' "$manifest")"

mkdir -p "$out_dir"
echo "$entries" | while read -r minor ref commit; do
	target="$out_dir/$minor"
	if [ -d "$target/.git" ] && [ "$(git -C "$target" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
		echo "$minor: $ref ($commit) already present"
		continue
	fi
	rm -rf "$target"
	mkdir -p "$target"
	git -C "$target" init -q
	git -C "$target" remote add origin "$repository"
	# shellcheck disable=SC2086 # sparse_paths is a space-separated list
	git -C "$target" sparse-checkout set --no-cone $sparse_paths
	git -C "$target" fetch -q --depth 1 --filter=blob:none origin "$commit"
	git -C "$target" checkout -q FETCH_HEAD
	echo "$minor: fetched $ref ($commit)"
done
