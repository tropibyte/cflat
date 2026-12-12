# C♭ design notes

Brainstorm notes behind the prototype: the name, the rules, how it relates to CSHW and Tarocco (the
card-stack compiler), and where it could go next.

## 1. The name: C♭ or C−

| | C♭ (C-flat) | C− (C-minus) |
|---|---|---|
| The joke | C♭ is the same piano key as B, and B is the language C came from: "C taken down a half step" | "C with things taken away" |
| What a reader hears | a musical, slightly classy name | a school grade: "barely passing" |
| Typing and searching | `cflat`, `.cb` files, `cbc` compiler; all plain ASCII | `c-` gets eaten by search engines and shells; `cminus` is already a well-known teaching language |
| Tagline | *Same notes, fewer accidents.* (accidentals are sharps and flats; accidents are bugs) | none comes to mind |

Decided: **C♭**, written `cflat` wherever ASCII is needed (repo `cflat`, files `.cb`, compiler `cbc`).

## 2. The one rule: agree or trap

Borrowed from rule R3 of Tarocco, the card-stack compiler (a program either behaves exactly as specified, or it
stops with a defined error, and it never silently differs). For C♭: **a program the compiler accepts either
does what its source says, or stops with `panic at file.cb:line: why`.** Concretely, in v0:

- integer `+ - * / %` trap on overflow, division by zero and `MIN / -1`; shifts trap past the type's width
- slice and string indexing and slicing are bounds-checked
- float to integer `as` traps when the value doesn't fit (C makes that undefined)
- every variable, field and allocation starts with a value; `zero` and `alloc` give all-zero bits
- wrapping is something you ask for, with `+% -% *%`, never something that just happens

The same project had a second rule worth taking: **left-to-right evaluation**. v0 does it for
`print`/`println`/`panic` (all values are computed before anything is printed); ordinary calls still inherit
C's unspecified order, and fixing that is a roadmap item.

## 3. What "flat" means

1. **Flat build.** No preprocessor and no headers. A module is a file; `pub` is the export list; nothing
   needs to be declared before it is used.
2. **Flat types.** Structs, tagged enums and methods. No classes, inheritance, overloading or hidden
   constructors and destructors; cleanup is a `defer` you can see.
3. **Flat control flow.** No exceptions, no `goto`, no fallthrough. Errors are values (`T ! E`), and every way
   out of a function is either in its signature or a panic.
4. **Flat memory.** No collector running at a time of its own choosing. A pointer points at one thing; a
   slice knows its length. (Section 16 revises this: heap memory is reference counted unless `unmanaged`.)
5. **Flat interop.** The output is readable C, and `extern` calls C directly. C♭ fits wherever C fits.

## 4. How it differs from C, TypeScript and Python

| | C | C♭ | TypeScript | Python |
|---|---|---|---|---|
| Runs as | native code | native code, via C | JavaScript in a browser or Node | bytecode in an interpreter |
| Memory | manual | manual with `defer`; zeroed allocation; bounds checks | garbage collected | garbage collected |
| Types checked | at compile time, loosely | at compile time, strictly (no implicit narrowing or signedness mixing) | at compile time, then erased; `any` lets anything through | at run time (hints are optional) |
| Data layout | you choose | you choose (`struct` is a C struct) | the engine chooses | the interpreter chooses |
| Errors | return codes, errno | `T ! E` values that can't be ignored | exceptions | exceptions |
| Integer overflow | undefined | traps, or wraps on request | numbers are doubles | integers grow without limit |
| Talking to the OS | directly | directly, through `extern` | through Node or browser APIs | through C extensions or ctypes |
| Best at | anything, if you're careful | the same jobs as C, more safely: tools, servers, plugins, compute kernels | UIs and web front ends | glue, scripting, data work |

The short version: TypeScript and Python make you safe by putting a runtime between you and the machine.
C♭ tries to get most of that safety with no runtime at all, which is why it can be used for things
like a CSHW builtin or a server plugin.

## 5. CSHW and C♭

The way to split the work: csh scripts for glue, C♭ for anything that has to be fast, exact or
long-lived. Three levels, from "works today" to "worth building":

