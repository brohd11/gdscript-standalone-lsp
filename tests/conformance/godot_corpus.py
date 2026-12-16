#!/usr/bin/env python3
"""Check LSP diagnostics against Godot's own GDScript integration-test corpus.

Each `foo.gd` under `parser/`, `analyzer/` and `runtime/` has a `foo.out` that
Godot generated (`--gdscript-generate-tests`). Its first line is a status, and
the lines that matter here are:

    >> ERROR at line N: message              analyzer errors (no column, no code)
    ~~ WARNING at line N: (CODE) message     warnings (only when analysis passed)

Parser-error outputs hold only the first message and no line, so they are
checked as "at least one LSP error".

Failures are compared with a per-version ratchet file, tests/conformance/gaps/<minor>.json.
An unlisted failure fails the run, and so does a listed case whose failure kinds
changed. Run with --write-gaps to rewrite the file after fixing or accepting
changes; existing reasons are kept.

Fetch the corpora first with `make godot-tests`. No Godot executable is needed.
"""
import argparse
import collections
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests'))

from engine_bridge import Client  # noqa: E402

MANIFEST = ROOT / 'tests/conformance/versions.json'
GAPS_DIR = ROOT / 'tests/conformance/gaps'
DEFAULT_CORPUS_DIR = ROOT / 'build/godot-tests'
SUITES = ('parser', 'analyzer', 'runtime')
# Godot's runner enables these warnings only for scripts that opt in.
OPT_IN_WARNINGS = ('UNTYPED_DECLARATION', 'INFERRED_DECLARATION')
ERROR_LINE = re.compile(r'^>> ERROR at line (\d+): (.*)$')
WARNING_LINE = re.compile(r'^~~ WARNING at line (\d+): \((\w+)\) (.*)$')
# Statuses whose output includes warnings: analysis succeeded.
ANALYZED = {'GDTEST_OK', 'GDTEST_RUNTIME_ERROR', 'GDTEST_COMPILER_ERROR'}


def load_manifest():
    return json.loads(MANIFEST.read_text(encoding='utf-8'))


def godot_warning_names(checkout):
    """Warning names from the pinned gdscript_warning.cpp, in Godot's order."""
    source = (checkout / 'modules/gdscript/gdscript_warning.cpp').read_text(encoding='utf-8')
    table = source[source.index('static const char *names[]'):]
    table = table[:table.index('};')]
    return re.findall(r'"([A-Z0-9_]+)"', table)


def project_settings(original, minor, warnings, enabled_warnings):
    features = f'config/features=PackedStringArray("{minor}")'

    def set_features(match):
        header, body = match.groups()
        body, replacements = re.subn(r'(?m)^[ \t]*config/features[ \t]*=.*$', features, body, count=1)
        return header + (body if replacements else features + '\n' + body)

    versioned, sections = re.subn(r'(?ms)^(\[application\][ \t]*\n)(.*?)(?=^\[|\Z)',
                                  set_features, original, count=1)
    if not sections:
        versioned = original.rstrip() + '\n\n[application]\n' + features
    lines = [versioned.rstrip(), '', '[debug]', '', 'gdscript/warnings/enable=true',
             'gdscript/warnings/directory_rules={}']
    for name in warnings:
        level = int(name not in OPT_IN_WARNINGS or name in enabled_warnings)
        lines.append(f'gdscript/warnings/{name.lower()}={level}')
    return '\n'.join(lines) + '\n'


def parse_out(text):
    lines = text.splitlines()
    status = lines[0].strip() if lines else ''
    errors, warnings = [], []
    for line in lines[1:]:
        if match := ERROR_LINE.match(line):
            errors.append((int(match[1]), match[2]))
        elif match := WARNING_LINE.match(line):
            warnings.append((int(match[1]), match[2], match[3]))
    first_message = lines[1] if status == 'GDTEST_PARSER_ERROR' and len(lines) > 1 else None
    return {'status': status, 'errors': errors, 'warnings': warnings, 'parser_message': first_message}


def collect_cases(corpus):
    cases, skipped = [], collections.Counter()
    for suite in SUITES:
        for script in sorted((corpus / suite).rglob('*.gd')):
            if script.name.endswith('.notest.gd'):
                continue
            out = script.with_suffix('.out')
            if not out.exists():
                skipped['no .out'] += 1
                continue
            expected = parse_out(out.read_text(encoding='utf-8'))
            if expected['status'] == 'GDTEST_LOAD_ERROR':
                skipped['load error'] += 1
                continue
            cases.append((script.relative_to(corpus).as_posix(), expected))
    return cases, skipped


