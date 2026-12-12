"""The checker: from a syntax tree to the typed tree that tree.py describes, or a CompileError.

Everything SPEC.md calls an error is found here. Nothing in this file knows how the program will be run."""
import math
import os
import re

from .syntax import CMP_OPS, SOURCES, CompileError, Node, Parser, lex
from .tree import (AddrOf, Alloc, Arm, ArrayLit, Assert, Assign, Binary, Block, BoolLit, Break, Call, CallValue, CallVirtual, Cast,
                   Catch, Continue, Defer, Deref, DoWhile, End, EnumLit, ExprStmt, Field, FloatLit, FnRef, ForEach, ForRange,
                   Free, Function, GlobalRef, If, Index, IntLit, Known, Len, Let, Local, LocalRef, Logic, Loop, Match, New, Null,
                   ObjField, Old, Panic,
                   PanicStr, Print, Program, Return, SizeOf, SliceOf, SlicePtr, StrLit, StructLit, TextPtr, Try, Unary,
                   While, Widen, Zero)
from .types import (ALIASES, BOOL, EXTERN_ALIAS_WHY, F32, F64, I32, I64, INT_INFO, NULLT, PRIMS, STR, U8, U16, U64, UFLOAT,
                    UINT, USIZE, VOID, ArrT, FnT, NamedT, OptT, Prim, PtrT, ResT, SliceT, float_const, goes_up, int_range,
                    is_class, is_float, is_int, is_num, is_ref, is_signed, trunc_div, tstr, widens, wrap_int)

BUILTINS = {'print', 'println', 'panic', 'assert', 'alloc', 'free', 'sizeof'}
C_TYPE_HINTS = {
    'char': "use u8 for bytes", 'short': "use i16", 'unsigned': "use u32",
    'double': "use f64", 'float': "use f32", 'size_t': "use usize", 'string': "use str",
    'String': "use str", 'boolean': "use bool",
}
NAME_HINTS = {
    'null': "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node",
    'NULL': "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node",
    'printf': "use print/println; their format strings are checked at compile time",
    'malloc': "use alloc(T, n), which returns a zeroed []T",
    'calloc': "use alloc(T, n), which returns a zeroed []T",
}


class Module:
    def __init__(self, name, path, items):
        self.name, self.path, self.items = name, path, items
        self.scope, self.imports = {}, {}