1. **Today.** `python cbc.py run tool.cb` from a CSHW script. C♭ was shaped to sit well in a shell: a
   `main` that returns `!E` prints `error: ...` to stderr and exits 1, and a panic exits 101 with the file
   and line, so `$status` and `if ($status != 0)` just work.
2. **Compiled scripts.** CSHW could treat a `.cb` file like a script: `cshw tool.cb args` compiles it once,
   caches the binary under a hash of its source, and runs it. Start-up stays instant after the first run,
   and nobody has to think about build steps. Tarocco's two-engine idea fits here too: a
   small reference interpreter (`cbi`) for instant runs and debugging, beside the compiler, with every test
   run through both and compared.
3. **C♭ as a plugin language.** The tsrvd plugin ABI is already plain C: a `TsrvdConn` table of function
   pointers, plus four exported functions. Two features would let C♭ implement it directly: **function
   values** (to call `c.recv(c.handle, ...)`) and **`export fn`** (to give a function an unmangled C name in
   a DLL). That makes a concrete milestone: rewrite the `echo` plugin in C♭, then let CSHW load builtins
   the same way.

CSHW's coroutines are a natural later addition too: `async`-free, stackful coroutines in the runtime,
so that C♭ code called from CSHW can yield back to the shell's scheduler.

## 6. Ideas from Tarocco

| There | Here |
|---|---|
| Agree or trap (R3) | the core rule of C♭ (section 2) |
| Literal names checked at compile time, so a typo is a compile error | format strings checked at compile time: placeholder count, `{x}` only on integers, `{.N}` only on floats |
| Every feature has an ID and a test (R6), and planted faults (R7) | every test states its expectation in its own first lines; planted-fault testing is a natural next step |
| Two engines compared on every input | `cbi` beside `cbc` (section 5) |
| Determinism (R4): no clock, address or hash order leaks in | worth keeping as a library rule: time and randomness come in through parameters |
| The message path, and one signature per message name | maps onto C♭'s tagged enums: a message is an enum variant, so its payload *is* its single signature; a path is a slice of handlers; `forward()` is a handler returning `Unhandled`. A card-and-stack UI library could be written in C♭ itself |

Tarocco was first called HyperCard, compiled. That name is an Apple trademark, so it was renamed: Tarocco is a
Sicilian blood orange, and tarocchi are the old Italian tarot cards.

## 7. Web

C♭ compiles to C, so it reaches the browser the same way C does: `clang --target=wasm32` with the WASI SDK,
or Emscripten. That suits the work you already do in Wasm, like the crash-dump viewer's parsers and the
puzzle generator's geometry: C♭ for the compute core, TypeScript for the page. C♭ isn't trying to replace
TypeScript for DOM work. Roadmap: an `extern "js"` form that becomes a Wasm import, and slices that cross
the boundary as pointer and length. Not built or tested yet.

## 8. Windows

- **Works now (compile-checked):** every example and runtime test cross-compiles for x64 Windows with MinGW
  gcc, warning-free with `-Wall -Wextra`. Use `--cc clang` or `--cc gcc` (MinGW). The binaries haven't run
  on Windows yet; the Wine in the build container was broken.
- **Win32 interop:** `extern "windows.h" fn MessageBoxW(...)` plus `w"..."` UTF-16 literals for the `...W`
  functions and `c"..."` for the `...A` ones. See `examples/windows/hello_win32.cb`. Handles are `*void`
  for now.
- **MSVC (`cl.exe`):** the output uses GNU statement expressions and `__builtin_*_overflow`. Making it MSVC-clean
  means lowering `try`, slicing and printing into ordinary statements with temporaries (cleaner C anyway),
  and using portable overflow checks. This is medium-sized and well understood.
- **DLLs:** `export fn` (above) gives you `__declspec(dllexport)` functions with plain C names.

## 9. VS Code

`vscode-cflat/` follows the same layout as `cshw-lang`: a TextMate grammar, language configuration, and a
`$cbc` problem matcher, so compile errors land in the Problems panel. `vscode-cflat/tasks.json`, copied into
`.vscode/`, binds Ctrl+Shift+B to "run the current file". A language server comes next: the compiler already knows every type and
position, so `cbc check --json` is a small step, and hover, go-to-definition and live errors follow from it.

## 10. A native backend: C♭ makes its own EXEs

