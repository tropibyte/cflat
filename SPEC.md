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
  exits with status 101. Running out of stack is a trap too.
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
  import in let loop match nullptr pub return struct true try until var while zero`. `foreach` is reserved: it is a keyword
  with no meaning yet (section 16). `self`, `ok` and `_` have special meaning in the places
  this document says, and are ordinary identifiers elsewhere.
- **L-5** Integer literals are decimal (`1_000`), hexadecimal (`0xFF`) or binary (`0b1010`); `_` may separate
  digits. A literal of 2^64 or more is an error. Literals take no suffix.
- **L-6** A float literal has digits on both sides of a `.` (`1.5`), or an exponent (`1e9`, `2.5e-3`), or both.
- **L-7** A character literal (`'a'`, `'\n'`) is an integer literal whose value is the character's code point.
- **L-8** Escapes in character and string literals: `\n \t \r \0 \\ \' \"` and `\xHH` (two hex digits). Any
  other escape is an error.
- **L-9** `"..."` is a `str`: the UTF-8 bytes between the quotes. `c"..."` is a `*u8` to the same bytes followed
  by a zero byte. `w"..."` is a `*u16` to the text in UTF-16 followed by a zero unit; it is an error if the bytes
  between the quotes are not valid UTF-8. What `c"..."` and `w"..."` point at lasts as long as the program and may
  be written to; each such literal in the source is one object. A string literal ends on the line where it starts.

## 3. Types

- **T-1** Integer types: `i8 i16 i32 i64 isize` (signed, two's complement) and `u8 u16 u32 u64 usize`
  (unsigned). `isize` and `usize` have the width of a pointer.
- **T-2** Float types: `f32` and `f64`, IEEE 754 binary32 and binary64.
- **T-3** `bool` has the values `true` and `false`. No other type converts to or from `bool` implicitly.
- **T-4** `str` is an immutable view of bytes: a pointer and a length (`.len`, a `usize`). Indexing a `str`
  gives a `u8`.
- **T-5** `void` is the type of a function that returns nothing. It is not the type of any variable, field,
  parameter or element.
- **T-6** `*T` is a pointer to exactly one `T`, and is never `nullptr`; `?*T` is one that may be (section 9a). A C function
  or a cast from a number can still make a `*T` that is null, and following it traps. Pointers cannot be indexed or used in
  arithmetic.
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
- **T-12** `fn(A, B) -> R` is the type of a function with those parameter types and that result; without `-> R` the
  function returns nothing. Two function types are the same if their parts are. `?fn(A) -> R` is one that may be
  `nullptr` (section 9a). Should a plain one be null after all, calling it traps.

Type syntax:

```
type      = "!" base | base [ "!" base ]
base      = "?" base | "*" base | "[" "]" base | "[" integer "]" base | name [ "." name ]
          | "fn" "(" [ type { "," type } ] ")" [ "->" type ]
```

## 4. Literals and conversions

- **V-1** An integer literal has no type of its own. It takes the type its context requires, and it is an
  error if the value does not fit that type. With no context it is `i32` if it fits, else `i64`, else `u64`.
- **V-2** A float literal takes type `f32` or `f64` from context, and is `f64` with none. An integer literal
  may be used where a float is required.
- **V-3** Arithmetic on integer literals alone is done exactly at compile time, and the result is again an
  untyped literal. An implementation may reject results past 512 bits.
- **V-4** Implicit conversions between different types are exactly these: an integer type to a wider integer
  type of the same signedness; an unsigned integer type to a strictly wider signed type; `f32` to `f64`; `*T` to `?*T`, and a function or class
  type to the same with `?`; and a class to a class that it comes from (K-16).
- **V-5** Every other conversion needs `as`. In particular, narrowing, signed to unsigned, and any
  conversion between integers and floats are errors without it.
- **V-6** `x as T` between integer types keeps the low bits of the two's-complement value (it wraps and
  never traps). Integer to float rounds to nearest. Float to integer drops the fraction, and traps if the
  result does not fit `T` or the value is NaN. `bool as` an integer type gives 0 or 1.
