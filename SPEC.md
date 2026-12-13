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
  import in let loop match nullptr pub return struct true try until var while zero`. `self`, `ok` and `_` have special meaning in the places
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
- **T-4** `str` is an immutable view of bytes: a pointer, a length (`.len`, a `usize`), and a counted reference to the memory from `format` that it is a view of, if it is one (B-8). Indexing a `str`
  gives a `u8`.
- **T-5** `void` is the type of a function that returns nothing. It is not the type of any variable, field,
  parameter or element.
- **T-6** `*T` is a pointer to exactly one `T`, and is never `nullptr`; `?*T` is one that may be (section 9a). A C function
  or `reinterpret` can still make a `*T` that is null, and following it traps. Pointers cannot be indexed or used in
  arithmetic. `rawptr` is C's `void*`: it doesn't say what is there, and can't be followed. `?rawptr` is one that may be `nullptr`.
- **T-7** `[]T` is a slice: a pointer and a length (`.len`, and `.ptr` of type `*T`), and a counted reference to the memory
  from `alloc` that it is a view of, if it is one (section 9c). `[N]T` is an array of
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
  type to the same with `?`; a class to a class that it comes from (K-16);
  and anything to the same with more `const` (K-41, M-6).
- **V-5** Every other conversion needs `as`. In particular, narrowing, signed to unsigned, and any
  conversion between integers and floats are errors without it.
- **V-6** `x as T` between integer types keeps the low bits of the two's-complement value (it wraps and
  never traps). Integer to float rounds to nearest. Float to integer drops the fraction, and traps if the
  result does not fit `T` or the value is NaN. `bool as` an integer type gives 0 or 1.
- **V-7** `as` also converts: `?*T` to `*T` and `?fn` to `fn`, which traps if it is `nullptr`; a pointer to `rawptr`, if what it points at is plain (V-9); an enum with no payload fields to an
  integer (its variant's position, from 0); and what V-10 and K-43 say of objects. It never changes what memory is taken for.
- **V-8** When a binary operator has operands of different numeric types, the narrower is converted by V-4
  to the other's type. If V-4 allows neither direction, it is an error.
- **V-9** `reinterpret(T, p)` is the same memory as another type. `T` and the type of `p` are pointers, `usize` or `u64`, and at least one is a pointer; `p` can also be an integer literal. A `?*T` that is `nullptr` traps
  if `T` can't be. Both have to be plain: no object and no slice in them, nor anywhere that they lead to, because these are counted. Following a pointer made this way is outside rule T-6: nothing checks that there
  is a `T`.
- **V-10** `x as ?Name` asks what an object is: it is the object, if that is a `Name` (K-16, K-31), and otherwise `nullptr`, also if it has ended. `x` is a reference to a class that can be a `Name`, or a `rawptr` (K-44).
  A `const` reference gives only a `?const Name`. `x as Name` is only for what surely is one.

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
- **M-5** `const []T` is a slice whose elements can't be changed through it, and `const *T` a pointer through which nothing can be. `free` refuses a `const []T`, and its `.ptr` is a `const *T`. A slice of an array that can't be changed where
  the slice is taken is a `const []T`: of a `let`, a parameter, a `const`, in a `const Name`, or in an `immutable` field of somebody else. So is one where a `const []T` is expected, and then nothing has to be changeable. In the same way, `&x` is
  a `const *T` where that is expected.
- **M-6** `const` can be added, and never taken away. A `T` can be used where its type with more `const` is expected, as a whole, or inside what is only read: a `[]Page` as a `const []Page` or a `const []const Page`, but not as a `[]const Page`, because
  somebody could put a `const Page` into it. A function can be used as one that is given more and promises less: a `fn(const Page)` as a `fn(Page)`. `as` and `reinterpret` keep the `const` of a pointer, and a `const *T` can't become a `rawptr`:
  a C function that only reads is declared with `const *T`. The promise is about the elements, not about what they refer to.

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
- **S-13** `foreach (var x in s) { }` is `for x in s { }` in the form that C# has: `x` is immutable, and the parentheses are required.
  `foreach (T x in s) { }` gives `x` the type `T`, to which each element is converted by V-4. There is no form with an index, or for a range; `for` has both.

## 8. `match`

- **X-1** `match e { pattern => statement ... }` runs the first arm whose pattern matches. An arm's
  statement may be a block. Arms do not fall through.
- **X-2** On an enum, a pattern is a variant name, optionally with one name per field in parentheses to
  bind the fields. The arms must cover every variant, or end with `_`.
- **X-3** On an error union, the patterns are `ok` or `ok(name)`, and `err` or `err(name)`. Both must be
  covered, or `_` used.
- **X-4** On an integer, patterns are integer literals, and a final `_` arm is required.
- **X-7** On an object, a pattern is the name of a class, optionally with one name in parentheses for the object, which then has that type.
  It matches an object of that class, of one that comes from it, or of one that is like it (K-31); the first arm that fits is taken, and it is an error if an arm above always takes it.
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
  `protected`, `private`, `immutable`, `mutable`, `final`, `friend`, `virtual`, `override`, `like`, `property`, `get`, `set` and `clone` are words only where they have this meaning, and names elsewhere.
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
  `immutable` may be written with it, before or after, and changes nothing.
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

`final` and `const fn`:

```
class Account {
public:
    final immutable number: str,                                // only Account changes it, not its children
    mutable reads: i32 = 0,                                     // a `const fn` may change this
    virtual const fn fee(self) -> i64 { self.reads += 1; return 5; }
}
class Savings : Account { public final override const fn fee(self) -> i64 { return 0; } }
```

- **K-37** `final` goes with `immutable` or `mutable(A)`, for a field or a property, and with `override fn`. A `final` field or property can't be changed by the classes that come from its class, or by those
  that they trust; the class itself and those that it trusts can. A `final override fn` can't be overridden again. `final` is an error where it cuts nothing off: on a field that everyone who may use it
  can change, a private one, a `const` one, a destructor, and a function that isn't virtual. With `virtual` it is an error too.
- **K-38** `const fn` in a class promises to change nothing of its object. It needs `self`, which is a `const Name` there (K-40). What overrides a `const` function has to be `const`; a `const` one can override one
  that isn't. `const get` in a property promises the same.
- **K-39** `mutable field: T`, without brackets, is a field that `const` functions may change. It says nothing about who may change it, so it can be written with `immutable`, `mutable(A)` and `final`, but not with `const`. A
  property isn't `mutable` by itself: what counts is the field that it names.
- **K-40** `const Name`, where `Name` is a class, is a reference that the object can't be changed through. `?const Name` is one that may be `nullptr`. Through it, no field and no part of one can be changed, unless the
  field is `mutable` (K-39), and `&` and slices of one can only read (M-5). Only functions that are `const` can be called, and only properties whose `get` is `const` can be read. `free` refuses it. Everything else is as for
  a `Name`: it can be copied, passed, returned, compared, printed, and kept in fields, slices and variables. Others who have a plain `Name` can still change the object.
- **K-41** A `Name` can be used as a `const Name`, and as a `const Parent`, wherever K-16 allows a conversion. Nothing turns a `const Name` into a `Name`: no conversion, no `as`, and no `match`, which binds
  a `const` child. No pointer to either can be cast or reinterpreted (V-7, V-9), and a ticket keeps the promise (K-44).
- **K-42** The promise ends at the object. A field of type `Name` in it is a plain reference to another object, and memory that a slice in it refers to can be changed. In `let x: const Name`, `let` is about the variable
  and `const` about the object; `const x = e;` in a function is the same as `let x = e;`.

Properties:

```
class Circle {
    r: f64,
public:
    immutable property radius = r;                              // another name for r, that others can only read
    property size: f64 { get { return self.r * 2.0; } set(s) { self.r = s / 2.0; } }
}
```

- **K-28** `property name = field;` is another name for a field of the class, or of its parents if the class may use it. `property name: T { get { } set(v) { } }`
  has functions: `get` returns a `T`, and `set`, which may be left out, takes one. Both have `self`. A property is used like a field: `c.size`, `c.size = 3.0`, `c.size += 1.0`. It is not
  given to `new`, and not written by `{}`.
- **K-29** A property has the access of a member (K-6). `immutable`, `mutable(A)` and `final` mean what they mean for a field (K-7, K-8, K-37), and the words come in any order. Changing a property takes
  what the property asks and what its field asks. One without `set` can't be changed.
- **K-30** What a `get` gives is a value: it has no address, and no part of it can be changed. In `x.p op= v`, `x` is found once, then `get` runs, then `v` is evaluated, and then `set` runs.

`like`:

```
class Square : Shape like Rectangle, Rhombus {
    const angle: f64 = 90.0,
public:
    side: f64,                                                  // Rhombus.side
    property Rectangle.w = side;
    property Rectangle.h = side;
    property immutable Rhombus.angle = angle;
    override fn area(self) -> f64 { return Rectangle.area(self); }
    override fn skew(self, a: f64) { }
}
```

- **K-31** `class Name like A, B { }` answers as `A` and as `B`, and as all that these answer as, without having their fields. A `Name` can be used as an `A` wherever K-16 lets a child be used as its parent, and X-7
  finds it. A class can have a parent and be like others, but not like one that it comes from.
- **K-32** The class needs an answer for every field of those classes that it does not have from its own parents. This is, in this order: `property A.field = ...;` or `property A.field { get { } set(v) { } }`
  in the class; the answer of a class that it is like; or a field or property of the same name and type, which has to be at least as open as the field of `A`. A child has the answers of its parent.
- **K-33** Using a field through an `A` uses what answers for it in the object's own class. To change it, both `A` and the answer have to allow it. If the class of the variable already rules it out, that is an
  error, and otherwise a trap: "access denied". This holds for `&` and for a change of a part too, which a `get` and `set` never allow.
- **K-34** `object.name` is a member that the class has itself, if it may be used there, and otherwise one of the classes that it is like. If two of these have different answers, it is an error; `(x as A).name` says which.
- **K-35** The class gets the functions and properties of the classes that it is like. They work on its answers, and count as its own functions where these change an `immutable` field (K-7). It is an error if one of them changes, in its own
  object, a field whose answer is `const`, or has no `set`, or changes a part of one that functions answer for. A `virtual` one can be overridden instead. Destructors are not taken over.
  Where the answer is `final`, these functions do not count as the class's own, so it is an error if one of them changes it, unless the class trusts it. If one of them is `const`, what it changes has to be `mutable` in the answer too. Where a field is read through a
  `const Name`, it is an error if any class that is like `Name` answers for it with a `get` that isn't `const`; changing a `mutable` one whose answer isn't `mutable` traps.
- **K-36** Where several of the parent and the classes that it is like have different versions of a function, the one of a class that answers as the others' classes counts. If that doesn't decide it, the class has to write its own. `override` replaces all virtual
  ones of that name. A function that isn't virtual can be written again only if two classes that it is like bring different ones, and then stays theirs for who uses the object as one of them. A function that the parent has, and that isn't virtual, comes before all these.

Objects and C:

```
fn on_event(data: rawptr) { let b = data as ?Button; if b != nullptr { b.click(); } }
set_callback(on_event, button as rawptr);                       // a loan: `button` has to stay
start_thread(work, pin(new Job{}));                             // the pin keeps the Job, until `work` does unpin(data)
```

- **K-43** `object as rawptr` is a *ticket* for the object. C can keep it and give it back, and can't do anything else with it: it is not an address. The same object gives the same ticket, but one made from a `const Name`
  is another one. The ticket doesn't keep the object. A new object can't be used directly, `new Name{} as rawptr`, because nothing would hold it. A `?Name` gives a `?rawptr`.
- **K-44** `data as ?Name` (V-10) gives the object, if `data` is a ticket for one that is a `Name` and hasn't ended, and `nullptr` for anything else: a ticket of an object that is gone, an address, any number. A ticket that
  was made from a `const Name` gives only a `?const Name`. Any thread may do this.
- **K-45** `pin(object)` is a ticket that holds a reference to the object, until `unpin(ticket)` lets go of it. Each `pin` needs one `unpin`, and an `unpin` without one traps. `free(object)` ends a pinned object too, and then the
  `unpin` does nothing more.

Copies:

```
class Card {
public:
    name: str, marks: []i32 = zero,
    clone(from) { let m = alloc(i32, from.marks.len); for i in 0..m.len { m[i] = from.marks[i]; } self.marks = m; }
}
let b = a.clone();
```

- **K-46** `object.clone()` makes a new object of the class that the object really has, with the value of each field, copied as an assignment does: objects and slices are shared. It has the type that `object` is known as, without
  `const`. A function or field of the class with the name `clone` comes before it.
- **K-47** `clone(from) { }` in a class runs on the new object after that, with `from` as a `const` reference to the old one: that of the parent first, and then that of the child. It takes no other words.
  What a class is like has no part in it. A `const` field keeps the value that was copied.
- **K-48** A class with a destructor can be cloned only if it has a `clone(from)`, and so have its parents that have a destructor. Otherwise `clone` is an error, or a trap if only the object's own class forbids it.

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

## 9c. Memory from `alloc`

```
fn squares(n: usize) -> []u64 {
    let s = alloc(u64, n);
    for i in 0..n { s[i] = (i * i) as u64; }
    return s;
}
let few = squares(100)[..3];                            // keeps the memory; it goes when `few` does
```

- **K-21** Memory from `alloc` is counted like an object (K-9). Every slice that is a view of it counts: the one that `alloc` gives, copies, and
  parts of them. When there is none left, the elements let go of what they hold, first to last, and the memory is given back. A slice of an array, and one
  from a host, counts nothing.
- **K-22** `free(s)` ends the memory at once. From then on, reaching an element through any slice of it traps, and `{}` writes such a slice as `nullptr`. `.len` stays. `free` of memory
  that has ended does nothing. `free` of a slice that does not begin where its memory does traps. The bytes are given back when the last slice goes.
- **K-23** K-13 and K-14 hold for slices as they do for objects. So in `s[0] = f()`, where `f` puts another slice in `s`, the element belongs to the
  memory that was in `s` before.
- **K-24** Pointers don't count. `s.ptr` and `&s[0]` don't keep the memory (section 16).
- **K-25** `unmanaged alloc(T, n)` gives memory that nobody counts. It stays until `free`, which has to be called once. Counted elements are let go by that `free`.
  Slices of it have the same type as any other. `unmanaged` is a word only before `alloc` and in K-26, and a name elsewhere.
- **K-26** A file that begins with `unmanaged;`, before everything but comments, has only such memory: each `alloc` in it is `unmanaged`, and `class` and `new` are errors.
  Slices that it gets from other files are what they were.
- **K-49** `malloc(n)` gives `n` bytes, a `usize`, all zero, that nobody counts, as a `rawptr`. It traps if memory is unavailable. The bytes stay until `free`, of that same `rawptr`, which has to be called once. In a compiled program this is C's
  own memory: C may `free` it, and `free(p)` takes a `rawptr` from a C function that leaves this to its caller.
- **K-50** `free` of a `rawptr` does what `free` of the thing itself does, if that is managed. A ticket (K-43) ends its object, pinned or not, and does nothing if that is gone; one that was made from a `const Name` traps. The `.ptr` of a slice that
  `alloc` returned ends that memory. `nullptr` does nothing. Anything else has to come from `malloc`, from `unmanaged alloc`, or from C. In `cbc` it is *undetected* if it doesn't, except that an address taken with `&` is an error where it can be seen.
- **K-27** Counting, letting go and `free` work from any thread at any time, for objects and for memory: each ends once, on the thread that ended it. This is all that is
  promised. If one thread changes a variable, a field or an element that another uses, the program has to see to it that they take turns. C♭ has no threads of its own yet; they come from C.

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

## 12a. Generics

```
class List<T> {
    data: []T = zero,
public:
    immutable len: usize = 0,
    fn add(self, x: T) { ... }
    const fn items(self) -> const []T { return self.data[..self.len]; }
    const fn map<U>(self, f: fn(T) -> U) -> List<U> { ... }
}
struct Pair<A, B> { first: A, second: B }
fn Pair.swap(self) -> Pair<B, A> { return Pair<B, A>{first: self.second, second: self.first}; }
fn largest<T>(xs: const []T) -> T { var best = xs[0]; for x in xs { if x > best { best = x; } } return best; }