Decided: the no-interpreter rule stays, and C♭ should be able to compile to machine code and write
executables itself. Today `cbc` already produces native binaries with no interpreter inside, but it gets
there by writing C and needs gcc or clang installed.

| Route | What it takes | Trade-off |
|---|---|---|
| Through C (today) | nothing more | every platform and a mature optimizer, but users need a C compiler |
| Ship a C compiler beside `cbc` | packaging only | feels self-contained; still someone else's compiler |
| Own backend | typed IR, x86-64 and ARM64 code generators, executable writers | no dependencies at all; weaker optimization for a long time |

Tarocco already has a typed IR, x86-64 and ARM64 generators and an ELF writer. The missing piece for
Windows is a PE writer, including the import table for calling DLLs.

Plan: keep the C route as the reference, add the native backend beside it, and run every test through
both and compare. That is Tarocco's two-engine check, and it is how a new code generator earns trust.
The C route stays useful for optimized release builds.

Order, decided: the native backend starts only after `cbc` works flawlessly on top of gcc (section 18).
What the native route gives up at first: gcc's optimizer, and source-level debugging in Visual Studio,
which needs PDB files and is the hardest single piece.

## 11. `extern winapi`: share CSHW's function table

Without a C compiler nothing can read `windows.h`, so an extern names where the function lives instead.
CSHW already works this way: `winapi MessageBox 0 "hi" "cshw" 0` looks the name up in a built-in table,
finds the DLL, picks the W variant and calls it through `rundllproc`; `%APPDATA%\cshw\winapi.tsv` adds
or overrides entries. C♭ should use the same model and the same table:

```
extern winapi fn MessageBox(owner: *void, text: *u16, caption: *u16, flags: u32) -> i32;
extern "my.dll" fn Frobnicate(handle: *void) -> i32;      // the explicit form, like rundllproc
```

- Same rule as CSHW: the bare name means the W variant; add `A` to force ANSI.
- A name plus a DLL is exactly what a PE import table stores, so this fits the native backend.
- The two complement each other. CSHW calls are untyped, and a wrong argument can crash the shell. C♭
  declares the signature, so every call is checked before anything runs. Try a call in a CSHW script,
  then move it to C♭ when it has to be safe and fast.
- Later: let the table carry signatures for common functions, so CSHW can refuse a bad `winapi` call
  and C♭ needs no declaration for them.

## 12. Python: only if needed, and outside the process

Python was a placeholder in the card-stack project. C♭ is the language going forward, and Python access
is optional, so nothing about Python goes into the language or the compiler.

1. **Out of process first.** A C♭ program or CSHW script runs `python script.py` and reads the result.
   This needs only a small process-and-pipes library, which CSHW scripting wants anyway.
2. **Python calling C♭.** Once `export fn` exists, a `.cb` file builds as a DLL that Python loads with
   `ctypes`; `cbc` could write the wrapper.
3. **In-process embedding, later, as a library.** CPython's API is plain C, so a `py` module can be
   written in C♭ itself, with Python exceptions returned as `T ! py.Error`.

In Tarocco, Python always stays out of process, and each call's result is written into the recorded
input (as dialog answers are), so replay stays deterministic and no interpreter enters the binary.

## 13. C♭ as Tarocco's scripting language

C♭ replaces the typed-Python subset in stacks. The fit is close: both are fully compiled, both follow
"agree or trap," and Tarocco's rule that all handlers of one message share a signature maps onto C♭'s
tagged enums (section 6). Open questions, to settle by trying it:

- Tarocco scripts lean on a garbage collector, growable lists, dicts and f-strings; C♭ v0 has slices,
  `alloc`/`free` and `defer`. Stacks probably need a small standard library (growable list, map, string
  builder) and a per-event arena, so handlers never call `free`.
- Tarocco's reference interpreter would have to interpret C♭ (the `cbi` in section 5), or the second
  engine becomes the C route against the native backend.

## 14. Where the syntax comes from

Kept as is. It is the modern systems-language style: `fn name(x: i32) -> i32` and sized integer names
from Rust and Zig; `let`/`var` from Swift; `*T`, `[]T`, `[N]T` from Zig and Go; error unions with `try`
and `catch` from Zig; enums with payloads and `match` from Rust and ML; `defer` from Go; methods attached
from outside the type, as in Go. From C: braces, semicolons, operators, `struct`, and the memory model.
Every declaration starts with a keyword, which removes C's `a * b;` ambiguity and keeps the parser small.