- **V-7** `as` also converts: `?*T` to `*T` and `?fn` to `fn`, which traps if it is `nullptr`; between pointer types; between a pointer and `usize` or `u64`; an integer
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
  bytes), two `bool`, two pointers of one type, two functions of one type (also one that may be `nullptr` with one
  that may not), and two values of an enum type none of whose variants carry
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
- **E-16** Operands are evaluated left to right: both sides of an operator (after E-7), a receiver and then its
  arguments, the values of a struct, enum or array constructor in the order written, and the parts of `a[i]` and
  `a[lo..hi]`. Each is evaluated completely, traps included, before the next one starts.

## 6. Places and mutability

- **M-1** A *place* is a variable, a field of a place, an element of a place, a field of an object, or `*p`.
- **M-2** A `var` is mutable. A `let`, a local `const`, a parameter, a loop variable and a `match` binding
  are immutable, and so are their fields and array elements. For a field of an object, K-7 decides.
- **M-3** `*p` is mutable. Elements reached through a slice are mutable. Bytes of a `str` are immutable.
- **M-4** Only a mutable place may be assigned to, be the operand of `&`, or receive a method call whose
  `self` is a pointer.

## 7. Statements

- **S-1** `let name [: T] = e;` and `var name [: T] = e;` declare a variable. An initial value is required:
  there are no uninitialized variables.
- **S-2** A name may be declared once per block. An inner block may declare a name an outer block uses;
  the inner one hides the outer until the block ends. The name `_` declares nothing and discards the value.
- **S-3** `place = e;` finds the place, evaluates `e`, then assigns. `place op= e;` for `+ - * / % & | ^ << >> +% -% *%` means `place = place op e`
  with `place` found once, and its old value read before `e` is evaluated.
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
- **X-7** On an object, a pattern is the name of a class, optionally with one name in parentheses for the object, which then has that type.
  It matches an object of that class or of one that comes from it; the first arm that fits is taken, and it is an error if an arm above always takes it.
  The last arm is `_` or the subject's own class. If the subject may be `nullptr`, the pattern `nullptr` matches that, and an object that has ended. Matching
  on a plain `Name` whose object has ended traps.
- **X-5** `p | q` matches when either does. An arm with `|` binds no names.
- **X-6** `_` matches anything and must be the last arm. A variant covered twice is an error.

## 9. Functions and methods

- **F-1** `fn name(p: T, ...) [-> R] { }`. Declarations may appear in any order; a name is usable throughout
  its module.
- **F-2** A function with a return type other than `void` or `!E` must return on every path, and it is an
  error if the compiler cannot show that it does. The analysis treats as terminating: `return`; a call to
  `panic`; an `if` with an `else` whose branches both terminate; a `match` whose arms all terminate;
  `while true` or a bare `loop` with no `break`; a block containing a terminating statement.
- **F-3** `fn Type.name(...)` declares a method of a struct or enum in the same module as the type. If its
  first parameter is `self` (meaning `self: Type`) or `self: *Type`, it is called as `value.name(...)`;
  otherwise it is called as `Type.name(...)`.
- **F-4** In `value.name(...)`, a `self: *Type` method on a non-pointer `value` takes its address (so M-4
  applies), and a `self: Type` method on a pointer reads through it.

- **F-5** The name of a function, without a call, is that function as a value: `name`, `module.name`, or `Type.name` for a
  method, whose receiver is then its first parameter. An `extern` function is a value in the same way. A built-in
  function is not a value, and neither is `value.name`: a function value does not remember anything.
- **F-6** `e(args)` calls the function that `e` gives, where `e` is any expression of a function type. `e` is evaluated
  first, then the arguments, and then it traps if there is no function. In `x.name(args)`, a method `name` goes before a
  field `name`.

## 9a. `nullptr`

- **N-1** `?*T` and `?fn(A) -> R` hold a pointer or a function, or `nullptr`. Only pointers, functions and classes (section 9b) have such a type. `nullptr`
  takes its type from its context, and it is an error where a plain `*T` or `fn` is needed.
- **N-2** What may be `nullptr` can be compared, copied and passed on. Following it, calling it, or using it as a plain `*T` or `fn`
  is an error, unless N-3 says that it is there.
- **N-3** A local variable or parameter `p` of such a type counts as a plain `*T` or `fn` where the compiler knows that it is not
  `nullptr`: where `p != nullptr` is true or `p == nullptr` is false, by an `if`, a loop condition, the left side of `&&` or
  `||`, or `!`; after an `if`, loop or `match` if that holds on every way that gets there; and after `p` was given a plain
  `*T` or `fn`. Assigning `p` ends it. At the start of a loop nothing is known of a variable that the loop assigns.