class Checker:
    def __init__(self):
        self.modules = {}
        self.setup = []               # globals and extern functions, each global after the ones it uses
        self.const_ctx = False        # inside a global's initial value
        self.in_extern = False
        self.in_defer = self.loops = 0
        self.mod = self.cur_fn = None
        self.who = ()                 # the function being checked, and the type it belongs to: whose private things it can use
        self.scopes = []
        self.known = set()            # the locals of a ?*T or ?fn type that are not nullptr here (SPEC N-3)
        self.never_known = set()      # names of locals that something else than an assignment here can change

    def err(self, msg, pos=None, note=None):
        raise CompileError(msg, pos, note)

    # ---- driver ----
    def check(self, path):
        entry = self.load(path)
        self.register()
        fns = [self.function(it) for m in self.modules.values() for it in m.items if it.kind == 'Fn' and it.body]
        main = self.check_main(entry)
        self.check_sizes()
        return Program(self.modules, self.setup, fns, main)

    def load(self, path, from_pos=None):
        name = os.path.splitext(os.path.basename(path))[0]
        if name in self.modules:
            m = self.modules[name]
            if os.path.abspath(m.path) != os.path.abspath(path):
                self.err(f"two different modules are named `{name}`", from_pos)
            return m
        if not re.fullmatch('[A-Za-z_][A-Za-z0-9_]*', name):
            self.err(f"module file name `{name}` must be a valid identifier", from_pos)
        try:
            with open(path, encoding='utf-8-sig') as f:      # -sig: Windows editors may write a byte order mark
                text = f.read()
        except OSError:
            self.err(f"cannot open `{path}`", from_pos)
        except UnicodeDecodeError as e:
            line = e.object.count(b'\n', 0, e.start) + 1
            self.err(f"this file isn't valid UTF-8 (byte 0x{e.object[e.start]:02x})", (path, line, 1),
                     "save it as UTF-8 and try again")
        SOURCES[path] = text
        m = Module(name, path, Parser(lex(path, text)).module())
        self.modules[name] = m
        for it in m.items:
            if it.kind == 'Import':
                if it.name in m.imports:
                    self.err(f"`{it.name}` is imported twice", it.pos)
                m.imports[it.name] = self.load(os.path.join(os.path.dirname(path), it.name + '.cb'), it.pos)
        return m

    def register(self):
        for m in self.modules.values():
            for it in m.items:
                if it.kind == 'Import':
                    continue
                it.mod = m
                if it.kind == 'Fn' and it.recv:
                    continue
                if it.name in BUILTINS:
                    self.err(f"`{it.name}` is a builtin and can't be redefined", it.pos)
                if it.name in PRIMS or it.name in ALIASES:
                    self.err(f"`{it.name}` is a builtin type and can't be redefined", it.pos)
                prev = m.scope.get(it.name)
                if prev:
                    self.err(f"`{it.name}` is already defined in this module", it.pos,
                             f"first defined on line {prev.pos[1]}")
                if it.name in m.imports:
                    self.err(f"`{it.name}` clashes with the imported module of the same name", it.pos)
                m.scope[it.name] = it
                if it.kind in ('Struct', 'Enum', 'Class'):
                    it.methods = {}
                if it.kind == 'Global':
                    it.state, it.untyped, it.cval = None, None, None
        classes = [it for m in self.modules.values() for it in m.items if it.kind == 'Class']
        self.parents(classes)
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                if it.kind in ('Struct', 'Class'):
                    it.rfields, seen = [], set()
                    for fname, ft, fp in it.fields:
                        if fname in seen:
                            self.err(f"field `{fname}` appears twice", fp)
                        seen.add(fname)
                        t = self.rtype(ft)
                        if t == VOID:
                            self.err("a field can't be void", fp)
                        it.rfields.append((fname, t))
                    if it.kind == 'Class':
                        it.trusted = self.friends(it.friends)
                        for info in it.info.values():
                            info.trusted = self.friends(info.may)
                            info.owner = it
                elif it.kind == 'Enum':
                    it.rvariants, seen = [], set()
                    for vname, fields, vp in it.variants:
                        if vname in seen:
                            self.err(f"variant `{vname}` appears twice", vp)
                        seen.add(vname)
                        rf, fseen = [], set()
                        for fname, ft, fp in fields:
                            if fname in fseen:
                                self.err(f"field `{fname}` appears twice", fp)
                            fseen.add(fname)
                            t = self.rtype(ft)
                            if t == VOID:
                                self.err("a field can't be void", fp)
                            rf.append((fname, t))
                        it.rvariants.append((vname, rf))
                    it.unit_only = all(not fs for _, fs in it.rvariants)
        for d in sorted(classes, key=lambda d: len(d.line)):           # parents first
            if d.parent:
                for fname, _, fp in d.fields:
                    if fname in d.parent.info:
                        self.err(f"`{d.parent.info[fname].owner.name}`, which `{d.name}` comes from, already has a field `{fname}`", fp)
                d.rfields, d.info = d.parent.rfields + d.rfields, {**d.parent.info, **d.info}
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                if it.kind in ('Fn', 'Extern'):
                    self.in_extern = it.kind == 'Extern'
                    self.signature(it)
                    self.in_extern = False
        for d in sorted(classes, key=lambda d: len(d.line)):
            self.virtuals(d)
        for m in self.modules.values():
            for it in m.items:
                if it.kind == 'Global':
                    self.ensure_global(it)
                elif it.kind == 'Extern':
                    self.setup.append(it)
                elif it.kind == 'Class':
                    self.defaults(it)

    def parents(self, classes):
        """Sets, for every class, `parent`, `line` (the class, its parent and so on) and `heirs` (every class that has it in
        its line, itself included)."""
        for d in classes:
            self.mod, d.heirs = d.mod, []
            if d.parent:
                path, pos = d.parent
                d.parent = self.lookup_type_path(path, pos)
                if d.parent.kind != 'Class':
                    self.err(f"`{'.'.join(path)}` is not a class, so it can't be a parent", pos)
        for d in classes:
            d.line, c = [d], d.parent
            while c:
                if c is d:
                    self.err(f"`{d.name}` would be its own parent", d.pos)
                if c in d.line:
                    break                            # the error is in another class
                d.line.append(c)
                c = c.parent
        for d in classes:
            for c in d.line:
                c.heirs.append(d)

    def virtuals(self, d):
        """Sets `slots`, the virtual functions of a class, each as the version that its objects have, and adds what it gets from
        its parent to its methods."""
        p = d.parent
        d.slots, own = list(p.slots) if p else [], [f for f in d.methods.values() if f.name != '~']
        for f in own:
            old = p.methods.get(f.name) if p else None
            if old is None:
                if f.virt == 'override':
                    self.err(f"`{f.name}` overrides nothing: " + (f"`{p.name}` has no function `{f.name}`" if p else
                                                                  f"`{d.name}` has no parent"), f.pos)
                if f.virt:
                    if f.self_kind is None:
                        self.err("a virtual function needs `self`: the object decides which version runs", f.pos)
                    f.slot, f.root = len(d.slots), f
                    d.slots.append(f)
                continue
            if not old.virt:
                self.err(f"`{old.recv}`, which `{d.name}` comes from, already has a function `{f.name}`", f.pos,
                         "it could be replaced if it were `virtual` there")
            if f.virt != 'override':
                self.err(f"`{f.name}` is virtual in `{old.recv}`; write `override fn {f.name}` to replace it", f.pos)
            if f.self_kind is None or f.rret != old.rret or [t for _, t in f.rparams[1:]] != [t for _, t in old.rparams[1:]]:
                t = FnT(tuple(t for _, t in old.rparams[1:]), old.rret)
                self.err(f"`{f.name}` has to take and return the same as the one it overrides: {tstr(t)}, after `self`", f.pos)
            if f.said and f.access != old.access:
                self.err(f"`{f.name}` is {old.access} in `{old.recv}`, and that can't change", f.pos)
            f.access, f.slot, f.root = old.access, old.slot, old.root
            d.slots[f.slot] = f
        if p:
            d.methods = {**p.methods, **d.methods}
            if not d.end:
                d.methods.pop('~', None)

    def defaults(self, d):
        """The values of fields that `new` need not give: constants, like those of globals."""
        d.defaults = {}
        for fname, ft in d.rfields:
            node = d.info[fname].default
            if node is not None and d.info[fname].owner is d:
                self.mod, self.const_ctx, self.scopes = d.mod, True, []
                d.defaults[fname] = self.coerce(self.ex(node, ft), ft, node.pos, f"field `{fname}`")
                self.const_ctx = False

    def signature(self, f):
        recv = None
        if f.recv:
            recv = self.mod.scope.get(f.recv)
            if recv is not None and recv.kind == 'Class' and not hasattr(f, 'access'):
                self.err("the functions of a class are written inside it", f.pos, f"move `{f.name}` into `class {f.recv} {{ }}`")
            if recv is None or recv.kind not in ('Struct', 'Enum', 'Class'):
                self.err(f"`{f.recv}` is not a struct or enum declared in this module", f.pos,
                         "methods live in the same module as their type")
            if f.name in recv.methods:
                self.err(f"`{f.recv}` already has a method `{f.name}`", f.pos)
            recv.methods[f.name] = f
        f.self_kind, f.rparams, seen = None, [], set()
        for idx, (pname, pt, pp) in enumerate(f.params):
            if pname == 'self':
                if idx != 0 or recv is None:
                    self.err("`self` is only allowed as the first parameter of a method", pp)
                rt = NamedT(recv)
                t = rt if pt is None else self.rtype(pt)
                if t == rt:
                    f.self_kind = 'val'
                elif t == PtrT(rt) and recv.kind != 'Class':
                    f.self_kind = 'ptr'
                elif recv.kind == 'Class':
                    self.err("`self` of a class is just `self`: it already refers to the object", pp)
                else:
                    self.err(f"`self` must be `{recv.name}` or `*{recv.name}`", pp)
            else:
                t = self.rtype(pt)
            if pname in seen and pname != '_':
                self.err(f"parameter `{pname}` appears twice", pp)
            if t == VOID:
                self.err("a parameter can't be void", pp)
            seen.add(pname)
            f.rparams.append((pname, t))
        f.rret = self.rtype(f.ret) if f.ret else VOID
        if f.kind == 'Extern':
            for t in [t for _, t in f.rparams] + [f.rret]:
                if mentions_class(t, set()):
                    self.err(f"a C function can't work with a {tstr(t)}", f.pos, "objects are counted, and C knows nothing of that")

    def ensure_global(self, g):
        if g.state == 'done':
            return
        if g.state == 'busy':
            self.err(f"`{g.name}` is defined in terms of itself", g.pos)
        g.state = 'busy'
        saved = (self.mod, self.const_ctx, self.scopes)
        self.mod, self.const_ctx, self.scopes = g.mod, True, []
        try:
            ty = self.rtype(g.ty) if g.ty else None
            v = self.ex(g.init, ty)
            if ty is None:
                if g.const and v.ty in (UINT, UFLOAT):
                    g.untyped, g.state = v, 'done'
                    return
                ty = self.concretize(v, g.init.pos).ty
            if ty == VOID:
                self.err("a global can't be void", g.pos)
            g.value, g.rty = self.coerce(v, ty, g.init.pos), ty
            if g.const:
                g.cval = g.value
            self.setup.append(g)
        finally:
            self.mod, self.const_ctx, self.scopes = saved
        g.state = 'done'

    def check_main(self, m):
        f = m.scope.get('main')
        if f is None or f.kind != 'Fn':
            self.err(f"`{m.path}` has no `fn main`")
        if f.rparams and (len(f.rparams) != 1 or f.rparams[0][1] != SliceT(STR)):
            self.err("`main` takes no parameters, or `args: []str`", f.pos)
        r = f.rret
        if not (r in (VOID, I32) or (isinstance(r, ResT) and r.val in (VOID, I32))):
            self.err("`main` must return nothing, i32, `!E` or `i32 ! E`", f.pos)
        return f

    def check_sizes(self):
        """T-10: no type contains itself by value."""
        state = {}

        def visit(t, pos):
            if state.get(t) == 'done':
                return
            if state.get(t) == 'busy':
                self.err(f"type `{tstr(t)}` contains itself by value", pos,
                         "use a pointer (`*T`) or a slice (`[]T`) to break the cycle")
            state[t] = 'busy'
            for part in by_value(t):
                visit(part, pos)
            state[t] = 'done'
        for m in self.modules.values():
            for d in m.items:
                if d.kind in ('Struct', 'Enum'):
                    visit(NamedT(d), d.pos)

    # ---- types ----
    def rtype(self, t):
        k = t.kind
        if k == 'TPtr':
            return PtrT(self.rtype(t.elem))
        if k == 'TOpt':
            e = self.rtype(t.elem)
            if not isinstance(e, (PtrT, FnT)) and not is_class(e):
                self.err(f"only a pointer, a function or an object can be nullptr, not a {tstr(e)}", t.pos,
                         f"for a value that may be missing, use an error union such as `{tstr(e)} ! Error`")
            return OptT(e)
        if k == 'TSlice':
            e = self.rtype(t.elem)
            if e == VOID:
                self.err("a slice of void isn't a thing", t.pos)
            return SliceT(e)
        if k == 'TArray':
            e = self.rtype(t.elem)
            if e == VOID or t.n == 0:
                self.err("arrays need a non-void element type and a length above zero", t.pos)
            return ArrT(t.n, e)
        if k == 'TResult':
            e = self.rtype(t.err)
            if e == VOID:
                self.err("the error type of `T ! E` can't be void", t.pos)
            return ResT(self.rtype(t.val), e)
        if k == 'TFn':
            params = tuple(self.rtype(p) for p in t.params)
            if VOID in params:
                self.err("a parameter can't be void", t.pos)
            return FnT(params, self.rtype(t.ret) if t.ret else VOID)
        if len(t.path) == 1 and t.path[0] in PRIMS:
            return Prim(t.path[0])
        if len(t.path) == 1 and t.path[0] in ALIASES and t.path[0] not in self.mod.scope:
            name = t.path[0]
            if self.in_extern:
                self.err(f"`{name}` means {ALIASES[name]} in C♭ and can't be used in an `extern` declaration",
                         t.pos, EXTERN_ALIAS_WHY[name])
            return Prim(ALIASES[name])
        d = self.lookup_type_path(t.path, t.pos)
        if d.kind in ('Struct', 'Enum', 'Class'):
            return NamedT(d)
        self.err(f"`{'.'.join(t.path)}` is not a type", t.pos)

    def lookup_type_path(self, path, pos):
        if len(path) == 1:
            d = self.mod.scope.get(path[0])
            if d is None:
                if path[0] in self.mod.imports:
                    self.err(f"`{path[0]}` is a module, not a type", pos)
                self.err(f"unknown type `{path[0]}`", pos, C_TYPE_HINTS.get(path[0]))
            return d
        if len(path) == 2:
            m = self.mod.imports.get(path[0])
            if m is None:
                self.err(f"unknown module `{path[0]}`", pos, f"add `import {path[0]};` at the top of the file")
            d = m.scope.get(path[1])
            if d is None:
                self.err(f"module `{m.name}` has no `{path[1]}`", pos)
            self.check_pub(d, pos)
            return d
        self.err("a type path is at most `module.Type`", pos)

    def friends(self, names):
        """The classes and functions that `friend` or `mutable` names."""
        out = []
        for path, pos in names:
            m = self.mod
            if len(path) == 2:
                m = m.imports.get(path[0])
                if m is None:
                    self.err(f"unknown module `{path[0]}`", pos, f"add `import {path[0]};` at the top of the file")
            d = m.scope.get(path[-1]) if len(path) < 3 else None
            if d is None or d.kind not in ('Fn', 'Struct', 'Enum', 'Class'):
                self.err(f"`{'.'.join(path)}` is not a class or a function", pos)
            self.check_pub(d, pos)
            out.append(d)
        return out

    def within(self, d, heirs, trusted=()):
        """Is this code in class d (heirs: or in one that comes from it), or trusted by it, be it only with this field?"""
        return any(w in trusted or any(w is c or w in c.trusted for c in (d.heirs if heirs else [d])) for w in self.who)

    def denied(self, v, pos):
        """The error for changing a place that lies in a field of an object, if it does."""
        while isinstance(v, Field) or (isinstance(v, Index) and isinstance(v.base.ty, ArrT)):
            v = v.base
        if not isinstance(v, ObjField):
            return
        info = v.obj.ty.decl.info[v.name]
        d = info.owner
        if info.how == 'const':
            self.err(f"access denied: `{v.name}` is `const` in class `{d.name}`, so it stays as `new` made it", pos)
        who = ' and '.join([f"`{d.name}`"] + ["its children"] * (len(d.heirs) > 1) + [f"`{w.name}`" for w in info.trusted])
        self.err(f"access denied: `{v.name}` of a `{d.name}` can only be changed by {who}", pos)

    def check_access(self, d, name, access, pos, trusted=()):
        if access != 'public' and not self.within(d, access == 'protected', trusted):
            self.err(f"`{name}` is {access} in class `{d.name}`", pos,
                     "what is in a class is private unless it says `public`" if access == 'private' else None)

    def check_method(self, d, f, pos):
        if d.kind == 'Class':
            self.check_access(f.mod.scope[f.recv], f.name, f.access, pos)
        else:
            self.check_pub(f, pos)

    def check_pub(self, d, pos):
        if d.mod is not self.mod and not d.pub:
            self.err(f"`{d.name}` is private to module `{d.mod.name}`", pos, "mark it `pub` there to export it")

    # ---- coercion ----
    def concretize(self, v, pos):
        """Give a literal that has no context its default type (V-1, V-2)."""
        if v.ty == NULLT:
            self.err("`nullptr` needs a known type here", pos, "e.g. `let p: ?*Node = nullptr;`")
        if v.ty == UINT:
            for t in (I32, I64, U64):
                lo, hi = int_range(t)
                if lo <= v.const <= hi:
                    return IntLit(t, v.pos, v.const, const=v.const)
            self.err(f"integer literal {v.const} doesn't fit in any integer type", pos)
        return self.coerce(v, F64, pos) if v.ty == UFLOAT else v

    def coerce(self, v, to, pos, what=None):
        """v as a value of type `to`, by the implicit conversions of V-1, V-2 and V-4."""
        f = v.ty
        if f == to:
            return v
        if f == UINT:
            if is_int(to):
                lo, hi = int_range(to)
                if not lo <= v.const <= hi:
                    self.err(f"integer literal {v.const} doesn't fit in {to.name} (range {lo}..{hi})", pos)
                return IntLit(to, v.pos, v.const, const=v.const)
            if is_float(to):
                x = float_const(v.const, to)
                return FloatLit(to, v.pos, x, str(v.const), const=x)
        if f == UFLOAT and is_float(to):
            x = float_const(v.const, to)
            return FloatLit(to, v.pos, x, v.text, const=x)
        if f == NULLT and isinstance(to, OptT):
            return Null(to, v.pos)
        if f == NULLT and (isinstance(to, (PtrT, FnT)) or is_class(to)):
            self.err(f"a {tstr(to)} can't be nullptr", pos, f"write ?{tstr(to)} for one that may be")
        if isinstance(f, OptT) and (f.elem == to or (is_class(to) and goes_up(f.elem, to))):
            self.may_be_null(v, pos)
        if (is_int(f) and is_int(to) and widens(f, to)) or (f == F32 and to == F64) or to == OptT(f) or goes_up(f, to):
            return Widen(to, v.pos, v, const=v.const)
        if is_num(f) and is_num(to):
            if is_int(f) and is_int(to):
                sf, bf = INT_INFO[f.name]
                st, bt = INT_INFO[to.name]
                why = ("it could lose high bits" if bt < bf else
                       "a negative value has no unsigned form" if sf and not st else
                       "a large unsigned value would overflow the signed type")
            elif is_float(f) and is_float(to):
                why = "it could lose precision"
            else:
                why = "int <-> float conversions are always explicit"
            self.err(f"cannot implicitly convert {tstr(f)} to {tstr(to)} ({why})", pos,
                     f"C would convert silently; in C♭ write `as {tstr(to)}` if you mean it")
        where = f" for {what}" if what else ""
        self.err(f"type mismatch{where}: expected {tstr(to)}, found {tstr(f)}", pos, self.down(f, to))

    @staticmethod
    def down(f, to):
        """What to say to someone who has an f and needs a `to`, which some of them are."""
        if is_ref(f) and is_ref(to):
            x, y = (t.elem if isinstance(t, OptT) else t for t in (f, to))
            if x.decl in y.decl.line and x != y:
                return f"`match` finds out what it is: `match ... {{ {y.decl.name}(x) => {{ ... }} _ => {{ }} }}`"
        return None

    def may_be_null(self, v, pos):
        """The error for using a ?*T or ?fn as if it were there."""
        what = f"`{v.local.name}`" if isinstance(v, LocalRef) else f"this {tstr(v.ty)}"
        if isinstance(v, LocalRef) and v.local.name not in self.never_known:
            note = f"check it first: `if {v.local.name} != nullptr {{ ... }}`"
        else:
            note = "only a local variable that nothing else can change can be checked: `let x = ...; if x != nullptr { ... }`"
        self.err(f"{what} may be nullptr", pos, note)

    def literal(self, n, pos):
        """An untyped integer. V-3 arithmetic is exact, but not endless."""
        if abs(n) >= 1 << 512:
            self.err("this literal arithmetic goes past 512 bits", pos)
        return IntLit(UINT, pos, n, const=n)

    def unify(self, l, r, op, pos):
        a, b = l.ty, r.ty
        if a == b:
            return a
        if a in (UINT, UFLOAT) and b not in (UINT, UFLOAT):
            return b
        if b in (UINT, UFLOAT) and a not in (UINT, UFLOAT):
            return a
        if is_int(a) and is_int(b):
            if widens(a, b):
                return b
            if widens(b, a):
                return a
            self.err(f"`{op}` mixes {a.name} and {b.name}", pos,
                     "C would silently convert one side (the classic `-1 < 0u` is false); cast one side with `as`")
        if is_float(a) and is_float(b):
            return F64
        self.err(f"`{op}` can't combine {tstr(a)} and {tstr(b)}", pos)

    # ---- scopes ----
    def lookup_local(self, name):
        for sc in reversed(self.scopes):
            if name in sc:
                return sc[name]
        return None

    def declare(self, name, ty, mut, pos):
        if name == '_':
            return None
        if name in self.scopes[-1]:
            self.err(f"`{name}` is already declared in this scope", pos,
                     "C♭ allows shadowing only from an inner block")
        loc = self.scopes[-1][name] = Local(name, ty, mut)
        return loc

    def path_target(self, e):
        """Does this Name/Field chain name a module or a type (rather than a value)?"""
        if e.kind == 'Name':
            if self.lookup_local(e.name):
                return None
            d = self.mod.scope.get(e.name)
            if d is not None:
                return ('type', d) if d.kind in ('Struct', 'Enum', 'Class') else None
            m = self.mod.imports.get(e.name)
            return ('module', m) if m else None
        if e.kind == 'Field':
            t = self.path_target(e.e)
            if t and t[0] == 'module':
                d = t[1].scope.get(e.name)
                if d is None:
                    self.err(f"module `{t[1].name}` has no `{e.name}`", e.pos)
                self.check_pub(d, e.pos)
                if d.kind in ('Struct', 'Enum', 'Class'):
                    return ('type', d)
        return None

    # ========================================================================
    # Expressions
    # ========================================================================
    def ex(self, e, expect=None):
        fn = getattr(self, 'ex_' + e.kind, None)
        if fn is None:
            self.err("this isn't an expression", e.pos)
        return fn(e, expect)

    def ex_Int(self, e, expect):
        return self.literal(e.val, e.pos)

    def ex_Float(self, e, expect):
        return FloatLit(UFLOAT, e.pos, float(e.text), e.text, const=float(e.text))

    def ex_Bool(self, e, expect):
        return self.bool_val(e.val, e.pos)

    @staticmethod
    def bool_val(b, pos):
        return BoolLit(BOOL, pos, b, const=b)

    def ex_Str(self, e, expect):
        return StrLit(STR, e.pos, bytes(e.data), const=bytes(e.data))

    def ex_CStr(self, e, expect):
        return TextPtr(PtrT(U8), e.pos, bytes(e.data), False)

    def ex_WStr(self, e, expect):
        try:
            bytes(e.data).decode('utf-8')
        except UnicodeDecodeError:
            self.err('this w"..." text isn\'t valid UTF-8, so it has no UTF-16 form', e.pos,
                     "write the character itself: `\\x` escapes above 7F are single bytes")
        return TextPtr(PtrT(U16), e.pos, bytes(e.data), True)

    def ex_Zero(self, e, expect):
        if expect is None:
            self.err("`zero` needs a known type here", e.pos, "e.g. `var buf: [64]u8 = zero;`")
        if expect == VOID:
            self.err("void has no values, so it has no zero", e.pos)
        self.check_zero(expect, "`zero`", e.pos)
        return self.zero_const(expect, e.pos) if self.const_ctx else Zero(expect, e.pos)

    def ex_Null(self, e, expect):
        return Null(NULLT, e.pos)

    def check_zero(self, t, what, pos):
        """All-zero bits are a fine value of most types, but not of a pointer that has to point at something."""
        bad = no_zero(t, set())
        if bad:
            self.err(f"{what} would make a {tstr(bad)} that is nullptr", pos, f"write ?{tstr(bad)} for one that may be")

    def zero_const(self, t, pos):
        if is_int(t):
            return IntLit(t, pos, 0, const=0)
        if t == BOOL:
            return self.bool_val(False, pos)
        c = None
        if is_float(t):
            c = 0.0
        elif t == STR:
            c = b''
        elif isinstance(t, NamedT) and t.decl.kind == 'Struct':
            c = {f: self.zero_const(ft, pos) for f, ft in t.decl.rfields}
        elif isinstance(t, NamedT) and t.decl.unit_only:
            c = ('variant', 0)
        return Zero(t, pos, const=c)

    def deref(self, v, pos):
        if isinstance(v.ty, OptT):
            self.may_be_null(v, pos)
        if self.const_ctx:
            self.err("pointers can't be followed in a global's initial value", pos)
        if v.ty.elem == VOID:
            self.err("a *void can't be followed, because it doesn't say what it points at", pos,
                     "cast it first, e.g. `p as *u8`")
        return Deref(v.ty.elem, pos, v, lv=True, mut=True)

    def ex_Name(self, e, expect):
        loc = self.lookup_local(e.name)
        if loc:
            v = LocalRef(loc.ty, e.pos, loc, lv=True, mut=loc.mut)
            return Known(loc.ty.elem, e.pos, v) if loc in self.known else v
        d = self.mod.scope.get(e.name)
        if d is not None:
            return self.item_value(d, e.pos)
        if e.name in self.mod.imports:
            self.err(f"`{e.name}` is a module; name something inside it, like `{e.name}.thing`", e.pos)
        if e.name in BUILTINS:
            self.err(f"`{e.name}` is a builtin function; call it", e.pos)
        if e.name in PRIMS or e.name in ALIASES:
            self.err(f"`{e.name}` is a type, not a value", e.pos)
        self.err(f"unknown name `{e.name}`", e.pos, NAME_HINTS.get(e.name))

    def item_value(self, d, pos):
        if d.kind == 'Global':
            self.ensure_global(d)
            if d.untyped is not None:
                return d.untyped
            if self.const_ctx:
                if d.cval is None:
                    self.err("a global's initial value can only use literals and constants", pos,
                             f"`{d.name}` is a `var`, which can change")
                return d.cval
            return GlobalRef(d.rty, pos, d, lv=True, mut=not d.const)
        if d.kind in ('Fn', 'Extern'):
            return self.fn_value(d, pos)
        self.err(f"`{d.name}` is a type, not a value", pos)

    @staticmethod
    def fn_value(d, pos):
        return FnRef(FnT(tuple(t for _, t in d.rparams), d.rret), pos, d)

    def ex_Field(self, e, expect):
        tgt = self.path_target(e.e)
        if tgt:
            kind, obj = tgt
            if kind == 'module':
                d = obj.scope.get(e.name)
                if d is None:
                    self.err(f"module `{obj.name}` has no `{e.name}`", e.pos)
                self.check_pub(d, e.pos)
                return self.item_value(d, e.pos)
            if obj.kind == 'Enum':
                for vname, fields in obj.rvariants:
                    if vname == e.name:
                        if fields:
                            self.err(f"`{obj.name}.{vname}` carries data; write `{obj.name}.{vname}(...)`", e.pos)
                        return self.enum_value(obj, vname, [], e.pos)
                if e.name not in obj.methods:
                    self.err(f"enum `{obj.name}` has no variant `{e.name}`", e.pos)
            if e.name in obj.methods:
                self.check_method(obj, obj.methods[e.name], e.pos)
                self.has_body(obj.methods[e.name], e.pos)
                return self.fn_value(obj.methods[e.name], e.pos)
            self.err(f"type `{obj.name}` has no member `{e.name}`", e.pos)
        return self.field_of(self.ex(e.e), e.name, e.pos)

    def field_of(self, v, name, pos):
        if isinstance(v.ty, OptT) and is_class(v.ty.elem):
            self.may_be_null(v, pos)
        if isinstance(v.ty, (PtrT, OptT)):
            v = self.deref(v, pos)
        t = v.ty
        if is_class(t):
            d, ft = t.decl, dict(t.decl.rfields).get(name)
            if ft is None:
                self.err(f"class `{d.name}` has no field `{name}`", pos, "it's a function, so call it" if name in d.methods else None)
            info = d.info[name]
            self.check_access(info.owner, name, info.access, pos, info.trusted)
            mut = info.how is None or (info.how == 'immutable' and self.within(info.owner, True, info.trusted))
            return ObjField(ft, pos, v, name, lv=True, mut=mut)
        if isinstance(t, NamedT) and t.decl.kind == 'Struct':
            for fname, ft in t.decl.rfields:
                if fname == name:
                    if self.const_ctx:
                        return v.const[fname]
                    return Field(ft, pos, v, fname, lv=v.lv, mut=v.mut)
            hint = "it's a method, so call it" if name in t.decl.methods else None
            self.err(f"struct `{t.decl.name}` has no field `{name}`", pos, hint)
        if name == 'len' and (t == STR or isinstance(t, ArrT)) and self.const_ctx:
            n = len(v.const) if t == STR else t.n
            return IntLit(USIZE, pos, n, const=n)
        if isinstance(t, SliceT) and self.const_ctx:
            self.err("a slice can't be read in a global's initial value", pos)
        if name == 'len' and (t == STR or isinstance(t, (ArrT, SliceT))):
            return Len(USIZE, pos, v)
        if name == 'ptr' and isinstance(t, SliceT):
            return SlicePtr(PtrT(t.elem), pos, v)
        if isinstance(t, NamedT):
            self.err(f"`{t.decl.name}` is an enum; its payloads are read with `match`", pos)
        self.err(f"{tstr(t)} has no field `{name}`", pos)

    def enum_value(self, d, vname, vals, pos):
        const = ('variant', [vn for vn, _ in d.rvariants].index(vname)) if d.unit_only else None
        return EnumLit(NamedT(d), pos, d, vname, vals, const=const)

    def ex_StructLit(self, e, expect):
        tgt = self.path_target(e.path)
        if not tgt or tgt[0] != 'type':
            self.err("this isn't a struct type", e.pos)
        d = tgt[1]
        if d.kind == 'Class':
            self.err(f"`{d.name}` is a class; make an object with `new {d.name}{{...}}`", e.pos)
        if d.kind != 'Struct':
            self.err(f"`{d.name}` is an enum; build one with `{d.name}.Variant`", e.pos)
        given, ftypes = {}, dict(d.rfields)
        for name, val, fp in e.fields:
            if name in given:
                self.err(f"field `{name}` is given twice", fp)
            if name not in ftypes:
                self.err(f"struct `{d.name}` has no field `{name}`", fp)
            ft = ftypes[name]
            given[name] = self.coerce(self.ex(val, ft), ft, val.pos, f"field `{name}`")
        missing = [f for f, _ in d.rfields if f not in given]
        if missing:
            self.err(f"`{d.name}` literal is missing {', '.join('`' + m + '`' for m in missing)}", e.pos,
                     "C♭ never leaves fields uninitialized; write `field: zero` for an explicit zero")
        return StructLit(NamedT(d), e.pos, d, list(given.items()), const=given if self.const_ctx else None)

    def ex_New(self, e, expect):
        if self.const_ctx:
            self.err("`new` isn't allowed in a global's initial value", e.pos)
        tgt = self.path_target(e.path)
        if not tgt or tgt[0] != 'type':
            self.err("this isn't a class", e.pos)
        d = tgt[1]
        if d.kind != 'Class':
            self.err(f"`{d.name}` is not a class, so it needs no `new`", e.pos, f"a {d.kind.lower()} is a value: write `{d.name}{{...}}`"
                     if d.kind == 'Struct' else None)
        for f in d.slots:
            if not f.body:
                self.err(f"a `{d.name}` can't be made: its function `{f.name}` has no body", e.pos,
                         f"make one of a child class that has `override fn {f.name}`")
        given, ftypes = {}, dict(d.rfields)
        for name, val, fp in e.fields:
            if name in given:
                self.err(f"field `{name}` is given twice", fp)
            if name not in ftypes:
                self.err(f"class `{d.name}` has no field `{name}`", fp)
            info = d.info[name]
            self.check_access(info.owner, name, info.access, fp, info.trusted)
            ft = ftypes[name]
            given[name] = self.coerce(self.ex(val, ft), ft, val.pos, f"field `{name}`")
        missing = [f for f, _ in d.rfields if f not in given and f not in d.info[f].owner.defaults]
        for f in missing:
            i = d.info[f]
            if i.access == 'public' or self.within(i.owner, i.access == 'protected', i.trusted):
                continue
            if i.owner is d:
                self.err(f"only `{d.name}`'s own functions can make one: `{f}` is {i.access} and has no default", e.pos,
                         f"give the field a value, as in `{f}: ... = 0`, or write a `public fn` in the class that makes one")
            self.err(f"a `{d.name}` can't be made here: `{f}` is {i.access} in `{i.owner.name}` and has no default", e.pos,
                     f"give the field a value there, as in `{f}: ... = 0`" + (", or make it `protected`" if i.access == 'private' else ""))
        if missing:
            self.err(f"`new {d.name}` is missing {', '.join('`' + m + '`' for m in missing)}", e.pos)
        values = list(given.items()) + [(f, d.info[f].owner.defaults[f]) for f, _ in d.rfields if f not in given]
        return New(NamedT(d), e.pos, d, values)

    def ex_ArrayLit(self, e, expect):
        first = []
        if isinstance(expect, ArrT):
            et = expect.elem
            if len(e.elems) != expect.n:
                self.err(f"{tstr(expect)} needs {expect.n} elements, found {len(e.elems)}", e.pos)
        else:
            if not e.elems:
                self.err("an empty array literal needs a known type", e.pos)
            first = [self.ex(e.elems[0])]
            et = self.concretize(first[0], e.elems[0].pos).ty
            if et == VOID:
                self.err("this produces no value, so it can't be an array element", e.elems[0].pos)
        vals = [self.coerce(v, et, x.pos) for v, x in
                zip(first + [self.ex(x, et) for x in e.elems[len(first):]], e.elems)]
        return ArrayLit(ArrT(len(e.elems), et), e.pos, vals)

    def ex_Un(self, e, expect):
        op = e.op
        if op == '&':
            v = self.ex_raw(e.e)
            if not v.lv:
                self.err("`&` needs a variable, field or element", e.pos)
            if not v.mut:
                self.denied(v, e.pos)
                self.err("can't take `&` of an immutable value", e.pos,
                         "`let` bindings and parameters never change; declare it with `var` to hand out a pointer")
            return AddrOf(PtrT(v.ty), e.pos, v)
        if op == '*':
            v = self.ex(e.e)
            if not isinstance(v.ty, (PtrT, OptT)):
                self.err(f"can't dereference {tstr(v.ty)}; it isn't a pointer", e.pos)
            return self.deref(v, e.pos)
        v = self.ex(e.e, expect)
        t = v.ty
        if op == '-':
            if t == UINT:
                return self.literal(-v.const, e.pos)
            if t == UFLOAT:
                return FloatLit(UFLOAT, e.pos, -v.const, f"(-{v.text})", const=-v.const)
            if is_float(t):
                return Unary(t, e.pos, op, v, const=None if v.const is None else -v.const)
            if is_int(t):
                if not is_signed(t):
                    self.err(f"can't negate an unsigned {t.name}", e.pos)
                if self.const_ctx:
                    return self.int_const(-self.known_value(v, e.pos), t, e.pos, f"-({v.const})")
                return Unary(t, e.pos, op, v)
            self.err(f"can't negate {tstr(t)}", e.pos)
        if op == '!':
            if t != BOOL:
                self.err(f"`!` needs a bool, found {tstr(t)}", e.pos,
                         "C♭ has no truthiness; compare explicitly, e.g. `x == 0`")
            return self.bool_val(not v.const, e.pos) if self.const_ctx else Unary(BOOL, e.pos, op, v)
        if t == UINT:
            if not is_int(expect):
                self.err("`~` on a literal needs a known integer type", e.pos, "e.g. `~(0x0F as u8)`")
            v, t = self.coerce(v, expect, e.pos), expect
        if not is_int(t):
            self.err(f"`~` needs an integer, found {tstr(t)}", e.pos)
        if self.const_ctx:
            return self.int_const(wrap_int(~self.known_value(v, e.pos), t), t, e.pos)
        return Unary(t, e.pos, op, v)

    # ---- typed arithmetic in a global's initial value: done here, exactly, so it can't wrap unseen ----
    def known_value(self, v, pos):
        if v.const is None:
            self.err("this value isn't known at compile time, so a global's initial value can't compute with it", pos)
        return v.const

    def int_const(self, n, t, pos, shown=None):
        lo, hi = int_range(t)
        if not lo <= n <= hi:
            self.err(f"integer overflow in a constant: {shown or n} does not fit in {t.name}", pos)
        return IntLit(t, pos, n, const=n)

    def const_arith(self, op, a, b, t, pos):
        if op in ('<<', '>>'):
            bits = INT_INFO[t.name][1]
            if not 0 <= b < bits:
                self.err(f"shift by {b} is too far for {t.name}", pos)
            return self.int_const(wrap_int(a << b, t) if op == '<<' else a >> b, t, pos)
        if op in ('/', '%') and b == 0:
            self.err("division by zero in a constant", pos)
        n = self.int_arith(op, a, b)
        return self.int_const(wrap_int(n, t) if len(op) == 2 else n, t, pos, f"{a} {op} {b}")

    @staticmethod
    def int_arith(op, a, b):
        """The exact result. `+% -% *%` still have to be wrapped to a type."""
        return {'+': lambda: a + b, '-': lambda: a - b, '*': lambda: a * b,
                '/': lambda: trunc_div(a, b), '%': lambda: a - b * trunc_div(a, b),
                '&': lambda: a & b, '|': lambda: a | b, '^': lambda: a ^ b}[op[0]]()

    @staticmethod
    def compare(op, a, b):
        return {'==': a == b, '!=': a != b}[op] if op in ('==', '!=') else \
               {'<': a < b, '<=': a <= b, '>': a > b, '>=': a >= b}[op]

    def ex_Bin(self, e, expect):
        op = e.op
        if op in ('&&', '||'):
            l, before = self.ex(e.l, BOOL), self.known
            self.known = before | self.facts(l, op == '&&')        # what the right side can count on
            r = self.ex(e.r, BOOL)
            self.known = before
            for side, node in ((l, e.l), (r, e.r)):
                if side.ty != BOOL:
                    self.err(f"`{op}` needs bools, found {tstr(side.ty)}", node.pos,
                             "C♭ has no truthiness; compare explicitly")
            if self.const_ctx:
                return self.bool_val((l.const and r.const) if op == '&&' else (l.const or r.const), e.pos)
            return Logic(BOOL, e.pos, op, l, r)
        sub = expect if op not in CMP_OPS and op not in ('<<', '>>') else None
        if op in ('==', '!=') and 'Null' in (e.l.kind, e.r.kind):
            return self.null_test(op, self.ex_raw(e.l), self.ex_raw(e.r), e.pos)
        return self.binop(op, self.ex(e.l, sub), self.ex(e.r, sub), e.pos, expect)

    def ex_raw(self, e):
        """ex(), but a local is what it was declared to be, whatever is known of it here."""
        before, self.known = self.known, set() if e.kind == 'Name' else self.known
        v = self.ex(e)
        self.known = before
        return v

    def null_test(self, op, l, r, pos):
        v = r if l.ty == NULLT else l
        if isinstance(v.ty, (PtrT, FnT)):
            self.err(f"a {tstr(v.ty)} is never nullptr", pos, f"?{tstr(v.ty)} is the type of one that may be")
        if not isinstance(v.ty, OptT) and not is_class(v.ty):
            self.err(f"`{op}` can't combine {tstr(l.ty)} and {tstr(r.ty)}", pos)
        if self.const_ctx:
            self.known_value(v, pos)
        t = OptT(v.ty) if is_class(v.ty) else v.ty          # whether an object has ended can always be asked
        return Binary(BOOL, pos, op, self.coerce(l, t, pos), self.coerce(r, t, pos))

    def binop(self, op, l, r, pos, expect=None):
        if op in ('<<', '>>'):
            return self.shift(op, l, r, pos, expect)
        if l.ty == UINT and r.ty == UINT:
            a, b = l.const, r.const
            if op in CMP_OPS:
                return self.bool_val(self.compare(op, a, b), pos)
            if op in ('/', '%') and b == 0:
                self.err("division by zero", pos)
            return self.literal(self.int_arith(op, a, b), pos)
        if {l.ty, r.ty} == {UINT, UFLOAT}:
            l, r = [FloatLit(UFLOAT, x.pos, float(x.const), f"{x.const}.0", const=float(x.const)) if x.ty == UINT else x
                    for x in (l, r)]
        if l.ty == UFLOAT and r.ty == UFLOAT:
            if op in CMP_OPS:
                return self.bool_val(self.compare(op, l.const, r.const), pos)
            if op in ('+', '-', '*', '/'):
                x = self.float_arith(op, l.const, r.const, F64)
                return FloatLit(UFLOAT, pos, x, f"({l.text} {op} {r.text})", const=x)
            self.err(f"`{op}` doesn't apply to float literals", pos)
        if op in ('==', '!=') and l.ty == r.ty:
            t = l.ty
            if t in (STR, BOOL) or isinstance(t, (PtrT, FnT, OptT)) or is_class(t) or (isinstance(t, NamedT) and t.decl.kind == 'Enum'
                                                           and t.decl.unit_only):
                if self.const_ctx:
                    return self.bool_val(self.compare(op, self.known_value(l, pos), self.known_value(r, pos)), pos)
                return Binary(BOOL, pos, op, l, r)
            if isinstance(t, NamedT):
                how = "use `match`" if t.decl.kind == 'Enum' else "compare the fields, or write an `eq` method"
                self.err(f"`{op}` isn't defined for {t.decl.name}", pos,
                         f"C♭ has no operator overloading; {how}")
        if op in ('==', '!=') and (OptT(l.ty) == r.ty or OptT(r.ty) == l.ty):
            t = r.ty if isinstance(r.ty, OptT) else l.ty           # a *T with a ?*T
            return self.binop(op, self.coerce(l, t, pos), self.coerce(r, t, pos), pos, expect)
        if op in ('==', '!=') and is_ref(l.ty) and is_ref(r.ty):       # of a class and one that comes from it
            a, b = (x.ty.elem if isinstance(x.ty, OptT) else x.ty for x in (l, r))
            t = b if b.decl in a.decl.line else a if a.decl in b.decl.line else None
            if t:
                t = OptT(t) if isinstance(l.ty, OptT) or isinstance(r.ty, OptT) else t
                return Binary(BOOL, pos, op, self.coerce(l, t, pos), self.coerce(r, t, pos))
        t = self.unify(l, r, op, pos)
        l, r = self.coerce(l, t, pos), self.coerce(r, t, pos)
        if op in CMP_OPS:
            if not is_num(t):
                self.err(f"`{op}` doesn't apply to {tstr(t)}", pos)
            if self.const_ctx:
                return self.bool_val(self.compare(op, self.known_value(l, pos), self.known_value(r, pos)), pos)
            return Binary(BOOL, pos, op, l, r)
        if op in ('&', '|', '^') and t == BOOL:
            if self.const_ctx:
                return self.bool_val({'&': l.const and r.const, '|': l.const or r.const, '^': l.const != r.const}[op], pos)
            return Binary(t, pos, op, l, r)
        if op in ('&', '|', '^') and not is_int(t):
            self.err(f"`{op}` needs integers, found {tstr(t)}", pos)
        if op in ('+%', '-%', '*%') and not is_int(t):
            self.err(f"wrapping `{op}` needs integers, found {tstr(t)}", pos)
        if is_int(t):
            if self.const_ctx:
                return self.const_arith(op, self.known_value(l, pos), self.known_value(r, pos), t, pos)
            return Binary(t, pos, op, l, r)
        if is_float(t):
            if op == '%':
                self.err("`%` doesn't apply to floats", pos, 'declare `extern "math.h" fn fmod(a: f64, b: f64) -> f64;`')
            const = self.float_arith(op, self.known_value(l, pos), self.known_value(r, pos), t) if self.const_ctx else None
            return Binary(t, pos, op, l, r, const=const)
        self.err(f"`{op}` doesn't apply to {tstr(t)}", pos)

    def shift(self, op, l, r, pos, expect):
        lt = l.ty
        if lt == UINT and r.ty == UINT:
            if r.const < 0 or r.const >= 64:
                self.err("shift amount must be 0..63", pos)
            return self.literal(l.const << r.const if op == '<<' else l.const >> r.const, pos)
        if lt == UINT:
            lt = expect if is_int(expect) else I32
        if not is_int(lt) or not (is_int(r.ty) or r.ty == UINT):
            self.err(f"`{op}` needs integers, found {tstr(l.ty)} and {tstr(r.ty)}", pos)
        l = self.coerce(l, lt, pos)
        if r.ty == UINT:
            if r.const < 0:
                self.err("negative shift amount", pos)
            r = self.coerce(r, U64, pos)
        if self.const_ctx:
            return self.const_arith(op, self.known_value(l, pos), self.known_value(r, pos), lt, pos)
        return Binary(lt, pos, op, l, r)

    @staticmethod
    def float_arith(op, a, b, t):
        a, b = float_const(a, t), float_const(b, t)
        if op == '/' and b == 0:
            return math.nan if a == 0 or a != a else math.copysign(math.inf, a) * math.copysign(1.0, b)
        return float_const({'+': lambda: a + b, '-': lambda: a - b, '*': lambda: a * b, '/': lambda: a / b}[op](), t)

    def ex_Cast(self, e, expect):
        to = self.rtype(e.ty)
        v = self.ex(e.e, to)
        f = v.ty
        if f == to:
            return v if self.const_ctx else Cast(to, e.pos, v, const=v.const)      # a Cast is not a place
        if goes_up(f, to):
            return self.coerce(v, to, e.pos)
        if is_ref(f) and is_ref(to):
            self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos, self.down(f, to))
        if f in (UINT, UFLOAT):
            v = self.concretize(v, e.pos)
            f = v.ty
            if is_pointer(to) and is_int(f):
                return Cast(to, e.pos, v)
        if (is_num(f) or f == BOOL) and is_num(to) and not (f == BOOL and is_float(to)):
            if not self.const_ctx:
                return Cast(to, e.pos, v)
            c = self.known_value(v, e.pos)
            if is_float(to):
                return Cast(to, e.pos, v, const=float_const(c, to))
            if is_float(f):
                if c != c or math.isinf(c):
                    self.err(f"{c} does not fit in {to.name}", e.pos)
                return self.int_const(math.trunc(c), to, e.pos, repr(c))
            return self.int_const(wrap_int(int(c), to), to, e.pos)
        if (is_pointer(f) and (is_pointer(to) or to in (USIZE, U64))) or (f in (USIZE, U64) and is_pointer(to)):
            return Cast(to, e.pos, v)
        if isinstance(f, OptT) and f.elem == to or OptT(f) == to:
            return Cast(to, e.pos, v)                          # of functions
        if isinstance(f, NamedT) and f.decl.kind == 'Enum' and f.decl.unit_only and is_int(to):
            if self.const_ctx:
                return self.int_const(wrap_int(self.known_value(v, e.pos)[1], to), to, e.pos)
            return Cast(to, e.pos, v)
        self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos)

    def index(self, node):
        v = self.ex(node, USIZE)
        if v.ty == UINT:
            if v.const < 0:
                self.err("negative index", node.pos)
            return self.coerce(v, USIZE, node.pos), v.const
        if not is_int(v.ty):
            self.err(f"an index must be an integer, found {tstr(v.ty)}", node.pos)
        return v, None

    def deref_container(self, b, pos):
        t = b.ty.elem if isinstance(b.ty, OptT) else b.ty
        if isinstance(t, PtrT) and (isinstance(t.elem, (SliceT, ArrT)) or t.elem == STR):
            return self.deref(b, pos)
        return b

    def ex_Index(self, e, expect):
        if self.const_ctx:
            self.err("indexing isn't allowed in a global's initial value", e.pos)
        b = self.deref_container(self.ex(e.e), e.pos)
        t = b.ty
        i, const = self.index(e.i)
        if isinstance(t, ArrT):
            if const is not None and const >= t.n:
                self.err(f"index {const} is out of bounds for {tstr(t)}", e.pos)
            return Index(t.elem, e.pos, b, i, lv=b.lv, mut=b.mut)
        if isinstance(t, SliceT):
            return Index(t.elem, e.pos, b, i, lv=True, mut=True)
        if t == STR:
            return Index(U8, e.pos, b, i, lv=True, mut=False)
        if isinstance(t, PtrT):
            self.err("C♭ has no pointer indexing or pointer arithmetic", e.pos,
                     "a pointer points at exactly one thing; use a slice (`[]T`) for many")
        self.err(f"can't index {tstr(t)}", e.pos)

    def ex_SliceOf(self, e, expect):
        if self.const_ctx:
            self.err("slicing isn't allowed in a global's initial value", e.pos)
        b = self.deref_container(self.ex(e.e), e.pos)
        t = b.ty
        lo = self.index(e.lo)[0] if e.lo else None
        hi = self.index(e.hi)[0] if e.hi else None
        if isinstance(t, ArrT):
            if not b.lv:
                self.err("only an array variable can be sliced", e.pos, "bind it with `let` first")
            return SliceOf(SliceT(t.elem), e.pos, b, lo, hi)
        if isinstance(t, SliceT) or t == STR:
            return SliceOf(t, e.pos, b, lo, hi)
        self.err(f"can't slice {tstr(t)}", e.pos)

    def ex_Try(self, e, expect):
        if self.in_defer:
            self.err("`try` can't be used inside `defer`", e.pos)
        if self.const_ctx:
            self.err("`try` isn't allowed in a global's initial value", e.pos)
        v = self.ex(e.e)
        if not isinstance(v.ty, ResT):
            self.err(f"`try` needs an error union (`T ! E`), found {tstr(v.ty)}", e.pos)
        fr = self.cur_fn.rret
        if not isinstance(fr, ResT):
            self.err(f"`try` hands the error to the caller, but `{self.cur_fn.name}` returns {tstr(fr)}", e.pos,
                     f"make it return `{tstr(fr)} ! {tstr(v.ty.err)}`, or handle the error here with `catch` or `match`")
        if fr.err != v.ty.err:
            self.err(f"`try` would pass up a {tstr(v.ty.err)} error, but `{self.cur_fn.name}` "
                     f"returns {tstr(fr.err)} errors", e.pos, "convert it with `match` first")
        return Try(v.ty.val, e.pos, v)

    def ex_Catch(self, e, expect):
        if self.const_ctx:
            self.err("`catch` isn't allowed in a global's initial value", e.pos)
        v = self.ex(e.e)
        if not isinstance(v.ty, ResT):
            self.err(f"`catch` needs an error union (`T ! E`), found {tstr(v.ty)}", e.pos)
        if v.ty.val == VOID:
            self.err("`catch` supplies a fallback value, but this returns no value", e.pos,
                     "use `match` with `ok`/`err` arms to handle the error")
        fb = self.ex(e.fallback, v.ty.val)
        fb = self.coerce(fb, v.ty.val, e.fallback.pos, "the `catch` fallback")
        return Catch(v.ty.val, e.pos, v, fb)

    # ---- calls ----
    def ex_Call(self, e, expect):
        c = e.callee
        if self.const_ctx:
            tgt = self.path_target(c.e) if c.kind == 'Field' else None
            if not (tgt and tgt[0] == 'type' and tgt[1].kind == 'Enum' and c.name in dict(tgt[1].rvariants)):
                self.err("calls aren't allowed in a global's initial value", e.pos)
        if c.kind == 'Name':
            if not self.lookup_local(c.name) and c.name not in self.mod.scope and c.name in BUILTINS:
                return getattr(self, 'builtin_' + c.name)(e, expect)
            loc = self.lookup_local(c.name)
            if loc:
                return self.call_value(self.ex(c), c.name, e)
            d = self.mod.scope.get(c.name)
            if d and d.kind in ('Fn', 'Extern'):
                return self.call(d, e.args, e.pos)
            if d and d.kind == 'Global':
                return self.call_value(self.ex(c), c.name, e)
            if d and d.kind == 'Struct':
                self.err(f"build a `{d.name}` with `{d.name}{{field: value, ...}}`", c.pos)
            if d:
                self.err(f"`{c.name}` isn't a function", c.pos)
            self.err(f"unknown function `{c.name}`", c.pos, NAME_HINTS.get(c.name))
        if c.kind == 'Field':
            tgt = self.path_target(c.e)
            if tgt and tgt[0] == 'module':
                d = tgt[1].scope.get(c.name)
                if d is None:
                    self.err(f"module `{tgt[1].name}` has no `{c.name}`", c.pos)
                self.check_pub(d, c.pos)
                if d.kind == 'Global':
                    return self.call_value(self.ex(c), c.name, e)
                if d.kind not in ('Fn', 'Extern'):
                    self.err(f"`{c.name}` isn't a function", c.pos)
                return self.call(d, e.args, e.pos)
            if tgt and tgt[0] == 'type':
                decl = tgt[1]
                if decl.kind == 'Enum':
                    for vname, fields in decl.rvariants:
                        if vname == c.name:
                            if len(e.args) != len(fields):
                                self.err(f"`{decl.name}.{vname}` takes {len(fields)} value(s), got {len(e.args)}", e.pos)
                            vals = [self.coerce(self.ex(a, ft), ft, a.pos, f"field `{fn}`")
                                    for a, (fn, ft) in zip(e.args, fields)]
                            return self.enum_value(decl, vname, vals, e.pos)
                f = decl.methods.get(c.name)
                if f is None:
                    self.err(f"`{decl.name}` has no method or variant `{c.name}`", c.pos)
                self.check_method(decl, f, c.pos)
                self.has_body(f, c.pos)
                return self.call(f, e.args, e.pos)         # this version, whatever the object is
            recv = self.ex(c.e)
            t = recv.ty.elem if isinstance(recv.ty, OptT) else recv.ty
            t = t.elem if isinstance(t, PtrT) else t
            if isinstance(t, NamedT) and c.name in t.decl.methods:
                f = t.decl.methods[c.name]
                self.check_method(t.decl, f, c.pos)
                if f.self_kind is None:
                    self.err(f"`{t.decl.name}.{c.name}` has no `self`; call it as `{t.decl.name}.{c.name}(...)`", c.pos)
                out = self.call(f, e.args, e.pos, self.receiver(recv, f, c.pos))
                if t.decl.kind == 'Class' and f.virt and (not f.body or any(h.slots[f.slot] is not f for h in t.decl.heirs)):
                    return CallVirtual(out.ty, out.pos, f, out.args)
                return out
            if isinstance(t, NamedT) and t.decl.kind in ('Struct', 'Class') and c.name in dict(t.decl.rfields):
                f = self.field_of(recv, c.name, c.pos)
                if not isinstance(f.ty, FnT) and not (isinstance(f.ty, OptT) and isinstance(f.ty.elem, FnT)):
                    self.err(f"`{c.name}` is a field of {t.decl.name}, not a method", c.pos)
                return self.call_value(f, c.name, e)
            self.err(f"{tstr(recv.ty)} has no method `{c.name}`", c.pos)
        return self.call_value(self.ex(c), None, e)

    def call_value(self, f, name, e):
        """Call what is in a variable, a field, an array..."""
        if isinstance(f.ty, OptT) and isinstance(f.ty.elem, FnT):
            self.may_be_null(f, e.callee.pos)
        if not isinstance(f.ty, FnT):
            if name is None:
                self.err(f"this is a {tstr(f.ty)}, so it can't be called", e.pos)
            self.err(f"`{name}` is a {tstr(f.ty)}, not a function", e.callee.pos)
        shown = f"`{name}`" if name else f"this {tstr(f.ty)}"
        if len(e.args) != len(f.ty.params):
            self.err(f"{shown} takes {len(f.ty.params)} argument(s), got {len(e.args)}", e.pos)
        vals = [self.coerce(self.ex(a, pt), pt, a.pos, f"argument {i + 1} of {shown}")
                for i, (a, pt) in enumerate(zip(e.args, f.ty.params))]
        return CallValue(f.ty.ret, e.pos, f, vals)

    def receiver(self, v, f, pos):
        """The receiver as the method's first argument."""
        tname = f.recv
        if isinstance(v.ty, OptT):
            self.may_be_null(v, pos)
        if f.self_kind == 'ptr':
            if isinstance(v.ty, PtrT):
                return v
            if not v.lv:
                self.err(f"`{f.name}` takes `self: *{tname}`, so it needs a variable to work on", pos)
            if not v.mut:
                self.denied(v, pos)
                self.err(f"`{f.name}` takes `self: *{tname}` and may change it, but this value is immutable", pos,
                         "declare it with `var`")
            return AddrOf(PtrT(v.ty), pos, v)
        v = self.deref(v, pos) if isinstance(v.ty, PtrT) else v
        return self.coerce(v, f.rparams[0][1], pos) if is_class(v.ty) else v

    def has_body(self, f, pos):
        if f.kind == 'Fn' and not f.body:
            self.err(f"`{f.recv}.{f.name}` has no body; call it as `object.{f.name}(...)`, and the object decides which one runs", pos)

    def call(self, f, args, pos, recv=None):
        params = f.rparams[1:] if recv is not None else f.rparams
        shown = f"{f.recv}.{f.name}" if f.recv else f.name
        if len(args) != len(params):
            self.err(f"`{shown}` takes {len(params)} argument(s), got {len(args)}", pos)
        vals = [recv] if recv is not None else []
        for a, (pn, pt) in zip(args, params):
            vals.append(self.coerce(self.ex(a, pt), pt, a.pos, f"argument `{pn}` of `{shown}`"))
        return Call(f.rret, pos, f, vals)

    # ---- builtins ----
    def parse_fmt(self, node):
        data, segs, lit, i = node.data, [], [], 0
        while i < len(data):
            c = data[i]
            if c == ord('{'):
                if i + 1 < len(data) and data[i + 1] == ord('{'):
                    lit.append(c)
                    i += 2
                    continue
                try:
                    j = data.index(ord('}'), i)
                except ValueError:
                    self.err("unclosed `{` in format string", node.pos, "write `{{` for a literal brace")
                if lit:
                    segs.append(('lit', bytes(lit)))
                    lit = []
                segs.append(('arg', bytes(data[i + 1:j]).decode('utf-8', 'replace')))
                i = j + 1
                continue
            if c == ord('}'):
                if i + 1 < len(data) and data[i + 1] == ord('}'):
                    lit.append(c)
                    i += 2
                    continue
                self.err("unmatched `}` in format string", node.pos, "write `}}` for a literal brace")
            lit.append(c)
            i += 1
        if lit:
            segs.append(('lit', bytes(lit)))
        return segs

    def format_parts(self, e, newline):
        if not e.args or e.args[0].kind != 'Str':
            self.err("the first argument must be a string literal; its placeholders are checked at compile time",
                     e.pos)
        segs = self.parse_fmt(e.args[0])
        if newline:
            segs.append(('lit', b'\n'))
        holes, given = sum(1 for k, _ in segs if k == 'arg'), e.args[1:]
        if holes != len(given):
            self.err(f"the format string has {holes} placeholder(s) but {len(given)} value(s) were given", e.args[0].pos)
        parts, rest = [], iter(given)
        for kind, x in segs:
            if kind == 'lit':
                parts.append(x)
                continue
            a = next(rest)
            v = self.concretize(self.ex(a), a.pos)
            if v.ty == VOID:
                self.err("this produces no value to print", a.pos)
            self.check_spec(x, v.ty, a.pos)
            parts.append((v, x))
        return parts

    def check_spec(self, spec, t, pos):
        if spec == '':
            return
        if spec in ('x', 'c'):
            if not is_int(t):
                self.err(f"`{{{spec}}}` needs an integer, found {tstr(t)}", pos)
        elif re.fullmatch(r'\.[0-9]+', spec):
            if len(spec) > 5 or int(spec[1:]) > 1000:
                self.err(f"`{{{spec}}}` asks for more than 1000 decimals", pos)
            if not is_float(t):
                self.err(f"`{{{spec}}}` needs a float, found {tstr(t)}", pos)
        else:
            self.err(f"unknown format `{{{spec}}}`", pos, "C♭ v0 knows {}, {x}, {c} and {.N}")

    def builtin_print(self, e, expect):
        return Print(VOID, e.pos, self.format_parts(e, False))

    def builtin_println(self, e, expect):
        return Print(VOID, e.pos, self.format_parts(e, True))

    def builtin_panic(self, e, expect):
        if e.args and e.args[0].kind == 'Str':
            return Panic(VOID, e.pos, self.format_parts(e, False))
        if len(e.args) != 1:
            self.err("panic takes a format string and values, or one str", e.pos)
        return PanicStr(VOID, e.pos, self.coerce(self.ex(e.args[0], STR), STR, e.args[0].pos))

    def builtin_assert(self, e, expect):
        if len(e.args) != 1:
            self.err("assert takes one bool", e.pos)
        v = self.ex(e.args[0], BOOL)
        if v.ty != BOOL:
            self.err(f"assert needs a bool, found {tstr(v.ty)}", e.args[0].pos)
        return Assert(VOID, e.pos, v, SOURCES[e.pos[0]].split('\n')[e.pos[1] - 1].strip())

    def builtin_alloc(self, e, expect):
        if len(e.args) != 2:
            self.err("alloc takes a type and a count: `alloc(u8, 64)`", e.pos)
        t = self.rtype(e.args[0])
        if t == VOID:
            self.err("can't allocate void", e.pos)
        self.check_zero(t, "`alloc` gives all-zero elements, which", e.pos)
        n = self.coerce(self.ex(e.args[1], USIZE), USIZE, e.args[1].pos, "the count")
        return Alloc(SliceT(t), e.pos, t, n)

    def builtin_free(self, e, expect):
        if len(e.args) != 1:
            self.err("free takes the slice that alloc returned", e.pos)
        v = self.ex(e.args[0])
        if is_class(v.ty.elem if isinstance(v.ty, OptT) else v.ty):
            return End(VOID, e.pos, v)
        if not isinstance(v.ty, SliceT):
            self.err(f"free takes an object, or a slice from alloc, found {tstr(v.ty)}", e.args[0].pos)
        return Free(VOID, e.pos, v)

    def builtin_sizeof(self, e, expect):
        if len(e.args) != 1:
            self.err("sizeof takes one type", e.pos)
        t = self.rtype(e.args[0])
        if t == VOID:
            self.err("void has no size", e.pos)
        return SizeOf(USIZE, e.pos, t)

    # ========================================================================
    # Statements
    # ========================================================================
    def stmt(self, s):
        return getattr(self, 'st_' + s.kind)(s)

    def block(self, b, pre=()):
        """pre: locals the block starts with: [(name, type)]. Returns the Block, and a Local or None for each."""
        self.scopes.append({})
        locs = [self.declare(name, ty, False, b.pos) for name, ty in pre]
        stmts = [self.stmt(x) for x in b.stmts]
        self.scopes.pop()
        return Block(b.pos, stmts, not self.terminates(b)), locs

    def st_Block(self, s):
        return self.block(s)[0]

    def cond(self, e):
        v = self.ex(e, BOOL)
        if v.ty != BOOL:
            self.err(f"a condition must be a bool, found {tstr(v.ty)}", e.pos,
                     "C♭ has no truthiness; compare explicitly, e.g. `n != 0`")
        return v

    def st_Let(self, s):
        ty = self.rtype(s.ty) if s.ty else None
        v = self.ex(s.init, ty)
        if ty is None:
            v = self.concretize(v, s.init.pos)
            if v.ty == VOID:
                self.err("this produces no value to bind", s.init.pos)
        else:
            if ty == VOID:
                self.err("a variable can't be void", s.pos)
            v = self.coerce(v, ty, s.init.pos)
        loc = self.declare(s.name, v.ty, s.mut, s.pos)
        self.learn(loc, v)
        return Let(s.pos, loc, v)

    def learn(self, loc, v):
        """The local now holds v."""
        self.known = self.known - {loc}
        if loc and isinstance(v, Widen) and isinstance(loc.ty, OptT) and loc.name not in self.never_known:
            self.known = self.known | {loc}

    # ---- what is known about ?*T and ?fn locals (SPEC N-3) ----
    def facts(self, v, holds):
        """The locals that are not nullptr if the condition v is `holds`."""
        if isinstance(v, Unary) and v.op == '!':
            return self.facts(v.value, not holds)
        if isinstance(v, Logic) and (v.op == '&&') == holds:
            return self.facts(v.left, holds) | self.facts(v.right, holds)
        if isinstance(v, Binary) and v.op in ('==', '!=') and (v.op == '!=') == holds:
            for a, b in ((v.left, v.right), (v.right, v.left)):
                if isinstance(a, LocalRef) and isinstance(b, Null) and a.local.name not in self.never_known:
                    return {a.local}
        return set()

    def forget(self, *nodes):
        """Before a loop: what it assigns may have changed by its next pass."""
        names = set().union(*(assigned(n) for n in nodes))
        self.known = {loc for loc in self.known if loc.name not in names}

    def meet(self, before, ways):
        """After a fork: what holds on every way that goes on. ways: [(what is known, does it go on)]"""
        on = [k for k, goes_on in ways if goes_on]
        self.known = set.intersection(*map(set, on)) if on else before

    def leaves(self, s):
        """Does control never go on after s? Unlike terminates(), this counts break and continue."""
        if s.kind in ('Break', 'Continue'):
            return True
        if s.kind == 'Block':
            return any(self.leaves(x) for x in s.stmts)
        if s.kind == 'If':
            return s.els is not None and self.leaves(s.then) and self.leaves(s.els)
        if s.kind == 'Match':
            return all(self.leaves(a.body) for a in s.arms)
        return self.terminates(s)

    def st_Assign(self, s):
        lhs = self.ex_raw(s.lhs)
        if not lhs.lv:
            self.err("can't assign to this", s.pos)
        if not lhs.mut:
            self.denied(lhs, s.pos)
            what = f"`{s.lhs.name}`" if s.lhs.kind == 'Name' else "this"
            self.err(f"can't assign to {what}; it's immutable", s.pos,
                     "`let` bindings, parameters and str bytes never change; use `var` for something that does")
        rhs = self.ex(s.rhs, lhs.ty)
        if s.op == '=':
            v = self.coerce(rhs, lhs.ty, s.rhs.pos)
            if isinstance(lhs, LocalRef):
                self.learn(lhs.local, v)
            return Assign(s.pos, lhs, v, False)
        v = self.binop(s.op[:-1], Old(lhs.ty, s.lhs.pos), rhs, s.oppos, lhs.ty)
        return Assign(s.pos, lhs, self.coerce(v, lhs.ty, s.oppos), True)

    def st_ExprStmt(self, s):
        v = self.ex(s.e)
        if isinstance(v.ty, ResT):
            self.err(f"this error is ignored: the call returns {tstr(v.ty)}", s.pos,
                     "pass it up with `try`, supply a fallback with `catch`, or handle it with `match`")
        if s.e.kind not in ('Call', 'Try', 'Catch'):
            self.err("this expression does nothing", s.e.pos, "did you mean `=` instead of `==`?")
        return ExprStmt(s.pos, v)

    def st_Return(self, s):
        if self.in_defer:
            self.err("`return` can't be used inside `defer`", s.pos)
        fr, name = self.cur_fn.rret, self.cur_fn.name
        if s.err:
            if not isinstance(fr, ResT):
                self.err(f"`return err` needs a function that returns `T ! E`; `{name}` returns {tstr(fr)}", s.pos)
            return Return(s.pos, 'err', self.coerce(self.ex(s.val, fr.err), fr.err, s.val.pos, 'the error'))
        if s.val is None:
            if fr == VOID:
                return Return(s.pos, 'none', None)
            if isinstance(fr, ResT) and fr.val == VOID:
                return Return(s.pos, 'ok', None)
            self.err(f"`{name}` must return a {tstr(fr)}", s.pos)
        if fr == VOID:
            self.err(f"`{name}` returns nothing, but a value was given", s.val.pos)
        v = self.ex(s.val, fr.val if isinstance(fr, ResT) else fr)
        if not isinstance(fr, ResT) or v.ty == fr:
            return Return(s.pos, 'value', self.coerce(v, fr, s.val.pos, "the return value"))
        if fr.val == VOID:
            self.err(f"`{name}` returns `{tstr(fr)}`, which carries no value; write `return;`", s.val.pos)
        return Return(s.pos, 'ok', self.coerce(v, fr.val, s.val.pos, "the return value"))

    def st_If(self, s):
        cond, before = self.cond(s.cond), self.known
        self.known = before | self.facts(cond, True)
        then, after_then = self.block(s.then)[0], self.known
        self.known = before | self.facts(cond, False)
        els = None if s.els is None else self.st_If(s.els) if s.els.kind == 'If' else self.block(s.els)[0]
        self.meet(before, [(after_then, not self.leaves(s.then)), (self.known, s.els is None or not self.leaves(s.els))])
        return If(s.pos, cond, then, els)

    def loop_body(self, body, pre=()):
        self.loops += 1
        out = self.block(body, pre)
        self.loops -= 1
        return out

    def st_While(self, s):
        self.forget(s.body)
        cond, before = self.cond(s.cond), self.known
        self.known = before | self.facts(cond, True)
        body = self.loop_body(s.body)[0]
        self.known = before if self.has_jump(s.body, 'Break') else before | self.facts(cond, False)
        return While(s.pos, cond, body)

    def st_Loop(self, s):
        if s.count is None:
            body = self.loop_again(s.body)[0]
            return Loop(s.pos, None, None, body)
        n = self.concretize(self.ex(s.count), s.count.pos)
        if not is_int(n.ty):
            self.err(f"`loop` needs an integer count, found {tstr(n.ty)}", s.count.pos)
        body, (var,) = self.loop_again(s.body, [(s.var or '_', n.ty)])
        return Loop(s.pos, n, var, body)

    def loop_again(self, body, pre=()):
        """The body of a loop that can run any number of times."""
        self.forget(body)
        before = self.known
        out = self.loop_body(body, pre)
        self.known = before
        return out

    def st_DoWhile(self, s):
        self.forget(s.body)
        before = self.known
        body = self.loop_body(s.body)[0]
        if self.has_jump(s.body, 'Continue'):
            self.known = before
        cond = self.cond(s.cond)
        self.known = before if self.has_jump(s.body, 'Break') else self.known | self.facts(cond, s.until)
        return DoWhile(s.pos, body, cond, s.until)

    def st_For(self, s):
        if s.hi is not None:
            lo, hi = self.ex(s.iter), self.ex(s.hi)
            if lo.ty == UINT and hi.ty == UINT:
                t = I32 if all(int_range(I32)[0] <= x <= int_range(I32)[1] for x in (lo.const, hi.const)) else I64
            else:
                t = self.unify(lo, hi, '..', s.pos)
            if not is_int(t):
                self.err(f"a range needs integer bounds, found {tstr(t)}", s.iter.pos)
            lo, hi = self.coerce(lo, t, s.iter.pos), self.coerce(hi, t, s.hi.pos)
            body, (var,) = self.loop_again(s.body, [(s.var, t)])
            return ForRange(s.pos, var, lo, hi, body)
        v = self.deref_container(self.ex(s.iter), s.iter.pos)
        if not (v.ty == STR or isinstance(v.ty, (SliceT, ArrT))):
            self.err(f"can't loop over {tstr(v.ty)}", s.iter.pos, "for a range of numbers write `for i in 0..n`")
        body, (idx, var) = self.loop_again(s.body, [(s.idx or '_', USIZE), (s.var, U8 if v.ty == STR else v.ty.elem)])
        return ForEach(s.pos, idx, var, v, body)

    def jump(self, s, word, node):
        if self.in_defer:
            self.err(f"`{word}` can't be used inside `defer`", s.pos)
        if not self.loops:
            self.err(f"`{word}` outside a loop", s.pos)
        return node(s.pos)

    def st_Break(self, s):
        return self.jump(s, 'break', Break)

    def st_Continue(self, s):
        return self.jump(s, 'continue', Continue)

    def st_Defer(self, s):
        self.in_defer += 1
        before = self.known           # it runs later, when a variable may hold something else
        self.known = {loc for loc in before if not loc.mut}
        body = self.stmt(s.body)
        self.known = before
        self.in_defer -= 1
        return Defer(s.pos, body)

    def st_Match(self, s):
        v = self.concretize(self.ex(s.subj), s.subj.pos)
        p = v.ty.elem if isinstance(v.ty, OptT) else v.ty
        if isinstance(p, PtrT) and isinstance(p.elem, NamedT):
            v = self.deref(v, s.subj.pos)
        t = v.ty
        on = ('enum' if isinstance(t, NamedT) and t.decl.kind == 'Enum' else
              'result' if isinstance(t, ResT) else 'int' if is_int(t) else 'class' if is_ref(t) else None)
        if on is None:
            self.err(f"can't match on {tstr(t)}", s.subj.pos, "match works on enums, error unions, integers and objects")
        covered, wild, arms = [], False, []
        before, ways = self.known, []
        for arm in s.arms:
            if wild:
                self.err("this arm can never run: the `_` arm above matches everything", arm.pos)
            tests, binds = [], []
            for p in arm.pats:
                if p.kind == 'PWild':
                    wild = True
                    break
                test, b = self.pattern(p, t, on, covered)
                tests.append(test)
                binds += b
            if len(arm.pats) > 1 and binds:
                self.err("an arm with `|` alternatives can't bind payload values", arm.pos)
            body = arm.body if arm.body.kind == 'Block' else Node('Block', arm.body.pos, stmts=[arm.body],
                                                                    end=arm.body.pos)
            self.known = before
            body, locs = self.block(body, [(name, ty) for name, ty, _ in binds])
            ways.append((self.known, not self.leaves(arm.body)))
            arms.append(Arm(arm.pos, None if wild else tests,
                            [(loc, what) for loc, (_, _, what) in zip(locs, binds) if loc], body))
        if not wild:
            if on == 'enum':
                missing = [vn for vn, _ in t.decl.rvariants if vn not in covered]
                if missing:
                    self.err(f"match on {t.decl.name} isn't exhaustive: missing {', '.join(missing)}", s.pos,
                             "add the missing arms, or a `_ =>` arm")
            elif on == 'result':
                missing = [w for w in ('ok', 'err') if w not in covered]
                if missing:
                    self.err(f"match on {tstr(t)} isn't exhaustive: missing {' and '.join(missing)}", s.pos)
            elif on == 'class':
                c = t.elem if isinstance(t, OptT) else t
                if isinstance(t, OptT) and 'nullptr' not in covered:
                    self.err(f"a match on {tstr(t)} needs a `nullptr =>` arm or a `_ =>` arm", s.pos)
                if c.decl not in covered:
                    self.err(f"a match on {tstr(t)} needs a `_ =>` arm", s.pos, f"any class can come from `{c.decl.name}`")
            else:
                self.err(f"a match on {tstr(t)} needs a `_ =>` arm", s.pos)
        self.meet(before, ways)
        return Match(s.pos, on, v, arms)

    def pattern(self, p, t, on, covered):
        """What the pattern tests for (as in tree.Arm), and its bindings: [(name, type, what)]."""
        if p.kind == 'PInt':
            if on != 'int':
                self.err(f"an integer pattern can't match {tstr(t)}", p.pos)
            lo, hi = int_range(t)
            if not lo <= p.val <= hi:
                self.err(f"{p.val} can never be a {t.name}", p.pos)
            return p.val, []
        if p.kind == 'PNull':
            if not isinstance(t, OptT):
                self.err(f"`nullptr` can't match {tstr(t)}", p.pos)
            if 'nullptr' in covered:
                self.err("`nullptr` is already handled by an earlier arm", p.pos)
            covered.append('nullptr')
            return 'nullptr', []
        if p.kind == 'PVariant' and on == 'class':
            c, d = (t.elem if isinstance(t, OptT) else t).decl, self.lookup_type_path(p.path, p.pos)
            if d.kind != 'Class':
                self.err(f"`{p.name}` is not a class", p.pos)
            if c not in d.line:
                self.err(f"a {c.name} is never a {d.name}", p.pos, f"`{d.name}` doesn't come from `{c.name}`")
            for x in d.line:
                if x in covered:
                    self.err(f"`{p.name}` is already handled by an earlier arm", p.pos,
                             f"every {d.name} is a {x.name}; put `{p.name}` first" if x is not d else None)
            covered.append(d)
            if p.binds is None:
                return d, []
            if len(p.binds) != 1:
                self.err(f"`{p.name}` is one object, so the pattern gives it one name", p.pos)
            return d, [(p.binds[0], NamedT(d), None)]
        if p.kind == 'PVariant':
            if on == 'result':
                self.err("a match on an error union uses `ok(x)` and `err(e)` arms", p.pos)
            if on != 'enum':
                self.err(f"`{p.name}` can't match {tstr(t)}", p.pos)
            fields = dict(t.decl.rvariants).get(p.name)
            if fields is None:
                self.err(f"`{t.decl.name}` has no variant `{p.name}`", p.pos)
            if p.name in covered:
                self.err(f"`{p.name}` is already handled by an earlier arm", p.pos)
            covered.append(p.name)
            if p.binds is None:
                return p.name, []
            if len(p.binds) != len(fields):
                self.err(f"`{p.name}` has {len(fields)} field(s), but the pattern names {len(p.binds)}", p.pos)
            return p.name, [(bname, ft, fname) for bname, (fname, ft) in zip(p.binds, fields)]
        which = 'ok' if p.kind == 'POk' else 'err'
        if on != 'result':
            self.err(f"`{which}` patterns match error unions, not {tstr(t)}", p.pos)
        if which in covered:
            self.err(f"`{which}` is already handled by an earlier arm", p.pos)
        covered.append(which)
        bt = t.val if which == 'ok' else t.err
        if p.bind and bt == VOID and p.bind != '_':
            self.err("`ok` of a `!E` carries no value; write just `ok`", p.pos)
        return which, [(p.bind, bt, None)] if p.bind else []

    # ---- flow analysis ----
    def terminates(self, s):
        k = s.kind
        if k == 'Return':
            return True
        if k == 'Block':
            return any(self.terminates(x) for x in s.stmts)
        if k == 'If':
            return s.els is not None and self.terminates(s.then) and self.terminates(s.els)
        if k == 'Match':
            return all(self.terminates(a.body) for a in s.arms)
        if k == 'ExprStmt':
            e = s.e
            return e.kind == 'Call' and e.callee.kind == 'Name' and e.callee.name == 'panic'
        if k == 'While':
            return s.cond.kind == 'Bool' and s.cond.val and not self.has_jump(s.body, 'Break')
        if k == 'Loop':
            return s.count is None and not self.has_jump(s.body, 'Break')
        if k == 'DoWhile':
            # `continue` goes to the test, so with one the body's `return` may never be reached
            return not self.has_jump(s.body, 'Break') and (
                (self.terminates(s.body) and not self.has_jump(s.body, 'Continue'))
                or (s.cond.kind == 'Bool' and s.cond.val != s.until))
        return False

    def has_jump(self, s, kind):
        """Does s contain a `break` or `continue` (kind) that belongs to the loop around s?"""
        k = s.kind
        if k == kind:
            return True
        if k == 'Block':
            return any(self.has_jump(x, kind) for x in s.stmts)
        if k == 'If':
            return self.has_jump(s.then, kind) or (s.els is not None and self.has_jump(s.els, kind))
        if k == 'Match':
            return any(self.has_jump(a.body, kind) for a in s.arms)
        return False

    # ---- functions ----
    def function(self, f):
        self.mod, self.cur_fn = f.mod, f
        owner = f.mod.scope[f.recv] if f.recv else None
        self.who = (f, owner) if owner else (f,)
        self.scopes, self.loops, self.in_defer = [{}], 0, 0
        self.known, self.never_known = set(), changed_elsewhere(f.body)
        params = [self.declare(pname, pt, False, pp) for (pname, pt), (_, _, pp) in zip(f.rparams, f.params)]
        body = Block(f.body.pos, [self.stmt(x) for x in f.body.stmts], not self.terminates(f.body))
        fr = f.rret
        if body.falls and fr != VOID and not (isinstance(fr, ResT) and fr.val == VOID):
            self.err(f"`{f.name}` can reach its end without returning a {tstr(fr)}", f.body.end)
        return Function(f, params, body)


