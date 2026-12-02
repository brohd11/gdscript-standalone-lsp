# Godot corpus conformance

These runners check the server against Godot's own GDScript integration tests,
`modules/gdscript/tests/scripts` in the Godot repository. Godot generates the
expected outputs itself, so they are the reference for what the server should
report. No Godot executable is needed.

```sh
make test-godot-corpus                 # diagnostics, every version
make test-godot-completion VERSION=4.7 # completion, one version
make godot-corpus-diff OLD=4.7 NEW=4.8 # what changed between two versions
```

## Versions

`versions.json` pins one corpus per supported Godot minor version to a commit.
`make godot-tests` fetches them into `build/godot-tests/<minor>/` as sparse,
shallow checkouts. A version marked `"blocking": false` reports results without
failing the run. Use that for a version that is not released yet, or one that is
still being brought up.

To move a version to a new patch release, change its `ref` and `commit`, run the
suites with `ARGS=--write-gaps`, and review the gap diff.

## What is compared

Diagnostics (`godot_corpus.py`) use every `.gd` with a `.out` under `parser/`,
`analyzer/` and `runtime/`, except `*.notest.gd` helpers:

| `.out` status | Expectation |
| --- | --- |
| `GDTEST_OK`, `GDTEST_RUNTIME_ERROR` | no LSP errors |
| `GDTEST_PARSER_ERROR` | at least one LSP error (the file gives only the first message, with no line) |
| `GDTEST_ANALYZER_ERROR` | LSP error lines equal the `>> ERROR at line N` lines |
| warnings (`~~ WARNING at line N: (CODE)`) | the same (line, code) pairs, for statuses where analysis passed |

The workspace copies the corpus and enables warnings as Godot's runner does: every
warning at warn level except `UNTYPED_DECLARATION` and `INFERRED_DECLARATION`.
Message text is report-only unless `--strict-messages` is given.

Completion (`godot_completion.py`) removes the `➡` caret from each
`completion/**/*.gd`, opens the text, requests completion there, and checks the
`.cfg` `include` and `exclude` lists by name. `insert_text`, `kind`, `location`,
`call_hint` and `forced` are not compared yet, and C# cases are skipped.

## Gap files

The pinned diagnostics corpora match completely: 610 cases for 4.6.3 and 496
cases for 4.7.2. Their diagnostic gap files are empty. Exact message wording is
still report-only, and completion maintains its separate gap files. The 4.8
corpus remains informational and non-blocking.

`gaps/<minor>.json` (diagnostics) and `gaps/<minor>-completion.json` record the
known differences, one case per line with its failure kinds. A run fails when:

- a case fails that is not listed,
- a listed case fails with different kinds, or
- a listed case now passes.

After fixing something, or after accepting a change, rewrite the file with
`make test-godot-corpus ARGS=--write-gaps` and review the diff. Existing
`reason` text is kept; fill it in when a gap is deliberate.

Useful while working on a gap: `ARGS="--filter analyzer/warnings -v"` runs the
matching cases and prints Godot's expected output next to the server's.

## Adding a Godot version

1. Add the version to `versions.json` with `"blocking": false`, then run `make godot-tests`.
2. Run `make godot-corpus-diff OLD=<previous> NEW=<new>`. Each `changed` or `added`
   case is a behaviour change. Implement it behind a target-version check
   (`GodotVersion`), so the older corpora keep passing. Godot sometimes merges
   small tests into grouped files, so check `removed` cases against the `added`
   ones before treating them as dropped behaviour.
3. Seed `gaps/<new>.json` with `--write-gaps` and work through it.
4. Set `"blocking": true` once the version is released and its gaps are reviewed.
