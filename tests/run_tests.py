#!/usr/bin/env python3
"""Run every C♭ test: examples and tests/pass (stdout must match <name>.expected),
compile errors in tests/fail, runtime traps in tests/panic, and the command line.

    python3 tests/run_tests.py [--cc clang] [--cbi path/to/cbi]

Every program is compiled, and then interpreted as well if cbi has been built (see lib/README.md): both must do what
the test expects, and the two checkers must agree on every file.

A test file states what it expects in comments at the top:
    // expect-error: <text the compile error must contain>
    // expect-panic: <text the panic message must contain>    (exit code 101)
    // expect-exit: <code>          // expect-stderr: <text>
    // expect-endless: <seconds>    (the program must still be running after that long)
"""
import glob
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CBC = [sys.executable, os.path.join(ROOT, 'cbc.py')]


def expectations(path):
    exp = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            if not line.startswith('//'):
                break
            body = line[2:].strip()
            if body.startswith('expect-') and ':' in body:
                k, v = body.split(':', 1)
                exp[k[len('expect-'):]] = v.strip()
    return exp


def run(args, **kw):
    return subprocess.run(CBC + args, capture_output=True, text=True, encoding='utf-8', **kw)


def find_cbi():
    if '--cbi' in sys.argv:
        return sys.argv[sys.argv.index('--cbi') + 1]
    places = [os.path.join(ROOT, 'lib', 'build', sub, 'cbi' + ext) for sub in ('', 'Release', 'Debug') for ext in ('', '.exe')]
    return next((p for p in places if os.path.isfile(p)), None)


def check_same_tree(path, cbi):
    """Do the Python and the C++ checker make the same typed tree, or find the same error?"""
    a = run(['tree', path])
    b = subprocess.run([cbi, '--tree', path], capture_output=True, text=True, encoding='utf-8')
    if (a.returncode, a.stdout, a.stderr) == (b.returncode, b.stdout, b.stderr):
        return None
    for x, y in zip((a.stdout + a.stderr).split('\n'), (b.stdout + b.stderr).split('\n')):
        if x != y:
            return f"the checkers differ:\ncbc: {x[:400]}\ncbi: {y[:400]}"
    return f"the checkers differ: exit {a.returncode} and {b.returncode}"


def check(path, cc, cbi=None):
    """With cbi: interpret the program, instead of compiling it."""
    exp = expectations(path)
    if 'error' in exp:
        p = run(['c', path]) if not cbi else subprocess.run([cbi, path], capture_output=True, text=True, encoding='utf-8')
        if p.returncode == 0 or (cbi and 'has no `fn main`' not in exp['error'] and p.returncode != 1):
            return "compiled, but should have been rejected"
        if exp['error'] not in p.stderr:
            return f"wrong error; wanted {exp['error']!r}, got:\n{p.stderr}"
        return None
    if 'endless' in exp:
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, 'prog.exe')
            p = None if cbi else run(['build', '--cc', cc, '-o', exe, path])
            if p and p.returncode != 0:
                return "didn't build:\n" + p.stderr
            try:
                code = subprocess.run([cbi, path] if cbi else [exe], capture_output=True, timeout=float(exp['endless'])).returncode
            except subprocess.TimeoutExpired:
                return None
            return f"the program ended (exit {code}), but it should run forever"
    p = subprocess.run([cbi, path], capture_output=True, text=True, encoding='utf-8') if cbi else run(['run', '--cc', cc, path])
    if 'panic' in exp:
        if p.returncode != 101 or exp['panic'] not in p.stderr:
            return f"wanted a panic containing {exp['panic']!r} (exit 101); got exit {p.returncode}:\n{p.stderr}"
        return None
    want_exit = int(exp.get('exit', 0))
    if p.returncode != want_exit:
        return f"exit code {p.returncode}, wanted {want_exit}:\n{p.stderr}"
    if 'stderr' in exp and exp['stderr'] not in p.stderr:
        return f"stderr lacks {exp['stderr']!r}:\n{p.stderr}"
    if 'note: the C compiler warned' in p.stderr or 'internal error' in p.stderr:
        return "the generated C produced warnings:\n" + p.stderr
    golden = os.path.splitext(path)[0] + '.expected'
    if os.path.exists(golden):
        with open(golden, encoding='utf-8') as f:
            want = f.read()
        if p.stdout != want:
            return f"stdout differs from {os.path.basename(golden)}:\n--- got ---\n{p.stdout}--- wanted ---\n{want}"
    return None


