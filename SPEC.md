# The C♭ Language Specification

**Draft 0.1, December 2026. Tropibyte, Inc.**

This document defines C♭ (C-flat). It describes the language, not the compiler: where `cbc` and this text
disagree, one of them has a bug, and section 16 lists the disagreements known today.

Every rule has an ID. A rule is **tested** when a file under `examples/` or `tests/` fails if the rule is
broken; section 17 maps rules to tests. A rule with no test is marked *(untested)* there, and closing those
gaps is part of the work of this draft.

Words used precisely:

- **error**: the program is rejected at compile time.
- **trap**: the running program stops at once, prints `panic at file:line: message` to standard error, and
  exits with status 101.
- **implementation-defined**: the implementation chooses, and documents its choice.

## 1. Conformance

- **C-1** *Agree or trap.* A program that compiles either behaves as this document says, or traps. No rule
  in this document leaves behavior undefined.
- **C-2** The exception is code reached through `extern`: a C function may do anything, and C♭ makes no
  promise about a program after such a function misbehaves.
- **C-3** A conforming implementation rejects every program this document calls an error.

## 2. Lexical structure

- **L-1** Source files are UTF-8. Spaces, tabs, carriage returns and newlines separate tokens and are
  otherwise ignored.
- **L-2** `//` starts a comment that runs to the end of the line. `/*` starts a comment that ends at the
  first `*/`; block comments do not nest.
- **L-3** An identifier is a letter or `_` followed by letters, digits or `_`. Letters are `A`-`Z` and `a`-`z`.
- **L-4** Keywords: `as break catch const continue defer do else enum err extern false fn for foreach if
  import in let loop match pub return struct true try until var while zero`. `foreach` is reserved: it is a keyword
  with no meaning yet (section 16). `self`, `ok` and `_` have special meaning in the places
  this document says, and are ordinary identifiers elsewhere.
- **L-5** Integer literals are decimal (`1_000`), hexadecimal (`0xFF`) or binary (`0b1010`); `_` may separate
  digits. A literal of 2^64 or more is an error. Literals take no suffix.
- **L-6** A float literal has digits on both sides of a `.` (`1.5`), or an exponent (`1e9`, `2.5e-3`), or both.
- **L-7** A character literal (`'a'`, `'\n'`) is an integer literal whose value is the character's code point.
- **L-8** Escapes in character and string literals: `\n \t \r \0 \\ \' \"` and `\xHH` (two hex digits). Any
  other escape is an error.
- **L-9** `"..."` is a `str`: the UTF-8 bytes between the quotes. `c"..."` is a `*u8` to the same bytes followed
  by a zero byte. `w"..."` is a `*u16` to the text in UTF-16 followed by a zero unit. A string literal ends on
  the line where it starts.

## 3. Types

- **T-1** Integer types: `i8 i16 i32 i64 isize` (signed, two's complement) and `u8 u16 u32 u64 usize`
  (unsigned). `isize` and `usize` have the width of a pointer.
- **T-2** Float types: `f32` and `f64`, IEEE 754 binary32 and binary64.
- **T-3** `bool` has the values `true` and `false`. No other type converts to or from `bool` implicitly.
- **T-4** `str` is an immutable view of bytes: a pointer and a length (`.len`, a `usize`). Indexing a `str`
  gives a `u8`.
- **T-5** `void` is the type of a function that returns nothing. It is not the type of any variable, field,
  parameter or element.
- **T-6** `*T` is a pointer to exactly one `T`. It always points at a live object; there is no null pointer
  in the language. Pointers cannot be indexed or used in arithmetic.
- **T-7** `[]T` is a slice: a pointer and a length (`.len`, and `.ptr` of type `*T`). `[N]T` is an array of
  `N` elements, `N` > 0; it is a value, and assigning or passing it copies all `N` elements.
- **T-8** `T ! E` is an error union: either a `T` (success) or an `E` (error). `!E` is short for `void ! E`.
  `E` is not `void`.
- **T-9** A `struct` has named fields. An `enum` has one or more variants; each variant may carry named
  fields. Two declared types are the same type only if they are the same declaration.
- **T-10** A type may not contain itself by value, directly or through other structs, enums, arrays or error
  unions. Containment through `*T` or `[]T` is allowed.
- **T-11** `int` and `long` are other names for `i64`: the same type, not a new one. They may not be used in
  an `extern` declaration, where the C function's own sizes must be written (C's `int` is 32 bits, and C's
  `long` is 32 or 64 depending on the platform).

Type syntax:

```
type      = "!" base | base [ "!" base ]
base      = "*" base | "[" "]" base | "[" integer "]" base | name [ "." name ]
```