History, for the name: B (Thompson, 1969) was typeless, every value one machine word. C added types to
B. C♭ keeps B's small, plain surface and tightens C's types further.

## 15. Loops: what is decided, and the `foreach` question

Decided:

- **`loop`** is the keyword CSHW already uses, so C♭ uses it the same way (`iterate` was considered and
  dropped). `loop { }` is `while true`; `loop n { }` runs n times; `loop n as i { }` also gives the counter.
- **`do { } while c;`** as in C, and **`do { } until c;`**, which stops when the condition becomes true.
  There is no `do { } loop`: a bare `loop { }` already says that.
- `while` stays as it is.

Open: **`foreach`**. The keyword is reserved so no program can take the name. Today `for` does two jobs
(`for i in 0..n` and `for x in xs`), and `loop n as i` now overlaps the first one. The choices:

| Choice | Looks like | For | Against |
|---|---|---|---|
| A. Split by job | `for i in 0..n`, `foreach x in xs` | one spelling per job; the keyword says what is being walked | `for` and `loop n as i` still overlap when the range starts at 0 |
| B. Both spellings | `for x in xs` and `foreach x in xs` | nothing breaks; either habit works | two ways to write one thing, which a spec has to justify |
| C. CSHW style | `foreach x (xs) { }` | a script moves between CSHW and C♭ with little change | parentheses here and nowhere else in C♭ |
| D. Retire `for` | `loop n as i`, `foreach x in xs`, `while` for other ranges | smallest set: every loop keyword has one job | a range that starts above 0 or steps needs `while`, or `loop` grows a `from` |

Questions that decide it: should a CSHW script be pasteable into C♭ with few edits (favors C), or is C♭
its own language that merely feels related (favors A or D)? And should `foreach` give the index too, as
`for i, x in xs` does now?

## 16. Memory: managed by default, `unmanaged` when you say so

Decided:

- **Heap memory is managed by default.** A managed pointer is reference counted. The compiler inserts
  the bookkeeping at every copy and every scope exit, and the object is freed when the last reference
  goes away.
- **An explicit `free` ends the object at once, and every other reference to it knows.** This is the
  behavior of the `managed_ptr<T>` class this design comes from (rebuilt as the `managed_ptr` repository,
  a C++17 header with tests): free once, and no reference dangles.
  In C♭ terms, using a reference after that traps.
- **`unmanaged` is the explicit opt-out**, for memory handed to the operating system (a clipboard block
  belongs to Windows once it is given away), for `extern` calls, and for code where a count costs too much.
  It follows the language's pattern that the risky thing is the one you spell out, like `+%` and `as`.
  With freedom and privilege comes responsibility: nothing checks an unmanaged pointer.
- **C♭ cannot save the world.** The promise stops at `extern` (SPEC rule C-2). Managed pointers do not
  cross into C; only unmanaged ones do.
- **Plain `*T` from `&x`** stays, as a borrow of a local or a field.

- **The mechanism is `managed_ptr`'s, under the hood.** C♭'s default allocation uses the same table as the
  `managed_ptr` C++ project: object address to the addresses of every reference, each nulled when the
  object is freed. C♭ programs never name it; there is no `managed_ptr` type in the language. The C++ class
  is a separate library for C++ programs. (Measured there: dereferencing costs nothing extra, and copies
  cost a lock and a lookup.)

A sketch, not final syntax:

```
let p = new Point{ x: 1, y: 2 };            // managed: counted, freed for you
let q = p;                                  // second reference
free(p);                                    // the object ends now; q knows
let buf: unmanaged []u8 = alloc(u8, 64);    // yours to free or to hand off
```

This replaces "no hidden allocation, no collector" (section 3, point 4) with: nothing is collected
behind your back at an unknown time, but counts are kept for you unless you opt out. It also closes
most of SPEC open issue 1.

Open questions:

