"""The typed tree: a checked C♭ program, with every name found, every type known and every conversion spelled out.

This is the meeting point between the checker and whatever runs the program. Nothing in here knows about C.
Reading it needs only these rules:

- Operands are evaluated left to right, in the order they are listed (SPEC E-16). An operation that can trap
  does so with `pos` as its place.
- Every type is concrete. An untyped literal has become an IntLit or FloatLit of the type its context asked for.
- `defer` is a statement like any other. Whoever runs the tree runs the deferred statements on the way out (SPEC D-1).
- A value of a class type is a counted reference, and so is a slice, to the memory from `alloc` that it is a view of. Whoever runs the tree keeps the count: every variable, field, element and
  parameter that holds one counts, and so does a temporary until its statement is done (see K-9 to K-14 in SPEC.md).
- A global's `value` is a constant: literals, constructors, casts and float arithmetic, with nothing left that can trap.
"""


class Tree:
    fields = ()

    def __init__(self, pos, *values):
        assert len(values) == len(self.fields), type(self).__name__
        self.pos = pos                      # (path, line, column)
        for name, v in zip(self.fields, values):
            setattr(self, name, v)


class Expr(Tree):
    """ty: its type.  lv: it is a place (SPEC M-1).  mut: that place may be changed.
    const: its value, where the checker needed to know it (an int, float, bool, bytes, ('variant', n),
    or {field: Expr} for a struct)."""

    def __init__(self, ty, pos, *values, lv=False, mut=False, const=None):
        super().__init__(pos, *values)
        self.ty, self.lv, self.mut, self.const = ty, lv, mut, const


class Stmt(Tree):
    pass


class Local:
    """A parameter, variable, loop variable or match binding. Two locals with one name are two objects."""

    def __init__(self, name, ty, mut):
        self.name, self.ty, self.mut = name, ty, mut


# ---- values ----

class IntLit(Expr):
    fields = ('value',)


class FloatLit(Expr):
    """value: the number, already rounded to `ty`.  text: how the source wrote it, for readable output."""
    fields = ('value', 'text')


class BoolLit(Expr):
    fields = ('value',)


class StrLit(Expr):
    fields = ('data',)                      # bytes


class TextPtr(Expr):
    """c"..." or w"...": a pointer to text that lasts as long as the program and may be written to.
    data: the UTF-8 bytes, without the zero at the end.  wide: the text is stored as UTF-16."""
    fields = ('data', 'wide')


class Zero(Expr):
    """All-zero bits."""


class Null(Expr):
    """nullptr, of a type ?*T or ?fn(...)."""


class StructLit(Expr):
    fields = ('decl', 'values')             # [(field name, Expr)], in the order written, which is the order to evaluate


class EnumLit(Expr):
    fields = ('decl', 'variant', 'values')  # variant: its name.  values: one Expr per field


class ArrayLit(Expr):
    fields = ('values',)


class New(Expr):
    """A new object. values: [(field name, Expr)], every field once: those given, in the order written, and then the defaults."""
    fields = ('decl', 'values')


class FnRef(Expr):
    """A function as a value.  fn: its declaration."""
    fields = ('fn',)


class SizeOf(Expr):
    fields = ('of',)                        # a type


# ---- places ----

class LocalRef(Expr):
    fields = ('local',)


class GlobalRef(Expr):
    fields = ('decl',)


class Field(Expr):
    """A field of a struct. `x.f` through a pointer is Field(Deref(x))."""
    fields = ('base', 'name')


class ObjField(Expr):
    """A field of the object that `obj` refers to. Traps if the object has ended, except through `self`."""
    fields = ('obj', 'name')


class Answer(Expr):
    """Where classes answer in different ways for a field of one that they are `like`. table: [(class, name of its field)] for every class
    that obj can be of. With None for a name this traps: access denied, `what` can't be changed there.
    Of type *T it points at that field. Of the type of obj it is obj, after that test; the names are '' then."""
    fields = ('obj', 'what', 'table')


class Deref(Expr):
    """What a pointer points at. Traps if the pointer is null."""
    fields = ('ptr',)


class Index(Expr):
    """An element of an array, slice or str. Traps if the index is out of range."""
    fields = ('base', 'index')


class Old(Expr):
    """Only inside an Assign's value: what the place holds before the assignment (for `+=` and friends)."""


# ---- operations ----

class AddrOf(Expr):
    fields = ('place',)


class Len(Expr):
    """The length of an array, slice or str. The base is evaluated even when its type gives the length."""
    fields = ('base',)


class SlicePtr(Expr):
    fields = ('base',)


class SliceOf(Expr):
    """base[lo..hi]. lo and hi may be None. Traps unless lo <= hi <= length."""
    fields = ('base', 'lo', 'hi')


class Widen(Expr):
    """An implicit conversion (SPEC V-4). It never changes the value."""
    fields = ('value',)


class Known(Expr):
    """A ?*T or ?fn(...) that has been checked, as the *T or fn(...) it holds. It can't be nullptr here."""
    fields = ('value',)


class Cast(Expr):
    """`value as ty` (SPEC V-6, V-7). From float to integer it can trap, and from a ?*T that is nullptr to a *T it does. Casting to the same type is allowed."""
    fields = ('value',)


class AsObject(Expr):
    """`value as ?Name`: the object if it is one of class decl, and otherwise nullptr. value is a reference, or a rawptr that may be a
    ticket (see Ticket). A ticket that was made from a `const` reference is only good for a `?const Name`."""
    fields = ('value', 'decl')


class Ticket(Expr):
    """`object as rawptr`, or pin(object): a number that stands for the object, and for how it was known: `const` or not. It is the same
    each time. Only a pin keeps the object, until Unpin."""
    fields = ('obj', 'pin')


