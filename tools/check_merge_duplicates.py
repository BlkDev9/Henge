#!/usr/bin/env python3
"""List names defined twice where both copies can be compiled -- what a merge does
when it keeps a function, a case or a property from both sides.

3503f71 (the hartlco/Henge merge) kept the fork's henge_ios_release_high_room() and
main's, and the archive build spent its first error on the second copy:

    henge-ios-jit.c:603:19: error: redefinition of 'henge_ios_release_high_room'

Clang stops at the first one of those, and the two copies can sit hundreds of lines
apart, so tracking them down by hand costs one full build each. This reads the
sources the way a translation unit does and lists them all at once:

  C      a function defined twice in one .c, and a case label twice in one switch
  Swift  a type or a value (let/var) declared twice in one scope of one file

Copies in mutually exclusive #if/#else branches cannot both be compiled, so they
are not duplicates: the !iOS stubs behind #else are correct. Every declaration
remembers the branch path it sits in, and only paths that can be compiled
together are compared. A scope is named by its type (`extension Foo`), never by
indentation, so two sibling types may both declare `start` without a word here.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP_DIRS = {'.git', 'build', 'third_party', 'Screenshots', '__pycache__'}


def source_files(suffix):
    for base, dirs, names in os.walk(ROOT):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        for name in sorted(names):
            if name.endswith(suffix):
                yield os.path.relpath(os.path.join(base, name), ROOT)


def read(path):
    with open(os.path.join(ROOT, path), encoding='utf-8', errors='replace') as f:
        return f.read()


def blank(text):
    """Comments and string/char literals to spaces, newlines kept: line numbers hold."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('"""', i):
            j = text.find('"""', i + 3)
            j = n if j < 0 else j + 3
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            j = min(j + 1, n)
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
        else:
            out.append(c)
            i += 1
            continue
        out.append(re.sub(r'[^\n]', ' ', text[i:j]))
        i = j
    return ''.join(out)


def branch_sigs(text):
    """Per line, the #if branch path the line is compiled in: (frame, branch) pairs."""
    sigs, frames, next_id = [], [], 0
    for line in text.split('\n'):
        t = line.strip()
        if t.startswith('#'):
            word = re.match(r'#\s*(\w+)', t)
            w = word.group(1) if word else ''
            if w in ('if', 'ifdef', 'ifndef'):
                frames.append([next_id, 0])
                next_id += 1
            elif w in ('elif', 'else') and frames:
                frames[-1][1] += 1
            elif w == 'endif' and frames:
                frames.pop()
        sigs.append(tuple((f, b) for f, b in frames))
    return sigs


def together(a, b):
    """True when two branch paths are not mutually exclusive."""
    x, y = dict(a), dict(b)
    return all(x[k] == y[k] for k in x.keys() & y.keys())


def duplicates(entries):
    """(key, line, sig) -> [(key, [lines])] for every pair that can compile together."""
    found = {}
    for i, (key, line, sig) in enumerate(entries):
        for other_key, other_line, other_sig in entries[i + 1:]:
            if key == other_key and together(sig, other_sig):
                found.setdefault(key, set()).update((line, other_line))
    return sorted((key, sorted(lines)) for key, lines in found.items())


def code_lines(text):
    """Preprocessor lines (and their backslash continuations) blanked, newlines kept."""
    out, cont = [], False
    for line in text.split('\n'):
        t = line.lstrip()
        if cont or t.startswith('#'):
            cont = t.endswith('\\')
            out.append(' ' * len(line))
        else:
            out.append(line)
    return '\n'.join(out)


C_NOT_A_NAME = {
    'if', 'for', 'while', 'switch', 'return', 'else', 'do', 'sizeof', 'typedef', 'struct', 'union', 'enum',
    'extern', 'namespace', 'asm', '__asm', 'int', 'char', 'void', 'short', 'long', 'float', 'double', 'signed',
    'unsigned', 'const', 'size_t', 'bool', 'static', 'inline',
}


def c_function_name(decl):
    """The name of a top-level function whose body opens here, or None for a struct,
    an array initializer, an `extern "C"` block and the like."""
    b = ' '.join(decl.split())
    if not b or '(' not in b:
        return None
    m = re.search(r'([A-Za-z_]\w*)\s*\(', b)
    if not m or m.group(1) in C_NOT_A_NAME:
        return None
    if re.search(r'\b(typedef|struct|union|enum|extern)\b', b[:m.start()]):
        return None
    return m.group(1)


def c_functions(path):
    text = blank(read(path))
    sigs = branch_sigs(text)
    code = code_lines(text)
    defs, buf, depth, line = [], [], 0, 1
    for ch in code:
        if ch == '\n':
            line += 1
            buf.append(' ')
        elif depth:
            if ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
        elif ch == '{':
            name = c_function_name(''.join(buf))
            if name:
                defs.append((name, line, sigs[line - 1]))
            buf, depth = [], 1
        elif ch in ';}':
            buf = []
        else:
            buf.append(ch)
    return defs