- **N-4** N-3 does not hold for a variable whose address is taken anywhere in the function, or that a `defer` assigns, because it can
  change in other ways; nor for fields, elements and globals. Copying one to a `let` gives something that can be checked. A
  deferred statement knows only of variables that can't change.
- **N-5** `zero` and `alloc` are errors for a type whose all-zero bits would hold a plain `*T` or `fn` that is `nullptr`. Comparing
  a plain one with `nullptr` is an error too.

## 9b. Classes

```
class Button {
    clicks: i32 = 0,                                    // private, because nothing says otherwise
public:
    label: str,
    immutable width: i32 = 80,                          // others can read it
    fn click(self) -> i32 { self.clicks += 1; return self.clicks; }
    ~Button() { println("{} is gone", self.label); }
}
let b = new Button{label: "OK"};
```

What a class is:

- **K-1** `class Name { }` has fields, and functions written inside it. A field ends with `,` or `;`, which may be left out
  before `}`. A function whose first parameter is `self` is called as `object.name(...)`, any other as `Name.name(...)`. `class`, `new`, `public`,
  `protected`, `private`, `immutable`, `mutable`, `friend`, `virtual` and `override` are words only where they have this meaning, and names elsewhere.
- **K-2** A value of a class type is a reference to an object. Copying it gives another reference to the same object. `==` and `!=`
  say whether two are the same object. Fields are reached with `.`, and one that may change can be changed through any
  reference, a `let` too.
- **K-3** `new Name{field: value, ...}` makes an object. Fields that are left out get their default, `field: T = value`, which is
  built as for a global (G-3); a field without a default must be given.
- **K-4** `?Name` may also be `nullptr`, and section 9a holds for it. A plain `Name` can't be made `nullptr`, but it can be compared
  with it, because its object may have ended (K-10).
- **K-5** No `extern` function may use a class type, itself or inside another.

Who may use what:

- **K-6** A member is `private` unless it says `public` or `protected`, or comes after one of these with a colon. What is private can be
  used by the class's own functions, and by those it trusts (K-8). What is `protected` can also be used by the classes that come from it (K-15), and by those
  that they trust.
- **K-7** A plain field can be read and changed by whoever may use it. An `immutable` field can be changed only by the functions of the class and of
  the classes that come from it, and read by whoever may use it. A `const` field is given by `new` and never changes. `&` needs a field
  that may be changed at that place.
- **K-8** `friend A, b;` in a class lets the functions of the type `A`, and the function `b`, use everything in it.
  `mutable(A, b) field: T` is an `immutable` field that these can also change, and use if it is private: a `friend` for one field.
  Neither works the other way around, or is passed on to the friends of a friend.

Parents:

```
class Shape           { public: name: str, virtual fn area(self) -> f64; fn show(self) { println("{} {}", self.name, self.area()); } }
class Circle : Shape  { public: r: f64,    override fn area(self) -> f64 { return 3.14159 * self.r * self.r; } }
let s: Shape = new Circle{name: "sun", r: 2.0};
s.show();                                               // Circle's area
match s { Circle(c) => { println("{}", c.r); } _ => { } }
```

- **K-15** `class Name : Parent { }` has all the fields and functions of `Parent`, and of its parents in turn, and then its own. The parent's fields come first, also in
  `new` and when an object is written. A class has at most one parent, and can't be its own. A name can't be used again for another field, or for another function except by
  K-17. What is private in a parent can't be used in the child, but `new` still sets it to its default.
- **K-16** A reference to a `Name` can be used as a `Parent`, and a `?Name` as a `?Parent`, wherever V-4 allows a conversion, and with `as`. It is still
  the same object. `==` compares references to a class and to one that comes from it. The other way needs `match` (X-7).
- **K-17** `virtual fn` in a class can be replaced in the classes that come from it, with `override fn`. Both words are needed. An
  `override` takes and returns the same types, and has the access that the function has in the parent. In `object.name(...)` the object
  decides which version runs: the one of its own class, or else of its nearest parent that has one.
- **K-18** `virtual fn name(self, ...) -> T;`, without a body, leaves it to the children. Objects of a class that still has such a function can't be made.
- **K-19** `Name.function(object, ...)`, and `Name.function` as a value, is exactly the version that `Name` has, whatever the object is. This is how
  an `override` calls its parent's version: `Parent.function(self)`.