class Unary(Expr):
    """op: `-` (traps on the lowest integer), `!` or `~`."""
    fields = ('op', 'value')


class Binary(Expr):
    """Any operator but && and ||. Both operands have the same type, except that a shift count may be any integer
    type. `== !=` also compare str, bool, pointers and enums without payloads."""
    fields = ('op', 'left', 'right')


class Logic(Expr):
    """&& or ||: the right side runs only if it is needed."""
    fields = ('op', 'left', 'right')


class Try(Expr):
    """The value of an error union, or leave the function with its error."""
    fields = ('value',)


class Catch(Expr):
    """The value of an error union, or the fallback, which runs only then."""
    fields = ('value', 'fallback')


class Call(Expr):
    """fn: the declaration of a C♭ or extern function.  args: one per parameter, the receiver first."""
    fields = ('fn', 'args')


class CallVirtual(Expr):
    """The same, for a virtual function that children replace: the first argument's object decides which one runs."""
    fields = ('fn', 'args')


class CallValue(Expr):
    """Call the function that `callee` gives. The callee is evaluated first, then the arguments; then it traps if there is
    no function (all-zero bits)."""
    fields = ('callee', 'args')


# ---- built-in functions ----

class Print(Expr):
    """parts: bytes to write as they are, or (Expr, spec) with the spec between the braces ('', 'x', 'c' or '.N').
    Every value is evaluated before anything is written (SPEC B-1)."""
    fields = ('parts',)


class Format(Expr):
    """The text that Print would write, in counted memory of its own, with a zero byte after it."""
    fields = ('parts',)


class Panic(Expr):
    fields = ('parts',)                     # as in Print


class PanicStr(Expr):
    fields = ('message',)


class Assert(Expr):
    fields = ('cond', 'text')               # text: the source line


class Alloc(Expr):
    fields = ('elem', 'count', 'managed')   # elem: a type.  managed: the memory is counted


class Malloc(Expr):
    """malloc(count): so many bytes, all zero, that nobody counts, as a rawptr."""
    fields = ('count',)


class Free(Expr):
    """slice: or a rawptr. That is a ticket for an object, which ends; the start of counted memory, which does too; or memory from malloc
    or from C."""
    fields = ('slice',)


class End(Expr):
    """free(object): it ends now, for everyone."""
    fields = ('obj',)


class Unpin(Expr):
    """unpin(ticket): traps if it isn't pinned."""
    fields = ('ticket',)


# ---- statements ----

class Block(Stmt):
    """falls: control can reach the end of the block."""
    fields = ('stmts', 'falls')


class Let(Stmt):
    """local: None for `let _ = ...`, which evaluates and forgets."""
    fields = ('local', 'init')


class Assign(Stmt):
    """Find the place, evaluate the value, store it. compound: the value is Binary(op, Old, right)."""
    fields = ('place', 'value', 'compound')


class ExprStmt(Stmt):
    fields = ('value',)


class Return(Stmt):
    """how: 'value' (the function's own return type), 'ok' (a success, value None when it carries none),
    'err' (the error), or 'none' (the function returns nothing)."""
    fields = ('how', 'value')


class If(Stmt):
    fields = ('cond', 'then', 'els')        # els: None, a Block or another If


class While(Stmt):
    fields = ('cond', 'body')


class Loop(Stmt):
    """count: None to repeat forever.  var: the counter, or None."""
    fields = ('count', 'var', 'body')


class DoWhile(Stmt):
    fields = ('body', 'cond', 'until')      # until: stop when cond is true, rather than when it is false


class ForRange(Stmt):
    fields = ('var', 'lo', 'hi', 'body')    # var: None for `_`


class ForEach(Stmt):
    """Over an array, slice or str. A slice is read once, before the first pass; an array is walked in place."""
    fields = ('index', 'var', 'seq', 'body')


class Break(Stmt):
    pass


class Continue(Stmt):
    pass


class Defer(Stmt):
    fields = ('body',)


class Match(Stmt):
    """on: 'enum', 'result', 'int' or 'class'. The arms cover every case, and the first that fits is taken. An object
    that has ended is `nullptr` if the subject may be that, and traps if it is of a plain class."""
    fields = ('on', 'subject', 'arms')


class Arm(Tree):
    """tests: the variant names, 'ok' / 'err', integers, or declarations of classes and 'nullptr' that choose this arm, or None
    for `_`.  binds: [(Local, what)], where what is a field name of the one variant, or None for an error union's content or
    the object."""
    fields = ('tests', 'binds', 'body')


# ---- the whole program ----

class Function:
    def __init__(self, decl, params, body):
        self.decl = decl                    # name, recv, mod, rparams, rret
        self.params = params                # a Local per parameter, or None for `_`
        self.body = body


class Program:
    """modules: name -> Module, with its declarations in `items`.  roots: the virtual functions by number, each as its first version.  setup: the globals (with `rty` and `value`) and the
    extern functions, each global after the ones it uses.  functions: every Function.  main: the entry declaration.

    The checker leaves these on the declarations:
    struct: rfields [(name, type)].  enum: rvariants [(name, [(field, type)])], unit_only.
    function: rparams [(name, type)], rret, self_kind (None, 'val' or 'ptr').
    class: rfields, kinds (the classes it answers as, itself included), heirs (those that answer as it), slots (the number of a virtual
    function -> the version its objects have, or None where nothing calls one).
    """

    def __init__(self, modules, setup, functions, main, roots, makes_texts):
        self.makes_texts = makes_texts                       # is there a Format in it?
        self.modules, self.setup, self.functions, self.main, self.roots = modules, setup, functions, main, roots