def check_cli(cc):
    """(name, problem) for each thing the command line promises."""
    hello = os.path.join(ROOT, 'examples', 'hello.cb')
    ansi = dict(os.environ, PYTHONIOENCODING='cp1252', PYTHONUTF8='0')      # how Windows may start Python
    with tempfile.TemporaryDirectory() as d:
        def source(name, text, **kw):
            path = os.path.join(d, name)
            with open(path, 'w', **{'encoding': 'utf-8', **kw}) as f:
                f.write(text)
            return path

        def want(name, p, code, out='', err=''):
            ok = p.returncode == code and out in p.stdout and err in p.stderr and 'Traceback' not in p.stderr
            return name, None if ok else f"exit {p.returncode}, wanted {code}\n{p.stdout[-500:]}{p.stderr[-500:]}"
        args = source('args.cb', 'fn main(args: []str) { println("{}", args[1..]); }')
        yield want('--cc before the file', run(['run', '--cc', cc, args, 'a', '--cc']), 0, '["a", "--cc"]')
        yield want('--cc after the file', run(['run', args, '--cc', cc, 'a']), 0, '["a"]')
        yield want('-- ends cbc\'s options', run(['run', '--cc', cc, args, '--', '--cc', 'x']), 0, '["--cc", "x"]')
        exe = os.path.join(d, 'args.exe')
        yield want('compiling is the default', run([args, '--cc', cc, '-o', exe]), 0)
        p = subprocess.run([exe, 'a'], capture_output=True, text=True) if os.path.exists(exe) else None
        yield 'and the program runs', None if p and p.stdout.strip() == '["a"]' else f"got {p}"
        yield want('missing C compiler', run(['run', hello, '--cc', 'no-such-cc']), 2, '', "can't find the C compiler")
        bare = source('tool', 'fn main() { }')
        if os.name != 'nt':
            yield want('build keeps the source', run(['build', '--cc', cc, 'tool'], cwd=d), 1, '', 'would overwrite')
        yield want('build -o keeps the source', run(['build', '--cc', cc, '-o', bare, bare]), 1, '', 'would overwrite')
        yield want('♭ in an ANSI code page', run(['c', hello], env=ansi), 0, 'C♭')
        yield want('--help in an ANSI code page', run(['--help'], env=ansi), 0, 'C♭')
        bom = source('bom.cb', 'fn main() { println("bom"); }', encoding='utf-8-sig')
        yield want('byte order mark', run(['run', '--cc', cc, bom]), 0, 'bom')
        latin = source('latin.cb', 'fn main() { }\n// é', encoding='latin-1')
        yield want('source not in UTF-8', run(['c', latin]), 1, '', 'latin.cb:2:1: error: this file isn\'t valid UTF-8')
        sort = source('sort.cb', 'extern "stdlib.h" fn qsort(base: *void, n: usize, size: usize, order: fn(*void, *void) -> i32);\n'
                      'fn down(a: *void, b: *void) -> i32 { return *(b as *i32) - *(a as *i32); }\n'
                      'fn main() { var xs = [3, 9, -2, 5]; qsort((&xs) as *void, 4, 4, down); println("{}", xs); }')
        yield want('a C function calls back', run(['run', '--cc', cc, sort]), 0, '[9, 5, 3, -2]')
        lost = source('lost.cb', 'extern "no_such.h" fn f();\nfn main() { f(); }')
        yield want('missing header', run(['run', '--cc', cc, lost]), 2, '', "can't find the header `no_such.h`")
        deep = source('deep.cb', 'fn main() { var x = 1; x = ' + ' + '.join(['x'] * 600)
                      + '; println("{}", ' + '(' * 300 + 'x' + ')' * 300 + '); }')
        yield want('deep nesting', run(['run', '--cc', cc, deep]), 0, '600')


def main():
    for stream in (sys.stdout, sys.stderr):        # test names and messages contain `♭`
        stream.reconfigure(encoding='utf-8', errors='replace')
    cc = sys.argv[sys.argv.index('--cc') + 1] if '--cc' in sys.argv else (
        os.environ.get('CC') or next((c for c in ('cc', 'gcc', 'clang') if shutil.which(c)), 'cc'))
    cases = sorted(glob.glob(os.path.join(ROOT, 'examples', '*.cb')))
    cases += [os.path.join(ROOT, 'examples', 'modules', 'main.cb')]
    cases += sorted(f for f in glob.glob(os.path.join(ROOT, 'tests', 'pass', '*.cb'))
                    if os.path.exists(os.path.splitext(f)[0] + '.expected') or expectations(f))
    cases += sorted(f for f in glob.glob(os.path.join(ROOT, 'tests', 'fail', '*.cb')) if expectations(f))
    cases += sorted(glob.glob(os.path.join(ROOT, 'tests', 'panic', '*.cb')))
    total = failed = 0

    def report(name, problem):
        nonlocal total, failed
        total += 1
        print(f"{'FAIL' if problem else 'ok  '} {name}", flush=True)
        if problem:
            failed += 1
            print('     ' + problem.replace('\n', '\n     '))
    cbi = find_cbi()
    for path in cases:
        report(os.path.relpath(path, ROOT), check(path, cc))
        if cbi:
            report(os.path.relpath(path, ROOT) + ' (cbi)', check(path, cc, cbi))
    if cbi:
        for path in sorted(glob.glob(os.path.join(ROOT, '*', '**', '*.cb'), recursive=True)):
            report('same tree: ' + os.path.relpath(path, ROOT), check_same_tree(path, cbi))
        host = os.path.join(os.path.dirname(cbi), 'cflat_host_test' + os.path.splitext(cbi)[1])
        if os.path.exists(host):
            p = subprocess.run([host], capture_output=True, text=True, encoding='utf-8')
            report('the C interface (cflat_host_test)', p.stdout if p.returncode else None)
    for name, problem in check_cli(cc):
        report('command line: ' + name, problem)
    print(f"\n{total - failed} of {total} passed (cc = {cc}, cbi = {cbi or 'not built, so nothing was interpreted'})")
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
