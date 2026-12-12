# C♭ (C-flat)

*Same notes, fewer accidents.*

On a piano, C♭ is the same key as B, and B is the language C grew out of. So C♭ is C taken down a half step:
the same machine model, the same speed and the same C ABI, minus the accidents: no undefined integer
overflow, no out-of-bounds writes, no silent conversions, no forgotten error codes, no header files.

This is a working prototype. `cbc.py` checks C♭ source and lowers it to readable C, then hands the C to
gcc or clang. Every C♭ program either does what its source says or stops with a message that names
the file and line. It never quietly does something else.

```
python3 cbc.py run examples/hello.cb        # build and run
python3 cbc.py c examples/hello.cb          # show the generated C
python3 cbc.py build examples/hello.cb -o hello
python3 tests/run_tests.py                  # 48 tests; add --cc clang to use clang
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
| `malloc` and `goto cleanup` | `alloc(T, n)` returns a zeroed `[]T`; `defer free(buf);` runs on every way out |
| `switch` with fallthrough | `match` on tagged enums, error unions and integers; missing cases are compile errors |
| `errno`, -1, NULL returns | `T ! E` error unions with `try`, `catch` and `match`; ignoring one is a compile error |
| `printf("%d", x)` with unchecked varargs | `println("{} {x} {.2}", a, b, c)`, checked at compile time; structs and enums print themselves |
| `->` | `.` reaches through pointers |
| `++`, `?:`, the comma operator, `goto` | gone |
| calling C | still one line: `extern "math.h" fn sqrt(x: f64) -> f64;` and `c"..."` / `w"..."` literals |

## Language summary

- **Items:** `fn`, `struct`, `enum` (variants may carry fields), `const`, `var` (globals), `import`, `extern`, `pub`.
- **Methods:** `fn Vec2.len(self) -> f64`; `self: *Vec2` for methods that change their receiver;
  no `self` for associated functions called as `Vec2.new(...)`.
- **Types:** primitives above; `*T`, `[]T`, `[N]T`, `T ! E` (error union), `!E` (no value, or an error).
- **Statements:** `let`, `var`, `if`/`else`, `while`, `do { } while c;`, `do { } until c;`, `loop { }`, `loop n { }`, `loop n as i { }`,
  `for i in 0..n`, `for x in xs`, `for i, x in xs`, `match`,
  `defer`, `break`, `continue`, `return`, `return err e`.
- **Builtins:** `print`, `println`, `panic` (format strings), `assert`, `alloc(T, n)`, `free(slice)`, `sizeof(T)`.
- **Format placeholders:** `{}` any value, `{x}` hex, `{c}` character, `{.N}` float with N decimals; `{{` and `}}` for braces.
- **`main`** may return nothing, `i32`, `!E` or `i32 ! E` (an error prints `error: ...` and exits 1), and may take `args: []str`.
- **Exit codes:** a panic exits 101 with `panic at file.cb:line: message` on stderr.

## Layout

```
cbc.py               the compiler (one file, Python 3.8+, no dependencies)
examples/            hello, shapes, errors, memory, interop, modules/, windows/
tests/pass/          programs whose output must match, backing rules in SPEC.md
tests/fail/          programs that must not compile, each with the expected error
tests/panic/         programs that must trap at run time, each with the expected message
tests/run_tests.py   runs all of it
vscode-cflat/        VS Code extension (highlighting, brackets, Problems-panel errors) and a tasks.json
SPEC.md              the language definition (draft 0.1): numbered rules, each mapped to its tests
DESIGN.md            why it's shaped this way, and where it could go (CSHW, web, Windows)
```

## Status

- 48 of 48 tests pass with gcc 13 and clang 18 on Linux, and the generated C is free of `-Wall -Wextra` warnings.
- All examples cross-compile for 64-bit Windows with MinGW gcc, also without warnings. They have **not been
  run on Windows yet**; `examples/windows/hello_win32.cb` is the first thing to try there.
- Known gaps in v0: no generics, function values or optional pointers yet (`0 as *void` is the explicit
  interop escape hatch); slicing a `let` array yields a writable slice; argument evaluation order inside
  ordinary calls is C's (unspecified), though `print`, `println` and `panic` evaluate left to right; a panic
  exits without running `defer`s; `usize` is assumed to be 64 bits.