def lsp_code_to_godot(code):
    return str(code).upper().replace('-', '_')


def evaluate(expected, diagnostics, godot_warnings):
    """Returns (failure kinds, message mismatches, details)."""
    lsp_errors = sorted((d['range']['start']['line'] + 1, d.get('message', ''))
                        for d in diagnostics if d.get('severity') == 1)
    lsp_warnings = sorted((d['range']['start']['line'] + 1, lsp_code_to_godot(d.get('code', '')), d.get('message', ''))
                          for d in diagnostics if d.get('severity') == 2
                          and lsp_code_to_godot(d.get('code', '')) in godot_warnings)
    kinds, mismatches, details = set(), [], []
    status = expected['status']

    if status == 'GDTEST_PARSER_ERROR':
        if not lsp_errors:
            kinds.add('missing-error')
            details.append(f"expected a parser error: {expected['parser_message']}")
        elif expected['parser_message'] and expected['parser_message'] not in {m for _, m in lsp_errors}:
            mismatches.append(f"parser message: want {expected['parser_message']!r}, got {lsp_errors[0][1]!r}")
    elif status == 'GDTEST_ANALYZER_ERROR':
        want = {line for line, _ in expected['errors']}
        got = {line for line, _ in lsp_errors}
        if not got:
            kinds.add('missing-error')
        else:
            if want - got:
                kinds.add('missing-error-line')
            if got - want:
                kinds.add('extra-error-line')
        if want != got:
            details.append(f'error lines: want {sorted(want)}, got {sorted(got)}')
            details.extend(f'  godot  {line}: {message}' for line, message in expected['errors'])
            details.extend(f'  lsp    {line}: {message}' for line, message in lsp_errors)
        want_messages = collections.Counter(expected['errors'])
        for line, message in lsp_errors:
            if (line, message) not in want_messages and line in want:
                mismatches.append(f'line {line}: got {message!r}')
    else:
        if lsp_errors:
            kinds.add('extra-error')
            details.extend(f'  lsp error {line}: {message}' for line, message in lsp_errors)

    if status in ANALYZED:
        want = collections.Counter((line, code) for line, code, _ in expected['warnings'])
        got = collections.Counter((line, code) for line, code, _ in lsp_warnings)
        missing, extra = want - got, got - want
        if missing:
            kinds.add('missing-warning')
            details.extend(f'  missing warning {line}: {code}' for line, code in sorted(missing))
        if extra:
            kinds.add('extra-warning')
            details.extend(f'  extra warning   {line}: {code}' for line, code in sorted(extra))
        want_messages = {(line, code): message for line, code, message in expected['warnings']}
        for line, code, message in lsp_warnings:
            if (line, code) in want_messages and want_messages[(line, code)] != message:
                mismatches.append(f'{code} line {line}: want {want_messages[(line, code)]!r}, got {message!r}')
    return sorted(kinds), mismatches, details


def locate_corpus(minor, entry, corpus_dir):
    checkout = corpus_dir / minor
    corpus = checkout / load_manifest()['corpus_path']
    if not corpus.is_dir():
        raise SystemExit(f'{minor}: corpus not found at {corpus}; run `make godot-tests`')
    if (checkout / '.git').exists():
        head = subprocess.run(['git', '-C', str(checkout), 'rev-parse', 'HEAD'],
                              capture_output=True, text=True)
        if head.returncode or head.stdout.strip() != entry['commit']:
            raise SystemExit(f"{minor}: corpus checkout does not match {entry['ref']}; "
                             f"run `make godot-tests VERSION={minor}`")
    return checkout, corpus


def resolve_api(minor, entry, *, writing_gaps=False):
    """Use the pinned API, with fallback for informational runs only."""
    api = ROOT / entry['api']
    if api.is_file():
        header = json.loads(api.read_text(encoding='utf-8'))['header']
        version = '.'.join(str(header.get(f'version_{part}')) for part in ('major', 'minor', 'patch'))
        if version != entry['version'] or (entry['ref'].endswith('-stable') and header.get('version_status') != 'stable'):
            raise SystemExit(f"{minor}: {entry['api']} must contain the API for {entry['ref']}")
        return api
    if entry.get('blocking', True) or writing_gaps:
        raise SystemExit(f"{minor}: missing {entry['api']} for {entry['ref']}")

    def key(version):
        return tuple(int(part) for part in version.split('.'))
    older = [(key(other), ROOT / value['api']) for other, value in load_manifest()['versions'].items()
             if key(other) < key(minor) and (ROOT / value['api']).exists()]
    if not older:
        raise SystemExit(f"{minor}: no bundled native API at or below this version")
    fallback = max(older)[1]
    print(f"{minor}: {entry['api']} is not bundled yet; using {fallback.relative_to(ROOT)}", file=sys.stderr)
    return fallback