- **K-20** An object is what `new` made until all its destructors have run: a virtual function that is called in a parent's destructor is the child's.

When an object ends:

- **K-9** An object counts the references to it. Every variable, parameter, field, element and payload that holds one counts. The
  object ends as soon as there is none left. Objects that refer to each other in a ring keep each other; ending one of them with `free`,
  or setting a field to `nullptr`, breaks it.
- **K-10** `free(object)` ends it at once. Every reference to it is `nullptr` from then on. Reaching a field through one, or calling a function of
  the object, traps. `free` of what has ended or is `nullptr` does nothing.
- **K-11** While a function of an object runs, the object stays whole, and `self` can be used, even if the object ends meanwhile.
  What follows when an object ends waits until the last of its functions has returned.
- **K-12** What follows is: first the destructor `~Name()` runs, once, and then those of its parents, the nearest first; then all the fields let go of what they hold, in the order they are declared. Objects that end because
  of that are finished one after the other, and not inside each other, so a long list needs no stack.
- **K-13** A variable, and a parameter, lets go when its scope is left, in turn with the `defer`s of that scope: last in, first out (D-1). An
  assignment lets go of the old value after the new one is in place, so `head = head.next` is fine. Globals let go when `main`
  has returned, the last one first. A trap lets go of nothing.
- **K-14** A statement that gets an object from a function holds it until the statement is done, or until a `try` leaves it. A statement that
  calls functions also holds the objects it found in places that can change. It lets go of the newest first. A condition, the bounds and the count of a
  loop, and the value of a `match` are done before what follows; what a `for` walks over is held for the whole loop.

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

- **D-1** `defer statement` runs the statement (any statement, or a block) when control leaves the enclosing block: by reaching its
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
  is built only from literals, `zero`, functions, other `const`s, operators, casts, fields and `.len` of them, and struct, enum
  and array constructors. It is computed at compile time, and it is an error if computing it would trap. A `const` with an integer or float literal value and no type stays untyped (V-1).

## 13. Built-in functions

- **B-1** `print(fmt, values...)` and `println(...)` write to standard output; `println` adds a newline.
  `fmt` is a string literal. Each `{}` takes the next value. The number of placeholders must equal the
  number of values. All values are evaluated, left to right, before anything is written.
- **B-2** Placeholders: `{}` any value; `{x}` an integer in lowercase hexadecimal; `{c}` an integer as the
  character with that code point; `{.N}` a float with `N` digits after the point. `{{` and `}}` write braces.
  A placeholder applied to the wrong kind of value is an error.
- **B-3** `{}` writes: integers in decimal; `bool` as `true`/`false`; `str` as its bytes; floats in the
  shortest of up to 15 significant digits (7 for `f32`), always with a `.` or exponent,
  or `inf`, `-inf` or `nan`; a struct as
  `Name{f: v, ...}`; an enum as `Name.Variant` or `Name.Variant(v, ...)`; arrays and slices as `[a, b]`; an
  error union as `ok(v)` or `err(e)`. A `str` nested inside another value is written in double quotes.
  An object is written as what it really is (K-16): as `Name{f: v, ...}`, or as just `Name` inside another value, and as `nullptr` when it has ended.
  A function is written as `fn`, and `nullptr` as `nullptr`. The text written for a pointer is implementation-defined.
- **B-4** `panic(fmt, values...)` traps with the formatted message. `assert(c)` traps when `c` is false.
- **B-5** `alloc(T, n)` returns a `[]T` of `n` elements, all zero bits; it traps if memory is unavailable.
  `free(s)` releases a slice that `alloc` returned, and first lets go of the objects its elements hold. For objects, see K-10. Using storage after `free`, or freeing anything else, is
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
  to `float`/`double`; `bool` to `bool`; `*T` and `?*T` to a pointer; `fn(A) -> R`, with
  or without `?`, to a pointer to such a function. A C function that may return null should be declared with `?`. Passing other types to C is implementation-defined.
- **I-3** A program that is interpreted can call only the C functions its host offers; calling any other is a
  compile error. `cbi` offers the mathematical functions of `math.h`, and `abs`, `labs`, `llabs`, `atoi`, `strlen`,
  `strcmp`, `puts` and `putchar`.