def c_switch_cases(path):
    """One (label, line, sig) list per switch: labels of two switches in one
    function are not alternatives, so they must never be compared."""
    code = blank(read(path))
    sigs = branch_sigs(code)
    for m in re.finditer(r'\bswitch\s*\(', code):
        cases = []
        open_at = code.find('{', m.end())
        if open_at < 0:
            continue
        depth, i = 0, open_at
        while i < len(code):
            if code[i] == '{':
                depth += 1
            elif code[i] == '}':
                depth -= 1
                if depth == 0:
                    break
            i += 1
        body_start, body_end = open_at + 1, i
        for label in re.finditer(r'\bcase\b([^:;{}]*):', code[body_start:body_end]):
            at = body_start + label.start()
            if code.count('{', body_start, at) - code.count('}', body_start, at) != 0:
                continue  # inside a nested block, not this switch's level
            text = ' '.join(label.group(1).split())
            if not text:
                continue
            line = code.count('\n', 0, at) + 1
            cases.append((text, line, sigs[line - 1]))
        yield cases


SWIFT_MODIFIERS = {
    'public', 'private', 'fileprivate', 'internal', 'open', 'final', 'static', 'override', 'mutating',
    'nonmutating', 'required', 'convenience', 'indirect', 'lazy', 'weak', 'unowned', 'dynamic', 'optional',
    'prefix', 'postfix', 'infix', 'async', 'nonisolated', 'distributed', 'class',
}
SWIFT_TYPE = re.compile(r'^\s*(?:@\w+(?:\([^)]*\))?\s+)*((?:struct|class|enum|protocol|actor|typealias)\b)\s+([A-Za-z_]\w*)')
SWIFT_VALUE = re.compile(r'^\s*(?:@\w+(?:\([^)]*\))?\s+)*(?:var|let)\s+([A-Za-z_]\w*)')
SWIFT_SCOPE = re.compile(r'\b(struct|class|enum|protocol|actor|extension)\s+([A-Za-z_]\w*)')


def swift_declarations(path):
    """(kind, name, line, scope, sig) for type and value declarations.

    A function is left out on purpose: Swift overloads by parameter type, so two
    `func start` in one type are usually correct. A value or a type twice in one
    scope is not.
    """
    text = blank(read(path))
    sigs = branch_sigs(text)
    code = code_lines(text)
    defs, stack, anon, last = [], [], 0, ''
    for number, line in enumerate(code.split('\n'), 1):
        def add(kind, name):
            scope = '.'.join(stack) or '<file>'
            defs.append((kind, scope + '.' + name, number, sigs[number - 1]))
        # Each switch case is a scope of its own: `let range` in case 206 and in case 416 is
        # correct, so a case label starts a fresh anonymous scope for what follows it.
        if re.match(r'^\s*(case|default)\b', line) and stack:
            anon += 1
            stack[-1] = '#%d' % anon
        m = SWIFT_TYPE.match(line)
        if m and m.group(2) not in SWIFT_MODIFIERS:
            add('type', m.group(2))
        else:
            m = SWIFT_VALUE.match(line)
            if m:
                add('value', m.group(1))
        for prefix, brace, rest in _braces(line):
            if brace == '{':
                found = SWIFT_SCOPE.search(prefix) or SWIFT_SCOPE.search(last)
                if found:
                    stack.append(found.group(2))
                else:
                    anon += 1
                    stack.append('#%d' % anon)
            elif stack:
                stack.pop()
            last = rest.strip() or prefix.strip() or last
    return defs


def _braces(line):
    """Yield (text before this brace, the brace, text after it) for each brace on the line."""
    start = 0
    for i, ch in enumerate(line):
        if ch in '{}':
            yield line[start:i], ch, line[i + 1:]
            start = i + 1


def report(path, entries, what):
    for name, lines in duplicates(entries):
        print('%s: %s %s twice (%s)' % (path, what, name, ', '.join('line %d' % n for n in lines)))
        yield name


def main():
    bad, c_count, swift_count = 0, 0, 0
    for path in source_files('.c'):
        c_count += 1
        bad += len(list(report(path, c_functions(path), 'function')))
        for cases in c_switch_cases(path):
            bad += len(list(report(path, cases, 'case label')))
    for path in source_files('.swift'):
        swift_count += 1
        defs = swift_declarations(path)
        for kind, what in (('type', 'type'), ('value', 'value')):
            bad += len(list(report(path, [(key, line, sig) for k, key, line, sig in defs if k == kind], what)))
    if bad:
        print('\n%d name(s) defined twice where both copies compile: a merge kept both sides.' % bad)
        return 1
    print('no duplicate definitions in %d C and %d Swift files' % (c_count, swift_count))
    return 0


if __name__ == '__main__':
    sys.exit(main())
