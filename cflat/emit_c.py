"""The C writer: from the typed tree to C11 plus two GNU extensions (statement expressions and
__builtin_*_overflow). Everything cbc knows about C is in this file."""
import os
import re

from .check import by_value
from .tree import Answer, Call, CallValue, CallVirtual, End, Expr, FloatLit, Free, If, IntLit, Known, LocalRef, Unpin, Widen
from .types import (TEXTS, bare, BOOL, F32, I32, INT_INFO, STR, USIZE, VOID, ArrT, FnT, NamedT, OptT, Prim, PtrT, ResT, SliceT, counted,
                    is_class, is_float, is_int, is_ref, is_view, read_only)

CPRIM = {'i8': 'int8_t', 'i16': 'int16_t', 'i32': 'int32_t', 'i64': 'int64_t', 'isize': 'ptrdiff_t',
         'u8': 'uint8_t', 'u16': 'uint16_t', 'u32': 'uint32_t', 'u64': 'uint64_t', 'usize': 'size_t',
         'f32': 'float', 'f64': 'double', 'bool': 'bool', 'void': 'void', 'str': 'cb_str'}
MIN_C = {'i8': 'INT8_MIN', 'i16': 'INT16_MIN', 'i32': 'INT32_MIN', 'i64': 'INT64_MIN', 'isize': 'PTRDIFF_MIN'}
# What C♭ means depends on these: C would otherwise let the compiler assume that pointers of different types
# never meet, that loops always end, and that a*b+c may be rounded once instead of twice.
SEMANTIC_FLAGS = ['-std=gnu11', '-fno-strict-aliasing', '-fno-finite-loops', '-ffp-contract=off']
# Words a C compiler, or the headers every generated file includes, already gives a meaning to.
C_RESERVED = set("""auto break case char const continue default do double else enum extern float for goto
if inline int long register restrict return short signed sizeof static struct switch typedef union unsigned
void volatile while bool true false main errno stdin stdout stderr asm typeof typeof_unqual alignas alignof
constexpr nullptr static_assert thread_local linux unix i386 near far small hyper interface pascal cdecl huge
environ onexit_t popen pclose wpopen matherr sys_errlist sys_nerr wcswcs strcasecmp strncasecmp math_errhandling
size_t ptrdiff_t wchar_t int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t uint64_t uintptr_t intptr_t
L_tmpnam P_tmpdir L_ctermid L_tmpnam_s I""".split())
STD_HEADERS = set("""assert.h ctype.h errno.h fenv.h float.h inttypes.h iso646.h limits.h locale.h math.h setjmp.h
signal.h stdarg.h stdbool.h stddef.h stdint.h stdio.h stdlib.h string.h time.h wchar.h wctype.h""".split())


def int_lit(v, t):
    signed, bits = INT_INFO[t.name]
    if signed and bits == 64 and v == -(1 << 63):
        return '(-9223372036854775807LL - 1)'
    s = str(abs(v))
    if bits == 64 or abs(v) > 0x7fffffff:
        s += 'LL' if signed else 'ULL'
    elif not signed:
        s += 'u'
    return f'(-{s})' if v < 0 else s


def needs_suffix(name):
    """Could this C♭ name mean something else in C? Adding `_` to a name never changes the answer,
    so suffixing every such name keeps distinct names distinct (`int` -> `int_`, `int_` -> `int__`)."""
    base = name.rstrip('_')
    return (base in C_RESERVED or name.startswith(('cb_', '_cb', '__'))
            or (name[0] == '_' and name[1:2].isupper())
            or (len(base) > 1 and base.isupper()))          # ALL_CAPS is where C headers keep their macros


def c_string(data):
    out = []
    for b in data:
        if b == 34:
            out.append('\\"')
        elif b == 92:
            out.append('\\\\')
        elif 32 <= b < 127:
            out.append(chr(b))
        else:
            out.append(f'\\{b:03o}')
    return '"' + ''.join(out) + '"'


def c_wstring(data):
    out = []
    for ch in data:
        o = ord(ch)
        if ch == '"':
            out.append('\\"')
        elif ch == '\\':
            out.append('\\\\')
        elif 32 <= o < 127:
            out.append(ch)
        elif o < 0xA0:
            out.append(f'\\{o:03o}')
        else:
            out.append(f'\\U{o:08X}')
    return 'u"' + ''.join(out) + '"'


def plain_name(name):
    """The name of a `List<i32>`, for C."""
    return re.sub('[^A-Za-z0-9_]+', '_', name)


# What evaluating an expression can do, in rising order. Two operands have to be evaluated strictly left
# to right only when swapping them could be noticed (see Writer.conflict).
PURE, READS, NULLCHECK, TRAPS, EFFECTS = range(5)


class Code:
    """An expression in C.

    fx      what evaluating it can do (PURE..EFFECTS)
    pfx     for a place: what finding it can do, without reading it
    nonnull a pointer that can't be null, such as `&x`
    plain   it can be written twice, if what it names is simple
    owned   for a type that holds references to objects or memory: the code makes new ones, which someone has to drop. Otherwise
            it only looks at references that are counted where they are stored.
    empty   it is owned, but there is nothing to drop in it
    at      when it is evaluated: larger for what comes later in the statement
    """
    __slots__ = ('code', 'ty', 'fx', 'pfx', 'nonnull', 'owned', 'at', 'plain', 'empty')

    def __init__(self, code, ty, fx, pfx=None, nonnull=False, owned=False):
        self.code, self.ty, self.fx, self.nonnull, self.owned = code, ty, fx, nonnull, owned
        self.at = 0
        self.plain, self.empty = True, False
        self.pfx = fx if pfx is None else pfx


def has_array(t):
    """Does a value of type t contain an array, directly or inside a struct, enum or error union?"""
    if isinstance(t, ArrT):
        return True
    if isinstance(t, ResT):
        return has_array(t.val) or has_array(t.err)
    if isinstance(t, NamedT) and not is_class(t):
        d = t.decl
        if getattr(d, 'has_array', None) is None:
            d.has_array = False            # a by-value cycle is an error elsewhere; don't loop on it here
            fs = d.rfields if d.kind == 'Struct' else [f for _, fl in d.rvariants for f in fl]
            d.has_array = any(has_array(ft) for _, ft in fs)
        return d.has_array
    return False


