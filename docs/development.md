# Development

## Tests

The standalone build and test suite do not require Godot editor addons.

Run the core and JSON-RPC integration tests with:

```sh
make test
```

Run isolated diagnostic cases, live LSP warning updates, and the parser coverage
matrix with:

```sh
make test-diagnostics
```

The diagnostic suite is documented in
[`tests/diagnostics/README.md`](../tests/diagnostics/README.md). Compare stable
rule categories and parser results with a Godot 4.6 editor executable using:

```sh
make test-conformance GODOT=/path/to/godot
```

The conformance tests use temporary projects and do not run the test scripts or
launch the debugger.

Check diagnostics and completion against Godot's own GDScript test corpus for
every supported version (4.6, 4.7 and 4.8) with:

```sh
make test-godot-corpus
make test-godot-completion
```

These fetch pinned corpora on first use and need no Godot executable. Known
differences are tracked per version in `tests/conformance/gaps`. See
[`tests/conformance/README.md`](../tests/conformance/README.md) for the
comparison rules and how to add a Godot version.

Run `make benchmark-completion` for cold and cached outline, warm completion,
body-edit, incomplete member-chain, and declaration-edit latency distributions.
Set `BENCHMARK_PROJECT=.` to measure this repository at project scale. The
benchmark reports p50, p95, and maximum timings without a machine-dependent
pass/fail threshold.

## Parser dependency

`make deps` checks out the pinned tree-sitter-gdscript dependency and applies a
tracked compatibility patch. The patch supports Godot-valid inline `if` lambda
bodies, fixes indentation across comment-only lines and deeply nested blocks, accepts
Godot dictionary, node-path, enum, and abstract-function syntax, and uses Godot 4.6's
Unicode 16 identifier ranges.

Generated parser artifacts and shared identifier tables are checked in, so
normal builds do not require the tree-sitter generator. The current artifacts
were regenerated with tree-sitter CLI 0.26.3.

## Architecture

- `src/core` contains the engine-neutral C++20 parser, symbol graph, inheritance
  resolver, type inference, and query API.
- `src/lsp` implements LSP 3.17 JSON-RPC over standard input and output, plus
  loopback TCP adapters for POSIX and Windows.
- The separate [Godot consumer](https://github.com/brohd11/godot-gdscript-lsp)
  owns godot-cpp bindings, structural projections, and CodeEdit integration.
- `data` contains the reduced native API snapshots, one per supported Godot
  minor version (`godot-4.6-extension-api.json`, `godot-4.7-extension-api.json`).
  Generate one with `godot --headless --dump-extension-api`, then
  `tools/reduce_extension_api.py extension_api.json data/godot-<major>.<minor>-extension-api.json`.

Indexing uses several passes: scripts are parsed, global/path/UID class
identities are registered, script constants and qualified aliases are linked,
and inheritance edges are resolved and checked for cycles. Queries run against
the completed graph, independent of editor-created `GDScript` resources and
file load order.

Each document version owns an immutable `SourceLexicalMap`, shared with its
workspace clones. Diagnostics, recovery, caret analysis, and expression/path
helpers use this scanner to distinguish code from comments and string literals,
including ordinary and triple-quoted multiline strings, raw strings, StringNames,
and NodePaths. Offsets refer to the original UTF-8 source. Edits rebuild the map;
caret queries reuse it without rebuilding a string mask.

During editing, damaged function blocks are reparsed within lexical boundaries.
Recovered signatures and body syntax feed the normal symbol and semantic
queries, while the original whole-document tree remains available for
incremental edits.

## Releases

Push a version tag on a commit containing the release workflow:

```sh
git tag v0.3.0
git push origin v0.3.0
```

Every `v*` tag builds and tests macOS, Linux, and Windows packages, validates the
extracted archives, and publishes a GitHub release with generated notes and
checksums. Tags containing a hyphen, such as `v0.2.0-rc.1`, become prereleases.
A failed workflow can resume an incomplete draft; an already published release
is left unchanged. The workflow uses the built-in `GITHUB_TOKEN`.
