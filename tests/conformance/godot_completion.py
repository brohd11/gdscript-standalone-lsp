#!/usr/bin/env python3
"""Check LSP completion against the completion cases in Godot's GDScript corpus.

Each `completion/**/foo.gd` marks the caret with `➡`, and `foo.cfg` lists the
options that must (`include`) and must not (`exclude`) be offered. Godot's
test_completion.h replaces the first `➡` with the caret, so this runner removes
it, opens the text and requests completion there.

Options are matched by name. Godot's `display` adds `(…)` or `()` to callables,
and override signatures end in `:`; both are removed before comparing with LSP
labels and filter text. `insert_text`, `kind`,
`location`, `call_hint` and `forced` are not compared yet. C# cases (`cs=true`)
are skipped, as Godot skips them in builds without Mono.

Failures ratchet against tests/conformance/gaps/<minor>-completion.json, the same
way godot_corpus.py does. Fetch the corpora first with `make godot-tests`.
"""
import argparse
import collections
import json
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

from godot_corpus import (  # noqa: E402
    Client, add_common_arguments, godot_warning_names, locate_corpus, prepare_workspace, resolve_api, run_selected,
)

CARET = '➡'
CALLABLE_SUFFIX = re.compile(r'\((…)?\)$')


def scan_line(line, quoted):
    """Strips a `;` comment outside strings and returns (text, bracket depth change, quoted after the line).

    `quoted` carries over between lines: corpus strings may span lines."""
    depth = 0
    for index, char in enumerate(line):
        if char == '"' and (index == 0 or line[index - 1] != '\\'):
            quoted = not quoted
        elif not quoted:
            if char == ';':
                return line[:index], depth, quoted
            depth += (char in '[{') - (char in ']}')
    return line, depth, quoted


def parse_cfg(text):
    """A small reader for the ConfigFile subset the corpus uses (JSON-like values)."""
    sections = collections.defaultdict(dict)
    section, key, buffer, depth, quoted = '', None, '', 0, False
    for raw in text.splitlines():
        line, change, quoted_after = scan_line(raw, quoted)
        if key is None:
            line = line.strip()
            if not line:
                continue
            if line.startswith('[') and line.endswith(']') and '=' not in line:
                section = line[1:-1]
                continue
            key, _, line = (part.strip() for part in line.partition('='))
            line, change, quoted_after = scan_line(line, False)
            buffer, depth = '', 0
        buffer += line + '\n'
        depth += change
        quoted = quoted_after
        if depth <= 0 and not quoted:
            value = re.sub(r',(\s*[\]}])', r'\1', buffer.strip())
            sections[section][key] = json.loads(value, strict=False)
            key = None
    return sections


def option_name(display):
    # Override options display as a signature ending in ":"; the LSP label omits it.
    if display.endswith(':') and '(' in display:
        display = display[:-1]
    return CALLABLE_SUFFIX.sub('', display)


def caret_position(text):
    offset = text.index(CARET)
    before = text[:offset]
    line = before.count('\n')
    column = len(before[before.rfind('\n') + 1:].encode('utf-16-le')) // 2
    return before + text[offset + 1:], {'line': line, 'character': column}


def collect_cases(corpus):
    cases, skipped = [], collections.Counter()
    for script in sorted((corpus / 'completion').rglob('*.gd')):
        if script.name.endswith('.notest.gd'):
            continue
        cfg = script.with_suffix('.cfg')
        if not cfg.exists():
            skipped['no .cfg'] += 1
            continue
        config = parse_cfg(cfg.read_text(encoding='utf-8'))
        if config['input'].get('cs', False):
            skipped['C#'] += 1
            continue
        text = script.read_text(encoding='utf-8')
        if CARET not in text:
            skipped['no caret'] += 1
            continue
        cases.append((script.relative_to(corpus).as_posix(), config))
    return cases, skipped


def evaluate(config, items):
    names = set()
    for item in items:
        for field in ('label', 'filterText'):
            if item.get(field):
                names.add(item[field])
                names.add(option_name(item[field]))
    output = config.get('output', {})
    missing = [option['display'] for option in output.get('include', [])
               if 'display' in option and option_name(option['display']) not in names]
    present = [option['display'] for option in output.get('exclude', [])
               if 'display' in option and option_name(option['display']) in names]
    kinds, details = [], []
    if missing:
        kinds.append('missing-include')
        details.append('missing: ' + ', '.join(missing))
    if present:
        kinds.append('unexpected-exclude')
        details.append('offered but excluded: ' + ', '.join(present))
    if config['input'].get('scene') or config.get('_implicit_scene'):
        details.append('(case uses a scene owner)')
    return kinds, details


def run_version(binary, minor, entry, corpus_dir, args):
    checkout, corpus = locate_corpus(minor, entry, corpus_dir)
    api = resolve_api(minor, entry, writing_gaps=args.write_gaps)
    cases, skipped = collect_cases(corpus)
    if args.filter:
        cases = [case for case in cases if args.filter in case[0]]

    results = {}
    with tempfile.TemporaryDirectory(prefix=f'godot-completion-{minor}-') as temporary:
        workspace = prepare_workspace(temporary, corpus, minor, godot_warning_names(checkout))
        client = Client(binary, workspace, api=api)
        try:
            for path, config in cases:
                script = workspace / path
                config['_implicit_scene'] = script.with_suffix('.tscn').exists()
                text, position = caret_position(script.read_text(encoding='utf-8'))
                uri = script.as_uri()
                client.send('textDocument/didOpen', {'textDocument': {
                    'uri': uri, 'languageId': 'gdscript', 'version': 1, 'text': text}})
                try:
                    response = client.request('textDocument/completion', {
                        'textDocument': {'uri': uri}, 'position': position,
                        'context': {'triggerKind': 1}}, timeout=30)
                    items = response['items'] if isinstance(response, dict) else (response or [])
                    kinds, details = evaluate(config, items)
                except AssertionError as error:
                    kinds, details = ['request-error'], [str(error)]
                client.send('textDocument/didClose', {'textDocument': {'uri': uri}})
                results[path] = {'kinds': kinds, 'details': details}
        finally:
            client.close()
    return results, skipped


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_common_arguments(parser)
    args = parser.parse_args()

    def run(minor, entry):
        results, skipped = run_version(args.binary.resolve(), minor, entry, args.corpus_dir, args)
        return results, skipped, []

    return run_selected(args, 'completion', 'completion corpus', run)


if __name__ == '__main__':
    sys.exit(main())