def rough_size(t, busy=()):
    """About how many bytes a value of type t takes (never much less than the C compiler will use)."""
    if isinstance(t, Prim):
        return {'void': 0, 'str': 24, 'f32': 4, 'bool': 1}.get(t.name, INT_INFO.get(t.name, (0, 64))[1] // 8)
    if isinstance(t, ArrT):
        return t.n * rough_size(t.elem, busy)
    if isinstance(t, ResT):
        return 8 + max(rough_size(t.val, busy), rough_size(t.err, busy))
    if isinstance(t, NamedT) and not is_class(t) and t.decl not in busy:
        d, busy = t.decl, busy + (t.decl,)
        if d.kind == 'Struct':
            return sum(max(8, rough_size(ft, busy)) for _, ft in d.rfields)
        return 8 + max(sum(max(8, rough_size(ft, busy)) for _, ft in fs) for _, fs in d.rvariants)
    return 24 if isinstance(t, SliceT) else 16


def has_calls(x):
    """Can running this part of the tree run other code of the program?"""
    todo = [x]
    while todo:
        x = todo.pop()
        if isinstance(x, (Call, CallValue, CallVirtual, End, Free, Unpin)):
            return True
        if isinstance(x, Expr):
            todo += [getattr(x, f) for f in x.fields]
        elif isinstance(x, (list, tuple)):
            todo += x
    return False


HELD = '\x01'           # in a statement's code, where it has to let go of what it holds


class Writer:
    web = False                   # is it for a web page? See web.py

    def __init__(self, program):
        self.program = program
        self.composites = {}      # C name -> slice / array / result type
        self.headers = []
        self.printers = {}        # C name -> type
        self.printer_names = {}   # type -> C name
        self.type_names = {}      # slice / array / result type -> C name
        self.decl_names = {}      # declaration -> C name
        self.tags = {}            # (enum, variant name) -> C name
        self.text_names = {}      # TextPtr -> C name
        self.local_names = {}     # Local -> C name, in the function being written
        self.c_names = set()      # every file-scope C name handed out so far
        self.literals_c, self.extern_protos, self.globals_c = [], [], []
        self.fns = []             # (Fn declaration, C signature, body lines, bytes of array-holding locals)
        self.calls = {}           # Fn declaration -> the ones it calls
        self.fn_types = {}        # C name -> function type, each after the ones it mentions
        self.taken = {}           # function used as a value -> C name
        self.indirect = set()     # the Fn declarations that call a function value
        self.thunks = []          # (prototype, definition) of C functions used as values
        self.versions = {}        # (a version of a virtual function, its root) -> the C name of one that takes what the root takes
        self.tables = {}          # which field answers, by class -> the C name of that table
        self.helpers = {}         # (what, type) -> C name of a function that keeps, drops or prints
        self.temps = []           # (when, C name, type) of the statement being written: what it holds until it is done
        self.clock = 0
        self.effects = False      # can that statement run other code?
        self.self_local = None    # the `self` of the class function being written
        self.tickets = False      # does an object ever become a rawptr, or the other way?
        self.raw_free = False     # is there a free() of a rawptr?
        self.ntmp = 0
        self.const_ctx = False    # inside a global's initial value
        self.cur_fn = None
        self.defers, self.loops, self.lines = [], [], []
        self.used_names = set()
        self.ind = self.frame = self.stmt_line = 0
        # A header we know nothing about can define any name as a macro
        self.suffix_all = any(it.kind == 'Extern' and it.header and it.header not in STD_HEADERS
                              for m in program.modules.values() for it in m.items)

    def write(self):
        TEXTS.made = self.program.makes_texts
        self.name_items()
        self.classes = [it for m in self.program.modules.values() for it in m.items if it.kind == 'Class']
        self.class_ids = {d: i for i, d in enumerate(self.classes)}
        for d in self.program.setup:
            self.extern(d) if d.kind == 'Extern' else self.global_var(d)
        for f in self.program.functions:
            self.function(f)
        fns = self.finish_fns()
        return self.assemble(fns, self.main_wrapper(self.program.main))

    # ---- small helpers ----
    def tmp(self, base):
        self.ntmp += 1
        return f'_cb{base}{self.ntmp}'

    def emit(self, s):
        self.lines.append('    ' * self.ind + s)

    def loc(self, pos):
        return f'"{os.path.basename(pos[0])}:{pos[1]}"'

    def decl(self, ty, name, mut):
        # Slicing an immutable array gives a writable slice (SPEC section 16), and in C writing to a `const`
        # object is undefined, so anything that holds an array is left non-const there.
        return f"{self.cname(ty)}{'' if mut or has_array(ty) else ' const'} {name}"

    def cid(self, name):
        """The C name of a local, a field or a payload."""
        return name + '_' if self.suffix_all or needs_suffix(name) else name

    def unique(self, name):
        """A file-scope C name nothing else uses: `S__m` and the method `S.m` both ask for `mod__S__m`."""
        n, k = name, 1
        while n in self.c_names:
            k += 1
            n = f'{name}_{k}'
        self.c_names.add(n)
        return n

    # ---- order of evaluation ----
    @staticmethod
    def conflict(a, b):
        """Could swapping two evaluations be noticed? Two null checks can swap: they say the same thing."""
        lo, hi = min(a, b), max(a, b)
        return (hi == EFFECTS and lo >= READS) or (hi == TRAPS and lo >= NULLCHECK)

    def ordered(self, items, build, then=PURE):
        """build(codes) for operands [(code, type, fx)], evaluated left to right as SPEC E-16 says. C doesn't
        fix the order, so an operand that conflicts with a later one goes into a temporary first.
        then: what build's code does among the operands, that has to come after all of them."""
        later, hoist = then, [False] * len(items)
        for k in range(len(items) - 1, -1, -1):
            hoist[k] = self.conflict(items[k][2], later)
            later = max(later, items[k][2])
        pre, codes = [], []
        for (code, ty, _), h in zip(items, hoist):
            if h:
                t = self.tmp('e')
                pre.append(f"{self.cname(ty)} {t} = {code}; ")
                code = t
            codes.append(code)
        out = build(codes)
        return f"({{ {''.join(pre)}{out}; }})" if pre else out

    def operands(self, vals, build, then=PURE, own=False):
        """ordered(), for Codes. own: build's code takes over the references in them; otherwise it only looks."""
        if not any(counted(v.ty) for v in vals):
            return self.ordered([(v.code, v.ty, v.fx) for v in vals], build, then)
        later, hoist = then, [False] * len(vals)
        for k in range(len(vals) - 1, -1, -1):
            # a reference made for this must not be lost if a later operand is a `try` that leaves
            fx = max(vals[k].fx, READS) if own and counted(vals[k].ty) else vals[k].fx
            hoist[k] = self.conflict(fx, later)
            later = max(later, fx)
        if own:                       # and everything that can leave is done before the first one is handed over
            first = next(k for k, v in enumerate(vals) if counted(v.ty))
            hoist = [h or (k > first and v.fx == EFFECTS) for k, (h, v) in enumerate(zip(hoist, vals))]
        pre, codes = [], []
        for v, h in zip(vals, hoist):
            if counted(v.ty):
                if h:
                    t = self.park(v)
                    pre.append(f"{t} = {self.own(v)}; ")
                    codes.append(f"CB_TAKE({t})" if own else t)
                else:
                    codes.append(self.own(v) if own else self.borrow(v).code)
            elif h:
                t = self.tmp('e')
                pre.append(f"{self.cname(v.ty)} {t} = {v.code}; ")
                codes.append(t)
            else:
                codes.append(v.code)
        out = build(codes)
        return f"({{ {''.join(pre)}{out}; }})" if pre else out

    # ---- references to objects ----
    # A statement holds what it has to until it is done or left, and lets go of the newest first.
    def park(self, v):
        """A variable of the statement being written for the references in v, empty until they are made."""
        t = self.tmp('t')
        self.temps.append((v.at, t, v.ty))
        return t

    def own(self, v):
        """Code that gives v with references of its own."""
        return v.code if v.owned or not counted(v.ty) else self.keep(v.ty, v.code)

    def borrow(self, v):
        """v, with someone else than its user to drop it."""
        if not v.owned or not counted(v.ty) or v.code == '0' or v.empty:
            return v
        return self.holding(v, f"({self.park(v)} = {v.code})")

    def look(self, e):
        """The value of e, to look into. In a statement that runs other code, an object stays until the statement is done, and so
        does the memory of a slice."""
        v = self.ex(e)
        if (is_ref(v.ty) or (is_view(v.ty) and counted(v.ty))) and not v.owned and self.effects:
            while isinstance(e, Known):
                e = e.value
            if not (isinstance(e, LocalRef) and not e.local.mut):      # that one holds it already
                return self.holding(v, f"({self.park(v)} = {self.own(v)})")
        return self.borrow(v)

    def holding(self, v, code):
        out = Code(code, v.ty, v.fx)
        out.at, out.plain = v.at, False
        return out

    def begin(self, *parts):
        saved = self.temps, self.effects
        self.temps, self.effects = [], any(has_calls(x) for x in parts)
        return saved

    def end(self, saved):
        """[(type, C name)] of what the statement holds, in order."""
        held = [(t, n) for _, n, t in sorted(self.temps, key=lambda x: x[0])]
        self.temps, self.effects = saved
        return held

    def let_go(self, held):
        return ''.join(f"{self.drop(t, n)}; " for t, n in reversed(held))

    def wrap(self, held, code):
        """(declarations, code, drops) of a statement; a `try` in it drops as well, see ex_Try."""
        drops = self.let_go(held)
        return ''.join(f"{self.cname(t)} {n} = {{0}}; " for t, n in held), code.replace(HELD, drops), drops

    def keep(self, t, code):
        return f"cb_keep({code})" if is_ref(t) else f"{self.helper('keep', t)}({code})"

    def drop(self, t, code):
        if is_view(t):
            return f"cb_drop(({code}).own)"
        return f"cb_drop((cb_obj*)({code}))" if is_ref(t) else f"{self.helper('drop', t)}({code})"

    def helper(self, what, t):
        t = bare(t)
        name = self.helpers.get((what, t))
        if name is None:
            self.cname(t)
            name = self.helpers[what, t] = self.unique(f"cb_{what}_{self.mangle(t)}")
        return name

    def full(self, e, own=False):
        """A whole expression of a statement: its code, with what it holds meanwhile let go at the end."""
        saved = self.begin(e)
        v = self.ex(e)
        code = self.own(v) if own else v.code
        decls, code, drops = self.wrap(self.end(saved), code)
        if not decls:
            return code
        if v.ty == VOID:
            return f"({{ {decls}{code}; {drops}(void)0; }})"
        r = self.tmp('f')
        return f"({{ {decls}{self.cname(v.ty)} {r} = {code}; {drops}{r}; }})"

    def gen_helper(self, what, t):
        """(prototype, definition) of a function that keeps or drops every reference in a t; for 'memory', of what the runtime
        has to know of memory with elements of type t."""
        if what == 'memory':
            name, ct = self.helpers[what, t], self.cname(t)
            return (f"static const cb_class {name};",
                    f"static void {name}_all(cb_obj* o) {{ {ct}* v = ({ct}*)CB_DATA(o); for (size_t i = 0; i < ((cb_mem*)o)->n; i++) "
                    f"{self.drop(t, 'CB_TAKE(v[i])')}; }}\nstatic const cb_class {name} = {{\"memory\", -1, 0, {name}_all, 0, 0}};")
        ct, name, do = self.cname(t), self.helpers[what, t], self.keep if what == 'keep' else self.drop
        if what == 'drop_all':
            sig, body = f"static void {name}({ct} v)", f"for (size_t i = 0; i < v.len; i++) {self.drop(t.elem, 'v.ptr[i]')};"
            return sig + ';', f"{sig} {{ {body} }}"

        def each(fields, at):
            return ' '.join(do(ft, f"{at}.{self.cid(f)}") + ';' for f, ft in fields if counted(ft))
        if is_view(t):
            body = "if (v.own) CB_INC(v.own->count);"
        elif isinstance(t, ArrT):
            body = f"for (size_t i = 0; i < {t.n}; i++) {do(t.elem, 'v.a[i]')};"
        elif isinstance(t, ResT):
            parts = [f"if ({c}) {do(x, 'v.' + f)};" for c, f, x in (('v.ok', 'val', t.val), ('!v.ok', 'err', t.err)) if counted(x)]
            body = ' '.join(parts)
        elif t.decl.kind == 'Struct':
            body = each(t.decl.rfields, 'v')
        else:
            body = ' '.join(f"if (v.tag == {self.tags[t.decl, vn]}) {{ {each(fs, f'v.as.{self.cid(vn)}')} }}"
                            for vn, fs in t.decl.rvariants if any(counted(ft) for _, ft in fs))
        sig = f"static {ct if what == 'keep' else 'void'} {name}({ct} v)"
        return sig + ';', f"{sig} {{ {body}{' return v;' if what == 'keep' else ''} }}"

    def gen_class(self, d):
        """(prototypes, definitions) of what the runtime has to know of a class."""
        k = self.decl_names[d]
        drops = ' '.join(self.drop(ft, f"CB_TAKE((({k}*)o)->{self.cid(f)})") + ';' for f, ft in d.rfields if counted(ft))
        protos, defs, end, fields, fns = [f"static const cb_class {k}__class;"], [], '0', '0', '0'
        ends = [c for c in d.line if c.end]              # its own destructor, and then those of its parents
        if ends:
            end = self.unique(k + '__ends')
            protos.append(f"static void {end}(cb_obj* o);")
            defs.append(f"static void {end}(cb_obj* o) {{ {' '.join(f'{self.decl_names[c.end]}(({self.decl_names[c]}*)o);' for c in ends)} }}")
        if drops:
            fields = self.unique(k + '__fields')
            protos.append(f"static void {fields}(cb_obj* o);")
            defs.append(f"static void {fields}(cb_obj* o) {{ {drops} }}")
        if d.slots:
            fns, n = self.unique(k + '__fns'), max(d.slots) + 1
            protos.append(f"static void* const {fns}[{n}];")
            versions = ', '.join(self.virtual(d.slots.get(i), self.program.roots[i], protos, defs) for i in range(n))
            defs.append(f"static void* const {fns}[{n}] = {{{versions}}};")
        kinds = self.unique(k + '__kinds')
        defs.append(f"static const cb_class* const {kinds}[] = {{{', '.join(f'&{self.decl_names[c]}__class' for c in d.kinds)}, 0}};")
        return protos, defs + [f'static const cb_class {k}__class = {{"{d.name}", {self.class_ids[d]}, {end}, {fields}, {kinds}, {fns}}};']

    def virtual(self, f, root, protos, defs):
        """A version of a virtual function, with the parameters that the first one has."""
        if not f or not f.body:
            return '0'
        name = self.decl_names[f]
        if f is not root:
            if (f, root) not in self.versions:
                v = self.versions[f, root] = self.unique(name + '__v')
                types = [self.cname(t) for _, t in root.rparams]
                args = [f"({self.cname(f.rparams[0][1])})a0"] + [f"a{i}" for i in range(1, len(types))]
                head = f"static {self.cname(f.rret)} {v}({', '.join(f'{t} a{i}' for i, t in enumerate(types))})"
                protos.append(head + ';')
                defs.append(f"{head} {{ {'return ' if f.rret != VOID else ''}{name}({', '.join(args)}); }}")
            name = self.versions[f, root]
        return f"(void*){name}"

    # ---- names ----
    def name_items(self):
        items = [(m, it) for m in self.program.modules.values() for it in m.items]
        for m, it in items:
            if it.kind == 'Import' or (it.kind == 'Fn' and it.recv):
                continue
            if it.kind != 'Extern':
                self.decl_names[it] = self.unique(f'{m.name}__{plain_name(it.name)}')
            else:      # without a header, cbc declares it, under a name no header can clash with
                self.decl_names[it] = it.name if it.header else self.unique(f'cbx_{it.name}')
        for m, it in items:
            if it.kind == 'Enum':
                for vname, _ in it.rvariants:
                    self.tags[it, vname] = self.unique(f'{self.decl_names[it]}__{vname}')
        for m, it in items:
            if it.kind == 'Fn' and it.recv:
                self.decl_names[it] = self.unique(f"{m.name}__{plain_name(it.recv)}__{'end' if it.name == '~' else plain_name(it.name.replace('.', '__'))}")

    def mangle(self, t):
        t = bare(t)
        if isinstance(t, Prim):
            return t.name
        if isinstance(t, PtrT):
            return 'ptr_' + self.mangle(t.elem)
        if isinstance(t, OptT):
            return 'opt_' + self.mangle(t.elem)
        if isinstance(t, NamedT):
            return self.decl_names[t.decl]
        if isinstance(t, SliceT):
            return 'slice_' + self.mangle(t.elem)
        if isinstance(t, ArrT):
            return f'arr{t.n}_' + self.mangle(t.elem)
        if isinstance(t, FnT):
            return '_'.join(['fn'] + [self.mangle(p) for p in t.params] + ['to', self.mangle(t.ret)])
        return f'res_{self.mangle(t.val)}_or_{self.mangle(t.err)}'

    def cname(self, t):
        t = bare(t)                                 # `const` is for the checker: there is one type for both
        if isinstance(t, Prim):
            return CPRIM[t.name]
        if isinstance(t, PtrT):
            return self.cname(t.elem) + '*'
        if isinstance(t, OptT):
            return self.cname(t.elem)
        if isinstance(t, NamedT):
            return self.decl_names[t.decl] + ('*' if is_class(t) else '')
        n = self.type_names.get(t)
        if n is None:
            for part in ((t.val, t.err) if isinstance(t, ResT) else (*t.params, t.ret) if isinstance(t, FnT) else (t.elem,)):
                self.cname(part)
            n = self.type_names[t] = self.unique('cb_' + self.mangle(t))
            (self.fn_types if isinstance(t, FnT) else self.composites)[n] = t
        return n

    def declare(self, local):
        """The C name of a new local."""
        base = self.cid(local.name)
        cn, k = base, 1
        while cn in self.used_names:
            k += 1
            cn = f"{base}_{k}"
        self.used_names.add(cn)
        self.local_names[local] = cn
        if has_array(local.ty):
            self.frame += rough_size(local.ty)
        return cn

    # ---- items ----
    def extern(self, d):
        if d.header:
            if d.header not in self.headers:
                self.headers.append(d.header)
            return
        ps = ', '.join(self.cname(t) for _, t in d.rparams) or 'void'
        self.extern_protos.append(f'{self.cname(d.rret)} {self.decl_names[d]}({ps}) __asm__(CB_SYMBOL("{d.name}"));')

    def global_var(self, d):
        self.const_ctx = True
        code = self.ex(d.value).code
        self.const_ctx = False
        self.globals_c.append(f"static {self.decl(d.rty, self.decl_names[d], not d.const)} = {code};")

    # ========================================================================
    # Expressions
    # ========================================================================
    def ex(self, e):
        v = getattr(self, 'ex_' + type(e).__name__)(e)
        self.clock += 1
        v.at = self.clock
        return v

    def ex_IntLit(self, e):
        return Code(int_lit(e.value, e.ty), e.ty, PURE)

    def ex_FloatLit(self, e):
        if re.fullmatch('-?[0-9]+', e.text):
            return Code(f"{e.text}.0" + ('f' if e.ty == F32 else ''), e.ty, PURE)
        return Code(f"((float){e.text})" if e.ty == F32 else e.text, e.ty, PURE)

    def ex_BoolLit(self, e):
        return Code('true' if e.value else 'false', BOOL, PURE)

    def ex_StrLit(self, e):
        body = f"(const uint8_t*){c_string(e.data)}, {len(e.data)}, NULL"
        v = Code(f"{{{body}}}" if self.const_ctx else f"((cb_str){{{body}}})", STR, PURE, owned=True)
        v.empty = True
        return v

    def ex_TextPtr(self, e):
        # The text can be written to, and C's own string literals can't be, so this is an array.
        t = self.text_names.get(e)
        if t is None:
            t = self.text_names[e] = self.tmp('c')
            ctype, text = ('uint16_t', c_wstring(e.data.decode('utf-8'))) if e.wide else ('uint8_t', c_string(e.data))
            self.literals_c.append(f"static {ctype} {t}[] = {text};")
        return Code(t, e.ty, PURE, nonnull=True)

    def ex_Zero(self, e):
        if self.const_ctx:
            return Code('0.0' if is_float(e.ty) else '0' if isinstance(e.ty, (PtrT, FnT, OptT)) else '{0}', e.ty, PURE)
        return Code(f"(({self.cname(e.ty)}){{0}})", e.ty, PURE, owned=True)

    def ex_Null(self, e):
        return Code('0', e.ty, PURE, owned=True)

    def ex_Known(self, e):
        v = self.ex(e.value)
        return Code(v.code, e.ty, v.fx, nonnull=True, owned=v.owned)

    def ex_LocalRef(self, e):
        loc = e.local
        return Code(self.local_names[loc], e.ty, READS if loc.mut or has_array(loc.ty) else PURE, PURE)

    def ex_GlobalRef(self, e):
        d = e.decl
        return Code(self.decl_names[d], e.ty, PURE if d.const and not has_array(d.rty) else READS, PURE)

    def ex_Deref(self, e):
        v = self.ex(e.ptr)
        if v.nonnull:
            return Code(f"(*{v.code})", e.ty, max(v.fx, READS), v.fx)
        # NULLCHECK is for checks that say exactly the same thing; on another line the message differs
        return Code(f"(*cb_nn({v.code}, {self.loc(e.pos)}))", e.ty,
                    max(v.fx, NULLCHECK if e.pos[1] == self.stmt_line else TRAPS))

    def ex_ObjField(self, e):
        v = self.look(e.obj)
        if self.is_self(e.obj):
            return Code(f"{v.code}->{self.cid(e.name)}", e.ty, READS, PURE)
        return Code(f'cb_at({v.code}, "{e.obj.ty.decl.name}", {self.loc(e.pos)})->{self.cid(e.name)}', e.ty, max(v.fx, TRAPS))

    def ex_Answer(self, e):
        """The field that answers in this object's class; or, of a class type, the object, once it is known that it may be changed."""
        check, me, what = is_class(e.ty), self.is_self(e.obj), c_string(e.what.encode())
        v = self.ex(e.obj) if check else self.look(e.obj)
        offs = tuple('0' if n is None else '1' if check else f"offsetof({self.decl_names[c]}, {self.cid(n)})" for c, n in e.table)
        key = tuple(zip([self.class_ids[c] for c, _ in e.table], offs))
        name = self.tables.get(key)
        if name is None:
            name = self.tables[key] = self.tmp('answers')
        o = self.tmp('o')
        there = f"{self.cname(e.obj.ty)} {o} = {v.code};" + ('' if me else f' (void)cb_at({o}, "{e.obj.ty.decl.name}", {self.loc(e.pos)});')
        find = f"cb_answer((cb_obj*){o}, {name}, {what}, {self.loc(e.pos)})"
        fx = v.fx if me and '0' not in offs else max(v.fx, TRAPS)
        if check:
            return Code(f"({{ {there} (void){find}; {o}; }})", e.ty, fx, owned=v.owned)
        return Code(f"({{ {there} ({self.cname(e.ty)}){find}; }})", e.ty, fx, nonnull=True)

    def ex_New(self, e):
        d, vals = e.decl, [self.ex(v) for _, v in e.values]

        def build(codes):
            o, k = self.tmp('o'), self.decl_names[d]
            sets = ''.join(f"{o}->{self.cid(f)} = {c}; " for (f, _), c in zip(e.values, codes))
            return f"({{ {k}* {o} = ({k}*)cb_new(sizeof({k}), &{k}__class, {self.loc(e.pos)}); {sets}{o}; }})"
        return Code(self.operands(vals, build, own=True), e.ty, max([v.fx for v in vals] + [TRAPS]), owned=True)

    def ex_Field(self, e):
        v = self.look(e.base)
        return Code(f"{v.code}.{self.cid(e.name)}", e.ty, v.fx, v.pfx)

    def ex_Len(self, e):
        v = self.borrow(self.ex(e.base))
        if not isinstance(v.ty, ArrT):
            return Code(f"{v.code}.len", USIZE, v.fx)
        code = int_lit(v.ty.n, USIZE)
        if v.pfx > READS:      # the length is known, but the value still has to be evaluated
            return Code(f"({{ (void){v.code}; {code}; }})", USIZE, v.pfx)
        return Code(code, USIZE, PURE)

    def ex_SlicePtr(self, e):
        v = self.look(e.base)
        return Code(f"{v.code}.ptr", e.ty, v.fx)

    def ex_AddrOf(self, e):
        v = self.ex(e.place)
        return Code(f"(({self.cname(e.ty)})&{v.code})" if e.ty.ro else f"(&{v.code})", e.ty, v.pfx, nonnull=True)

    def ex_EnumLit(self, e):
        d, vals = e.decl, [self.ex(v) for v in e.values]

        def build(codes):
            payload = f", .as.{self.cid(e.variant)} = {{{', '.join(codes)}}}" if codes else ""
            body = f"{{.tag = {self.tags[d, e.variant]}{payload}}}"
            return body if self.const_ctx else f"(({self.decl_names[d]}){body})"
        return Code(self.operands(vals, build, own=True), e.ty, max([v.fx for v in vals], default=PURE), owned=True)

    def ex_StructLit(self, e):
        d, vals = e.decl, [self.ex(v) for _, v in e.values]

        def build(codes):
            # evaluated in the order written, stored in declaration order
            code = dict(zip([f for f, _ in e.values], codes))
            inits = ', '.join(f".{self.cid(f)} = {code[f]}" for f, _ in d.rfields) or '0'
            return f"{{{inits}}}" if self.const_ctx else f"(({self.decl_names[d]}){{{inits}}})"
        return Code(self.operands(vals, build, own=True), e.ty, max([v.fx for v in vals], default=PURE), owned=True)

    def ex_ArrayLit(self, e):
        vals = [self.ex(v) for v in e.values]

        def build(codes):
            inner = '{{' + ', '.join(codes) + '}}'
            return inner if self.const_ctx else f"(({self.cname(e.ty)}){inner})"
        return Code(self.operands(vals, build, own=True), e.ty, max(v.fx for v in vals), owned=True)

    def ex_FnRef(self, e):
        f = e.fn
        name = self.taken.get(f)
        if name is None:
            name = self.taken[f] = self.decl_names[f] if f.kind == 'Fn' else self.thunk(f)
        return Code(name, e.ty, PURE, nonnull=True)

    def thunk(self, f):
        """A function of ours that calls a C function: that one can be a macro, and have other pointer types."""
        name = self.unique(f'cbt_{f.name}')
        params = [f'{self.cname(t)} a{i}' for i, (_, t) in enumerate(f.rparams)]
        call = self.call_code(f, [f'a{i}' for i in range(len(params))], f.pos)
        head = f"static {self.cname(f.rret)} {name}({', '.join(params) or 'void'})"
        drops = ' '.join(self.drop(t, f'a{i}') + ';' for i, (_, t) in enumerate(f.rparams) if counted(t))      # C doesn't
        if drops:
            body = f"{call}; {drops}" if f.rret == VOID else f"{self.cname(f.rret)} r = {call}; {drops} return r;"
        else:
            body = f"{'return ' if f.rret != VOID else ''}{call};"
        self.thunks.append((head + ';', f"{head} {{ {body} }}"))
        return name

    def ex_SizeOf(self, e):
        return Code(f"sizeof({self.cname(e.of)})", USIZE, PURE)

    def ex_Unary(self, e):
        v = self.ex(e.value)
        if e.op == '~':
            return Code(f"(({self.cname(e.ty)})~{v.code})", e.ty, v.fx)
        if e.op == '-' and is_int(e.ty):
            return Code(f"cb_sub_{e.ty.name}(0, {v.code}, {self.loc(e.pos)})", e.ty, max(v.fx, TRAPS))
        return Code(f"({e.op}{v.code})", e.ty, v.fx)

    def ex_Logic(self, e):
        l, r = self.ex(e.left), self.ex(e.right)
        return Code(f"({l.code} {e.op} {r.code})", BOOL, max(l.fx, r.fx))

    def ex_Binary(self, e):
        return self.binary(e, self.look(e.left), self.look(e.right))

    def binary(self, e, l, r):
        op, t, own = e.op, l.ty, PURE
        if op in ('<<', '>>'):
            form, own = f"cb_{'shl' if op == '<<' else 'shr'}_{t.name}({{l}}, {{r}}, {self.loc(e.pos)})", TRAPS
            if isinstance(e.right, IntLit):
                r.code = str(e.right.value)
        elif t == STR:
            form = f"({'!' if op == '!=' else ''}cb_str_eq({{l}}, {{r}}))"
        elif is_ref(t):
            form = '(' + ('' if op == '==' else '!') + 'cb_same((cb_obj*)({l}), (cb_obj*)({r})))'
        elif isinstance(t, NamedT):
            form = '({l}.tag ' + op + ' {r}.tag)'
        elif not is_int(t) or e.ty == BOOL:
            form = '({l} ' + op + ' {r})'
        elif op in ('&', '|', '^'):
            form = f"(({self.cname(t)})({{l}} {op} {{r}}))"
        elif op in ('+%', '-%', '*%'):
            form = f"(({self.cname(t)})((uint64_t)({{l}}) {op[0]} (uint64_t)({{r}})))"
        else:
            name = {'+': 'add', '-': 'sub', '*': 'mul', '/': 'div', '%': 'rem'}[op]
            form, own = f"cb_{name}_{t.name}({{l}}, {{r}}, {self.loc(e.pos)})", TRAPS
        code = self.operands([l, r], lambda c: form.format(l=c[0], r=c[1]))
        return Code(code, e.ty, max(l.fx, r.fx, own))

    def ex_Widen(self, e):
        v = self.ex(e.value)      # C converts it the same way by itself, except for objects
        if is_ref(e.ty) and self.cname(v.ty) != self.cname(e.ty):
            return Code(f"(({self.cname(e.ty)})({v.code}))", e.ty, v.fx, owned=v.owned)
        return Code(v.code, e.ty, v.fx, owned=v.owned)

    def ex_Cast(self, e):
        v = self.ex(e.value)
        c = self.cast(e, v)
        return Code(c.code, e.ty, c.fx, nonnull=c.nonnull, owned=v.owned)

    def cast(self, e, v):
        f, to, ct = v.ty, e.ty, self.cname(e.ty)
        literal = isinstance(e.value, (IntLit, FloatLit))
        if f == to and not literal:
            return Code(v.code, to, v.fx, nonnull=v.nonnull)
        if isinstance(f, OptT) and isinstance(to, (PtrT, FnT)):           # this is where it has to be there
            there = f"cb_n{'n' if isinstance(to, PtrT) else 'f'}({v.code}, {self.loc(e.pos)})"
            v = Code(there, f.elem, max(v.fx, TRAPS), nonnull=True)
            f = f.elem
            if f == to:
                return v
        f, to = (t.elem if isinstance(t, OptT) else t for t in (f, to))
        if is_float(f) and is_int(to):
            return Code(f"cb_ftoi_{to.name}((double)({v.code}), {self.loc(e.pos)})", to, max(v.fx, TRAPS))
        if isinstance(f, PtrT) and isinstance(to, PtrT):
            return Code(f"(({ct})({v.code}))", to, v.fx, nonnull=v.nonnull)
        if isinstance(to, PtrT) and literal:
            return Code(f"(({ct})(uintptr_t){v.code})", to, PURE)
        if isinstance(f, PtrT) or isinstance(to, PtrT):
            return Code(f"(({ct})(uintptr_t)({v.code}))", to, v.fx)
        if isinstance(f, NamedT):
            return Code(f"(({ct})({v.code}).tag)", to, v.fx)
        return Code(f"(({ct})({v.code}))", to, v.fx)

    def ex_AsObject(self, e):
        v, ct, cls = self.look(e.value), self.cname(e.ty), f"&{self.decl_names[e.decl]}__class"
        if is_ref(v.ty):
            return Code(f"(({ct})cb_keep(cb_as((cb_obj*)({v.code}), {cls})))", e.ty, max(v.fx, READS), owned=True)
        self.tickets = True
        return Code(f"(({ct})cb_redeem({v.code}, {cls}, {int(e.ty.elem.ro)}))", e.ty, max(v.fx, READS), owned=True)

    def ex_Ticket(self, e):
        self.tickets = True
        v = self.look(e.obj)
        code = f"(cb_obj*)({v.code})"
        if isinstance(v.ty, OptT):                # there, what has ended is nullptr
            code = f"cb_live({code})"
        return Code(f"cb_ticket({code}, {int(read_only(v.ty))}, {int(e.pin)}, {self.loc(e.pos)})", e.ty, max(v.fx, TRAPS), nonnull=not isinstance(v.ty, OptT))

    def ex_Unpin(self, e):
        self.tickets = True
        return Code(f"cb_unpin({self.ex(e.ticket).code}, {self.loc(e.pos)})", VOID, EFFECTS)

    @staticmethod
    def is_simple(e):
        """A name, or fields of one: cheap to write twice."""
        return type(e).__name__ in ('LocalRef', 'GlobalRef') or (type(e).__name__ == 'Field' and Writer.is_simple(e.base))

    def ex_Index(self, e):
        b, i = self.look(e.base), self.ex(e.index)
        t, L = b.ty, self.loc(e.pos)
        if isinstance(t, ArrT):
            own = PURE if isinstance(e.index, IntLit) else TRAPS
            fx, pfx = max(b.fx, i.fx, own), max(b.pfx, i.fx, own)
            if not self.conflict(b.pfx, i.fx):
                return Code(f"{b.code}.a[cb_idx({i.code}, {t.n}, {L})]", e.ty, fx, pfx)
            a, at = self.tmp('a'), self.cname(t)
            if e.base.lv:
                return Code(f"(*({{ {at}* {a} = ({at}*)&{b.code}; &{a}->a[cb_idx({i.code}, {t.n}, {L})]; }}))",
                            e.ty, fx, pfx)
            return Code(f"({{ {at} {a} = {b.code}; {a}.a[cb_idx({i.code}, {t.n}, {L})]; }})", e.ty, fx)
        fx = max(b.fx, i.fx, TRAPS)
        # The pointer and the length must come from the same slice value, so the short form is only for
        # an index that can't change the slice, and a slice that is cheap to name twice.
        def at(s):
            return f"cb_idx({i.code}, {s}.len, {L})" if t == STR else f"cb_sidx({i.code}, {s}.len, {s}.own, {L})"
        if b.plain and self.is_simple(e.base) and b.fx <= READS and not self.conflict(b.fx, i.fx):
            return Code(f"{b.code}.ptr[{at(b.code)}]", e.ty, fx)
        s = self.tmp('s')
        return Code(f"(*({{ {self.cname(t)} {s} = {b.code}; &{s}.ptr[{at(s)}]; }}))", e.ty, fx)

    def ex_SliceOf(self, e):
        b = self.look(e.base)
        t, L = b.ty, self.loc(e.pos)
        lo = self.ex(e.lo) if e.lo else Code('0', USIZE, PURE)
        hi = self.ex(e.hi) if e.hi else None
        lo_t, hi_t = self.tmp('lo'), self.tmp('hi')
        fx = max(b.fx, lo.fx, hi.fx if hi else PURE, TRAPS)
        if isinstance(t, ArrT):
            sc, ac, a = self.cname(e.ty), self.cname(t), self.tmp('a')
            return Code(f"({{ {ac}* {a} = ({ac}*)&{b.code}; size_t {lo_t} = {lo.code}, {hi_t} = {hi.code if hi else t.n}; "
                        f"cb_range({lo_t}, {hi_t}, {t.n}, {L}); ({sc}){{{a}->a + {lo_t}, {hi_t} - {lo_t}, NULL}}; }})", e.ty, fx)
        sc, s = self.cname(t), self.tmp('s')
        return Code(f"({{ {sc} {s} = {b.code}; size_t {lo_t} = {lo.code}, {hi_t} = {hi.code if hi else s + '.len'}; "
                    f"cb_range({lo_t}, {hi_t}, {s}.len, {L}); ({sc}){{{s}.ptr + {lo_t}, {hi_t} - {lo_t}, {s}.own}}; }})", e.ty, fx)

    def ex_Try(self, e):
        v, fr = self.ex(e.value), self.cur_fn.rret
        t = self.tmp('r')
        defers = HELD + ' '.join(line.strip() for d in reversed(self.all_defers()) for line in d)
        val = f"{t}.val" if e.ty != VOID else "(void)0"
        return Code(f"({{ {self.cname(v.ty)} {t} = {self.own(v)}; if (!{t}.ok) {{ {defers + ' ' if defers else ''}"
                    f"return ({self.cname(fr)}){{.ok = false, .err = {t}.err}}; }} {val}; }})", e.ty, EFFECTS, owned=True)

    def ex_Catch(self, e):
        v, fb = self.ex(e.value), self.ex(e.fallback)
        t = self.tmp('r')
        if counted(v.ty):
            r = self.tmp('f')
            err = self.drop(v.ty.err, f"{t}.err") + '; ' if counted(v.ty.err) else ''
            return Code(f"({{ {self.cname(v.ty)} {t} = {self.own(v)}; {self.cname(e.ty)} {r}; if ({t}.ok) {r} = {t}.val; "
                        f"else {{ {err}{r} = {self.own(fb)}; }} {r}; }})", e.ty, EFFECTS, owned=True)
        return Code(f"({{ {self.cname(v.ty)} {t} = {v.code}; {t}.ok ? {t}.val : {fb.code}; }})", e.ty, EFFECTS)

    def ex_Call(self, e):
        f, vals = e.fn, [self.ex(a) for a in e.args]
        if f.kind == 'Fn':
            self.calls.setdefault(self.cur_fn, set()).add(f)
        if f.kind == 'Fn' and f.self_kind and is_class(vals[0].ty) and not self.is_self(e.args[0]):

            def build(codes):           # an object that has ended can't start anything new
                codes[0] = f'cb_at({codes[0]}, "{vals[0].ty.decl.name}", {self.loc(e.pos)})'
                return self.call_code(f, codes, e.pos)
            return Code(self.operands(vals, build, TRAPS, own=True), e.ty, EFFECTS, owned=True)
        return Code(self.operands(vals, lambda codes: self.call_code(f, codes, e.pos), own=f.kind == 'Fn'), e.ty, EFFECTS, owned=True)

    def ex_CallVirtual(self, e):
        f, vals, me = e.fn, [self.ex(a) for a in e.args], self.is_self(e.args[0])
        for h in f.mod.scope[f.recv].heirs:
            if h.slots[f.slot] and h.slots[f.slot].body:
                self.calls.setdefault(self.cur_fn, set()).add(h.slots[f.slot])
        root = f.root
        types = ', '.join(self.cname(t) for _, t in root.rparams)

        def build(codes):
            o = self.tmp('o')
            if not me:
                codes[0] = f'cb_at({codes[0]}, "{f.recv}", {self.loc(e.pos)})'
            return (f"({{ {self.cname(root.rparams[0][1])} {o} = ({self.cname(root.rparams[0][1])})({codes[0]}); "
                    f"(({self.cname(f.rret)} (*)({types}))(void*)((cb_obj*){o})->cls->fns[{f.slot}])({', '.join([o] + codes[1:])}); }})")
        return Code(self.operands(vals, build, TRAPS, own=True), e.ty, EFFECTS, owned=True)

    def is_self(self, e):
        while isinstance(e, Widen) or (isinstance(e, Answer) and is_class(e.ty)):
            e = e.value if isinstance(e, Widen) else e.obj
        return isinstance(e, LocalRef) and e.local is self.self_local and e.local is not None

    def call_code(self, f, codes, pos):
        if f.kind == 'Extern':
            # C♭ has checked these against the extern declaration; C gets a void* so that
            # *u8 meets char* and *u16 meets wchar_t* without warnings.
            codes = [f"(void*)({c})" if isinstance(t, (PtrT, FnT, OptT)) else c for c, (_, t) in zip(codes, f.rparams)]
        code = f"{self.decl_names[f]}({', '.join(codes)})"
        if f.kind == 'Extern' and isinstance(f.rret, (PtrT, FnT, OptT)):
            code = f"(({self.cname(f.rret)})(void*){code})"
        return code

    def ex_CallValue(self, e):
        vals = [self.ex(e.callee)] + [self.ex(a) for a in e.args]
        self.indirect.add(self.cur_fn)

        def build(codes):
            return f"{codes[0] if vals[0].nonnull else f'cb_nf({codes[0]}, {self.loc(e.pos)})'}({', '.join(codes[1:])})"
        return Code(self.operands(vals, build, PURE if vals[0].nonnull else TRAPS, own=True), e.ty, EFFECTS, owned=True)

    # ---- builtins ----
    def format_parts(self, parts):
        """Statements that evaluate every value, left to right, and statements that then print."""
        temps, prints = [], []
        for part in parts:
            if isinstance(part, bytes):
                prints.append(f"cb_w({c_string(part)}, {len(part)});")
                continue
            v, spec = self.ex(part[0]), part[1]
            if counted(v.ty):
                tv = self.park(v)
                temps.append(f"{tv} = {self.own(v)};")
            else:
                tv = self.tmp('v')
                temps.append(f"{self.cname(v.ty)} {tv} = {v.code};")
            if spec == '':
                call = f"{self.printer(v.ty)}({tv})"
            elif spec == 'c':
                call = f"cb_pc((uint32_t)({tv}))"
            elif spec == 's':
                at, n = (f"{tv}.ptr", f"{tv}.len") if isinstance(v.ty, SliceT) else (f"{tv}.a", v.ty.n)
                call = (f"if ({tv}.len) (void)cb_sidx(0, 1, {tv}.own, {self.loc(part[0].pos)}); " if isinstance(v.ty, SliceT) else '') + f"cb_w((const char*){at}, {n})"
            elif spec == 'x':
                call = f"cb_px((uint64_t)(uint{INT_INFO[v.ty.name][1]}_t)({tv}))"
            else:
                call = f"cb_pf((double)({tv}), {int(spec[1:])})"
            prints.append(call + ';')
        return temps, prints

    def ex_Print(self, e):
        temps, prints = self.format_parts(e.parts)
        return Code('({ ' + ' '.join(temps + prints) + ' (void)0; })', VOID, EFFECTS)

    def ex_Format(self, e):
        temps, prints = self.format_parts(e.parts)
        b = self.tmp('b')
        return Code(f"({{ {' '.join(temps)} cb_buf {b} = cb_take_spare(); cb_to = &{b}; {' '.join(prints)} cb_to = NULL; cb_text(&{b}, {self.loc(e.pos)}); }})", STR, EFFECTS, owned=True)

    def ex_Panic(self, e):
        temps, prints = self.format_parts(e.parts)
        begin = f"cb_panic_begin({self.loc(e.pos)});"
        return Code('({ ' + ' '.join(temps + [begin] + prints) + ' cb_panic_end(); })', VOID, EFFECTS)

    def ex_PanicStr(self, e):
        return Code(f"cb_panic_str({self.ex(e.message).code}, {self.loc(e.pos)})", VOID, EFFECTS)

    def ex_Assert(self, e):
        text = c_string(('assertion failed: ' + e.text).encode())
        return Code(f"cb_assert({self.ex(e.cond).code}, {text}, {self.loc(e.pos)})", VOID, EFFECTS)

    def ex_Alloc(self, e):
        n = self.ex(e.count)
        ct, k, o = self.cname(e.elem), self.tmp('n'), self.tmp('o')
        if not e.managed:
            return Code(f"({{ size_t {k} = {n.code}; ({self.cname(e.ty)}){{({ct}*)cb_alloc(sizeof({ct}), {k}, "
                        f"{self.loc(e.pos)}), {k}, NULL}}; }})", e.ty, EFFECTS, owned=True)
        cls = self.helper('memory', e.elem) if counted(e.elem) else 'cb_plain'
        return Code(f"({{ size_t {k} = {n.code}; cb_obj* {o} = cb_mem_new(sizeof({ct}), {k}, &{cls}, {self.loc(e.pos)}); "
                    f"({self.cname(e.ty)}){{({ct}*)CB_DATA({o}), {k}, {o}}}; }})", e.ty, EFFECTS, owned=True)

    def ex_Malloc(self, e):
        return Code(f"cb_alloc(1, {self.ex(e.count).code}, {self.loc(e.pos)})", e.ty, EFFECTS, nonnull=True)

    def ex_Free(self, e):
        if not isinstance(e.slice.ty, SliceT):
            self.raw_free = True
            return Code(f"cb_free_raw({self.ex(e.slice).code}, {self.loc(e.pos)})", VOID, EFFECTS)
        v, s = self.look(e.slice), self.tmp('s')
        drops = f"{self.helper('drop_all', v.ty)}({s}); " if counted(v.ty.elem) else ''
        return Code(f"({{ {self.cname(v.ty)} {s} = {v.code}; if ({s}.own) cb_mem_end({s}.own, {s}.ptr, {self.loc(e.pos)}); "
                    f"else {{ {drops}cb_free({s}.ptr); }} }})", VOID, EFFECTS)

    def ex_End(self, e):
        return Code(f"cb_end((cb_obj*)({self.look(e.obj).code}))", VOID, EFFECTS)

    # ---- printers, generated per type ----
    def printer(self, t, nested=False):
        t = bare(t)
        if isinstance(t, Prim):
            if t == STR:
                return 'cb_p_strq' if nested else 'cb_p_str'
            return f"cb_p_{t.name}"
        if is_ref(t):      # inside another value, an object is only named
            t = t.elem if isinstance(t, OptT) else t
            name = self.helpers.get(('name' if nested else 'print', t))
            if name is None:
                name = self.helpers['name' if nested else 'print', t] = self.unique(f"cb_{'name' if nested else 'print'}_{self.mangle(t)}")
            return name
        if isinstance(t, OptT):
            return 'cb_p_opt' + ('ptr' if isinstance(t.elem, PtrT) else 'fn')
        if isinstance(t, PtrT):
            return 'cb_p_ptr'
        if isinstance(t, FnT):
            return 'cb_p_fn'
        name = self.printer_names.get(t)
        if name is None:
            name = self.printer_names[t] = self.unique(f"cb_print_{self.mangle(t)}")
            self.printers[name] = t
            self.cname(t)
        return name

    def gen_object_printer(self, what, t):
        d, name = t.decl, self.helpers[what, t]

        def lit(x):
            return f"cb_w({c_string(x.encode())}, {len(x.encode())});"
        if what == 'print' and len(d.heirs) > 1:           # as what it really is
            for h in d.heirs:
                self.helpers.setdefault(('exact', NamedT(h)), self.unique(f"cb_exact_{self.mangle(NamedT(h))}"))
            tests = ' '.join(f"if (c == &{self.decl_names[h]}__class) {{ {self.helpers['exact', NamedT(h)]}(({self.decl_names[h]}*)v); return; }}"
                             for h in d.heirs)
            sig = f"static void {name}({self.cname(t)} v)"
            return sig + ';', f"{sig} {{ if (!cb_live((cb_obj*)v)) {{ {lit('nullptr')} return; }} const cb_class* c = ((cb_obj*)v)->cls; {tests} }}"
        inside = ' '.join(lit((', ' if i else '') + f + ': ') + f" {self.printer(ft, True)}(v->{self.cid(f)});" for i, (f, ft) in enumerate(d.rfields))
        body = 'cb_w(((cb_obj*)v)->cls->name, strlen(((cb_obj*)v)->cls->name));' if what == 'name' else f"{lit(d.name + '{')} {inside} {lit('}')}"
        sig = f"static void {name}({self.cname(t)} v)"
        return sig + ';', f"{sig} {{ if (cb_live((cb_obj*)v)) {{ {body} }} else {lit('nullptr')} }}"

    def gen_printer(self, name, t):
        ct = self.cname(t)
        body = []

        def w(s):
            body.append('    ' + s)

        def lit(s):
            b = s.encode()
            return f"cb_w({c_string(b)}, {len(b)});"
        if isinstance(t, NamedT) and t.decl.kind == 'Struct':
            d = t.decl
            w(lit(d.name + '{'))
            for i, (fname, ft) in enumerate(d.rfields):
                w(lit((', ' if i else '') + fname + ': '))
                w(f"{self.printer(ft, True)}(v.{self.cid(fname)});")
            w(lit('}'))
        elif isinstance(t, NamedT):
            d = t.decl
            w("switch (v.tag) {")
            for vname, fs in d.rvariants:
                w(f"case {self.tags[d, vname]}:")
                w("    " + lit(f"{d.name}.{vname}" + ('(' if fs else '')))
                for i, (fname, ft) in enumerate(fs):
                    if i:
                        w("    " + lit(', '))
                    w(f"    {self.printer(ft, True)}(v.as.{self.cid(vname)}.{self.cid(fname)});")
                if fs:
                    w("    " + lit(')'))
                w("    break;")
            w("}")
        elif isinstance(t, (SliceT, ArrT)):
            ptr, n = ('v.ptr', 'v.len') if isinstance(t, SliceT) else ('v.a', str(t.n))
            if isinstance(t, SliceT):
                w(f"if (v.own && cb_ended(v.own)) {{ {lit('nullptr')} return; }}")
            w(lit('['))
            w(f"for (size_t i = 0; i < {n}; i++) {{ if (i) {lit(', ')} {self.printer(t.elem, True)}({ptr}[i]); }}")
            w(lit(']'))
        else:
            okv = f"{self.printer(t.val, True)}(v.val); " if t.val != VOID else ""
            w(f"if (v.ok) {{ {lit('ok(')} {okv}{lit(')')} }}")
            w(f"else {{ {lit('err(')} {self.printer(t.err, True)}(v.err); {lit(')')} }}")
        sig = f"static void {name}({ct} v)"
        return sig + ';', sig + '\n{\n' + '\n'.join(body) + '\n}'

    # ========================================================================
    # Statements
    # ========================================================================
    def stmt(self, s):
        self.stmt_line = s.pos[1]
        getattr(self, 'st_' + type(s).__name__)(s)

    def all_defers(self, depth=0):
        return [d for sc in self.defers[depth:] for d in sc]

    def emit_defers(self, ds):
        for d in reversed(ds):
            for line in d:
                self.emit(line)

    def block(self, b, pre=()):
        """pre: what the block's first locals start as: [(Local or None, C code)]"""
        self.emit('{')
        self.ind += 1
        self.defers.append([])
        for loc, code in pre:
            if loc:
                if counted(loc.ty):
                    code = self.keep(loc.ty, code)
                name = self.declare(loc)
                self.emit(f"{self.decl(loc.ty, name, loc.mut)} = {code};")
                self.drop_later(loc.ty, name)
        for st in b.stmts:
            self.stmt(st)
        if b.falls:
            self.emit_defers(self.defers[-1])
        self.defers.pop()
        self.ind -= 1
        self.emit('}')

    st_Block = block

    def drop_later(self, ty, name):
        """When the scope ends, or is left, in turn with its `defer`s."""
        if counted(ty):
            self.defers[-1].append([self.drop(ty, name) + ';'])

    def st_Let(self, s):
        code = self.full(s.init, own=True)
        if s.local:
            name = self.declare(s.local)
            self.emit(f"{self.decl(s.local.ty, name, s.local.mut)} = {code};")
            self.drop_later(s.local.ty, name)
        elif counted(s.init.ty):
            self.emit(self.drop(s.init.ty, code) + ';')
        else:
            self.emit(f"(void)({code});")

    def st_Assign(self, s):
        saved = self.begin(s.place, s.value)
        lhs, rhs = self.ex(s.place), self.ex(s.value.right if s.compound else s.value)
        # S-3: the place is found once, before the right side runs. Finding a plain variable does nothing.
        p = None
        if self.conflict(lhs.pfx, rhs.fx) or (s.compound and lhs.pfx > READS):
            p = self.tmp('p')
        place = f"(*{p})" if p else lhs.code
        code = self.binary(s.value, Code(place, lhs.ty, READS), rhs).code if s.compound else rhs.code
        if counted(lhs.ty):            # the new value first, and the old one let go last: it can hold the new one
            ct, p, new, old = self.cname(lhs.ty), self.tmp('p'), self.tmp('n'), self.tmp('o')
            line = (f"{ct}* {p} = &{lhs.code}; {ct} {new} = {self.own(rhs)}; {ct} {old} = *{p}; *{p} = {new}; "
                    f"{self.drop(lhs.ty, old)};")
        elif p:
            line = f"{self.cname(lhs.ty)}* {p} = &{lhs.code}; *{p} = {code};"
        else:
            line = f"{place} = {code};"
        decls, line, drops = self.wrap(self.end(saved), line)
        self.emit(f"{{ {decls}{line} {drops}}}" if decls or p else line)

    def st_ExprStmt(self, s):
        v, own = s.value, counted(s.value.ty)
        code = self.full(v, own=own)
        self.emit((self.drop(v.ty, code) if own else code) + ';')

    def st_Return(self, s):
        rc = self.cname(self.cur_fn.rret)
        code = self.full(s.value, own=True) if s.value else None
        if s.how == 'ok':
            code = f"({rc}){{.ok = true, .val = {code}}}" if code else f"({rc}){{.ok = true}}"
        elif s.how == 'err':
            code = f"({rc}){{.ok = false, .err = {code}}}"
        ds = self.all_defers()
        if not ds:
            self.emit(f"return {code};" if code else "return;")
            return
        r = self.tmp('ret') if code else None
        self.emit('{')
        self.ind += 1
        if code:
            self.emit(f"{rc} {r} = {code};")
        self.emit_defers(ds)
        self.emit(f"return {r};" if code else 'return;')
        self.ind -= 1
        self.emit('}')

    def st_If(self, s, chained=False):
        self.emit(f"{'else ' if chained else ''}if ({self.full(s.cond)})")
        self.block(s.then)
        if isinstance(s.els, If):
            self.st_If(s.els, chained=True)
        elif s.els:
            self.emit('else')
            self.block(s.els)

    def loop_body(self, body, pre=()):
        self.loops.append(len(self.defers))
        self.block(body, pre)
        self.loops.pop()

    def st_While(self, s):
        self.emit(f"while ({self.full(s.cond)})")
        self.loop_body(s.body)

    def st_Loop(self, s):
        if s.count is None:
            self.emit("for (;;)")
            self.loop_body(s.body)
            return
        n, ct = self.full(s.count), self.cname(s.count.ty)
        i, end = self.tmp('i'), self.tmp('end')
        self.emit(f"for ({ct} {i} = 0, {end} = {n}; {i} < {end}; {i}++)")
        self.loop_body(s.body, [(s.var, i)])

    def st_DoWhile(self, s):
        self.emit("do")
        self.loop_body(s.body)
        c = self.full(s.cond)
        self.emit(f"while ({'!' + c if s.until else c});")

    def st_ForRange(self, s):
        i = self.tmp('i')
        lo, hi = self.full(s.lo), self.full(s.hi)
        end = self.tmp('end')
        self.emit(f"for ({self.cname(s.lo.ty)} {i} = {lo}, {end} = {hi}; {i} < {end}; {i}++)")
        self.loop_body(s.body, [(s.var, i)])

    def st_ForEach(self, s):
        # What the sequence is found through stays for the whole loop, so its temporaries belong to the scope around it
        saved = self.begin()
        self.effects = True
        i, v, it = self.tmp('i'), self.ex(s.seq), self.tmp('it')
        held = self.end(saved)
        v.code = self.wrap(held, v.code)[1]
        t, ct = v.ty, self.cname(v.ty)
        self.emit('{')
        self.ind += 1
        self.defers.append([])
        for ty, n in held:
            self.emit(f"{self.cname(ty)} {n} = {{0}};")
            self.drop_later(ty, n)
        if not isinstance(t, ArrT):
            if not counted(t) or (isinstance(s.seq, LocalRef) and not s.seq.local.mut):      # that one holds its memory already
                self.emit(f"{ct} {it} = {v.code};")
            else:
                self.emit(f"{ct} {it} = {self.own(v)};")
                self.drop_later(t, it)
            n, get = f"{it}.len", f"{it}.ptr[{i}]" if t == STR else f"{it}.ptr[cb_sidx({i}, {it}.len, {it}.own, {self.loc(s.pos)})]"
        elif s.seq.lv:
            self.emit(f"{ct}* {it} = ({ct}*)&{v.code};")
            n, get = t.n, f"{it}->a[{i}]"
        else:
            self.emit(f"{ct} {it} = {self.own(v)};")
            self.drop_later(t, it)
            n, get = t.n, f"{it}.a[{i}]"
        self.emit(f"for (size_t {i} = 0; {i} < {n}; {i}++)")
        self.loop_body(s.body, [(s.index, i), (s.var, get)])
        self.close_scope()

    def close_scope(self):
        self.emit_defers(self.defers.pop())
        self.ind -= 1
        self.emit('}')

    def st_Break(self, s, word='break'):
        ds = self.all_defers(self.loops[-1])
        if not ds:
            self.emit(f"{word};")
            return
        self.emit('{')
        self.ind += 1
        self.emit_defers(ds)
        self.emit(f"{word};")
        self.ind -= 1
        self.emit('}')

    def st_Continue(self, s):
        self.st_Break(s, 'continue')

    def st_Defer(self, s):
        saved = (self.lines, self.ind)
        self.lines, self.ind = [], 0
        self.stmt(s.body)
        captured = self.lines
        self.lines, self.ind = saved
        self.defers[-1].append(captured)

    def st_Match(self, s):
        code, ty = self.full(s.subject, own=True), s.subject.ty
        m = self.tmp('m')
        self.emit('{')
        self.ind += 1
        self.defers.append([])
        self.emit(f"{self.cname(ty)} {m} = {code};")
        self.drop_later(ty, m)
        if s.on == 'class':
            o, m = m, self.tmp('k')
            self.emit(f"cb_obj* const {m} = cb_live((cb_obj*){o});")
            if is_class(ty):
                self.emit(f'(void)cb_at({o}, "{ty.decl.name}", {self.loc(s.pos)});')
        for k, arm in enumerate(s.arms):
            if arm.tests is not None:
                conds = ' || '.join(self.test(s.on, t, ty, m) for t in arm.tests)
                self.emit(f"{'else if' if k else 'if'} ({conds})")
            elif k:
                self.emit('else')
            self.block(arm.body, [(loc, self.content(s.on, arm, what, m)) for loc, what in arm.binds])
        self.close_scope()

    def test(self, on, t, ty, m):
        if on == 'enum':
            return f"{m}.tag == {self.tags[ty.decl, t]}"
        if on == 'class':
            return f"!{m}" if t == 'nullptr' else f"cb_is({m}, &{self.decl_names[t]}__class)"
        if on == 'int':
            return f"{m} == {int_lit(t, ty)}"
        return f"{m}.ok" if t == 'ok' else f"!{m}.ok"

    def content(self, on, arm, what, m):
        if on == 'class':
            return f"(({self.decl_names[arm.tests[0]]}*){m})"
        if on == 'enum':
            return f"{m}.as.{self.cid(arm.tests[0])}.{self.cid(what)}"
        return f"{m}.val" if arm.tests[0] == 'ok' else f"{m}.err"

    # ---- functions ----
    def function(self, fn):
        f = self.cur_fn = fn.decl
        self.lines, self.ind = [], 1
        self.defers, self.loops = [[]], []
        self.used_names, self.local_names, self.frame = set(), {}, 0
        params = []
        in_class = bool(f.recv) and f.mod.scope[f.recv].kind == 'Class'
        self.self_local = fn.params[0] if in_class and f.self_kind else None
        for loc, (_, ty) in zip(fn.params, f.rparams):
            name = self.declare(loc) if loc else self.tmp('unused')
            params.append(self.decl(ty, name, False))
            if f.name != '~':                    # a caller hands over its arguments; the runtime only lends a destructor its object
                self.drop_later(ty, name)
        if self.self_local and f.name != '~':    # an object stays whole while one of its functions runs, also if that ends it
            me = self.local_names[self.self_local]
            self.emit(f'cb_busy((cb_obj*){me}, "{f.recv}", {self.loc(f.pos)});')
            self.defers[-1].append([f"cb_idle((cb_obj*){me});"])
        for st in fn.body.stmts:
            self.stmt(st)
        fr = f.rret
        if fn.body.falls:
            self.emit_defers(self.defers[0])
            if fr != VOID:      # only a function returning `!E` may reach its end
                self.emit(f"return ({self.cname(fr)}){{.ok = true}};")
        elif fr != VOID:
            self.emit("CB_UNREACHABLE();")
        names = ', '.join(p.rsplit(' ', 1)[1] for p in params)
        self.fns.append((f, f"{self.cname(fr)} %s({', '.join(params) or 'void'})", names, self.lines, self.frame))

    def recursive_fns(self):
        """The functions that could call themselves, directly or not (plus a few between two such groups)."""
        out = {f: set(self.calls.get(f, ())) for f, *_ in self.fns}
        ends = {d.end for d in self.classes if d.end}
        if ends:                                       # and any function can let go of the last reference to an object
            for f in out:
                out[f] |= ends
        for f in self.indirect:                        # a function value can be any function that was used as one
            out[f] |= {g for g in self.taken if g.kind == 'Fn'}
        changed = True
        while changed:             # peel off functions that call nothing, or that nothing calls
            called = set().union(*out.values()) if out else set()
            keep = {f: {g for g in gs if g in out} for f, gs in out.items() if gs and f in called}
            changed = len(keep) != len(out) or keep != out
            out = keep
        return set(out)

    def finish_fns(self):
        """Add the stack checks, which need the whole call graph, and return (prototypes, definitions)."""
        protos, defs, recursive = [], [], self.recursive_fns()
        self.stack_checks = False
        for f, sig, names, lines, frame in self.fns:
            body = '\n'.join(lines) + '\n}'          # the texts in it can have any character, `%` too
            check = ''
            if f in recursive or frame >= 16384:
                self.stack_checks = True
                pad = f"{96 + 8 * len(lines)}, " if self.web else ''
                check = f"    CB_STACK({frame}, {pad}{self.loc(f.pos)});\n"
            head = 'static ' + sig % self.decl_names[f]
            protos.append(head + ';')
            if frame >= 16384:
                # C may touch a big frame before the first statement runs, so the check sits in a small caller
                inner = self.unique(self.decl_names[f] + '__frame')
                defs.append('__attribute__((noinline)) static ' + sig % inner + '\n{\n' + body)
                defs.append(f"{head}\n{{\n{check}    {'return ' if f.rret != VOID else ''}{inner}({names});\n}}")
            else:
                defs.append(head + '\n{\n' + check + body)
        return protos, defs

    def main_wrapper(self, f):
        out = ["int main(int argc, char** argv)", "{", "    (void)argc; (void)argv;"]
        if self.stack_checks:
            out.append("    cb_stack_init();")
        if f.rparams:
            sc = self.cname(SliceT(STR))
            out += [f"    {sc} args = {{(cb_str*)cb_alloc(sizeof(cb_str), (size_t)argc, \"main\"), (size_t)argc, NULL}};",
                    "    for (int i = 0; i < argc; i++) "
                    "args.ptr[i] = (cb_str){(const uint8_t*)argv[i], strlen(argv[i]), NULL};"]
            call = f"{self.decl_names[f]}(args)"
        else:
            call = f"{self.decl_names[f]}()"
        r = f.rret
        end = [f"    {{ {self.cname(d.rty)} v = {self.decl_names[d]}; memset(&{self.decl_names[d]}, 0, sizeof v); {self.drop(d.rty, 'v')}; }}"
               for d in reversed(self.program.setup) if d.kind == 'Global' and not d.const and counted(d.rty)]
        if r == VOID:
            out += [f"    {call};", *end, "    return 0;"]
        elif r == I32:
            out += [f"    int32_t r = {call};", *end, "    return r;"] if end else [f"    return {call};"]
        else:
            out += [f"    {self.cname(r)} r = {call};", *end,
                    "    if (!r.ok) {",
                    "        fflush(stdout);",
                    "        cb_out = stderr;",
                    f"        cb_w(\"error: \", 7); {self.printer(r.err)}(r.err); cb_w(\"\\n\", 1);",
                    "        return 1;",
                    "    }",
                    f"    return {'r.val' if r.val == I32 else '0'};"]
        return '\n'.join(out) + '\n}'

    # ---- output ----
    def table(self, key, name):
        """For ex_Answer: where the field is, from the start of the object, in each class. 0: it can't be had there."""
        offs = dict(key)
        return f"static const size_t {name}[{len(self.classes)}] = {{{', '.join(str(offs.get(i, 0)) for i in range(len(self.classes)))}}};"

    def type_def(self, t):
        k = self.cname(t)
        if isinstance(t, NamedT) and t.decl.kind == 'Struct':
            fields = ''.join(f"    {self.cname(ft)} {self.cid(fn)};\n" for fn, ft in t.decl.rfields) or "    char cb_empty;\n"
            return f"struct {k} {{\n{fields}}};"
        if isinstance(t, NamedT):
            d = t.decl
            s = f"enum {{ {', '.join(self.tags[d, vn] for vn, _ in d.rvariants)} }};\nstruct {k} {{\n    int32_t tag;\n"
            payload = [(vn, fs) for vn, fs in d.rvariants if fs]
            if payload:
                s += "    union {\n"
                for vn, fs in payload:
                    members = ' '.join(f"{self.cname(ft)} {self.cid(fn)};" for fn, ft in fs)
                    s += f"        struct {{ {members} }} {self.cid(vn)};\n"
                s += "    } as;\n"
            return s + "};"
        if isinstance(t, SliceT):
            return f"struct {k} {{ {self.cname(t.elem)}* ptr; size_t len; cb_obj* own; }};"
        if isinstance(t, ArrT):
            return f"struct {k} {{ {self.cname(t.elem)} a[{t.n}]; }};"
        if t.val == VOID:
            return f"struct {k} {{ bool ok; {self.cname(t.err)} err; }};"
        return f"struct {k} {{ bool ok; union {{ {self.cname(t.val)} val; {self.cname(t.err)} err; }}; }};"

    def gen_types(self):
        """Every type's definition, each after the ones it holds by value."""
        order, done = [], set()

        def visit(t):
            k = self.cname(t)
            if k in done or is_class(t):
                return
            done.add(k)
            for part in by_value(t):
                visit(part)
            order.append((k, self.type_def(t)))

        def visit_class(d):
            for _, ft in d.rfields:
                if ft in by_value(ArrT(1, ft)):
                    visit(ft)
            k = self.decl_names[d]
            fields = ''.join(f"    {self.cname(ft)} {self.cid(fn)};\n" for fn, ft in d.rfields)
            order.append((k, f"struct {k} {{\n    cb_obj _cbh;\n{fields}}};"))

        for m in self.program.modules.values():
            for d in m.items:
                if d.kind in ('Struct', 'Enum'):
                    visit(NamedT(d))
        for d in self.classes:
            visit_class(d)
        while True:               # writing a type's definition can name new types
            pending = [t for k, t in list(self.composites.items()) if k not in done]
            if not pending:
                break
            for t in pending:
                visit(t)
        fwd = [f"typedef struct {k} {k};" for k, _ in order]
        for name, t in self.fn_types.items():
            fwd.append(f"typedef {self.cname(t.ret)} (*{name})({', '.join(self.cname(p) for p in t.params) or 'void'});")
        return fwd, [d for _, d in order]

    def assemble(self, fns, main_c):
        cprotos, cdefs = [], []
        for d in self.classes:
            a, b = self.gen_class(d)
            cprotos += a
            cdefs += b
        pprotos, pdefs, done = [], [], set()
        while len(done) < len(self.printers) + len(self.helpers):      # writing one can ask for others
            for key in [*self.printers, *self.helpers]:
                if key not in done:
                    done.add(key)
                    p, d = (self.gen_printer(key, self.printers[key]) if isinstance(key, str) else
                            self.gen_object_printer(*key) if key[0] in ('print', 'exact', 'name') else self.gen_helper(*key))
                    pprotos.append(p)
                    pdefs.append(d)
        fwd, defs = self.gen_types()
        sections = [runtime_c(self.headers, self.stack_checks, True, self.tickets, self.raw_free, self.web),
                    "/* ---- types ---- */", '\n'.join(fwd), '\n\n'.join(defs),
                    "/* ---- C functions declared with extern ---- */", '\n'.join(self.extern_protos),
                    "/* ---- prototypes: declaration order never matters in C♭ ---- */",
                    '\n'.join(fns[0]), '\n'.join(p for p, _ in self.thunks), '\n'.join(cprotos + pprotos),
                    "/* ---- globals ---- */", '\n'.join(self.literals_c), '\n'.join(self.globals_c),
                    '\n'.join(self.table(key, name) for key, name in self.tables.items()),
                    "/* ---- functions ---- */", '\n\n'.join(fns[1]), '\n'.join([d for _, d in self.thunks] + cdefs),
                    "/* ---- printers generated for {} ---- */", '\n\n'.join(pdefs),
                    "/* ---- entry point ---- */", main_c]
        return '\n\n'.join(s for s in sections if s) + '\n'


# ============================================================================
# Runtime (emitted at the top of every generated C file)
# ============================================================================

RUNTIME = r'''
#ifndef CB_MOST
#define CB_MOST SIZE_MAX
#define CB_FITS(bytes) true
#endif
typedef struct cb_obj cb_obj;
typedef struct cb_str { const uint8_t* ptr; size_t len; cb_obj* own; } cb_str;       /* own: the memory from format() that it is a view of, or NULL */
static FILE* cb_out;
typedef struct cb_buf { char* p; size_t n, room; } cb_buf;
static _Thread_local cb_buf* cb_to;                  /* what format() is writing to, or NULL: then it goes to CB_OUT */
static _Thread_local cb_buf cb_spare;                /* the memory of an earlier format(), for the next one */
static inline cb_buf cb_take_spare(void) { cb_buf b = cb_spare; cb_spare = (cb_buf){0}; b.n = 0; return b; }
static inline void cb_give_spare(cb_buf* b) { if (cb_spare.p || b->room > 65536) free(b->p); else cb_spare = *b; }
#define CB_OUT (cb_out ? cb_out : stdout)
#define CB_UNREACHABLE() __builtin_unreachable()
/* the linker's name for a C function, whatever the platform puts in front of it */
#define CB_STR2(x) #x
#define CB_STR(x) CB_STR2(x)
#define CB_SYMBOL(name) CB_STR(__USER_LABEL_PREFIX__) name
/* a function value about to be called, and a pointer on its way to being followed */
#define cb_nf(f, loc) ({ __auto_type _cbq = (f); if (!_cbq) cb_panicf(loc, "null function"); _cbq; })
#define cb_nn(p, loc) ({ __auto_type _cbq = (p); if (!_cbq) cb_panicf(loc, "null pointer"); _cbq; })

__attribute__((noreturn, format(printf, 2, 3)))
static void cb_panicf(const char* loc, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
#ifdef CB_WEB
    char b[1200];
    int n = snprintf(b, sizeof b, "panic at %s: ", loc), k = vsnprintf(b + n, sizeof b - (size_t)n, fmt, ap);
    cb_js_panic(b, (uint32_t)(n + k < (int)sizeof b ? n + k : (int)sizeof b - 1));
#else
    fflush(stdout);
    fprintf(stderr, "panic at %s: ", loc);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(101);
#endif
}
#ifdef CB_WEB
static cb_buf cb_panic_text;
static inline void cb_w(const char* s, size_t n);
static inline void cb_panic_begin(const char* loc) { cb_panic_text.n = 0; cb_to = &cb_panic_text; cb_w("panic at ", 9); cb_w(loc, strlen(loc)); cb_w(": ", 2); }
__attribute__((noreturn)) static inline void cb_panic_end(void) { cb_to = NULL; cb_js_panic(cb_panic_text.p, (uint32_t)cb_panic_text.n); }
#else
static inline void cb_panic_begin(const char* loc) { cb_to = NULL; fflush(stdout); cb_out = stderr; fprintf(stderr, "panic at %s: ", loc); }
__attribute__((noreturn)) static inline void cb_panic_end(void) { fputc('\n', stderr); exit(101); }
#endif
static inline void cb_w(const char* s, size_t n);
__attribute__((noreturn)) static inline void cb_panic_str(cb_str m, const char* loc) { cb_panic_begin(loc); if (m.len) cb_w((const char*)m.ptr, m.len); cb_panic_end(); }
static inline void cb_assert(bool ok, const char* what, const char* loc) { if (!ok) cb_panicf(loc, "%s", what); }
static inline size_t cb_idx(uint64_t i, size_t len, const char* loc)
{
    if (i >= len) {
        if ((int64_t)i < 0) cb_panicf(loc, "index %lld is negative", (long long)(int64_t)i);
        cb_panicf(loc, "index %llu is out of bounds for length %llu", (unsigned long long)i, (unsigned long long)len);
    }
    return (size_t)i;
}
static inline void cb_range(size_t lo, size_t hi, size_t len, const char* loc)
{
    if (lo > hi || hi > len) cb_panicf(loc, "slice [%llu..%llu] is out of bounds for length %llu", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)len);
}
static inline void* cb_alloc(size_t size, size_t n, const char* loc)
{
    if (size && n > CB_MOST / size) cb_panicf(loc, "allocating %llu x %llu bytes overflows", (unsigned long long)n, (unsigned long long)size);
    void* p = CB_FITS(n * size) ? calloc(n ? n : 1, size ? size : 1) : NULL;
    if (!p) cb_panicf(loc, "out of memory (%llu x %llu bytes)", (unsigned long long)n, (unsigned long long)size);
    return p;
}
static inline void cb_free(void* p) { free(p); }
static inline bool cb_str_eq(cb_str a, cb_str b) { return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0); }
static inline void cb_w(const char* s, size_t n)
{
    cb_buf* b = cb_to;
#ifdef CB_WEB
    if (!b) { cb_js_write(s, (uint32_t)n); return; }
#else
    if (!b) { fwrite(s, 1, n, CB_OUT); return; }
#endif
    if (!n) return;
    if (n > b->room - b->n) {
        size_t room = b->room * 2 + n + 32;
        char* p = (char*)realloc(b->p, room);
        if (!p) cb_panicf("?", "out of memory (a text of %llu bytes)", (unsigned long long)room);
        b->p = p;
        b->room = room;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static inline void cb_ws(const char* s) { cb_w(s, strlen(s)); }
static inline void cb_p_whole(uint64_t v, bool minus)
{
    char b[24], *p = b + sizeof b;
    do *--p = (char)('0' + v % 10); while (v /= 10);
    if (minus) *--p = '-';
    cb_w(p, (size_t)(b + sizeof b - p));
}
static inline void cb_p_str(cb_str s) { if (s.len) cb_w((const char*)s.ptr, s.len); }
static inline void cb_p_strq(cb_str s) { cb_w("\"", 1); cb_p_str(s); cb_w("\"", 1); }
static inline void cb_p_bool(bool v) { cb_ws(v ? "true" : "false"); }
#define cb_p_fn(f) ((void)(f), cb_ws("fn"))
#define cb_p_optfn(f) cb_ws((f) ? "fn" : "nullptr")
static inline void cb_p_ptr(const void* p) { char b[40]; snprintf(b, sizeof b, "%p", p); cb_ws(b); }
/* C libraries write not-a-number in different ways, and infinity too: here it is always nan, inf and -inf */
static inline bool cb_odd(double v)
{
    if (v == v && v - v == 0) return false;
    cb_ws(v != v ? "nan" : v < 0 ? "-inf" : "inf");
    return true;
}
static inline void cb_p_optptr(const void* p) { if (p) cb_p_ptr(p); else cb_ws("nullptr"); }
static inline void cb_p_flt(double v, int digits)
{
    if (cb_odd(v)) return;
    char b[48];
    snprintf(b, sizeof b, "%.*g", digits, v);
    if (!strpbrk(b, ".e")) strcat(b, ".0");
    cb_ws(b);
}
static inline void cb_p_f64(double v) { cb_p_flt(v, 15); }
static inline void cb_p_f32(float v) { cb_p_flt((double)v, 7); }
static inline void cb_px(uint64_t v) { char b[24]; snprintf(b, sizeof b, "%llx", (unsigned long long)v); cb_ws(b); }
static inline void cb_pf(double v, int prec) { char b[1400]; if (!cb_odd(v)) { snprintf(b, sizeof b, "%.*f", prec, v); cb_ws(b); } }      /* prec: up to 1000 */
static inline void cb_pc(uint32_t c)
{
    unsigned char b[4];
    size_t n;
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
    if (c < 0x80) { b[0] = (unsigned char)c; n = 1; }
    else if (c < 0x800) { b[0] = (unsigned char)(0xC0 | (c >> 6)); b[1] = (unsigned char)(0x80 | (c & 0x3F)); n = 2; }
    else if (c < 0x10000) { b[0] = (unsigned char)(0xE0 | (c >> 12)); b[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); b[2] = (unsigned char)(0x80 | (c & 0x3F)); n = 3; }
    else { b[0] = (unsigned char)(0xF0 | (c >> 18)); b[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F)); b[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (unsigned char)(0x80 | (c & 0x3F)); n = 4; }
    cb_w((const char*)b, n);
}
'''


STACK_CHECK = r'''
/* Functions that can recurse, or that hold big arrays, ask for stack space before they use it. */
static _Thread_local uintptr_t cb_stack_end;          /* 0 on a thread that C has started: there is no check there */
#define CB_STACK(need, loc) do { if ((uintptr_t)__builtin_frame_address(0) < cb_stack_end + (need)) cb_panicf(loc, "stack overflow"); } while (0)
#ifdef _WIN32
__declspec(dllimport) void __stdcall GetCurrentThreadStackLimits(uintptr_t*, uintptr_t*);
static void cb_stack_init(void)
{
    uintptr_t lo, hi;
    GetCurrentThreadStackLimits(&lo, &hi);
    cb_stack_end = lo + (hi - lo) / 4;
}
#else
static void cb_stack_init(void)
{
    struct rlimit r;
    uintptr_t top = (uintptr_t)__builtin_frame_address(0);
    if (getrlimit(RLIMIT_STACK, &r) != 0 || r.rlim_cur == RLIM_INFINITY || r.rlim_cur > top) return;
    cb_stack_end = top - (uintptr_t)(r.rlim_cur - r.rlim_cur / 8);
}
#endif
'''


WEB = r'''
/* For a web page. A usize has 64 bits there too, so that a program does the same everywhere; C checks sizes before it uses them. */
#define CB_WEB
#define size_t uint64_t
#define ptrdiff_t int64_t
#define CB_MOST UINT64_MAX
#define CB_FITS(bytes) ((bytes) <= INT32_MAX)
#define CB_IMPORT(name) __attribute__((import_module("cflat"), import_name(name)))
#define CB_EXPORT(name) __attribute__((export_name(name)))
CB_IMPORT("write") void cb_js_write(const char* s, uint32_t n);
CB_IMPORT("panic") __attribute__((noreturn)) void cb_js_panic(const char* s, uint32_t n);
'''


WEB_STACK_CHECK = r'''
/* The browser has a stack of its own, which nobody can look at. So each function that can recurse takes some of ours, and ours is the first to be full. */
static uintptr_t cb_stack_end;
/* pad: more than the browser takes for the function, which grows with its size */
#define CB_STACK(need, pad, loc) do { char cb_pad[pad]; __asm__ volatile("" : : "r"(cb_pad) : "memory"); \
    if ((uintptr_t)__builtin_frame_address(0) < cb_stack_end + (need)) cb_panicf(loc, "stack overflow"); } while (0)
static void cb_stack_init(void) { cb_stack_end = (uintptr_t)__builtin_frame_address(0) - 900000; }        /* of the 1048576 that web.py asks for */
'''


OBJECTS = r'''
/* Objects, and memory from alloc. A reference is a pointer to one, and the object counts them. It ends when the last one is let
   go, or when the program says so with free(); then every reference there still is counts as nullptr, and the memory goes with
   the last. Any thread may keep and drop references, so `count` and `state` change only in one piece. state is CB_ENDED and
   CB_DONE, for an object that someone is finishing or has finished, and CB_BUSY for each of its functions that is running. */
typedef struct cb_obj cb_obj;
typedef struct cb_class cb_class;
struct cb_class { const char* name; int id; void (*end)(cb_obj*); void (*fields)(cb_obj*); const cb_class* const* kinds; void* const* fns; };
#ifdef CB_TICKETS
struct cb_obj { int64_t count, state; const cb_class* cls; cb_obj* next; uint64_t tickets; };
static void cb_forget(cb_obj* o);
#define cb_has_ticket(o) (__atomic_load_n(&(o)->tickets, __ATOMIC_ACQUIRE) != 0)
#else
struct cb_obj { int64_t count, state; const cb_class* cls; cb_obj* next; };
#define cb_has_ticket(o) false
#define cb_forget(o) ((void)0)
#endif
enum { CB_ENDED = 1, CB_DONE = 2, CB_BUSY = 4 };
#define CB_UNUSED __attribute__((unused))
#define CB_INC(n) ((void)__atomic_add_fetch(&(n), 1, __ATOMIC_RELAXED))
#define CB_DEC(n) __atomic_sub_fetch(&(n), 1, __ATOMIC_ACQ_REL)
#define CB_SET(o, bit) __atomic_fetch_or(&(o)->state, (bit), __ATOMIC_ACQ_REL)      /* and what was set before */
#define cb_ended(o) ((__atomic_load_n(&(o)->state, __ATOMIC_ACQUIRE) & CB_ENDED) != 0)
/* objects that ended because the one that held them did: each thread finishes its own */
static _Thread_local cb_obj *cb_waiting, *cb_last_waiting;
static _Thread_local bool cb_in_fields, cb_draining;

CB_UNUSED static void* cb_new(size_t size, const cb_class* cls, const char* loc)
{
    cb_obj* o = (cb_obj*)cb_alloc(size, 1, loc);
    o->count = 1;
    o->cls = cls;
    return o;
}
/* Let go of one reference: was it the last? Whoever has the only one needs no atomic step, as nobody else can make another, unless
   there is a ticket for the object. */
static inline bool cb_last(cb_obj* o)
{
    if (__atomic_load_n(&o->count, __ATOMIC_ACQUIRE) == 1 && !cb_has_ticket(o)) return true;
    if (CB_DEC(o->count) != 0) return false;
    if (cb_has_ticket(o)) cb_forget(o);
    return true;
}
static void cb_finish(cb_obj* o)                 /* by the one that has set CB_DONE, with a reference, so that it stays until this is done */
{
    if (o->cls->end) {
        (void)__atomic_add_fetch(&o->state, CB_BUSY, __ATOMIC_ACQ_REL);
        o->cls->end(o);
        (void)__atomic_sub_fetch(&o->state, CB_BUSY, __ATOMIC_ACQ_REL);
    }
    if (o->cls->fields) { cb_in_fields = true; o->cls->fields(o); cb_in_fields = false; }
    if (cb_last(o)) free(o);
    if (cb_draining) return;                     /* a long list ends one by one here, and not by ever deeper calls */
    cb_draining = true;
    while (cb_waiting) {
        cb_obj* w = cb_waiting;
        cb_waiting = w->next;
        w->next = NULL;
        cb_finish(w);
    }
    cb_draining = false;
}
CB_UNUSED static void cb_drop(cb_obj* o)
{
    if (!o || !cb_last(o)) return;
    int64_t was = __atomic_load_n(&o->state, __ATOMIC_ACQUIRE);      /* from here on nobody else knows o */
    if (was & CB_DONE) { free(o); return; }
    __atomic_store_n(&o->count, was & CB_ENDED ? 0 : 1, __ATOMIC_RELAXED);
    if (was & CB_ENDED) return;                  /* one of its functions is running, and will finish it */
    __atomic_store_n(&o->state, was | CB_ENDED | CB_DONE, __ATOMIC_RELAXED);
    if (!cb_in_fields) { cb_finish(o); return; }
    if (cb_waiting) cb_last_waiting->next = o;
    else cb_waiting = o;
    cb_last_waiting = o;
}
static inline void cb_end(cb_obj* o)
{
    if (!o) return;
    int64_t was = CB_SET(o, CB_ENDED);
    if (!(was & CB_ENDED) && was < CB_BUSY && !(CB_SET(o, CB_DONE) & CB_DONE)) { CB_INC(o->count); cb_finish(o); }
}
static inline void cb_busy(cb_obj* o, const char* what, const char* loc)
{
    if (o) {
        int64_t was = __atomic_fetch_add(&o->state, CB_BUSY, __ATOMIC_ACQ_REL);
        if (!(was & CB_ENDED) || was >= CB_BUSY) return;
    }
    cb_panicf(loc, "this %s has ended", what);
}
static inline void cb_idle(cb_obj* o)
{
    int64_t now = __atomic_sub_fetch(&o->state, CB_BUSY, __ATOMIC_ACQ_REL);
    if (now == CB_ENDED && !(CB_SET(o, CB_DONE) & CB_DONE)) { CB_INC(o->count); cb_finish(o); }
}
static inline cb_obj* cb_live(cb_obj* o) { return o && !cb_ended(o) ? o : NULL; }
static inline bool cb_is(cb_obj* o, const cb_class* cls)
{
    if (o) for (const cb_class* const* c = o->cls->kinds; *c; c++) if (*c == cls) return true;
    return false;
}
static inline cb_obj* cb_as(cb_obj* o, const cb_class* cls) { return cb_is(cb_live(o), cls) ? o : NULL; }
/* Where an object has the field that answers, by a table of its class. 0: access denied. */
static inline void* cb_answer(cb_obj* o, const size_t* table, const char* what, const char* loc)
{
    size_t off = table[o->cls->id];
    if (!off) cb_panicf(loc, "access denied: `%s` of a `%s` can't be changed", what, o->cls->name);
    return (char*)o + off;
}
static inline bool cb_same(cb_obj* a, cb_obj* b) { return cb_live(a) == cb_live(b); }
#define cb_keep(o) ({ __auto_type _cbk = (o); if (_cbk) CB_INC(((cb_obj*)(void*)_cbk)->count); _cbk; })
#define cb_at(o, what, loc) ({ __auto_type _cba = (o); if (!_cba || cb_ended((cb_obj*)(void*)_cba)) cb_panicf(loc, "this %s has ended", what); _cba; })
#define CB_TAKE(t) ({ __typeof__(t) _cbx = t; memset(&t, 0, sizeof _cbx); _cbx; })

/* Memory from alloc is an object with n elements after it. A slice of anything else has no `own`. */
typedef struct cb_mem { cb_obj o; size_t n; } cb_mem;
#ifdef CB_RAW_FREE
/* free() of a rawptr has to know such memory. So it begins 8 bytes after a multiple of 16, where nothing from malloc does, and right before
   it is a mark, which tells it from small pieces of memory of allocators that do that after all. These 8 bytes can always be read. */
#define CB_HEAD ((sizeof(cb_mem) + 15) / 16 * 16 + 8)
#define CB_MARK(p) ((uint64_t)(uintptr_t)(p) ^ 0xCBF1A7CBF1A7CBF1u)
#else
#define CB_HEAD ((sizeof(cb_mem) + 15) / 16 * 16)
#endif
#define CB_DATA(o) ((void*)((char*)(o) + CB_HEAD))
CB_UNUSED static const cb_class cb_plain = {"memory", -1, 0, 0, 0, 0};
CB_UNUSED static cb_obj* cb_mem_new(size_t size, size_t n, const cb_class* cls, const char* loc)
{
    if (size && n > (CB_MOST - CB_HEAD) / size) cb_panicf(loc, "allocating %llu x %llu bytes overflows", (unsigned long long)n, (unsigned long long)size);
    cb_mem* m = CB_FITS(CB_HEAD + n * size) ? (cb_mem*)calloc(1, CB_HEAD + n * size) : NULL;
    if (!m) cb_panicf(loc, "out of memory (%llu x %llu bytes)", (unsigned long long)n, (unsigned long long)size);
    m->o.count = 1;
    m->o.cls = cls;
    m->n = n;
#ifdef CB_RAW_FREE
    ((uint64_t*)CB_DATA(m))[-1] = CB_MARK(CB_DATA(m));
#endif
    return (cb_obj*)(void*)m;
}
CB_UNUSED static cb_str cb_text(cb_buf* b, const char* loc)          /* what format() has written, with a zero byte after it */
{
    cb_obj* m = cb_mem_new(1, b->n + 1, &cb_plain, loc);
    if (b->n) memcpy(CB_DATA(m), b->p, b->n);
    cb_str s = {(const uint8_t*)CB_DATA(m), b->n, m};
    cb_give_spare(b);
    return s;
}
static inline void cb_mem_end(cb_obj* o, const void* ptr, const char* loc)
{
    if (ptr != CB_DATA(o)) cb_panicf(loc, "free: this slice is not one that alloc returned");
    cb_end(o);
}
static inline size_t cb_sidx(uint64_t i, size_t len, cb_obj* own, const char* loc)
{
    size_t k = cb_idx(i, len, loc);
    if (own && cb_ended(own)) cb_panicf(loc, "this leads to memory that was freed");
    return k;
}
'''


TICKETS_64 = r'''
/* Tickets: what C gets for an object, as a rawptr. It is a place in this table and how often that place has been used before, with a
   first byte that no address has. So whatever comes back can be looked up, and is an object only if it was one, and still is. A
   ticket holds no reference, except when it is pinned. An object has up to two: one made from a `const` reference, and one not. */
typedef struct cb_entry { cb_obj* o; int64_t pins; uint32_t uses, next; bool ro; } cb_entry;
static cb_entry* cb_table;
static uint32_t cb_table_size, cb_table_free;        /* the first place that is free, plus one, and then by `next` */
static bool cb_table_busy;
#define CB_IS_TICKET(t) ((uint64_t)(uintptr_t)(t) >> 56 == 0xCB)
#define CB_NO_TICKET ((void*)(uintptr_t)0xCBFFFFFFFFFFFFFFu)
static inline void cb_lock(void) { while (__atomic_test_and_set(&cb_table_busy, __ATOMIC_ACQUIRE)) { } }
static inline void cb_unlock(void) { __atomic_clear(&cb_table_busy, __ATOMIC_RELEASE); }
static cb_entry* cb_find(const void* t)              /* while it is locked */
{
    uint64_t v = (uint64_t)(uintptr_t)t;
    uint32_t i = (uint32_t)v;
    return v >> 56 == 0xCB && i < cb_table_size && cb_table[i].o && (cb_table[i].uses & 0xFFFFFF) == (v >> 32 & 0xFFFFFF) ? &cb_table[i] : NULL;
}
static void* cb_ticket(cb_obj* o, bool ro, bool pin, const char* loc)
{
    if (!o) return NULL;
    if (cb_ended(o)) return CB_NO_TICKET;
    cb_lock();
    uint32_t i = (uint32_t)(o->tickets >> (ro ? 32 : 0));
    if (!i) {
        if (!cb_table_free) {
            uint32_t n = cb_table_size ? cb_table_size * 2 : 64;
            cb_entry* t = n > cb_table_size ? (cb_entry*)realloc(cb_table, n * sizeof(cb_entry)) : NULL;
            if (!t) cb_panicf(loc, "out of memory (%llu tickets)", (unsigned long long)n);
            memset(t + cb_table_size, 0, (n - cb_table_size) * sizeof(cb_entry));
            for (uint32_t k = n; k > cb_table_size; k--) { t[k - 1].next = cb_table_free; cb_table_free = k; }
            cb_table = t;
            cb_table_size = n;
        }
        i = cb_table_free;
        cb_table_free = cb_table[i - 1].next;
        cb_table[i - 1].o = o;
        cb_table[i - 1].ro = ro;
        __atomic_store_n(&o->tickets, o->tickets | (uint64_t)i << (ro ? 32 : 0), __ATOMIC_RELEASE);
    }
    cb_entry* e = &cb_table[i - 1];
    if (pin) { e->pins++; CB_INC(o->count); }
    void* t = (void*)(uintptr_t)((uint64_t)0xCB << 56 | (uint64_t)(e->uses & 0xFFFFFF) << 32 | (i - 1));
    cb_unlock();
    return t;
}
/* The object is let go by the last one who had it. Its memory stays until this is done, so whoever looks it up meanwhile finds it,
   but can't take it any more. */
static void cb_forget(cb_obj* o)
{
    cb_lock();
    for (int k = 0; k < 2; k++) {
        uint32_t i = (uint32_t)(o->tickets >> (k ? 32 : 0));
        if (!i) continue;
        cb_table[i - 1].o = NULL;
        cb_table[i - 1].uses++;
        cb_table[i - 1].next = cb_table_free;
        cb_table_free = i;
    }
    __atomic_store_n(&o->tickets, 0, __ATOMIC_RELEASE);
    cb_unlock();
}
'''


TICKETS_32 = r'''
/* The same where an address has 32 bits. Memory ends at 2 GB there, so a ticket has the first bit set, and the others are a number that is
   never used again. The table is in the order of these, and drops those that are gone when it is full. */
typedef struct cb_entry { cb_obj* o; int64_t pins; uint32_t number; bool ro; } cb_entry;
static cb_entry* cb_table;
static uint32_t cb_table_n, cb_table_room, cb_last_number;
#define CB_IS_TICKET(t) ((uint32_t)(uintptr_t)(t) >> 31 != 0)
#define CB_NO_TICKET ((void*)(uintptr_t)0x80000000u)
#define cb_lock() ((void)0)
#define cb_unlock() ((void)0)
static cb_entry* cb_numbered(uint32_t number)
{
    uint32_t lo = 0, hi = cb_table_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (cb_table[mid].number < number) lo = mid + 1;
        else hi = mid;
    }
    return lo < cb_table_n && cb_table[lo].number == number && cb_table[lo].o ? &cb_table[lo] : NULL;
}
static cb_entry* cb_find(const void* t) { return CB_IS_TICKET(t) ? cb_numbered((uint32_t)(uintptr_t)t & 0x7FFFFFFF) : NULL; }
static void* cb_ticket(cb_obj* o, bool ro, bool pin, const char* loc)
{
    if (!o) return NULL;
    if (cb_ended(o)) return CB_NO_TICKET;
    uint32_t number = (uint32_t)(o->tickets >> (ro ? 32 : 0));
    if (!number) {
        if (cb_table_n == cb_table_room) {
            uint32_t k = 0;
            for (uint32_t i = 0; i < cb_table_n; i++) if (cb_table[i].o) cb_table[k++] = cb_table[i];
            cb_table_n = k;
            if (k * 2 >= cb_table_room) {
                uint32_t room = cb_table_room * 2 + 64;
                cb_entry* t = (cb_entry*)realloc(cb_table, room * sizeof(cb_entry));
                if (!t) cb_panicf(loc, "out of memory (%llu tickets)", (unsigned long long)room);
                cb_table = t;
                cb_table_room = room;
            }
        }
        if (cb_last_number == 0x7FFFFFFF) cb_panicf(loc, "out of tickets");
        number = ++cb_last_number;
        cb_table[cb_table_n++] = (cb_entry){o, 0, number, ro};
        o->tickets |= (uint64_t)number << (ro ? 32 : 0);
    }
    if (pin) { cb_numbered(number)->pins++; CB_INC(o->count); }
    return (void*)(uintptr_t)(0x80000000u | number);
}
static void cb_forget(cb_obj* o)
{
    for (int k = 0; k < 2; k++) {
        uint32_t number = (uint32_t)(o->tickets >> (k ? 32 : 0));
        if (number) cb_numbered(number)->o = NULL;
    }
    o->tickets = 0;
}
'''


TICKETS = r'''
static bool cb_take(cb_obj* o)                       /* one more reference, unless the last one is gone already */
{
    int64_t n = __atomic_load_n(&o->count, __ATOMIC_RELAXED);
    while (n > 0 && !__atomic_compare_exchange_n(&o->count, &n, n + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { }
    return n > 0;
}
/* The object, with a reference for the one who asks, or NULL. */
CB_UNUSED static cb_obj* cb_redeem(const void* t, const cb_class* cls, bool ro)
{
    cb_lock();
    cb_entry* e = cb_find(t);
    cb_obj* o = e && (ro || !e->ro) ? cb_as(e->o, cls) : NULL;
    if (o && !cb_take(o)) o = NULL;
    cb_unlock();
    return o;
}
/* free() of a ticket: what free() of the object does. There is nothing to do if it is gone. */
CB_UNUSED static void cb_end_ticket(const void* t, const char* loc)
{
    cb_lock();
    cb_entry* e = cb_find(t);
    if (e && e->ro) cb_panicf(loc, "free: this ticket was made from a `const` reference, so the object can only be read");
    cb_obj* o = e && cb_take(e->o) ? e->o : NULL;
    cb_unlock();
    cb_end(o);
    cb_drop(o);
}
CB_UNUSED static void cb_unpin(const void* t, const char* loc)
{
    if (!t || t == CB_NO_TICKET) return;
    cb_lock();
    cb_entry* e = cb_find(t);
    if (!e || !e->pins) cb_panicf(loc, "unpin: this isn't pinned");
    cb_obj* o = e->o;
    e->pins--;
    cb_unlock();
    cb_drop(o);
}
'''


RAW_FREE = r'''
/* free() of a rawptr: a ticket, the start of counted memory, or anything from malloc or C */
static inline void cb_free_raw(void* p, const char* loc)
{
    (void)loc;
    __asm__ volatile("" : "+r"(p));              /* the C compiler may know where p is from, and must not conclude that nothing is before it */
#ifdef CB_TICKETS
    if (CB_IS_TICKET(p)) { cb_end_ticket(p, loc); return; }
#endif
#ifdef CB_RAW_FREE
    if (((uintptr_t)p & 15) == 8 && ((uint64_t*)p)[-1] == CB_MARK(p)) { cb_end((cb_obj*)(void*)((char*)p - CB_HEAD)); return; }
#endif
    free(p);
}
'''


def runtime_c(headers, stack_checks, objects, tickets, raw_free, web=False):
    out = ["/* Generated by cbc, the C-flat prototype compiler. Compile it with:",
           f"   {' '.join(SEMANTIC_FLAGS)} */",
           "#include <stdint.h>", "#include <stddef.h>", "#include <stdbool.h>", "#include <stdio.h>",
           "#include <stdlib.h>", "#include <string.h>", "#include <stdarg.h>"]
    out += [f"#include <{h}>" for h in headers]
    if stack_checks and not web:
        out += ["#ifndef _WIN32", "#include <sys/resource.h>", "#endif"]
    if web:
        out.append(WEB)
    out.append(RUNTIME)
    if tickets:
        out.append('#define CB_TICKETS')
    if raw_free and (objects or tickets):
        out.append('#define CB_RAW_FREE')
    if objects or tickets:
        out.append(OBJECTS)
    if tickets:
        out.append((TICKETS_32 if web else TICKETS_64) + TICKETS)
    if raw_free:
        out.append(RAW_FREE)
    if stack_checks:
        out.append(WEB_STACK_CHECK if web else STACK_CHECK)
    out.append("/* checked integer operations: C♭ traps where C would wrap or invoke UB */")
    for name, (signed, bits) in INT_INFO.items():
        T = CPRIM[name]
        fmt, cast = ('%lld', 'long long') if signed else ('%llu', 'unsigned long long')
        out.append(f'static inline void cb_p_{name}({T} v) {{ cb_p_whole({"v < 0 ? 0 - (uint64_t)v : (uint64_t)v, v < 0" if signed else "v, false"}); }}')
        for op, sym in (('add', '+'), ('sub', '-'), ('mul', '*')):
            out.append(f'static inline {T} cb_{op}_{name}({T} a, {T} b, const char* loc) {{ {T} r; '
                       f'if (__builtin_{op}_overflow(a, b, &r)) cb_panicf(loc, "integer overflow: {fmt} {sym} {fmt} '
                       f'does not fit in {name}", ({cast})a, ({cast})b); return r; }}')
        ovf = (f' if (a == {MIN_C[name]} && b == -1) cb_panicf(loc, "integer overflow: {fmt} / -1 does not fit '
               f'in {name}", ({cast})a);') if signed else ''
        out.append(f'static inline {T} cb_div_{name}({T} a, {T} b, const char* loc) {{ if (b == 0) '
                   f'cb_panicf(loc, "division by zero");{ovf} return ({T})(a / b); }}')
        fix = ' if (b == -1) return 0;' if signed else ''
        out.append(f'static inline {T} cb_rem_{name}({T} a, {T} b, const char* loc) {{ if (b == 0) '
                   f'cb_panicf(loc, "remainder by zero");{fix} return ({T})(a % b); }}')
        out.append(f'static inline {T} cb_shl_{name}({T} a, uint64_t b, const char* loc) {{ if (b >= {bits}) '
                   f'cb_panicf(loc, "shift by %llu is too far for {name}", (unsigned long long)b); '
                   f'return ({T})((uint64_t)a << b); }}')
        out.append(f'static inline {T} cb_shr_{name}({T} a, uint64_t b, const char* loc) {{ if (b >= {bits}) '
                   f'cb_panicf(loc, "shift by %llu is too far for {name}", (unsigned long long)b); '
                   f'return ({T})(a >> b); }}')
        # The fraction is dropped first, so -128.5 fits in i8. An f64 can't hold -2^63 - 1, nor anything between.
        lo = "v > -1.0" if not signed else f"v >= {-(2.0 ** 63)!r}" if bits == 64 else f"v > {-(2.0 ** (bits - 1)) - 1!r}"
        hi = repr(2.0 ** (bits - 1) if signed else 2.0 ** bits)
        out.append(f'static inline {T} cb_ftoi_{name}(double v, const char* loc) {{ if (!({lo} && v < {hi})) '
                   f'cb_panicf(loc, v != v ? "nan does not fit in {name}" : "%g does not fit in {name}", v); return ({T})v; }}')
    return '\n'.join(out)


def write_c(program):
    """The whole program as one C file. It has to be compiled with SEMANTIC_FLAGS."""
    return Writer(program).write()