| Question | Choices |
|---|---|
| What does a freed reference look like to the program? | It traps on use. Should there also be a test (`p.alive`), or an optional type so it can be checked with `if let`? |
| Cycles | A pointing to B pointing to A never reaches zero. Explicit `free` breaks a cycle safely. Are weak references also needed? |
| Threads | Counts shared across threads must be atomic. Always, or only for values marked shared? |
| A file-level declaration | Either a switch that turns management on for a file, or (suggested) a restriction such as "this module is `unmanaged` only", for kernel and plugin code. A restriction avoids splitting the language into two dialects. |
| Slices | Does `alloc` return a managed slice by default, with the same rules? |

## 17. Wider integers

- **In:** `i128`/`u128`, `i256`/`u256`, `i512`/`u512`. Fixed size, on the stack, trapping on overflow like
  every other integer. gcc, clang and MinGW support 128 bits directly, including overflow checks. 256
  and 512 need C♭'s own multi-word arithmetic (gcc 13 has no 256-bit type; clang 18 has one but its
  overflow checks stop at 128 bits). A native backend needs those routines anyway.
- **On hold until needed:** `bigint`, a number that grows. It needs heap memory, so it waits for the
  memory model above. CSHW's `bc` library is the natural base when the time comes.
- **Decided, and built:** `int` and `long` are both names for `i64`. They are refused in `extern`
  declarations, because C means something else by them there (`int` is 32 bits; `long` is 32 bits on
  Windows and 64 on Linux), and a silent size mismatch in a Win32 call is exactly the kind of accident C♭
  exists to stop.
- **Decided, waiting on `i128`:** `long long` will be the name for `i128`. Note for C and C++ readers: there
  `long long` is 64 bits.
- **Skipped:** `hyper` as a name for `i128`. The word is taken: in Microsoft's IDL and in the XDR standard,
  `hyper` means a 64-bit integer.
- **Still open:** whether an integer literal with no other context should default to `int` (it is `i32` today).

## 18. Roadmap

Decided: **`cbc` becomes self-sufficient in the end, but only after it works flawlessly on top of gcc.**
The C route is never dropped; it stays as a second backend for optimized and debuggable builds, and as
the reference every other engine is compared against.

### Phase 1: flawless on top of gcc

1. Left-to-right evaluation everywhere (hoist call arguments and struct fields into temporaries); this
   also removes most statement expressions, which is the MSVC work.
2. Optional pointers `?*T` with `if let p = maybe { }`, replacing `0 as *void`.
   Then `i128`/`u128` (with `long long` as its other name), and `i256`/`i512` with their own arithmetic
   (section 17).
3. Function values and `export fn`, then the C♭ tsrvd `echo` plugin.
4. `extern winapi` and `extern "name.dll"`, sharing CSHW's table.
5. The memory model: managed by default, `unmanaged`, `new` (section 16). It settles SPEC open issue 1.
6. A small standard library (list, map, string builder, processes and pipes), then C♭ in Tarocco.
7. `cbc check --json` and a language server.
8. Generics, kept small: generic functions and structs over types, no traits at first.

Decided: the compiler stays in Python through this phase and moves to C++ late, as the last step
before phase 2. The language itself is still being developed, and changes are quick to make in Python.
The move has to come before phase 2, since the native backend borrows Tarocco's C++ code generators;
the tests and SPEC.md check the port.

### The gate

A proposal for what "flawlessly" means, so the gate can be checked and not argued:

- every rule in SPEC.md has a test (17 do not yet), and SPEC section 16 has no open issue left that is
  not explicitly accepted;
- all tests pass on Windows (clang and MinGW) and on Linux (gcc and clang), with the generated C free
  of warnings;
- the examples have been run on a real Windows machine, including the Win32 one;
- generated random programs neither crash `cbc` nor produce C that the C compiler rejects.

### Phase 2: self-sufficient

First, port `cbc` from Python to C++, still producing C, and pass the gate again with the port.

9. `cbc run` as an interpreter: the same front end, a second way to execute, and instant starts for CSHW
   scripts. Calls to DLL functions can use the mechanism behind CSHW's `rundllproc`.
10. The native backend: IR, x86-64, the Windows calling convention, PE and ELF writers, and a runtime with
    no C library. Every test runs through the C route, the interpreter and the native backend, and the
    three must agree.
11. `extern "js"` and a Wasm target.
12. Rewrite `cbc` in C♭.