def is_pointer(t):
    return isinstance(t, PtrT) or (isinstance(t, OptT) and isinstance(t.elem, PtrT))


def mentions_class(t, seen):
    if isinstance(t, (PtrT, SliceT, ArrT, OptT)):
        return mentions_class(t.elem, seen)
    if isinstance(t, ResT):
        return mentions_class(t.val, seen) or mentions_class(t.err, seen)
    if isinstance(t, FnT):
        return any(mentions_class(p, seen) for p in (*t.params, t.ret))
    if isinstance(t, NamedT) and t not in seen:
        seen.add(t)
        d = t.decl
        return d.kind == 'Class' or any(mentions_class(ft, seen) for _, ft in
                                        (d.rfields if d.kind == 'Struct' else [f for _, fs in d.rvariants for f in fs]))
    return False


def no_zero(t, seen):
    """A pointer or function type inside t whose value would be nullptr if t were all zero bits, though it may not be."""
    if isinstance(t, (PtrT, FnT)) or is_class(t):
        return t
    if isinstance(t, ArrT):
        return no_zero(t.elem, seen)
    if isinstance(t, ResT):
        return None if t.err == VOID else no_zero(t.err, seen)        # all zero bits are the error
    if isinstance(t, NamedT) and t not in seen:
        seen.add(t)
        fields = t.decl.rfields if t.decl.kind == 'Struct' else t.decl.rvariants[0][1]       # the first variant
        return next(filter(None, (no_zero(ft, seen) for _, ft in fields)), None)
    return None


