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

The same project had a second rule worth taking: **left-to-right evaluation**. `cbc` does it everywhere (SPEC
E-16): where C's order could be noticed, operands go into temporaries first.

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
the boundary as pointer and length. Section 19 has what exists now:
the interpreter in a page. Compiling C♭ itself to WebAssembly, for speed, is still to do.

## 8. Windows

- **Works now:** every example and test passes as an x64 Windows program built with MinGW gcc and run under
  Wine, the Win32 example included. Use `--cc clang` or `--cc gcc` (MinGW).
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

Decided: compiled C♭ programs contain no interpreter (section 19 adds one beside the compiler), and C♭ should be able to compile to machine code and write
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

- **The behavior is `managed_ptr`'s; the mechanism is a count inside the object** (SPEC K-9 to K-14). `free` marks the object as ended,
  and its memory goes with the last reference. The table that `managed_ptr` began with, of the addresses of every
  reference, would have to be kept up to date whenever a struct or an array is copied. C♭ programs never name it; there is no `managed_ptr` type in the language. The C++ class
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

1. Left-to-right evaluation everywhere: **done**, with temporaries inside statement expressions. Lowering those
   to ordinary statements is still to do, and is the MSVC work.
2. Optional pointers `?*T` with `if let p = maybe { }`, replacing `0 as *void`.
   Then `i128`/`u128` (with `long long` as its other name), and `i256`/`i512` with their own arithmetic
   (section 17).
3. Function values (**done**, section 20) and `export fn`, then the C♭ tsrvd `echo` plugin.
4. `extern winapi` and `extern "name.dll"`, sharing CSHW's table.
5. The memory model: managed by default, `unmanaged`, `new` (section 16). It settles SPEC open issue 1.
6. A small standard library (list, map, string builder, processes and pipes), then C♭ in Tarocco.
7. `cbc check --json` and a language server.
8. Generics, kept small: generic functions and structs over types, no traits at first.

Revised: the Python compiler was written to prototype the language quickly, and the move to C++ now starts with the
library of section 19. Until the C++ version can do everything `cbc.py` does, `cbc.py` is the reference it is checked against.

### The gate

A proposal for what "flawlessly" means, so the gate can be checked and not argued:

- every rule in SPEC.md has a test (section 17 there lists the ones that do not yet), and SPEC section 16 has no open issue left that is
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

## 19. The library: C♭ inside other programs

Decided: the checker and an interpreter go into a **library in C++ with a plain C interface**, so that C♭ can live inside
other programs. The first two are the HyperCard-style card program, which is C++, and HTML pages.

| Command | What it does |
|---|---|
| `cbc prog.cb` | compiles |
| `cbc run prog.cb` | compiles, then runs |
| `cbi prog.cb` | interprets; a small program on top of the library, with no C compiler needed |

- **Same program, same behavior.** Every test runs through `cbc` and `cbi`, and output, panics and exit codes must match.
- **The interface** is a handful of C functions: load source, call a C♭ function, offer the host's functions to C♭, and
  receive output and errors. A trap in an embedded program comes back to the host as an error; it must not end the host.
- **HTML pages** use the library compiled to WebAssembly, and a small script that runs `<script type="text/cflat">`.
  C♭ reaches the page through functions that JavaScript offers.

The order:

1. Split `cbc.py` into a checker, a typed tree and a C writer: **done**. `cflat/tree.py` is the contract: the C++
   checker has to produce the same tree, and the interpreter runs it. Each Python file is the model for a C++ one.
2. The library in C++: lexer, parser, checker, interpreter, then `cbi` on top: **done**, in `lib/`. The interpreter
   compiles the tree to instructions of its own. Its pointers are (block, offset) pairs, checked at every use, so a
   script can't harm its host.
3. The WebAssembly build, the page script and a demo page: **done**, in `web/` and `lib/web/`. A `pub fn` is a function of
   the page, and all the C♭ scripts of a page are modules of one program.
4. The card program. `lib/examples/cards.cpp` stands in for it until then.
5. The C writer in C++ as well. Then the Python version can retire.

## 20. Making the language full

The order, each step finished in the compiler, the interpreter and the web version, with tests and SPEC.md, before the next:

1. **Functions in variables: done.** `let f: fn(i32) -> i32 = twice;`. They are plain functions. Ones that remember the
   variables around them come after step 3, because what they remember needs managed memory.
2. **Pointers that may be empty: done** (SPEC section 9a). `?*Node`, and the word is **`nullptr`**, because C♭ belongs to the C family.
   `if p != nullptr { }` makes `p` usable inside, and forgetting the test is a compile error. Only pointers and functions
   can be `nullptr`; a number that may be missing is `i32 ! E`, so that there is one way for each.
3. **Managed memory: done, together with the first part of classes** (SPEC section 9b; `unmanaged` is still to come). No garbage collector, and nothing is on the heap unless the program says so. `new` gives
   a counted reference, `free` ends the object at once and every other reference becomes `nullptr`, and `unmanaged` is
   for memory nobody counts. An object has to stay while one of its methods runs, even if that frees it: `managed_ptr`
   version 2 has `lock()` for this. An
   assignment has to take the new reference before it lets go of the old one: `head = head.next` is the test.