- **I-4** Planned: `extern winapi fn` and `extern "name.dll" fn` (DESIGN.md section 11), and `export fn`.

## 16. Open issues: where the draft or `cbc` falls short

1. **Memory safety is incomplete** (C-1, B-5). In `cbc`, use after `free`, double `free`, and a pointer or slice that
   outlives the variable it points into are not detected. `cbi` traps on all of these but one: a pointer to a variable
   of an inner block, used after that block but before the function ends. This is the largest hole in "agree or trap."
   Objects (section 9b) have none of these problems, except that `&object.field` can outlive its object.
   The plan (DESIGN.md section 16) for the rest is `unmanaged` as the explicit opt-out; types `i128` to `i512` are also planned (section 17).
2. **`.ptr` of an empty slice** points at no object (T-6, T-7), and that is not detected until it is used, and in `cbc` not
   always then.
3. **A slice of an immutable array is writable** in `cbc`, against M-2. The write takes effect. The fix is a
   read-only slice type.
4. **`extern` signatures are taken on trust** (I-1). Declaring `strlen` to return `u8` compiles, and C then drops the
   high bits. `cbc` could compare each declaration with the header.
5. **`usize` is assumed to be 64 bits** in `cbc` (T-1).
6. **Float printing** (B-3) does not round-trip: `0.1 + 0.2` prints `0.3`. Shortest round-trip digits
   would be better.
7. **`>>` on signed types and narrowing `as`** (E-4, V-6) rely on the C compiler's behavior in `cbc`; gcc and
   clang do what this document says.
8. **`foreach`** is reserved but undefined. DESIGN.md section 15 lays out the choices.
9. Not yet in the language: `like` and `property` of classes, generics, `export`, a standard library (DESIGN.md section 20).

## 17. Rules and their tests

