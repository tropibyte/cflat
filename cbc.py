#!/usr/bin/env python3
"""cbc - prototype compiler for C-flat (C♭).

C♭ source (.cb) is checked, then lowered to C11 plus two GNU extensions
(statement expressions and __builtin_*_overflow), then handed to a C compiler:
gcc or clang on Linux and macOS; clang or MinGW gcc on Windows. MSVC's cl.exe can't
compile the output yet, because it lacks those two extensions.

    python3 cbc.py       prog.cb [-o prog]    build an executable
    python3 cbc.py run   prog.cb [args...]    build and run
    python3 cbc.py web   prog.cb [-o prog.js] compile it for a web page
    python3 cbc.py c     prog.cb              print the generated C
    python3 cbc.py tree  prog.cb              print the typed tree

The compiler itself is in the cflat folder; this file is the command line.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

from cflat.check import check
from cflat.dump import dump
from cflat.emit_c import SEMANTIC_FLAGS, write_c
from cflat.syntax import CompileError, format_error
from cflat.web import MARK, build_wasm, built_in, make_js, write_web

# The C compiler's remarks about the generated code are useful when they point at a bug in cbc or at a dangling
# pointer. The ones turned off here are about ordinary C♭: a variable never read, `x == x`, an unused result.
CFLAGS = SEMANTIC_FLAGS + ['-O2', '-Wall', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-value',
                           '-Wno-unused-but-set-variable', '-Wno-tautological-compare', '-Wno-self-assign',
                           '-Wno-parentheses-equality']


def find_cc():
    return os.environ.get('CC') or next((c for c in ('cc', 'gcc', 'clang') if shutil.which(c)), None)


def build(csrc, out, cc):
    cc = cc or find_cc()
    if not cc or not shutil.which(cc):
        sys.stderr.write(f"cbc: can't find the C compiler `{cc}`\n" if cc else
                         "cbc: can't find a C compiler (looked for cc, gcc and clang)\n")
        sys.stderr.write("  note: install gcc or clang, or name one with --cc or the CC environment variable\n")
        return False
    with tempfile.TemporaryDirectory() as d:
        cfile = os.path.join(d, 'out.c')
        with open(cfile, 'w', encoding='utf-8') as f:
            f.write(csrc)
        libs = [] if os.name == 'nt' else ['-lm']      # the C runtime on Windows already has the maths

        def compile_c(*more):
            return subprocess.run([cc, *CFLAGS, *more, cfile, '-o', out, *libs], capture_output=True,
                                  encoding='utf-8', errors='replace')
        p = compile_c()
        if p.returncode != 0 and 'bracket nesting level' in p.stderr:
            p = compile_c('-fbracket-depth=1000000')       # clang stops at 256 unless told otherwise; gcc has no limit
        missing = re.search(r"fatal error: '?([^':]+)'?(?:: No such file| file not found)", p.stderr)
        if p.returncode != 0 and missing:
            sys.stderr.write(f"cbc: the C compiler can't find the header `{missing.group(1)}` named by an `extern`\n")
            return False
        if p.returncode != 0:
            sys.stderr.write("cbc: internal error: the C compiler rejected the generated code\n")
            sys.stderr.write(p.stdout + p.stderr)
            return False
        notes = '\n'.join(ln for ln in p.stderr.splitlines() if 'unrecognized command-line option' not in ln)
        if notes.strip():
            sys.stderr.write("cbc: note: the C compiler warned about the generated code:\n" + notes + '\n')
        return True


def compile_file(path, write=write_c, **options):
    """What `write` makes of the program at path, and the full paths of its source files. options: for check()."""
    box = {}

    def work():
        try:
            program = check(path, **options)
            box['ok'] = write(program), {os.path.abspath(m.path) for m in program.modules.values()}
        except RecursionError:
            box['err'] = CompileError(f"`{path}` is nested too deeply for cbc")
        except BaseException as e:
            box['err'] = e
    # On a thread with a big stack, because the compiler recurses as deep as the source is nested
    sys.setrecursionlimit(100000)
    threading.stack_size(512 * 1024 * 1024 if sys.maxsize > 1 << 32 else 64 * 1024 * 1024)
    t = threading.Thread(target=work)
    t.start()
    t.join()
    if 'err' in box:
        raise box['err']
    return box['ok']


def web(a):
    """cbc web"""
    out = a.output or os.path.splitext(os.path.basename(a.file))[0] + '.js'
    try:
        (csrc, about), _ = compile_file(a.file, lambda p: write_web(p, next(iter(p.modules.values()))), built_in=built_in(), need_main=False)
        if os.path.exists(out):
            with open(out, encoding='utf-8', errors='replace') as f:
                if not f.read(len(MARK)) == MARK:
                    raise CompileError(f"`{out}` is there already, and `cbc web` didn't make it", note="choose another name with -o")
    except CompileError as e:
        sys.stderr.write(format_error(e) + '\n')
        return 1
    if a.emit_c:
        with open(a.emit_c, 'w', encoding='utf-8') as f:
            f.write(csrc)
    wasm, problem = build_wasm(csrc)
    if problem:
        sys.stderr.write(f"cbc: {problem}\n")
        return 2
    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write(make_js(wasm, about))
    print(f"{out}: {(os.path.getsize(out) + 1023) // 1024} KB")
    return 0


def main(argv=None):
    for stream in (sys.stdout, sys.stderr):        # Windows may pick an encoding that has no `♭`
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(encoding='utf-8', errors='replace')
    ap = argparse.ArgumentParser(prog='cbc', description='C♭ (C-flat) prototype compiler',
                                 epilog='`cbc prog.cb` is short for `cbc build prog.cb`')
    sub = ap.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('build', help='compile to an executable (the default)')
    b.add_argument('file')
    b.add_argument('-o', '--output')
    b.add_argument('--emit-c', metavar='PATH', help='also write the generated C here')
    r = sub.add_parser('run', help='compile and run', usage='cbc run [--cc CC] file [--cc CC] [--] [args ...]')
    r.add_argument('file')
    r.add_argument('args', nargs='*', help="the program's arguments; put -- before them if they start with --cc")
    w = sub.add_parser('web', help='compile to a .js file for a web page')
    w.add_argument('file')
    w.add_argument('-o', '--output')
    w.add_argument('--emit-c', metavar='PATH', help='also write the generated C here')
    c = sub.add_parser('c', help='print the generated C')
    c.add_argument('file')
    t = sub.add_parser('tree', help='print the typed tree, for comparing checkers')
    t.add_argument('file')
    for p in (b, r):
        p.add_argument('--cc', help='the C compiler to use (default: $CC, or the first of cc, gcc and clang)')
    argv, rest = list(sys.argv[1:] if argv is None else argv), []
    if argv and argv[0] not in ('build', 'run', 'web', 'c', 'tree', '-h', '--help'):
        argv.insert(0, 'build')                    # compiling is what cbc does unless told otherwise
    if argv[:1] == ['run']:                        # what follows the file is the program's, so argparse never sees it
        k = 1
        while k < len(argv) and argv[k].startswith('-'):
            k += 2 if argv[k] == '--cc' else 1
        argv, rest = argv[:k + 1], argv[k + 1:]
    a = ap.parse_args(argv)
    if a.cmd == 'run':
        a.args = rest
        if a.args[:1] == ['--cc'] and len(a.args) > 1:
            a.cc, a.args = a.args[1], a.args[2:]
        elif rest and rest[0].startswith('--cc='):      # --cc also works right after the file name
            a.cc, a.args = a.args[0][len('--cc='):], a.args[1:]
    if a.cmd == 'web':
        return web(a)
    try:
        csrc, sources = compile_file(a.file, dump if a.cmd == 'tree' else write_c)
        out = None
        if a.cmd == 'build':
            out = a.output or os.path.splitext(os.path.basename(a.file))[0] + ('.exe' if os.name == 'nt' else '')
            for path in (out, a.emit_c):
                if path and os.path.abspath(path) in sources:
                    raise CompileError(f"the output `{path}` would overwrite the source file",
                                       note="choose another name with -o")
    except CompileError as e:
        sys.stderr.write(format_error(e) + '\n')
        return 1
    if a.cmd in ('c', 'tree'):
        sys.stdout.write(csrc)
        return 0
    if a.cmd == 'build':
        if a.emit_c:
            with open(a.emit_c, 'w', encoding='utf-8') as f:
                f.write(csrc)
        return 0 if build(csrc, out, a.cc) else 2
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, 'prog.exe' if os.name == 'nt' else 'prog')
        if not build(csrc, exe, a.cc):
            return 2
        args = a.args[1:] if a.args[:1] == ['--'] else a.args
        sys.stdout.flush()
        return subprocess.run([exe, *args]).returncode


if __name__ == '__main__':
    sys.exit(main())