def nodes(x):
    """Every syntax node in x."""
    todo = [x]
    while todo:
        x = todo.pop()
        if isinstance(x, Node):
            yield x
            todo += [v for k, v in vars(x).items() if k not in ('pos', 'end')]
        elif isinstance(x, (list, tuple)):
            todo += x


def assigned(x):
    """The names of the variables that x assigns."""
    return {n.lhs.name for n in nodes(x) if n.kind == 'Assign' and n.lhs.kind == 'Name'}


def changed_elsewhere(body):
    """The names of variables that can change without an assignment where they are used: through a pointer, or by `defer`."""
    out = {n.e.name for n in nodes(body) if n.kind == 'Un' and n.op == '&' and n.e.kind == 'Name'}
    return out.union(*(assigned(n.body) for n in nodes(body) if n.kind == 'Defer'))


def by_value(t):
    """The types a value of type t directly holds, leaving out the ones that hold nothing themselves."""
    if is_class(t):
        return []
    if isinstance(t, NamedT):
        d = t.decl
        parts = [ft for _, ft in d.rfields] if d.kind == 'Struct' else [ft for _, fs in d.rvariants for _, ft in fs]
    elif isinstance(t, ArrT):
        parts = [t.elem]
    elif isinstance(t, ResT):
        parts = [t.val, t.err]
    else:
        parts = []
    return [x for x in parts if isinstance(x, (NamedT, ArrT, ResT, SliceT))]


def check(path):
    """The typed tree of the program whose entry module is at path."""
    return Checker().check(path)
