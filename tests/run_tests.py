#!/usr/bin/env python3
"""Run every C♭ test: examples and tests/pass (stdout must match <name>.expected),
compile errors in tests/fail, and runtime traps in tests/panic.

    python3 tests/run_tests.py [--cc clang]

A test file states what it expects in comments at the top:
    // expect-error: <text the compile error must contain>
    // expect-panic: <text the panic message must contain>    (exit code 101)
    // expect-exit: <code>          // expect-stderr: <text>
"""
import glob
import os
import subprocess
import sys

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


def run(args):
    return subprocess.run(CBC + args, capture_output=True, text=True, encoding='utf-8')


def check(path, cc):
    exp = expectations(path)
    if 'error' in exp:
        p = run(['c', path])
        if p.returncode == 0:
            return "compiled, but should have been rejected"
        if exp['error'] not in p.stderr:
            return f"wrong error; wanted {exp['error']!r}, got:\n{p.stderr}"
        return None
    p = run(['run', '--cc', cc, path])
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


def main():
    cc = sys.argv[sys.argv.index('--cc') + 1] if '--cc' in sys.argv else os.environ.get('CC', 'cc')
    cases = sorted(glob.glob(os.path.join(ROOT, 'examples', '*.cb')))
    cases += [os.path.join(ROOT, 'examples', 'modules', 'main.cb')]
    cases += sorted(f for f in glob.glob(os.path.join(ROOT, 'tests', 'pass', '*.cb'))
                    if os.path.exists(os.path.splitext(f)[0] + '.expected'))
    cases += sorted(f for f in glob.glob(os.path.join(ROOT, 'tests', 'fail', '*.cb')) if expectations(f))
    cases += sorted(glob.glob(os.path.join(ROOT, 'tests', 'panic', '*.cb')))
    failed = 0
    for path in cases:
        problem = check(path, cc)
        rel = os.path.relpath(path, ROOT)
        print(f"{'FAIL' if problem else 'ok  '} {rel}")
        if problem:
            failed += 1
            print('     ' + problem.replace('\n', '\n     '))
    print(f"\n{len(cases) - failed} of {len(cases)} passed (cc = {cc})")
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
