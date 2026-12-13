# /// script
# dependencies = ["lizard==1.26.1"]
# ///
"""Run from the repository root: uv run scripts/hotspots.py [REV]."""

import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re
import subprocess

import lizard


def sources(ref):
    args = ['ls-tree', '-rz', '--name-only', ref] if ref else [
        'ls-files', '-z', '--cached', '--others', '--exclude-standard']
    names = subprocess.check_output(['git', *args]).decode().split('\0')
    for name in sorted(filter(None, names)):
        path = Path(name)
        if name.startswith('.amp/') or (not ref and not path.is_file()):
            continue
        if path.suffix not in {'.c', '.h', '.m', '.py', '.sh', '.el', '.test'} and name not in {
                'Makefile', '.agents/setup', 'scripts/xzile-mail', 'scripts/xzile-todo'}:
            continue
        data = subprocess.check_output(['git', 'show', f'{ref}:{name}']) if ref else path.read_bytes()
        yield path, data.decode(errors='replace')


def report(ref):
    totals = defaultdict(Counter)
    functions = []
    blocks = defaultdict(list)
    for path, text in sources(ref):
        group = 'tests' if path.name.endswith('-test.c') else path.parts[0]
        if group not in ('src', 'modes', 'tests'):
            group = 'cli' if group == 'scripts' and not path.suffix else 'tooling'
        lines = text.splitlines()
        totals[group].update(files=1, lines=len(lines))
        # Keep test scaffolding out of the production rankings.
        if group == 'tests':
            continue
        if path.suffix in ('.c', '.m', '.py') or group == 'cli':
            filename = str(path) + ('.py' if group == 'cli' else '')
            result = lizard.analyze_file.analyze_source_code(filename, text)
            for fn in result.function_list:
                totals[group].update(functions=1, ccn=fn.cyclomatic_complexity)
                functions.append((fn.cyclomatic_complexity, f'{path}:{fn.start_line} {fn.name}'))
        # Exact windows retain literals and identifiers. Count each later
        # occurrence once, even if a block occurs in many places.
        if path.suffix in ('.c', '.h', '.m'):
            text = re.sub(r'(?ms)^[ \t]*/\*.*?\*/', lambda m: '\n' * m[0].count('\n'), text)
        code = [(i, s.strip()) for i, s in enumerate(text.splitlines(), 1)
                if s.strip() and not s.lstrip().startswith(('//', '#include'))]
        for i in range(len(code) - 7):
            key = tuple(s for _, s in code[i:i + 8])
            if blocks[key]:
                totals[group]['repeats'] += 1
            blocks[key].append(f'{path}:{code[i][0]}')

    print(ref or 'Working tree')
    columns = ('files', 'lines', 'functions', 'ccn', 'repeats')
    print(' ' * 10, *(f'{col:>10}' for col in columns))
    totals['total'] = sum(totals.values(), Counter())
    for group, row in sorted(totals.items()):
        print(f'{group:<10}', *(f'{row[col]:10}' if col in row or group != 'tests' else f'{"-":>10}'
                               for col in columns))
    print('Highest cyclomatic complexity:')
    for score, location in sorted(functions, reverse=True)[:10]:
        print(f'{score:4}  {location}')
    print('Most frequent repeated windows (first three locations):')
    seen = set()
    for locations in sorted(blocks.values(), key=len, reverse=True):
        if len(locations) < 2 or len(seen) == 8:
            break
        files = tuple(loc.rsplit(':', 1)[0] for loc in locations)
        if files not in seen:
            print(f'{len(locations):4} ', *locations[:3])
            seen.add(files)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('revision', nargs='?')
    args = parser.parse_args()
    if args.revision:
        report(args.revision)
    report(None)