## 4. Literals and conversions

- **V-1** An integer literal has no type of its own. It takes the type its context requires, and it is an
  error if the value does not fit that type. With no context it is `i32` if it fits, else `i64`, else `u64`.
- **V-2** A float literal takes type `f32` or `f64` from context, and is `f64` with none. An integer literal
  may be used where a float is required.
- **V-3** Arithmetic on integer literals alone is done exactly at compile time, and the result is again an
  untyped literal.
- **V-4** Implicit conversions between different types are exactly these: an integer type to a wider integer
  type of the same signedness; an unsigned integer type to a strictly wider signed type; `f32` to `f64`.
- **V-5** Every other conversion needs `as`. In particular, narrowing, signed to unsigned, and any
  conversion between integers and floats are errors without it.
- **V-6** `x as T` between integer types keeps the low bits of the two's-complement value (it wraps and
  never traps). Integer to float rounds to nearest. Float to integer drops the fraction, and traps if the
  result does not fit `T` or the value is NaN. `bool as` an integer type gives 0 or 1.
- **V-7** `as` also converts: between pointer types; between a pointer and `usize` or `u64`; an integer
  literal to a pointer; an enum with no payload fields to an integer (its variant's position, from 0).
  These exist for C interop, and a pointer made this way is outside rule T-6.
- **V-8** When a binary operator has operands of different numeric types, the narrower is converted by V-4
  to the other's type. If V-4 allows neither direction, it is an error.

## 5. Expressions

Operators, loosest binding first; operators on one line bind equally and group left to right:

```
catch
||
&&
== != < <= > >=        (do not chain: a < b < c is an error)
|
^
&
<< >>
+ - +% -%
* / % *%
as
- ! ~ & * try          (prefix)
() [] [..] . {}        (postfix)
```

- **E-1** `+ - *` on integers trap if the mathematical result does not fit the type. On floats they follow
  IEEE 754 and never trap.
- **E-2** Integer `/` rounds toward zero, and `%` gives a remainder with the sign of the left operand.
  Both trap when the right operand is zero. `MIN / -1` traps; `MIN % -1` is 0.
- **E-3** `+% -% *%` are integer operators that wrap: the result is the low bits of the mathematical result.
- **E-4** `a << n` and `a >> n` need integers and trap when `n` is not less than the width of `a`'s type.
  `<<` discards bits shifted out. `>>` copies the sign bit for signed types.
- **E-5** `& | ^` need two integers of one type (after V-8), or two `bool`s. `~` needs an integer.
- **E-6** Prefix `-` needs a signed integer or a float. On the most negative integer it traps.
- **E-7** `&& || !` need `bool`. `&&` and `||` evaluate the right operand only when needed.
- **E-8** `< <= > >=` compare two numbers of one type. `== !=` also compare two `str` (equal when the same
  bytes), two `bool`, two pointers of one type, and two values of an enum type none of whose variants carry
  fields. Other types have no `==`.
- **E-9** Mixing a signed and an unsigned type in one operation is an error unless V-4 converts one side.
- **E-10** `&x` needs a mutable place (section 6) and gives a `*T`. `*p` is the object `p` points at.
- **E-11** `x.f` reads a field. If `x` is a pointer, `.` looks through it. Arrays, slices and `str` have `.len`.
- **E-12** `a[i]` on an array, slice or `str` traps unless 0 <= `i` < length. A constant index out of range
  for an array is an error.
- **E-13** `a[lo..hi]` is a slice of elements `lo` up to but not including `hi`; either bound may be omitted
  (0 and the length). It traps unless `lo` <= `hi` <= length. It shares storage with `a`.
- **E-14** `T{f: v, ...}` builds a struct; every field must be given exactly once. `E.V` or `E.V(v, ...)` builds
  an enum value; the values match the variant's fields in order. `[a, b, c]` builds an array. `zero` is the
  all-zero-bits value of the type its context requires.
- **E-15** A call evaluates its arguments and passes them by value. Argument count and types must match
  the parameters, after V-1, V-2 and V-4. There is no overloading and there are no default arguments.

## 6. Places and mutability

- **M-1** A *place* is a variable, a field of a place, an element of a place, or `*p`.
- **M-2** A `var` is mutable. A `let`, a local `const`, a parameter, a loop variable and a `match` binding
  are immutable, and so are their fields and array elements.
- **M-3** `*p` is mutable. Elements reached through a slice are mutable. Bytes of a `str` are immutable.
- **M-4** Only a mutable place may be assigned to, be the operand of `&`, or receive a method call whose
  `self` is a pointer.

## 7. Statements

- **S-1** `let name [: T] = e;` and `var name [: T] = e;` declare a variable. An initial value is required:
  there are no uninitialized variables.
- **S-2** A name may be declared once per block. An inner block may declare a name an outer block uses;
  the inner one hides the outer until the block ends. The name `_` declares nothing and discards the value.
- **S-3** `place = e;` assigns. `place op= e;` for `+ - * / % & | ^ << >> +% -% *%` means `place = place op e`
  with `place` evaluated once.
- **S-4** An expression used as a statement must be a call, a `try` or a `catch`. A statement whose value
  is an error union is an error: the error must be handled (section 10).
- **S-5** `if c { } else if d { } else { }`. A condition is a `bool`. Braces are required.
- **S-6** `while c { }` repeats while `c` is true.
- **S-7** `for i in lo..hi { }` runs with `i` = `lo`, `lo`+1, ... up to but not including `hi`. Both bounds
  are evaluated once, before the first pass.
- **S-8** `for x in s { }` runs once per element of an array, slice or `str`, in order; `for i, x in s { }`
  also binds the index as a `usize`. `x` is a copy of the element. For a slice or `str`, the length is read
  once, before the first pass.
- **S-9** `break` leaves the nearest enclosing loop; `continue` starts its next pass (in a `do` loop, it
  goes to the test). Outside a loop they are errors.
- **S-10** There is no `switch`, `goto`, `++`, `--`, `?:` or comma operator.
- **S-11** `loop { }` repeats until `break` or `return`. `loop n { }` runs `n` times, and `loop n as i { }` also
  binds `i` to 0, 1, ... `n`-1. `n` is an integer, evaluated once; `i` has its type and is immutable. If `n`
  is zero or negative the body does not run. In the count, `as` names the counter, so a cast there needs
  parentheses: `loop (n as u32) as i`.
- **S-12** `do { } while c;` runs the block, then repeats it while `c` is true. `do { } until c;` runs the
  block, then repeats it while `c` is false. `c` cannot use names declared inside the block.

## 8. `match`

- **X-1** `match e { pattern => statement ... }` runs the first arm whose pattern matches. An arm's
  statement may be a block. Arms do not fall through.
- **X-2** On an enum, a pattern is a variant name, optionally with one name per field in parentheses to
  bind the fields. The arms must cover every variant, or end with `_`.
- **X-3** On an error union, the patterns are `ok` or `ok(name)`, and `err` or `err(name)`. Both must be
  covered, or `_` used.
- **X-4** On an integer, patterns are integer literals, and a final `_` arm is required.
- **X-5** `p | q` matches when either does. An arm with `|` binds no names.
- **X-6** `_` matches anything and must be the last arm. A variant covered twice is an error.

## 9. Functions and methods

- **F-1** `fn name(p: T, ...) [-> R] { }`. Declarations may appear in any order; a name is usable throughout
  its module. Functions are not values.
- **F-2** A function with a return type other than `void` or `!E` must return on every path, and it is an
  error if the compiler cannot show that it does. The analysis treats as terminating: `return`; a call to
  `panic`; an `if` with an `else` whose branches both terminate; a `match` whose arms all terminate;
  `while true` or a bare `loop` with no `break`; a block containing a terminating statement.
- **F-3** `fn Type.name(...)` declares a method of a struct or enum in the same module as the type. If its
  first parameter is `self` (meaning `self: Type`) or `self: *Type`, it is called as `value.name(...)`;
  otherwise it is called as `Type.name(...)`.
- **F-4** In `value.name(...)`, a `self: *Type` method on a non-pointer `value` takes its address (so M-4
  applies), and a `self: Type` method on a pointer reads through it.

## 10. Errors as values

- **R-1** In a function returning `T ! E`: `return v;` returns success with `v`; `return err e;` returns
  the error `e`; with `T` = `void`, `return;` or reaching the end returns success.
- **R-2** `try e` needs an error union. On success its value is the `T`. On error, the enclosing function
  returns that error at once. The enclosing function must return an error union with the same `E`.
- **R-3** `e catch d` needs an error union with a non-void `T`. Its value is the `T` on success and `d`
  otherwise; `d` is evaluated only on error.
- **R-4** An error union must be consumed by `try`, `catch`, `match`, by binding it to a variable, or by
  returning it. Leaving one as a bare statement is an error (S-4).

## 11. `defer`

- **D-1** `defer statement` runs the statement when control leaves the enclosing block: by reaching its
  end, or by `return`, `break`, `continue` or a failing `try`.
- **D-2** Deferred statements run last in, first out. On `return e`, `e` is evaluated before they run.
- **D-3** A trap does not run deferred statements.
- **D-4** `return`, `break`, `continue` and `try` may not appear inside a deferred statement.

## 12. Modules and globals

- **G-1** A module is one file. `import name;` makes the module in `name.cb`, in the importing file's
  directory, available as `name`. Modules may import each other.
- **G-2** Items marked `pub` can be named from other modules, as `module.item`. Others are private. A
  method call from another module needs the method to be `pub`.
- **G-3** `const NAME [: T] = e;` and `var NAME [: T] = e;` at top level declare globals. The initial value
  is built only from literals, `zero`, other literal constants, operators on them, and struct, enum and
  array constructors. A `const` with an integer or float literal value and no type stays untyped (V-1).

## 13. Built-in functions

- **B-1** `print(fmt, values...)` and `println(...)` write to standard output; `println` adds a newline.
  `fmt` is a string literal. Each `{}` takes the next value. The number of placeholders must equal the
  number of values. All values are evaluated, left to right, before anything is written.
- **B-2** Placeholders: `{}` any value; `{x}` an integer in lowercase hexadecimal; `{c}` an integer as the
  character with that code point; `{.N}` a float with `N` digits after the point. `{{` and `}}` write braces.
  A placeholder applied to the wrong kind of value is an error.
- **B-3** `{}` writes: integers in decimal; `bool` as `true`/`false`; `str` as its bytes; floats in the
  shortest of up to 15 significant digits (7 for `f32`), always with a `.` or exponent; a struct as
  `Name{f: v, ...}`; an enum as `Name.Variant` or `Name.Variant(v, ...)`; arrays and slices as `[a, b]`; an
  error union as `ok(v)` or `err(e)`. A `str` nested inside another value is written in double quotes.
  The text written for a pointer is implementation-defined.
- **B-4** `panic(fmt, values...)` traps with the formatted message. `assert(c)` traps when `c` is false.
- **B-5** `alloc(T, n)` returns a `[]T` of `n` elements, all zero bits; it traps if memory is unavailable.
  `free(s)` releases a slice that `alloc` returned. Using storage after `free`, or freeing anything else, is
  outside C-1 in this draft (section 16).
- **B-6** `sizeof(T)` is the size of `T` in bytes, a `usize`.

## 14. Program start and exit

- **P-1** The program starts at `fn main` in the file given to the compiler. `main` takes no parameters,
  or `args: []str`. It returns nothing, `i32`, `!E` or `i32 ! E`.
- **P-2** The exit status is the returned `i32`, or 0. If `main` returns an error, the program writes
  `error: ` and the error (as `{}` would) to standard error and exits with status 1.
- **P-3** A trap exits with status 101 (see the definition of *trap*).

## 15. Calling C

- **I-1** `extern "header.h" fn name(params) [-> R];` declares a C function declared in that header.
  `extern fn name(...)` declares one with no header. The name is used unchanged.
- **I-2** Types correspond as: `iN`/`uN` to `intN_t`/`uintN_t`; `isize`/`usize` to `ptrdiff_t`/`size_t`; `f32`/`f64`
  to `float`/`double`; `bool` to `bool`; `*T` to a pointer. Passing other types to C is implementation-defined.
- **I-3** Planned: `extern winapi fn` and `extern "name.dll" fn` (DESIGN.md section 11), and `export fn`.

## 16. Open issues: where the draft or `cbc` falls short

1. **Memory safety is incomplete** (C-1, B-5). Use after `free`, double `free`, and a pointer or slice that
   outlives the variable it points into are not detected. This is the largest hole in "agree or trap."
   The plan (DESIGN.md section 16) is heap memory that is managed by default, with `unmanaged` as the
   explicit opt-out; types `i128` to `i512` are also planned (section 17).
2. **Evaluation order.** B-1 is left to right. For operands of other operators, call arguments and
   constructor fields, the order is not yet specified; `cbc` inherits C's. The intent is left to right.
3. **A slice of an immutable array is writable** in `cbc`, against M-2.
4. **Identifiers** (L-3): `cbc` also accepts non-ASCII letters.
5. **`usize` is assumed to be 64 bits** in `cbc` (T-1).
6. **Float printing** (B-3) does not round-trip: `0.1 + 0.2` prints `0.3`. Shortest round-trip digits
   would be better.
7. **`>>` on signed types and narrowing `as`** (E-4, V-6) rely on the C compiler's behavior in `cbc`; gcc and
   clang do what this document says.
8. **`foreach`** is reserved but undefined. DESIGN.md section 15 lays out the choices.
9. Not yet in the language: generics, function values, optional pointers, `export`, a standard library.

## 17. Rules and their tests

| Rule | Test |
|---|---|
| L-2 block comments do not nest | `tests/fail/nested_comment.cb` |
| L-5, L-6, L-7, V-1, V-2 literals and defaults | `tests/pass/semantics.cb`, `tests/fail/literal_range.cb` |
| L-9 `c"..."`, strings | `examples/interop.cb`, `examples/memory.cb` |
| T-6 no pointer indexing; no null | `tests/fail/pointer_index.cb`, `tests/fail/null.cb` |
| T-7 arrays are values; slices share | `examples/memory.cb` |
| T-10 no by-value cycles | `tests/fail/type_cycle.cb` |
| T-11 `int` and `long` are `i64`; not in `extern` | `tests/pass/int_alias.cb`, `tests/fail/int_narrowing.cb`, `tests/fail/extern_int.cb`, `tests/fail/extern_long.cb` |
| V-4, V-5 implicit conversions | `examples/hello.cb`, `tests/fail/narrowing.cb` |
| V-6 `as`: wrap, float to int trap | `tests/pass/semantics.cb`, `tests/panic/float_to_int.cb` |
| E-1 overflow traps | `tests/panic/overflow.cb`, `tests/panic/unsigned_underflow.cb` |
| E-2 division and remainder | `tests/pass/semantics.cb`, `tests/panic/divzero.cb` |
| E-3 wrapping operators | `examples/hello.cb` |
| E-4 shifts | `tests/pass/semantics.cb`, `tests/panic/shift_too_far.cb` |
| E-6 negating the minimum traps | `tests/panic/negate_min.cb` |
| E-7, S-5 conditions are `bool` | `tests/fail/truthiness.cb` |
| E-8 comparisons do not chain; precedence of `&` | `tests/fail/chained_compare.cb`, `examples/hello.cb` |
| E-9 signed with unsigned | `tests/fail/signed_unsigned.cb` |
| E-12, E-13 bounds | `tests/panic/bounds.cb`, `tests/panic/slice_range.cb` |
| E-14 all fields required | `tests/fail/missing_field.cb` |
| M-2, M-4 immutability | `tests/fail/let_assign.cb`, `tests/fail/const_mutation.cb` |
| S-1 initial value required | `tests/fail/uninitialized.cb`, `tests/fail/c_declaration.cb` |
| S-2 shadowing | `tests/pass/semantics.cb`, `tests/fail/shadow_same_scope.cb` |
| S-4, R-4 errors cannot be ignored | `tests/fail/ignored_error.cb` |
| S-7, S-8 loops | `examples/hello.cb`, `examples/shapes.cb` |
| S-10 removed constructs | `tests/fail/switch.cb`, `tests/fail/plusplus.cb` |
| S-11 `loop` | `tests/pass/loops.cb`, `tests/fail/loop_count_type.cb` |
| S-12 `do ... while`, `do ... until`; S-9 `continue` in `do` | `tests/pass/loops.cb`, `tests/fail/do_without_while.cb` |
| L-4 `foreach` reserved | `tests/fail/foreach_reserved.cb` |
| X-1, X-2 enum match, exhaustive | `examples/shapes.cb`, `tests/fail/nonexhaustive.cb` |
| X-3 match on error unions | `examples/errors.cb` |
| X-4 match on integers | `examples/windows/hello_win32.cb` (compile only) |
| F-2 must return | `tests/fail/missing_return.cb`, `examples/shapes.cb` |
| F-3, F-4 methods | `examples/hello.cb`, `examples/modules/main.cb` |
| R-1, R-2, R-3 `return err`, `try`, `catch` | `examples/errors.cb`, `tests/fail/try_outside.cb` |
| D-1, D-2 defer | `tests/pass/defer_order.cb`, `tests/pass/semantics.cb`, `examples/memory.cb` |
| G-1, G-2 modules, `pub`, import cycles | `examples/modules/main.cb`, `tests/fail/private.cb`, `tests/pass/semantics.cb` |
| G-3 globals | `tests/pass/semantics.cb` |
| B-1, B-2 format checking | `tests/fail/format_count.cb`, `examples/shapes.cb` |
| B-3 how values print | every `.expected` file |
| B-4 panic | `tests/panic/custom.cb` |
| P-2 error from `main` | `examples/errors.cb` |
| I-1 extern | `examples/interop.cb` |

*(untested)*: L-8 bad escapes; T-5; V-3; V-7; E-5; E-10; E-15 argument count; S-3 single evaluation; S-9
outside a loop; X-5; X-6; D-3; D-4; B-2 wrong placeholder kind; B-5; B-6; P-1 `args`; I-2.