def prepare_workspace(temporary, corpus, minor, warnings, enabled_warnings=()):
    """Copy the corpus and enable warnings the way Godot's test runner does."""
    workspace = pathlib.Path(temporary).resolve() / 'scripts'
    shutil.copytree(corpus, workspace)
    project = workspace / 'project.godot'
    project.write_text(project_settings(project.read_text(encoding='utf-8'), minor, warnings, enabled_warnings),
                       encoding='utf-8')
    return workspace


def run_version(binary, minor, entry, corpus_dir, args):
    checkout, corpus = locate_corpus(minor, entry, corpus_dir)
    api = resolve_api(minor, entry, writing_gaps=args.write_gaps)
    warnings = godot_warning_names(checkout)
    godot_warnings = set(warnings)
    cases, skipped = collect_cases(corpus)
    if args.filter:
        cases = [case for case in cases if args.filter in case[0]]

    groups = collections.defaultdict(list)
    for path, expected in cases:
        source = (corpus / path).read_text(encoding='utf-8')
        enabled = tuple(name for name in OPT_IN_WARNINGS if f'# enable {name}' in source)
        groups[enabled].append((path, expected))

    results = {}
    message_mismatches = 0
    for enabled, group in groups.items():
        with tempfile.TemporaryDirectory(prefix=f'godot-corpus-{minor}-') as temporary:
            workspace = prepare_workspace(temporary, corpus, minor, warnings, enabled)
            client = Client(binary, workspace, api=api)
            try:
                for path, expected in group:
                    uri = (workspace / path).as_uri()
                    diagnostics = client.request('textDocument/diagnostic', {'textDocument': {'uri': uri}}, timeout=30)['items']
                    kinds, mismatches, details = evaluate(expected, diagnostics, godot_warnings)
                    message_mismatches += bool(mismatches)
                    if args.strict_messages and mismatches:
                        kinds = sorted({*kinds, 'message'})
                        details = details + [f'  {m}' for m in mismatches]
                    results[path] = {'status': expected['status'], 'kinds': kinds, 'details': details}
            finally:
                client.close()
    return results, skipped, message_mismatches


def gaps_path(minor, suite='diagnostics'):
    return GAPS_DIR / (f'{minor}.json' if suite == 'diagnostics' else f'{minor}-{suite}.json')


def load_gaps(path, entry, args):
    if not path.exists():
        return {}
    data = json.loads(path.read_text(encoding='utf-8'))
    if data['godot_ref'] == entry['ref'] or (args.write_gaps and not args.filter):
        return data['cases']
    message = f"{path.name} targets {data['godot_ref']}, expected {entry['ref']}"
    if args.write_gaps or entry.get('blocking', True):
        raise SystemExit(f'{message}; run the full suite with --write-gaps to refresh it')
    print(f'{message}; running without a gap baseline', file=sys.stderr)
    return {}


def write_gaps(gap_file, entry, results, previous, filtered):
    cases = dict(previous) if filtered else {}
    for path, result in results.items():
        if result['kinds']:
            cases[path] = {'kinds': result['kinds'], 'reason': previous.get(path, {}).get('reason', '')}
        else:
            cases.pop(path, None)
    # One case per line keeps diffs of this file readable.
    rows = [f'\t\t{json.dumps(path)}: {json.dumps(value)}' for path, value in sorted(cases.items())]
    text = ('{\n'
            f'\t"godot_ref": {json.dumps(entry["ref"])},\n'
            '\t"note": "Known differences from the Godot corpus. Fill in a reason when a gap is deliberate.",\n'
            '\t"cases": {\n' + ',\n'.join(rows) + ('\n' if rows else '') + '\t}\n}\n')
    GAPS_DIR.mkdir(parents=True, exist_ok=True)
    gap_file.write_text(text, encoding='utf-8')


