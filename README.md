# C♭ (C-flat)

*Same notes, fewer accidents.*

On a piano, C♭ is the same key as B, and B is the language C grew out of. So C♭ is C taken down a half step:
the same machine model, the same speed and the same C ABI, minus the accidents: no undefined integer
overflow, no out-of-bounds writes, no silent conversions, no forgotten error codes, no header files.

This is a working prototype, in Python for now (the real one will be in C++). `cbc.py` checks C♭ source and lowers it to readable C, then hands the C to
gcc or clang. Every C♭ program either does what its source says or stops with a message that names
the file and line. It never quietly does something else.

```
python3 cbc.py examples/hello.cb            # compile to ./hello (-o names it something else)
python3 cbc.py run examples/hello.cb        # compile, then run
python3 cbc.py c examples/hello.cb          # show the generated C
lib/build/cbi examples/hello.cb             # run it without compiling; lib/README.md says how to build cbi
python3 tests/run_tests.py                  # 272 tests; add --cc clang to use clang
```

On Windows use clang (Visual Studio's "C++ Clang tools" component, or the LLVM installer) or MinGW gcc:
`python cbc.py run examples\hello.cb --cc clang`. MSVC's `cl.exe` can't compile the output yet (see
[DESIGN.md](DESIGN.md)).

## A taste

```
enum ParseError { Empty, BadDigit(at: usize), TooBig }

fn parse_u32(s: str) -> u32 ! ParseError {          // "a u32, or a ParseError"
    if s.len == 0 { return err ParseError.Empty; }
    var n: u64 = 0;
    for i, c in s {
        if c < '0' || c > '9' { return err ParseError.BadDigit(i); }
        n = n * 10 + (c - '0') as u64;               // overflow would trap, not wrap
        if n > 4294967295 { return err ParseError.TooBig; }
    }
    return n as u32;
}

fn main() -> !ParseError {
    let port = parse_u32("80x") catch 8080;          // fallback value
    match parse_u32("12x") {                         // must handle both outcomes
        ok(n) => println("got {}", n);
        err(e) => println("failed: {}", e);          // prints ParseError.BadDigit(2)
    }
    let total = try parse_u32("42");                 // pass the error up to the caller
    println("port {} total {}", port, total);
}
```

## What's in, what's out

| C has | C♭ has instead |
|---|---|
| `#include`, headers, declaration order | `import geom;` loads `geom.cb`; `pub` exports; order never matters |
| `int`, `long`, `size_t` of varying size | `i8`..`i64`, `u8`..`u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `str`; `int` and `long` both mean `i64` |
| silent narrowing, `-1 < 0u` being false | widening is implicit, narrowing needs `as`, mixing signed and unsigned is a compile error |
| signed overflow is undefined | `+ - * / %` trap on overflow and division by zero; `+% -% *%` wrap on purpose |
| `flags & MASK == 0` parses as `flags & (MASK == 0)` | bitwise operators bind tighter than comparisons |
| any integer is a condition | conditions are `bool` |
| uninitialized variables | every variable has a value; `zero` gives all-zero bits explicitly |
| `const` that you have to opt into | `let` is immutable, `var` is not; `&` only works on a `var` |
| pointer arithmetic, arrays that decay | `*T` points at exactly one thing; `[]T` slices carry their length and are bounds-checked; `[N]T` arrays are values |
| any pointer can be `NULL` | `*T` never is; `?*T` may be `nullptr`, and the compiler insists on a check before it is used |
| `new` and `delete`, `shared_ptr` | `new Card{name: "Home"}` is counted and ends by itself; `free(card)` ends it now, and every other reference becomes `nullptr` |
| `malloc`, and a `free` on every way out | `alloc(T, n)` returns a zeroed `[]T` that is counted too: it goes with the last slice of it, and using it after a `free` traps |
| managing memory by hand | when you say so: `unmanaged alloc(T, n)`, or `unmanaged;` at the top of a file |
| `switch` with fallthrough | `match` on tagged enums, error unions and integers; missing cases are compile errors |
| `errno`, -1, NULL returns | `T ! E` error unions with `try`, `catch` and `match`; ignoring one is a compile error |
| `printf("%d", x)` with unchecked varargs | `println("{} {x} {.2}", a, b, c)`, checked at compile time; structs and enums print themselves |
| `->` | `.` reaches through pointers |
| `++`, `?:`, the comma operator, `goto` | gone |
| `int (*f)(int)` | `fn(i32) -> i32`: functions in variables, fields, tables and parameters |
| calling C | still one line: `extern "math.h" fn sqrt(x: f64) -> f64;` and `c"..."` / `w"..."` literals |

## Language summary

- **Items:** `fn`, `struct`, `enum` (variants may carry fields), `class`, `const`, `var` (globals), `import`, `extern`, `pub`.
- **Methods:** `fn Vec2.len(self) -> f64`; `self: *Vec2` for methods that change their receiver;
  no `self` for associated functions called as `Vec2.new(...)`.
- **Classes:** `class Button : Control` has one parent; `virtual` and `override` functions; `match part { Button(b) => ... }` finds out what an object is.
  `class Square : Shape like Rectangle, Rhombus` answers as all three, with the fields of one; `property Rectangle.w = side;` says how, and `property size: f64 { get { } set(s) { } }` works things out. Fields and functions are private unless `public:` says otherwise; `new Card{...}`; the destructor `~Card()`;
  `immutable` (others can only read it), `const` (set once), `friend Editor;` and `mutable(Painter) color: str` for whom the class trusts.
  `final immutable` and `final override fn` are closed to children; a `const fn` changes nothing of its object, except fields that are `mutable`.
  `const Card` is a reference that only reads, `const []i32` a slice and `const *Pt` a pointer, and nothing casts that away.
  `part as ?Button` is `nullptr` if it isn't one; `card.clone()` copies an object, and `clone(from) { }` says what the copy gets of its own.
- **Generics:** `class List<T> { }`, `struct Pair<A, B> { }`, `fn largest<T>(xs: const []T) -> T`; `new List<i32>{}`, and `largest(numbers[..])` finds its types by itself. See `examples/generics`.
- **Types:** primitives above; `*T`, `[]T`, `[N]T`, `T ! E` (error union), `!E` (no value, or an error),
  `fn(A) -> R` (a function), and `?*T`, `?fn(A) -> R`, `?Card` (or `nullptr`).
- **Statements:** `let`, `var`, `if`/`else`, `while`, `do { } while c;`, `do { } until c;`, `loop { }`, `loop n { }`, `loop n as i { }`,
  `for i in 0..n`, `for x in xs`, `for i, x in xs`, `foreach (var x in xs)`, `match`,
  `defer`, `break`, `continue`, `return`, `return err e`.
- **C's `void*`** is `rawptr`. `object as rawptr` is a ticket that C can hand back, and `data as ?Card` looks it up.
- **Web pages:** `web/cflat.js` runs C♭ in a page, and `cbc web app.cb` compiles it for one. See [web/README.md](web/README.md).
- **Builtins:** `print`, `println`, `panic` (format strings), `format` (the same, as a `str`), `assert`, `alloc(T, n)` and `unmanaged alloc(T, n)`, `free(slice)` and `free(object)`, `malloc(n)` (bytes, as a `rawptr`) and `free(rawptr)`, `sizeof(T)`, `reinterpret(T, p)`, `pin(object)`, `unpin(ticket)`.
- **Format placeholders:** `{}` any value, `{x}` hex, `{c}` character, `{s}` bytes as text, `{.N}` float with N decimals; `{{` and `}}` for braces.
- **`main`** may return nothing, `i32`, `!E` or `i32 ! E` (an error prints `error: ...` and exits 1), and may take `args: []str`.
- **Order:** operands and arguments are evaluated left to right, always.
- **Exit codes:** a panic exits 101 with `panic at file.cb:line: message` on stderr.

## Layout

```
cbc.py               the command line (Python 3.8+, no dependencies)
cflat/syntax.py      source text -> syntax tree
cflat/check.py       syntax tree -> typed tree; finds every compile error
cflat/members.py     the part of it for classes: parents, `like`, properties, virtual functions
cflat/tree.py        the typed tree: what a checked program consists of
cflat/types.py       the types, and their arithmetic
cflat/emit_c.py      typed tree -> C; the only file that knows C
examples/            hello, classes, controls, squares, shapes, errors, memory, interop, modules/, windows/
tests/pass/          programs whose output must match, backing rules in SPEC.md
tests/fail/          programs that must not compile, each with the expected error
tests/panic/         programs that must trap at run time, each with the expected message
tests/run_tests.py   runs all of it, and checks the command line
lib/                 the checker and an interpreter as a C++ library with a C interface, for embedding C♭ in
                     other programs, and cbi on top of it; see lib/README.md
web/                 C♭ in web pages: cflat.js, a page of examples and a place to try C♭ (see web/README.md)
vscode-cflat/        VS Code extension (highlighting, brackets, Problems-panel errors) and a tasks.json
SPEC.md              the language definition (draft 0.1): numbered rules, each mapped to its tests
DESIGN.md            why it's shaped this way, and where it could go (CSHW, web, Windows)
```

## Status

- 272 of 272 tests pass with gcc 13 and clang 18 on Linux, and the generated C
  compiles without warnings.
- The tests of the language passed as 64-bit Windows programs, built with MinGW gcc and run under Wine 11, and so did
  `examples/windows/hello_win32.cb`, message box included. Since `alloc` is counted they have been built that way, but not run.
- With `cbi` built, the suite runs every program both ways and compares the two checkers: 794 checks. Interpreted
  programs run 3 to 11 times slower than compiled ones, and start in a few milliseconds.
- The suite passes through the WebAssembly build too (in Node), and `tests/web/index.html` passes in Chrome.
- Known gaps in v0: there are no lists or maps yet (DESIGN.md section 20 has the plan);
  objects or memory that refer to each other in a ring stay until `free` breaks it (SPEC K-9); slicing a `let` array yields a writable slice;
  nothing checks an `extern` declaration against its header; a panic exits without running `defer`s; `usize`
  is assumed to be 64 bits.
