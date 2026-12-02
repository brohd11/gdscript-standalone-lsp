# Features and diagnostics

The server implements incremental document synchronization, completion,
completion-item resolve, signature help, hover, definition, document symbols,
and push and pull diagnostics.

## Semantic model

The language service understands global classes, path- and UID-based
inheritance, qualified script aliases, script and scene resources, inner
classes, autoloads, typed containers, `:=` inference, inherited script and
native members, callables, signals, member and subscript chains, and unsaved
editor buffers.

Unsupported or ambiguous expressions resolve conservatively to `Variant` or an
unknown type. An untyped `var value = expression` remains dynamically typed,
although its initializer can still inform completion.

## Completion

Completion results are ranked by lexical scope and nearest-first inheritance.
Instance members precede type-level members at each level. Class receivers put
`new` first and omit instance-only members.

Callable items use Godot's compact `name()` or `name(…)` presentation.
Parameterized calls insert an opening parenthesis so clients with bracket
pairing place the cursor inside the call. At class scope, completion after
`func ` or `static func ` offers methods that can still be overridden and
inserts the full signature and a `pass` body.

Portable helpers provide expected enum values, extended type-hint names,
expected-type constructors, and method or property names used as strings.
Private members remain hidden until the typed prefix starts with `_`.

Each semantic completion item includes an opaque declaration ID in
`data.gdscriptLsp`. Clients can pass the item to `completionItem/resolve` for
declaration-backed detail and documentation.

## Diagnostics

Diagnostics cover syntax and structural errors, duplicate declarations,
inheritance failures, unknown or invalid types, typed assignments and returns,
known members and calls, argument count and types, invalid operators and casts,
typed array and dictionary operations, abstract classes, method override
signatures, static access, property accessors, declaration cycles, invalid
constant expressions, missing or nonconstant
`preload()` paths, and invalid control flow. Constant preload paths may be built
from other string constants, concatenation, formatting, and safe `String()`
construction. The lexical pass also checks string escapes and indentation.

The server avoids speculative errors for dynamic `Variant`, `Dictionary`, node
paths, and unresolved expressions. File-watch notifications and a portable disk
poll keep unopened files current without replacing unsaved editor buffers.

Warnings include unused and unassigned declarations, shadowing and confusable
usage, unreachable statements and match patterns, unsafe calls and casts,
numeric and enum conversions, await usage, tool/onready/export rules, and
no-effect expressions. See the [warning coverage catalog](../tests/diagnostics/warning_coverage.md)
for the categories exercised by the corpus and the remaining deferred warnings. Warning
levels and directory rules follow the GDScript settings in `project.godot`.

Use `@warning_ignore("unused_variable")` on a declaration or statement, or
`@warning_ignore_start(...)` and `@warning_ignore_restore(...)` around a region.
Suppression also applies when a warning is promoted to an error. Syntax and type
errors cannot be suppressed this way. Source warning names use underscores;
diagnostic codes use kebab-case.

## Compatibility

Godot 4.6 and 4.7 are supported, and conformance is tested against Godot's own
GDScript test suite for 4.6.3 and 4.7.2 (see `tests/conformance`). Diagnostics
have no remaining gaps under the corpus comparison rules. Completion matches 75
of 127 cases for each version: most differences are expected names that are not
suggested, concentrated in `get_node` paths and enum values in dictionaries. The target
version comes from the project's `project.godot`; see
[native API selection](configuration.md#native-api-selection). Newer, unmodeled
versions validate known annotations while accepting unknown annotation names. Older reduced API snapshots load conservatively and
omit operator, abstract-native-class, and read-only-property checks when the
required metadata is unavailable. Version 4.7 overrides inherit explicit parent
return types; the 4.6 behavior is retained for 4.6 projects.

Full warning parity and typed-dictionary and mutating-container-method checks
are not yet implemented.