def report(minor, entry, results, skipped, gaps, gap_file, args, title='corpus', extra=()):
    regressions, stale, changed = [], [], []
    for path, result in results.items():
        listed = gaps.get(path)
        if result['kinds'] and not listed:
            regressions.append(path)
        elif listed and not result['kinds']:
            stale.append(path)
        elif listed and listed['kinds'] != result['kinds']:
            changed.append(path)

    for path in regressions + changed:
        result = results[path]
        before = f" (listed as {gaps[path]['kinds']})" if path in gaps else ''
        print(f"FAIL {minor} {path}: {', '.join(result['kinds'])}{before}", file=sys.stderr)
        if args.verbose:
            for line in result['details']:
                print(f'    {line}', file=sys.stderr)
    for path in stale:
        print(f'STALE {minor} {path}: passes now; remove it from {gap_file.name}', file=sys.stderr)
    if args.verbose:
        # Listed gaps too, so `--filter ... -v` shows what is left to fix.
        for path, result in results.items():
            if result['kinds'] and path in gaps and path not in changed:
                print(f"GAP  {minor} {path}: {', '.join(result['kinds'])}", file=sys.stderr)
                for line in result['details']:
                    print(f'    {line}', file=sys.stderr)

    passing = sum(not r['kinds'] for r in results.values())
    by_kind = collections.Counter(kind for r in results.values() for kind in r['kinds'])
    by_suite = collections.defaultdict(lambda: [0, 0])
    for path, result in results.items():
        suite = '/'.join(path.split('/')[:2])
        by_suite[suite][0] += not result['kinds']
        by_suite[suite][1] += 1

    print(f"Godot {entry['ref']} {title}: {passing}/{len(results)} cases match"
          + (f" (skipped: {dict(skipped)})" if skipped else ''))
    for suite, (ok, total) in sorted(by_suite.items()):
        print(f'  {suite:<22} {ok:>4}/{total}')
    if by_kind:
        print('  failure kinds: ' + ', '.join(f'{kind} {count}' for kind, count in by_kind.most_common()))
    for line in extra:
        print(f'  {line}')
    print(f'  gaps: {len(gaps)} listed, {len(regressions)} new, {len(changed)} changed, {len(stale)} stale')
    return bool(regressions or changed or stale)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_common_arguments(parser)
    parser.add_argument('--strict-messages', action='store_true', help='treat message differences as failures')
    args = parser.parse_args()

    def run(minor, entry):
        results, skipped, message_mismatches = run_version(args.binary.resolve(), minor, entry, args.corpus_dir, args)
        extra = [] if args.strict_messages else [f'message differences (report only): {message_mismatches} cases']
        return results, skipped, extra

    return run_selected(args, 'diagnostics', 'corpus', run)


def add_common_arguments(parser):
    parser.add_argument('binary', type=pathlib.Path)
    parser.add_argument('--version', default='all', help='a minor version from versions.json, or "all"')
    parser.add_argument('--corpus-dir', type=pathlib.Path, default=DEFAULT_CORPUS_DIR)
    parser.add_argument('--write-gaps', action='store_true', help='rewrite the gap file from this run')
    parser.add_argument('--filter', help='only run cases whose path contains this text')
    parser.add_argument('--verbose', '-v', action='store_true', help='print expected and actual results')


def run_selected(args, suite, title, run):
    """Runs `run(minor, entry) -> (results, skipped, extra lines)` per selected version and applies the ratchet."""
    versions = load_manifest()['versions']
    selected = list(versions) if args.version == 'all' else [args.version]
    for minor in selected:
        if minor not in versions:
            raise SystemExit(f'unknown version {minor!r}; known: {", ".join(versions)}')

    failed = False
    for minor in selected:
        entry = versions[minor]
        results, skipped, extra = run(minor, entry)
        gap_file = gaps_path(minor, suite)
        gaps = load_gaps(gap_file, entry, args)
        if args.write_gaps:
            write_gaps(gap_file, entry, results, gaps, bool(args.filter))
            gaps = load_gaps(gap_file, entry, args)
        version_failed = report(minor, entry, results, skipped, gaps, gap_file, args, title, extra)
        blocking = entry.get('blocking', True)
        if version_failed and not blocking:
            print(f'  {minor} is non-blocking; not failing the run')
        failed |= version_failed and blocking
    return int(failed)


if __name__ == '__main__':
    sys.exit(main())