| Rule | Test |
|---|---|
| L-2 block comments do not nest | `tests/fail/nested_comment.cb` |
| L-5, L-6, L-7, V-1, V-2 literals and defaults | `tests/pass/semantics.cb`, `tests/fail/literal_range.cb` |
| L-3 names are ASCII; any name is safe in C | `tests/fail/ascii_names.cb`, `tests/pass/names.cb` |
| L-9 `c"..."`, `w"..."`, strings | `examples/interop.cb`, `examples/memory.cb`, `tests/pass/pointers.cb`, `tests/fail/wide_bytes.cb` |
| T-5 `void` holds no value | `tests/fail/void_variable.cb`, `void_field.cb`, `void_element.cb`, `void_deref.cb` |
| T-6 no pointer indexing; null from C traps | `tests/fail/pointer_index.cb`, `tests/panic/null_from_c.cb` |
| T-7 arrays are values; slices share | `examples/memory.cb` |
| T-10 no by-value cycles | `tests/fail/type_cycle.cb` |
| T-12, F-5, F-6 function values | `tests/pass/fn_values.cb`, `tests/fail/fn_*.cb`, `tests/panic/null_function.cb`, `tests/panic/function_recursion.cb` |
| T-11 `int` and `long` are `i64`; not in `extern` | `tests/pass/int_alias.cb`, `tests/fail/int_narrowing.cb`, `tests/fail/extern_int.cb`, `tests/fail/extern_long.cb` |
| V-4, V-5 implicit conversions | `examples/hello.cb`, `tests/fail/narrowing.cb` |
| V-6 `as`: wrap, float to int trap | `tests/pass/semantics.cb`, `tests/pass/statements.cb`, `tests/panic/float_to_int.cb` |
| V-7 pointer casts | `tests/pass/pointers.cb` (between pointer types), `tests/pass/constants.cb` (enum to integer) |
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
| E-16, S-3 order of evaluation | `tests/pass/eval_order.cb`, `tests/panic/null_order.cb` |
| M-2, M-4 immutability | `tests/fail/let_assign.cb`, `tests/fail/const_mutation.cb` |
| S-1 initial value required | `tests/fail/uninitialized.cb`, `tests/fail/c_declaration.cb` |
| S-2 shadowing | `tests/pass/semantics.cb`, `tests/fail/shadow_same_scope.cb` |
| S-4, R-4 errors cannot be ignored | `tests/fail/ignored_error.cb` |
| S-6 an endless loop does not end | `tests/pass/endless.cb` |
| S-7, S-8 loops | `examples/hello.cb`, `examples/shapes.cb` |
| S-10 removed constructs | `tests/fail/switch.cb`, `tests/fail/plusplus.cb` |
| S-11 `loop` | `tests/pass/loops.cb`, `tests/fail/loop_count_type.cb` |
| S-12 `do ... while`, `do ... until`; S-9 `continue` in `do` | `tests/pass/loops.cb`, `tests/fail/do_without_while.cb` |
| L-4 `foreach` reserved | `tests/fail/foreach_reserved.cb` |
| X-1, X-2 enum match, exhaustive | `examples/shapes.cb`, `tests/fail/nonexhaustive.cb` |
| X-3 match on error unions | `examples/errors.cb` |
| X-4 match on integers | `examples/windows/hello_win32.cb` (compile only) |
| F-2 must return | `tests/fail/missing_return.cb`, `tests/fail/do_continue_return.cb`, `examples/shapes.cb` |
| F-3, F-4 methods | `examples/hello.cb`, `examples/modules/main.cb` |
| N-1 to N-5, V-7 `nullptr` | `tests/pass/nullptr.cb`, `tests/fail/null_*.cb`, `tests/panic/null_cast.cb`, `tests/panic/null_function.cb` |
| K-1 to K-5 classes, `new` | `tests/pass/classes.cb`, `tests/fail/class_new_struct.cb`, `class_no_new.cb`, `class_missing.cb`, `class_default.cb`, `class_null.cb`, `class_maybe.cb`, `class_extern.cb` |
| K-15, K-16 parents | `tests/pass/parents.cb`, `examples/controls.cb`, `tests/fail/parent_*.cb`, `object_down.cb`, `object_cast_down.cb`, `object_compare.cb`, `object_maybe_up.cb` |
| K-17 to K-20 `virtual`, `override` | `tests/pass/parents.cb`, `examples/controls.cb`, `tests/fail/virtual_*.cb`, `override_*.cb`, `tests/panic/class_ended_virtual.cb` |
| X-7 match on objects | `tests/pass/parents.cb`, `tests/fail/object_match_*.cb`, `tests/panic/class_ended_match.cb` |
| K-6, K-7 who may use what | `tests/fail/class_private_*.cb`, `class_protected_fn.cb`, `class_const.cb`, `class_immutable*.cb`, `class_unmakeable.cb` |
| K-8 `friend`, `mutable` | `tests/pass/friends.cb`, `tests/fail/class_friend_*.cb`, `class_not_friend.cb`, `class_mutable_*.cb` |
| K-9, K-12, K-13, K-14 when objects end | `tests/pass/objects.cb`, `tests/pass/object_lives.cb` |
| K-10, K-11 `free`, and what still runs | `tests/pass/object_lives.cb`, `tests/panic/class_ended_*.cb`, `class_endless_end.cb`, `lib/tests/host.c` |
| R-1, R-2, R-3 `return err`, `try`, `catch` | `examples/errors.cb`, `tests/fail/try_outside.cb` |
| D-1, D-2 defer | `tests/pass/defer_order.cb`, `tests/pass/statements.cb`, `tests/pass/semantics.cb`, `examples/memory.cb` |
| G-1, G-2 modules, `pub`, import cycles | `examples/modules/main.cb`, `tests/fail/private.cb`, `tests/pass/semantics.cb` |
| G-3 globals | `tests/pass/semantics.cb`, `tests/pass/constants.cb`, `tests/fail/const_*.cb` |
| B-1, B-2 format checking | `tests/fail/format_count.cb`, `examples/shapes.cb` |
| B-3 how values print | every `.expected` file, `tests/pass/floats.cb` |
| B-4 panic | `tests/panic/custom.cb` |
| P-1 `args`; a program needs `main` | the command-line tests in `tests/run_tests.py`, `tests/fail/no_main.cb` |
| P-2 error from `main` | `examples/errors.cb` |
| P-3 and *trap*: out of stack | `tests/panic/stack_overflow.cb`, `tests/panic/big_local.cb` |
| I-3 host functions | `lib/tests/host.c` |
| I-1 extern | `examples/interop.cb`, `tests/pass/names.cb` (no header) |

*(untested)*: L-8 bad escapes; V-3; V-7 pointers and integers; E-5; E-10; E-15 argument count; S-9 outside a
loop; X-5; X-6; D-3; D-4; B-2 wrong placeholder kind; B-5; B-6; I-2.
