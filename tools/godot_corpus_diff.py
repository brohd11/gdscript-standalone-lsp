#!/usr/bin/env python3
"""List the behaviour changes between two Godot GDScript test corpora.

    tools/godot_corpus_diff.py 4.6 4.7 [--corpus-dir build/godot-tests] [--show-diff]

Arguments are minor versions from tests/conformance/versions.json (fetched with
`make godot-tests`). A case is a test script with its expected output (.out) or
completion config (.cfg). Cases are reported as:

  changed   same path, different expected output: a behaviour change to gate by version
  added     only in the newer corpus: new behaviour or new coverage
  removed   only in the older corpus
  moved     same script and expectation under a different path (no behaviour change)

Every `changed` or `added` case is a work item for the newer version. Implement it
behind a version check so the older corpus keeps passing.
"""
import argparse
import collections
import difflib
import hashlib
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / 'tests/conformance/versions.json'


def load_cases(corpus):
    """{relative script path: (script text, expectation text, expectation suffix)}"""
    cases = {}
    for script in corpus.rglob('*.gd'):
        if script.name.endswith('.notest.gd'):
            continue
        for suffix in ('.out', '.cfg'):
            expectation = script.with_suffix(suffix)
            if expectation.exists():
                cases[script.relative_to(corpus).as_posix()] = (
                    script.read_text(encoding='utf-8'), expectation.read_text(encoding='utf-8'), suffix)
                break
    return cases


def fingerprint(case):
    script, expectation, _ = case
    return hashlib.sha256((script + '\0' + expectation).encode('utf-8')).hexdigest()


def group(paths):
    grouped = collections.defaultdict(list)
    for path in sorted(paths):
        grouped['/'.join(path.split('/')[:2])].append(path)
    return grouped


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('old')
    parser.add_argument('new')
    parser.add_argument('--corpus-dir', type=pathlib.Path, default=ROOT / 'build/godot-tests')
    parser.add_argument('--show-diff', action='store_true', help='print expectation diffs for changed cases')
    parser.add_argument('--json', action='store_true', help='print the result as JSON')
    args = parser.parse_args()

    manifest = json.loads(MANIFEST.read_text(encoding='utf-8'))
    corpora = {}
    for minor in (args.old, args.new):
        if minor not in manifest['versions']:
            raise SystemExit(f'unknown version {minor!r}; known: {", ".join(manifest["versions"])}')
        corpus = args.corpus_dir / minor / manifest['corpus_path']
        if not corpus.is_dir():
            raise SystemExit(f'{minor}: corpus not found at {corpus}; run `make godot-tests`')
        corpora[minor] = load_cases(corpus)
    old, new = corpora[args.old], corpora[args.new]

    changed = [path for path in old.keys() & new.keys() if old[path][1] != new[path][1]]
    script_only = [path for path in old.keys() & new.keys()
                   if old[path][1] == new[path][1] and old[path][0] != new[path][0]]
    only_old = old.keys() - new.keys()
    only_new = new.keys() - old.keys()

    # A case that keeps its script and expectation but changes path is a move.
    old_prints = collections.defaultdict(list)
    for path in only_old:
        old_prints[fingerprint(old[path])].append(path)
    moved = []
    for path in sorted(only_new):
        candidates = old_prints.get(fingerprint(new[path]))
        if candidates:
            moved.append((candidates.pop(0), path))
    moved_old = {source for source, _ in moved}
    moved_new = {target for _, target in moved}
    removed = sorted(only_old - moved_old)
    added = sorted(only_new - moved_new)

    old_ref = manifest['versions'][args.old]['ref']
    new_ref = manifest['versions'][args.new]['ref']
    if args.json:
        print(json.dumps({'old': old_ref, 'new': new_ref, 'changed': sorted(changed), 'added': added,
                          'removed': removed, 'moved': moved, 'script_only': sorted(script_only)}, indent=2))
        return 0

    print(f'{old_ref} -> {new_ref}: {len(changed)} changed, {len(added)} added, {len(removed)} removed, '
          f'{len(moved)} moved, {len(script_only)} script-only edits')
    for title, paths in (('changed', changed), ('added', added), ('removed', removed)):
        if not paths:
            continue
        print(f'\n{title}:')
        for directory, items in group(paths).items():
            print(f'  {directory} ({len(items)})')
            for path in items:
                print(f'    {path}')
                if title == 'changed' and args.show_diff:
                    diff = difflib.unified_diff(old[path][1].splitlines(), new[path][1].splitlines(),
                                                old_ref, new_ref, lineterm='', n=0)
                    for line in list(diff)[2:]:
                        print(f'        {line}')
    if moved:
        print('\nmoved:')
        for directory, items in group(target for _, target in moved).items():
            print(f'  {directory} ({len(items)})')
    if script_only:
        print('\nscript-only edits (same expected output):')
        for path in sorted(script_only):
            print(f'    {path}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
