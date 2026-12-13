#!/usr/bin/env python3
"""Build web/cflat.js: the library as WebAssembly, inside the JavaScript that pages load. The browser extension gets a copy.

    pip install ziglang
    python lib/web/build.py

zig is used as a C++ compiler for WebAssembly here. It brings everything along, on Windows, macOS and Linux."""
import base64
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.dirname(HERE)
sys.path.insert(0, os.path.dirname(LIB))
from cflat.web import glue                     # noqa: E402
OUT = os.path.join(os.path.dirname(LIB), 'web', 'cflat.js')

EXPORTS = ['cflat_message', 'cflat_add_module', 'cflat_load', 'cflat_load_file', 'cflat_has', 'cflat_functions', 'cflat_call',
           'cflat_call_function', 'cflat_main', 'cflat_check_file', 'cflat_set_stack', 'cflat_set_compiler_stack', 'malloc', 'free']
SOURCES = ['base', 'syntax', 'tree', 'check', 'codegen', 'vm', 'api', 'clib']


def main():
    try:
        import ziglang
    except ImportError:
        sys.exit("this needs zig as its compiler: pip install ziglang")
    root = os.path.dirname(ziglang.__file__)
    zig = os.path.join(root, 'zig.exe' if os.name == 'nt' else 'zig')
    # WebAssembly's own exceptions, which browsers have had since 2021 or 2022
    target = ['-target', 'wasm32-wasi', '-mcpu=generic+exception_handling+bulk_memory+sign_ext+nontrapping_fptoint']
    cxx = ['-O2', '-fwasm-exceptions', '-fno-strict-aliasing', '-ffp-contract=off', '-DNDEBUG', '-w']
    abi, unwind = os.path.join(root, 'lib', 'libcxxabi'), os.path.join(root, 'lib', 'libunwind')
    with tempfile.TemporaryDirectory() as d:
        def run(*args):
            if subprocess.run([zig, *args]).returncode:
                sys.exit("the build failed")
        objs = []

        def compile_one(tool, source, *flags):
            objs.append(os.path.join(d, os.path.basename(source) + '.o'))
            run(tool, *target, *cxx, *flags, '-c', source, '-o', objs[-1])
        # The parts of the C++ runtime for exceptions that zig leaves out on WebAssembly, from the sources it comes with
        for f in ('cxa_exception', 'cxa_personality'):
            compile_one('c++', os.path.join(abi, 'src', f + '.cpp'), '-std=c++23', '-D__WASM_EXCEPTIONS__=1',
                        '-D_LIBCXXABI_HAS_NO_THREADS', '-D_LIBCXXABI_BUILDING_LIBRARY', '-D_LIBCPP_BUILDING_LIBRARY',
                        '-DLIBCXXABI_USE_LLVM_UNWINDER', '-I' + os.path.join(abi, 'include'), '-I' + os.path.join(abi, 'src'),
                        '-I' + os.path.join(root, 'lib', 'libcxx', 'src'), '-I' + os.path.join(unwind, 'include'))
        compile_one('cc', os.path.join(unwind, 'src', 'Unwind-wasm.c'), '-fdeclspec', '-D__WASM_EXCEPTIONS__=1',
                    '-D_LIBUNWIND_HAS_NO_THREADS', '-I' + os.path.join(unwind, 'include'), '-I' + os.path.join(unwind, 'src'))
        compile_one('cc', os.path.join(HERE, 'tag.S'))
        inc = '-I' + os.path.join(LIB, 'include')
        for f in SOURCES:
            compile_one('c++', os.path.join(LIB, 'src', f + '.cpp'), '-std=c++17', inc)
        compile_one('c++', os.path.join(HERE, 'web.cpp'), '-std=c++17', inc)
        wasm = os.path.join(d, 'cflat.wasm')
        run('c++', *target, '-O2', '-s', '-fwasm-exceptions', '-mexec-model=reactor', '-Wl,-z,stack-size=1048576',
            *(f'-Wl,--export={e}' for e in EXPORTS), *objs, '-o', wasm)
        with open(wasm, 'rb') as f:
            binary = f.read()
    js = glue('cflat.src.js')
    assert js.count('@WASM@') == 1
    with open(OUT, 'w', encoding='utf-8', newline='\n') as f:
        f.write(js.replace('@WASM@', base64.b64encode(binary).decode()))
    shutil.copyfile(OUT, os.path.join(os.path.dirname(LIB), 'extension', 'cflat.js'))
    print(f"{OUT}: {os.path.getsize(OUT) // 1024} KB, of which {len(binary) // 1024} KB is WebAssembly before encoding")


if __name__ == '__main__':
    main()