4. **Building text:** `format("{} clicks", n)` gives a text, with the rules of `println`.
5. **Classes** (section 21). Done: fields, functions, who may use what, `new`, `free` and destructors; one parent, `virtual` and `override`,
   and finding out what an object is with `match`. Next: `like` and `property`. This replaces "no classes" in section 3: what they have to do is set by the
   Tarocco samples, which lean on classes, growable lists and maps.
6. **Generics, kept small:** `List<i32>`, `Map<str, i32>`.
7. **Small things:** `match` on text, constants in `match` and in array sizes.

Targets: C is what `cbc` writes now, for gcc and clang. WebAssembly comes next, first through C and then written by the
library itself, so that a page can compile its own scripts. Machine code after that (section 10). .NET is left out until
there is a reason to use its libraries: a C# program can call a C♭ DLL once `export fn` exists.

## 21. Classes, and `like`

Decided, from a debate about `class Square : Rectangle, Rhombus`:

- **A class object lives on the heap**, is made with `new`, and is counted (section 16). Variables refer to it; a `struct` is still
  a value that is copied, with no parents.
- **Polymorphism** with `virtual` and `override`, both written out, so that a misspelled override is a compile error.
- **One parent gives a class its data and functions. Any number of classes can be named after `like`**: the class answers as each
  of them, without carrying their fields.
- **`like` is checked.** For every field of the pattern the class has a field of that name and type, or a `property`. It gets the
  pattern's functions, which work on those answers. If two of them bring the same function, it has to write its own.

```
class Shape             { public: name: str,          virtual fn area(self) -> f64; }
class Rectangle : Shape { public: w: f64, h: f64,     override fn area(self) -> f64 { return self.w * self.h; } }
class Rhombus   : Shape {
public:
    side: f64,
    angle: f64,                                       // a Rhombus can be given any angle
    virtual fn skew(self, a: f64) { self.angle = a; }
    override fn area(self) -> f64 { ... }
}

class Square : Shape like Rectangle, Rhombus {
    const angle: f64 = 90.0,
public:
    side: f64,                                        // answers Rhombus.side too
    property Rectangle.w = side;
    property Rectangle.h = side;
    property immutable Rhombus.angle = angle;         // whoever has a Square can read it, and not change it
    override fn skew(self, a: f64) { panic("a Square can't be skewed"); }
    override fn area(self) -> f64 { return Rectangle.area(self); }
}
```

**A property is never just a value.** It names a field, or it has a getter and perhaps a setter, which are functions and can do what they need to:

```
property diagonal: f64 {                              // of the class itself
    get { return self.side * 1.41421356; }
    set(d) { self.side = d / 1.41421356; }
}
property Rhombus.angle { get { return 90.0; } }       // or as the answer for a pattern; no setter, so it can't be changed
```

The words before a property come in any order, as they do for a field: `immutable property Rhombus.angle = angle;` and
`property immutable Rhombus.angle = angle;` are the same, and so is either with `public`. Both spellings need a test.

A `Square` seen as a `Rectangle` stays a square: `r.w = 5.0` sets its `side` to 5, and `r.h = 6.0` after that sets it to 6. That may
surprise, but it does no harm: it is a square the whole time. An `angle` of 35 degrees would break everything that makes it a square,
so `Square` answers for it with `property immutable`. A plain `Rhombus` can still be given any angle.
Several parents with data, as in C++, would give it a
`w`, an `h` and a `side` that can disagree. (With a shared ancestor as the default they could be added; `like` covers what
they were wanted for.)

**Who may change a field, and who says so.** In its own class:

| Field | From outside | In the class's own functions |
|---|---|---|
| plain | read and write | read and write |
| `immutable` | read | read and write |
| `const` | read | read; it is set once, by `new` |

A class that is `like` a pattern can be stricter than the pattern, with `property immutable`, a property without a setter, or a field that is
itself less open. Then `r.angle = 35.0` is "access denied: `Rhombus.angle` of a `Square` can't be changed". It is a compile error where the compiler sees that `r` is a `Square`. Where `r` is a `Rhombus` that may be one, only the running
program knows, so it is a trap.

- `&r.w` is `&` of the field that answers. If that may not be changed, or a getter answers, it is refused in the same way.
- A function taken over from the pattern counts as the class's own, so it may change an `immutable` field, but never a `const` one or a property without
  a setter. If it would, as `Rhombus.skew` does, the class has to `override` it, or it is a compile error. This is why `Square.angle` above is `const`: `immutable` alone
  keeps others out, and not `skew`.

**Whom a class trusts.** `friend Editor;` lets `Editor`'s functions use everything in the class. `mutable(Painter) color: str` does that
for one field: others can read it, and `Painter` can change it. The name is from C++, where `mutable` means something else (a member that may change in a
`const` object); the brackets keep the two apart. Done, see SPEC K-8.

Cost: reading a field through a class that something is `like` has to find out who answers. `cbc` and the interpreter see the whole
program, so other classes don't pay.

Also decided: the dot, also in a `property`. Members of a `class` are private unless marked, as in C++, with `public`, `protected`
and `private` for one member or, with a colon, for what follows. An object cleans up in its destructor, `~Window()`, which is
always virtual: what ends is the whole object, whatever it was seen as.