let names = new List<str>{};
let n = largest(numbers[..]);                                   // T is what the numbers are
```

- **G-4** A `struct`, `enum`, `class` or function can have names for types after its own: `Name<A, B>`. In it they are types like any other. A use gives the types: `List<i32>`, `new List<i32>{}`, `Pair<str, i32>{...}`, `Maybe<i32>.None`,
  `list.List<i32>` from a module. Inside itself, `List` alone is the one with its own types.
- **G-5** Each use with other types is a declaration of its own, as if it had been written with them. `List<i32>` and `List<i64>` are two types, which have nothing to do with each other, except that what is private in one can be used in the
  other. Nothing is said of the types before that: what a generic does with them has to work for those that it is used with.
- **G-6** So a generic is checked when it is used, and a function of a generic class, struct or enum when something uses that function. An error in it says with which types that was, and where.
- **G-7** The functions of a generic struct or enum know its names: `fn Pair.swap(self)`. They, and the functions of any class, can have names of their own: `fn map<U>(...)`.
- **G-8** A call of a generic function needs no types if its arguments show them: a parameter of type `T`, `const []T`, `fn(T) -> U`, `List<T>` and so on. The first argument that shows a type decides, and an untyped literal (V-1, V-2) only if nothing
  else does. Otherwise they are given: `size<u8>()`. Without a call, `largest<i32>` is that function as a value.
- **G-9** `name < ...` in an expression begins types if that can be read as types up to a `>`, and after it comes `(`, `.`, `{`, `)`, `]`, `,` or `;`. Comparisons don't chain (section 5), so this changes nothing but `f(a < b, c > (d))`, which needs parentheses.
- **G-10** A generic class has no parent and no children, isn't like another class, and has no virtual functions. A virtual function can't be generic, and neither can `main`. A generic that needs itself with ever bigger types is an error.
- **G-11** In a generic, `alloc(T, n)` and `zero` work for every type. A reference in there that was never set is as one to an object that has ended: it is equal to `nullptr`, and using it traps. So does following a pointer or calling a function that was never set.

## 13. Built-in functions

- **B-1** `print(fmt, values...)` and `println(...)` write to standard output; `println` adds a newline.
  `fmt` is a string literal. Each `{}` takes the next value. The number of placeholders must equal the
  number of values. All values are evaluated, left to right, before anything is written.
- **B-2** Placeholders: `{}` any value; `{x}` an integer in lowercase hexadecimal; `{c}` an integer as the
  character with that code point; `{s}` bytes (B-8); `{.N}` a float with `N` digits after the point. `{{` and `}}` write braces.
  A placeholder applied to the wrong kind of value is an error.
- **B-3** `{}` writes: integers in decimal; `bool` as `true`/`false`; `str` as its bytes; floats in the
  shortest of up to 15 significant digits (7 for `f32`), always with a `.` or exponent,
  or `inf`, `-inf` or `nan`; a struct as
  `Name{f: v, ...}`; an enum as `Name.Variant` or `Name.Variant(v, ...)`; arrays and slices as `[a, b]`; an
  error union as `ok(v)` or `err(e)`. A `str` nested inside another value is written in double quotes.
  An object is written as what it really is (K-16): as `Name{f: v, ...}`, or as just `Name` inside another value, and as `nullptr` when it has ended.
  A function is written as `fn`, and `nullptr` as `nullptr`. The text written for a pointer is implementation-defined.
- **B-4** `panic(fmt, values...)` traps with the formatted message. `assert(c)` traps when `c` is false.
- **B-5** `alloc(T, n)` returns a `[]T` of `n` elements, all zero bits; it traps if memory is unavailable. Section 9c says how long the memory stays,
  and what `free(s)` does. For `free` of objects, see K-10. Using `unmanaged` memory after `free`, and `free` of a slice that never came from `alloc`, are
  outside C-1 in this draft (section 16).
- **B-8** `format(fmt, values...)` gives the text that `print` would write, as a `str`. Its memory is counted (section 9c), and goes with the last `str` that is a view of it. After it comes a zero byte, so that `&text[0]` is a text for C.
  `{s}` writes bytes as they are, from a slice or an array of `u8`; it works in `print`, `println` and `panic` too. An `unmanaged` file can't use `format`.
- **B-7** `malloc(n)`: see K-49. `reinterpret(T, p)`: see V-9. `pin(object)` and `unpin(ticket)`: see K-45.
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
  to `float`/`double`; `bool` to `bool`; `*T` and `?*T` to a pointer; `rawptr` and `?rawptr` to `void*`; `fn(A) -> R`, with
  or without `?`, to a pointer to such a function. A C function that may return null should be declared with `?`. Passing other types to C is implementation-defined.
- **I-3** A program that is interpreted can call only the C functions its host offers; calling any other is a
  compile error. `cbi` offers the mathematical functions of `math.h`, and `abs`, `labs`, `llabs`, `atoi`, `strlen`,
  `strcmp`, `puts` and `putchar`.
- **I-5** A program that is compiled for a web page (`cbc web`) may be without `main`. Its `extern` functions with a header are C's, and so are those of I-3 without one. All others are JavaScript's, and one that nobody gives traps when it is called. A `usize` has 64 bits
  there too, but a pointer 32, and so has a `rawptr`.
- **I-4** Planned: `extern winapi fn` and `extern "name.dll" fn` (DESIGN.md section 11), and `export fn`.

## 16. Open issues: where the draft or `cbc` falls short

1. **Memory safety is incomplete** (C-1, B-5, K-24). In `cbc`, these are not detected: a pointer or slice that outlives the variable it points into, a pointer that
   outlives the memory or the object it points into (`s.ptr`, `&s[0]`, `&object.field`), and use after `free` or a second `free` of `unmanaged` memory.
   `cbi` traps on all of these but two: a pointer to a variable of an inner block, used after that block but before the function ends, and `&object.field` after `free`
   of an object that something still refers to. Objects, and slices of memory from `alloc`, have none of these problems.
2. **`.ptr` of an empty slice** points at no object (T-6, T-7), and that is not detected until it is used, and in `cbc` not
   always then.
3. **`c"..."` is a `*u8`** (L-9), so the compiler lets a program write to it, and in `cbc` that crashes. It should be a `const *u8`.
4. **`extern` signatures are taken on trust** (I-1). Declaring `strlen` to return `u8` compiles, and C then drops the
   high bits. `cbc` could compare each declaration with the header.
5. **`usize` is assumed to be 64 bits** in `cbc` (T-1). In a web page it is, though a pointer isn't.
6. **Float printing** (B-3) does not round-trip: `0.1 + 0.2` prints `0.3`. Shortest round-trip digits
   would be better.
7. **`>>` on signed types and narrowing `as`** (E-4, V-6) rely on the C compiler's behavior in `cbc`; gcc and
   clang do what this document says.
8. **Rings stay** (K-9, K-21): objects or memory that refer to each other are not found. There are no weak references; DESIGN.md section 16
   says how they can be added. And the stack is checked (P-3) only on the thread that `main` runs on.
9. **Addresses that are computed can still reach anything** (V-9): `reinterpret(*i32, reinterpret(usize, &x) + 8)` is whatever lies there, also a field of a `const` object, or a reference, past its count. `cbi` lets
   such an address reach only the memory block that it came from, or that a number found in memory names.
10. Not yet in the language: `export`, a standard library (DESIGN.md section 20).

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
| S-13 `foreach` | `tests/pass/foreach.cb`, `tests/fail/foreach_*.cb` |
| K-21, K-23 counted memory | `tests/pass/memory_counted.cb`, `lib/tests/host.c` |
| K-22 `free` of memory | `tests/pass/memory_counted.cb`, `tests/panic/memory_free*.cb`, `lib/tests/host.c` |
| K-37 `final` | `tests/pass/final.cb`, `tests/fail/final_*.cb`, `tests/panic/final_like_denied.cb` |
| M-5, M-6 `const []T`, `const *T` | `tests/pass/const_slice.cb`, `tests/fail/const_slice_*.cb`, `const_pointer*.cb`, `const_fn_type.cb` |
| K-40 to K-42 `const Name` | `tests/pass/const_ref.cb`, `tests/fail/const_ref_*.cb`, `const_fn_self*.cb`, `tests/panic/const_like_denied.cb` |
| V-7, V-9 `rawptr`, `reinterpret` | `tests/pass/rawptr.cb`, `tests/fail/cast_*.cb`, `reinterpret_*.cb`, `void_pointer.cb` |
| V-10 `as ?Name` | `tests/pass/rawptr.cb`, `tests/fail/as_*.cb` |
| K-43 to K-45 tickets, `pin` | `tests/pass/rawptr.cb`, `tests/fail/ticket_*.cb`, `pin_*.cb`, `unpin_what.cb`, `tests/panic/unpin_*.cb`, `lib/tests/host.c`; with threads in `tests/run_tests.py` |
| K-49, K-50 `malloc`, `free` of a `rawptr` | `tests/pass/malloc.cb`, `tests/pass/free_rawptr.cb`, `tests/fail/malloc_*.cb`, `free_*.cb`, `tests/panic/free_*.cb`, `malloc_too_much.cb`; with C's memory in `tests/run_tests.py` |
| K-46 to K-48 `clone` | `tests/pass/clone.cb`, `tests/fail/clone_*.cb`, `tests/panic/clone_*.cb` |
| K-38, K-39 `const fn`, `mutable` | `tests/pass/const_fn.cb`, `tests/fail/const_fn_*.cb`, `const_get.cb`, `const_set.cb`, `const_like_*.cb`, `const_mutable.cb`, `mutable_*.cb` |
| K-28 to K-30 properties | `tests/pass/properties.cb`, `tests/fail/property_*.cb` |
| K-31 to K-36 `like` | `tests/pass/like.cb`, `tests/pass/like_more.cb`, `examples/squares.cb`, `tests/fail/like_*.cb`, `tests/panic/like_*.cb` |
| K-25, K-26 `unmanaged` | `tests/pass/unmanaged.cb`, `tests/fail/unmanaged_*.cb` |
| K-27 threads | the command-line tests in `tests/run_tests.py` (not on Windows) |
| V-1 the type of a number | `tests/pass/literal_types.cb`, `tests/fail/literal_i64.cb`, `tests/panic/literal_i32.cb` |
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
| K-8 `friend`, `mutable(...)` | `tests/pass/friends.cb`, `tests/pass/mutable_words.cb`, `tests/fail/class_friend_*.cb`, `class_not_friend.cb`, `class_mutable_*.cb` |
| K-9, K-12, K-13, K-14 when objects end | `tests/pass/objects.cb`, `tests/pass/object_lives.cb` |
| K-10, K-11 `free`, and what still runs | `tests/pass/object_lives.cb`, `tests/panic/class_ended_*.cb`, `class_endless_end.cb`, `lib/tests/host.c` |
| R-1, R-2, R-3 `return err`, `try`, `catch` | `examples/errors.cb`, `tests/fail/try_outside.cb` |
| D-1, D-2 defer | `tests/pass/defer_order.cb`, `tests/pass/statements.cb`, `tests/pass/semantics.cb`, `examples/memory.cb` |
| G-1, G-2 modules, `pub`, import cycles | `examples/modules/main.cb`, `tests/fail/private.cb`, `tests/pass/semantics.cb` |
| G-3 globals | `tests/pass/semantics.cb`, `tests/pass/constants.cb`, `tests/fail/const_*.cb` |
| G-4 to G-11 generics | `tests/pass/generics.cb`, `examples/generics/main.cb`, `tests/fail/generic_*.cb` |
| B-8 `format`, counted texts | `tests/pass/format.cb`, `tests/fail/format_*.cb` |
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
