"""The checker: from a syntax tree to the typed tree that tree.py describes, or a CompileError.

Everything SPEC.md calls an error is found here. Nothing in this file knows how the program will be run."""
import copy
import math
import os
import re
from dataclasses import replace

from .members import Members
from .syntax import CMP_OPS, SOURCES, CompileError, Node, Parser, generic, lex
from .tree import (AddrOf, Alloc, Arm, ArrayLit, AsObject, Assert, Assign, Binary, Block, BoolLit, Break, Call, CallValue, CallVirtual, Cast,
                   Catch, Continue, Defer, Deref, DoWhile, End, EnumLit, ExprStmt, Field, FloatLit, FnRef, ForEach, ForRange, Format,
                   Free, Function, GlobalRef, If, Index, IntLit, Known, Len, Let, Local, LocalRef, Logic, Loop, Malloc, Match, New, Null,
                   ObjField, Old, Panic,
                   PanicStr, Print, Program, Return, SizeOf, SliceOf, SlicePtr, StrLit, StructLit, TextPtr, Ticket, Try, Unary, Unpin,
                   While, Widen, Zero)
from .types import (adds_const, bare, fits, ALIASES, BOOL, EXTERN_ALIAS_WHY, F32, F64, I32, I64, INT_INFO, NULLT, PRIMS, RAW, STR, U8, U16, U64, UFLOAT,
                    UINT, USIZE, VOID, ArrT, FnT, NamedT, OptT, Prim, PtrT, ResT, SliceT, float_const, goes_up, int_range,
                    is_class, is_float, is_int, is_num, is_ref, is_signed, is_view, read_only, trunc_div, tstr, widens, wrap_int)

BUILTINS = {'print', 'println', 'panic', 'assert', 'alloc', 'free', 'sizeof', 'reinterpret', 'pin', 'unpin', 'malloc', 'format'}
C_TYPE_HINTS = {
    'char': "use u8 for bytes", 'short': "use i16", 'unsigned': "use u32",
    'double': "use f64", 'float': "use f32", 'size_t': "use usize", 'string': "use str",
    'String': "use str", 'boolean': "use bool",
}
NAME_HINTS = {
    'null': "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node",
    'NULL': "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node",
    'printf': "use print/println; their format strings are checked at compile time",
    'delete': "C♭ has no `delete`; use `free(p)`, or let it go out of scope",
    'calloc': "use alloc(T, n) for a []T, or malloc(n) for so many bytes; both are zeroed",
}


JUST_READ = SliceT(VOID, True)        # what is expected of a slice that is only looked at


class Module:
    def __init__(self, name, path, items):
        self.name, self.path, self.items = name, path, items
        self.scope, self.imports = {}, {}


class Checker(Members):
    def __init__(self, built_in=(), need_main=True):
        self.built_in = dict(built_in)    # name -> text of the modules that need no file
        self.need_main = need_main
        self.modules = {}
        self.setup = []               # globals and extern functions, each global after the ones it uses
        self.const_ctx = False        # inside a global's initial value
        self.in_extern = False
        self.in_defer = self.loops = 0
        self.mod = self.cur_fn = None
        self.who = ()                 # the function being checked, and the type it belongs to: whose private things it can use
        self.scopes = []
        self.known = set()            # the locals of a ?*T or ?fn type that are not nullptr here (SPEC N-3)
        self.roots = []               # the virtual functions by number, each as its first version
        self.cloners = {}
        self.makes_texts = False
        self.env = {}                 # in a generic: the name of each of its types -> what it is here
        self.instances = {}           # (a generic, its types) -> the declaration that was made of it
        self.extra = []               # these, in the order they were made, with their functions
        self.queue = []               # the functions of theirs that are still to be checked
        self.unfinished = []          # the ones that are waiting until everything is registered, or None after that
        self.accessors, self.directs, self.made = {}, {}, []      # functions that the checker makes up, see Members.accessor()
        self.changes = {}             # what functions change of their own object: function -> [((class, field), only a part of it?)]
        self.const_reads = []         # what is read through a `const Name`: [(the function that does it, class, (class, field))]
        self.self_local = None        # the `self` of the class function being checked
        self.never_known = set()      # names of locals that something else than an assignment here can change

    def err(self, msg, pos=None, note=None):
        raise CompileError(msg, pos, note)

    # ---- driver ----
    def check(self, path):
        entry = self.load(path)
        self.register()
        fns = [self.function(it) for m in self.modules.values() for it in m.items if it.kind == 'Fn' and it.body]
        while self.queue:
            f = self.queue.pop(0)
            fns.append(self.told(f, lambda: self.function(f)))
        for it in self.extra:
            it.mod.items.append(it)
        self.taken_over([it for m in self.modules.values() for it in m.items if it.kind == 'Class'])
        self.only_read()
        main = self.check_main(entry) if self.need_main or 'main' in entry.scope else None
        self.check_sizes()
        for f in self.made:
            f.decl.mod.items.append(f.decl)
        return Program(self.modules, self.setup, fns + self.made, main, self.roots, self.makes_texts)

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
            if from_pos and name in self.built_in:
                text = self.built_in[name]
            else:
                with open(path, encoding='utf-8-sig') as f:      # -sig: Windows editors may write a byte order mark
                    text = f.read()
        except OSError:
            self.err(f"cannot open `{path}`", from_pos)
        except UnicodeDecodeError as e:
            line = e.object.count(b'\n', 0, e.start) + 1
            self.err(f"this file isn't valid UTF-8 (byte 0x{e.object[e.start]:02x})", (path, line, 1),
                     "save it as UTF-8 and try again")
        SOURCES[path] = text
        parser = Parser(lex(path, text))
        m = Module(name, path, parser.module())
        m.unmanaged = parser.unmanaged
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
                it.mod, it.env = m, {}
                if it.kind == 'Class' and m.unmanaged:
                    self.err("an `unmanaged` file can't have classes", it.pos, "objects are counted; use a `struct`, or put the class in another file")
                if it.kind == 'Fn' and it.recv:
                    continue
                if it.name in BUILTINS:
                    self.err(f"`{it.name}` is a builtin and can't be redefined", it.pos)
                if it.name in PRIMS or it.name in ALIASES or it.name == 'rawptr':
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
        methods = [f for m in self.modules.values() for f in self.set_aside(m)]
        classes = [it for m in self.modules.values() for it in m.items if it.kind == 'Class']
        order = self.kinds(classes)
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                self.content(it)
        for d in order:
            if d.parent:
                for fname, _, fp in d.fields:
                    if fname in d.parent.info:
                        self.err(f"`{d.parent.info[fname].owner.name}`, which `{d.name}` comes from, already has a field `{fname}`", fp)
                    if fname in d.parent.props:
                        self.err(f"`{d.parent.props[fname].owner.name}`, which `{d.name}` comes from, already has a property `{fname}`", fp)
                d.rfields, d.info = d.parent.rfields + d.rfields, {**d.parent.info, **d.info}
            self.properties(d)
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                if it.kind in ('Fn', 'Extern'):
                    self.in_extern = it.kind == 'Extern'
                    self.signature(it)
                    self.in_extern = False
        for f in methods:
            self.mod = f.mod
            self.generic_method(f)
        for d in order:
            self.virtuals(d)
        for m in self.modules.values():
            for it in m.items:
                if it.kind == 'Global':
                    self.ensure_global(it)
                elif it.kind == 'Extern':
                    self.setup.append(it)
                elif it.kind == 'Class':
                    self.defaults(it)
        waiting, self.unfinished = self.unfinished, None
        for d, fns in waiting:
            self.finish(d, fns)

    def content(self, it):
        """The types of what is in a struct, enum or class, and whom it trusts."""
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

    def defaults(self, d):
        """The values of fields that `new` need not give: constants, like those of globals."""
        d.defaults = {}
        for fname, ft in d.rfields:
            node = d.info[fname].default
            if node is not None and d.info[fname].owner is d:
                saved = self.mod, self.const_ctx, self.scopes, self.env
                self.mod, self.const_ctx, self.scopes, self.env = d.mod, True, [], d.env
                d.defaults[fname] = self.coerce(self.ex(node, ft), ft, node.pos, f"field `{fname}`")
                self.mod, self.const_ctx, self.scopes, self.env = saved

    def signature(self, f):
        recv = None
        if f.recv:
            recv = self.mod.scope.get(f.recv)
            if recv is not None and recv.kind == 'Class' and not hasattr(f, 'access'):
                self.err("the functions of a class are written inside it", f.pos, f"move `{f.name}` into `class {f.recv} {{ }}`")
            if recv is None or recv.kind not in ('Struct', 'Enum', 'Class'):
                self.err(f"`{f.recv}` is not a struct or enum declared in this module", f.pos,
                         "methods live in the same module as their type")
            if f.name in recv.methods and '<' not in f.name:
                self.err(f"`{f.recv}` already has a method `{f.name}`", f.pos)
            if '.' not in f.name and '<' not in f.name:      # the functions of a property are only for that, and those of a generic have it there
                recv.methods[f.name] = f
        f.self_kind, f.rparams, seen = None, [], set()
        for idx, (pname, pt, pp) in enumerate(f.params):
            if pname == 'self':
                if idx != 0 or recv is None:
                    self.err("`self` is only allowed as the first parameter of a method", pp)
                rt = NamedT(recv, recv.kind == 'Class' and f.const)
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
        if f.kind == 'Fn' and recv is not None and recv.kind == 'Class' and f.const and f.self_kind is None:
            self.err("a `const fn` needs `self`: it promises to change nothing of its object", f.pos)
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
        saved = (self.mod, self.const_ctx, self.scopes, self.env)
        self.mod, self.const_ctx, self.scopes, self.env = g.mod, True, [], {}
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
            self.mod, self.const_ctx, self.scopes, self.env = saved
        g.state = 'done'

    def check_main(self, m):
        f = m.scope.get('main')
        if f is None or f.kind != 'Fn':
            self.err(f"`{m.path}` has no `fn main`")
        if generic(f):
            self.err("`main` can't be generic", f.pos)
        if f.rparams and (len(f.rparams) != 1 or f.rparams[0][1] not in (SliceT(STR), SliceT(STR, True))):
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
        if k == 'TProp':
            return t.prop.ty
        if k in ('TSlice', 'TPtr') and t.elem.kind == 'TConst':
            e = self.rtype(t.elem.elem)
            if not (is_class(e) or isinstance(e, (SliceT, PtrT))):
                self.err("`const` goes before the whole type", t.elem.pos, f"write `const {'[]' if k == 'TSlice' else '*'}{tstr(e)}`")
        if k == 'TPtr':
            e = self.rtype(t.elem)
            if e == VOID:
                self.err("C's `void*` is `rawptr` in C♭", t.pos)
            return PtrT(e)
        if k == 'TOpt':
            e = self.rtype(t.elem)
            if not isinstance(e, (PtrT, FnT)) and not is_class(e):
                self.err(f"only a pointer, a function or an object can be nullptr, not a {tstr(e)}", t.pos,
                         f"for a value that may be missing, use an error union such as `{tstr(e)} ! Error`")
            return OptT(e)
        if k == 'TConst':
            e = self.rtype(t.elem)
            if e == RAW or not (is_class(e) or isinstance(e, (SliceT, PtrT))):
                self.err(f"only a class, a slice or a pointer can be `const`, and {tstr(e)} isn't one", t.pos,
                         "C can always write through a `void*`; use `const *T`" if e == RAW else "what is copied needs no promise; a `let` never changes")
            if e.ro:
                self.err("`const` is there twice", t.pos)
            return replace(e, ro=True)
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
        if k == 'TInst':
            d = self.lookup_type_path(t.path, t.pos, True)
            if not generic(d):
                self.err(f"`{'.'.join(t.path)}` takes no types", t.pos)
            return NamedT(self.instance(d, [self.rtype(a) for a in t.args], t.pos))
        if len(t.path) == 1 and t.path[0] in self.env:
            return self.env[t.path[0]]
        if t.path == ['rawptr']:
            return RAW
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

    def lookup_type_path(self, path, pos, types=False):
        """types: they come after it, so it may be a generic."""
        d = self.find_type_path(path, pos, types)
        if generic(d) and not types:
            self.needs_types(d, pos)
        return d

    def needs_types(self, d, pos):
        self.err(f"`{d.name}` needs its types, as in `{d.name}<{', '.join(['i32'] * len(d.tparams))}>`", pos)

    def find_type_path(self, path, pos, types):
        if len(path) == 1:
            if path[0] in self.env and not (types and path[0] in self.mod.scope):
                t = self.env[path[0]]
                if not isinstance(t, NamedT):
                    self.err(f"`{path[0]}` is a {tstr(t)} here", pos)
                return t.decl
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

    def within(self, d, classes, trusted=()):
        """Is this code in one of these classes, or trusted by one, or trusted with this one field of class d?"""
        who = [getattr(w, 'origin', w) for w in self.who]          # all that was made of one generic can use each other's
        return any(w in trusted or any(w is getattr(c, 'origin', c) or w in c.trusted for c in classes) for w in who)

    def keep(self, f, v, pos):
        """Only a `const fn` can be called on a `const Name`."""
        if is_class(v.ty) and v.ty.ro and not f.const:
            self.err((f"`{self.cur_fn.name}` is `const`" if self.own_self(v) else f"this is a `{tstr(v.ty)}`")
                     + f", and `{f.recv}.{f.name}` isn't{'' if self.own_self(v) else ' a `const fn`'}, so it may change the object", pos,
                     f"if it changes nothing, make it `const fn {f.name}`")

    def denied(self, v, pos):
        """The error for changing a place that lies in a field of an object, if it does."""
        while isinstance(v, Field) or (isinstance(v, Index) and isinstance(v.base.ty, ArrT)):
            v = v.base
        t = v.base.ty if isinstance(v, Index) else v.ptr.ty if isinstance(v, Deref) else None
        if isinstance(t, OptT):
            t = t.elem
        if isinstance(t, (SliceT, PtrT)) and t.ro:
            self.err(f"this is a `{tstr(t)}`, so nothing can be changed through it", pos)
        if not isinstance(v, ObjField):
            return
        info = v.obj.ty.decl.info[v.name]
        d = info.owner
        if info.how == 'const':
            self.err(f"access denied: `{v.name}` is `const` in class `{d.name}`, so it stays as `new` made it", pos)
        if info.final and self.within(d, d.children):
            self.err(f"access denied: `{v.name}` is final in class `{d.name}`, so its children can't change it", pos)
        self.err(f"access denied: `{v.name}` of a `{d.name}` can only be changed by {self.who_may(info)}", pos)

    def check_access(self, d, name, access, pos, trusted=()):
        if access != 'public' and not self.within(d, d.heirs if access == 'protected' else [d], trusted):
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
        if isinstance(f, OptT) and (adds_const(f.elem, to) or (is_class(to) and goes_up(f.elem, to))):
            self.may_be_null(v, pos)
        if (is_int(f) and is_int(to) and widens(f, to)) or (f == F32 and to == F64) or fits(f, to) or goes_up(f, to):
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
        if f != to and isinstance(f, (SliceT, PtrT)) and bare(f) == bare(to):
            if f.ro and not to.ro:
                return (f"what is `const` stays `const`; whatever only reads can take a `{tstr(replace(to, ro=True))}`"
                        + (", and a slice can be written to if its array is a `var`" if isinstance(f, SliceT) else ""))
            if isinstance(f, SliceT):
                return f"somebody could put something else into it; `{tstr(replace(to, ro=True))}` is only read, so it can take this"
        if is_ref(f) and is_ref(to):
            x, y = (t.elem if isinstance(t, OptT) else t for t in (f, to))
            if x.ro and not y.ro and (y.decl in x.decl.kinds or x.decl in y.decl.kinds):
                return f"what is `const` stays `const`, so that nobody can change the object through it; `const {y.decl.name}` is the type for one that only reads"
            if x.decl in y.decl.kinds and x.decl is not y.decl:
                return f"`match` finds out what it is, and `as ?{tstr(y)}` is `nullptr` if it isn't one: `match ... {{ {y.decl.name}(x) => {{ ... }} _ => {{ }} }}`"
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

    def path_target(self, e, types=False):
        """Does this Name/Field chain name a module or a type (rather than a value)? types: they come after it, so it may be a generic."""
        if e.kind == 'Inst':
            t = self.path_target(e.e, True)
            if not t or t[0] != 'type':
                return None
            if not generic(t[1]):
                self.err(f"`{t[1].name}` takes no types", e.pos)
            return ('type', self.instance(t[1], [self.rtype(a) for a in e.args], e.pos))
        t = self.plain_target(e, types)
        if t and t[0] == 'type' and generic(t[1]) and not types:
            self.needs_types(t[1], e.pos)
        return t

    def plain_target(self, e, types):
        if e.kind == 'Name':
            if self.lookup_local(e.name):
                return None
            if e.name in self.env and not (types and e.name in self.mod.scope):
                t = self.env[e.name]
                return ('type', t.decl) if isinstance(t, NamedT) else None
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
        bad = None if self.env else no_zero(t, set())          # in a generic, a reference that was never set is as one that has ended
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
            self.err("a rawptr can't be followed, because it doesn't say what it points at", pos,
                     "say it first: `reinterpret(*u8, p)` for plain memory, `p as ?Name` for an object")
        return Deref(v.ty.elem, pos, v, lv=True, mut=not (v.ty.elem if isinstance(v.ty, OptT) else v.ty).ro)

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
        if e.name in PRIMS or e.name in ALIASES or e.name == 'rawptr':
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
            if generic(d):
                self.needs_types(d, pos)
            return self.fn_value(d, pos)
        self.err(f"`{d.name}` is a type, not a value", pos)

    def ex_Inst(self, e, expect):
        d = self.fn_of(e.e)
        if d is None or not generic(d):
            self.err("this isn't a generic function", e.pos)
        return self.fn_value(self.fn_instance(d, [self.rtype(a) for a in e.args], e.pos), e.pos)

    def fn_of(self, e):
        """The function that is named here, if one is."""
        if e.kind == 'Name' and not self.lookup_local(e.name):
            d = self.mod.scope.get(e.name)
        elif e.kind == 'Field':
            t = self.path_target(e.e)
            d = None if not t else t[1].scope.get(e.name) if t[0] == 'module' else t[1].methods.get(e.name)
            if d is not None and t[0] == 'module':
                self.check_pub(d, e.pos)
            elif d is not None:
                self.check_method(t[1], d, e.pos)
        else:
            return None
        return d if d is not None and d.kind == 'Fn' else None

    def fn_value(self, d, pos):
        self.need(d)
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
                if generic(obj.methods[e.name]):
                    self.needs_types(obj.methods[e.name], e.pos)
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
            d, m = t.decl, self.member(t, name, pos)
            if m is None:
                self.err(f"class `{d.name}` has no field `{name}`", pos, "it's a function, so call it" if name in d.methods else None)
            key, rules, ans, shown = m
            ty = dict(key[0].rfields)[key[1]] if key else rules[0].ty
            return self.use(v, d, key, ty, rules, ans, shown, pos)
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
            return SlicePtr(PtrT(t.elem, t.ro), pos, v)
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
        if self.mod.unmanaged:
            self.err("an `unmanaged` file can't use `new`", e.pos, "objects are counted; `alloc` gives memory that nobody counts here")
        tgt = self.path_target(e.path)
        if not tgt or tgt[0] != 'type':
            self.err("this isn't a class", e.pos)
        d = tgt[1]
        if d.kind != 'Class':
            self.err(f"`{d.name}` is not a class, so it needs no `new`", e.pos, f"a {d.kind.lower()} is a value: write `{d.name}{{...}}`"
                     if d.kind == 'Struct' else None)
        for f in d.slots.values():
            if f and not f.body:
                self.err(f"a `{d.name}` can't be made: its function `{f.name}` has no body", e.pos,
                         f"make one of a child class that has `override fn {f.name}`")
        given, ftypes = {}, dict(d.rfields)
        for name, val, fp in e.fields:
            if name in given:
                self.err(f"field `{name}` is given twice", fp)
            if name not in ftypes:
                self.err(f"class `{d.name}` has no field `{name}`", fp, "it is a property; `new` gives values to fields" if name in d.props else None)
            info = d.info[name]
            self.check_access(info.owner, name, info.access, fp, info.trusted)
            ft = ftypes[name]
            given[name] = self.coerce(self.ex(val, ft), ft, val.pos, f"field `{name}`")
        missing = [f for f, _ in d.rfields if f not in given and f not in d.info[f].owner.defaults]
        for f in missing:
            i = d.info[f]
            if i.access == 'public' or self.within(i.owner, i.owner.heirs if i.access == 'protected' else [i.owner], i.trusted):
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
        if op == '&' and isinstance(expect, (PtrT, OptT)) and getattr(expect.elem if isinstance(expect, OptT) else expect, 'ro', False):
            v = self.ex_raw(e.e)                               # it is only going to be read
            if not v.lv:
                self.err("`&` needs a variable, field or element", e.pos)
            return AddrOf(PtrT(v.ty, True), e.pos, v)
        if op == '&':
            v = self.place(self.ex_raw(e.e), e.pos)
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
        if op in ('==', '!=') and l.ty != r.ty and not is_ref(l.ty) and isinstance(l.ty, (PtrT, OptT, FnT)):
            for t in (l.ty, r.ty):
                if fits(l.ty, t) and fits(r.ty, t):                # one that only reads, with one that doesn't
                    return Binary(BOOL, pos, op, self.coerce(l, t, pos), self.coerce(r, t, pos))
        if op in ('==', '!=') and (OptT(l.ty) == r.ty or OptT(r.ty) == l.ty):
            t = r.ty if isinstance(r.ty, OptT) else l.ty           # a *T with a ?*T
            return self.binop(op, self.coerce(l, t, pos), self.coerce(r, t, pos), pos, expect)
        if op in ('==', '!=') and is_ref(l.ty) and is_ref(r.ty):       # of a class and one that comes from it
            a, b = (x.ty.elem if isinstance(x.ty, OptT) else x.ty for x in (l, r))
            t = b if b.decl in a.decl.kinds else a if a.decl in b.decl.kinds else None
            if t:
                t = NamedT(t.decl, a.ro or b.ro)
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
        if goes_up(f, to) or (fits(f, to) and not isinstance(f, (OptT, FnT)) and f != NULLT):
            return self.coerce(v, to, e.pos)
        if is_ref(f) and is_ref(to):
            if isinstance(to, OptT) and (read_only(to) or not read_only(f)):
                c, d = (f.elem if isinstance(f, OptT) else f).decl, to.elem.decl
                if not any(h in c.heirs for h in d.heirs):
                    self.err(f"a {c.name} is never a {d.name}", e.pos, f"`{d.name}` doesn't come from `{c.name}`")
                return AsObject(to, e.pos, v, d)
            self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos, self.down(f, to))
        if f in (RAW, OptT(RAW)) and is_ref(to):
            if self.const_ctx:
                self.err("objects can't be used in a global's initial value", e.pos)
            if not isinstance(to, OptT):
                self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos, f"`as ?{tstr(to)}` finds out, and is `nullptr` if it isn't one")
            return AsObject(to, e.pos, v, to.elem.decl)
        if is_ref(f) and to in (RAW, OptT(RAW)):
            if isinstance(f, OptT) and to == RAW:
                self.may_be_null(v, e.pos)
            x = v
            while isinstance(x, (Widen, Cast)):
                x = x.value
            if isinstance(x, New) or (isinstance(x, (Call, CallVirtual)) and x.fn in self.cloners.values()):
                self.err("nothing holds this new object, so it would end before C could use it", e.pos,
                         "`pin(...)` keeps it until `unpin`, or put it in a variable first")
            return Ticket(to, e.pos, v, False)
        if f in (UINT, UFLOAT):
            v = self.concretize(v, e.pos)
            f = v.ty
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
        if isinstance(f, OptT) and f.elem == to or OptT(f) == to:
            return Cast(to, e.pos, v)                          # of functions
        if is_pointer(f) or is_pointer(to):
            a, b = (t.elem if isinstance(t, OptT) else t for t in (f, to))
            plain = not holds_counted(a, set()) and not holds_counted(b, set())
            if isinstance(a, PtrT) and a.ro and not getattr(b, 'ro', False):
                self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos, "what is `const` stays `const`"
                         + (f", and C can write through a rawptr; if it only reads, declare its parameter as `{tstr(a)}`" if b == RAW else ""))
            if b == RAW and is_pointer(f) and plain:
                return Cast(to, e.pos, v)
            self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos, self.same_memory(f, to, plain))
        if isinstance(f, NamedT) and f.decl.kind == 'Enum' and f.decl.unit_only and is_int(to):
            if self.const_ctx:
                return self.int_const(wrap_int(self.known_value(v, e.pos)[1], to), to, e.pos)
            return Cast(to, e.pos, v)
        self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos)

    @staticmethod
    def same_memory(f, to, plain):
        """What to say to someone who wants a pointer to be something else."""
        if not all(is_pointer(t) or is_int(t) for t in (f, to)):
            return None
        if not plain:
            return "objects, slices and texts are counted, and memory that holds them can't be seen as something else; what C has to give back can be an object: `object as rawptr`"
        return f"`as` converts values; to see the same memory as another type, write `reinterpret({tstr(to)}, ...)`"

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
            return Index(t.elem, e.pos, b, i, lv=True, mut=not t.ro)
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
            b, ro = self.sliced(b, e.pos, isinstance(expect, SliceT) and expect.ro)
            return SliceOf(SliceT(t.elem, ro), e.pos, b, lo, hi)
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
        c, types = e.callee, None
        if c.kind == 'Inst':
            c, types = c.e, [self.rtype(a) for a in c.args]
        if self.const_ctx and not (c.kind == 'Name' and c.name == 'reinterpret'):
            tgt = self.path_target(c.e) if c.kind == 'Field' else None
            if not (tgt and tgt[0] == 'type' and tgt[1].kind == 'Enum' and c.name in dict(tgt[1].rvariants)):
                self.err("calls aren't allowed in a global's initial value", e.pos)
        if c.kind == 'Name':
            if not self.lookup_local(c.name) and c.name not in self.mod.scope and c.name in BUILTINS:
                if types:
                    self.err(f"`{c.name}` takes no types", c.pos)
                return getattr(self, 'builtin_' + c.name)(e, expect)
            loc = self.lookup_local(c.name)
            if loc:
                return self.call_value(self.ex(c), c.name, e)
            d = self.mod.scope.get(c.name)
            if d and d.kind in ('Fn', 'Extern'):
                return self.call(d, e.args, e.pos, types=types)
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
                return self.call(d, e.args, e.pos, types=types)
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
                return self.call(f, e.args, e.pos, types=types)         # this version, whatever the object is
            recv = self.ex(c.e)
            t = recv.ty.elem if isinstance(recv.ty, OptT) else recv.ty
            t = t.elem if isinstance(t, PtrT) else t
            if isinstance(t, NamedT) and c.name in t.decl.methods:
                f = t.decl.methods[c.name]
                self.check_method(t.decl, f, c.pos)
                if f.self_kind is None:
                    self.err(f"`{t.decl.name}.{c.name}` has no `self`; call it as `{t.decl.name}.{c.name}(...)`", c.pos)
                self.keep(f, recv, c.pos)
                out = self.call(f, e.args, e.pos, self.receiver(recv, f, c.pos), types)
                if t.decl.kind == 'Class' and f.virt and (not f.body or any(h.slots[f.slot] is not f for h in t.decl.heirs)):
                    return CallVirtual(out.ty, out.pos, f, out.args)
                return out
            if isinstance(t, NamedT) and ((t.decl.kind == 'Struct' and c.name in dict(t.decl.rfields))
                                          or (t.decl.kind == 'Class' and any(c.name in k.info or c.name in k.props for k in t.decl.kinds))):
                f = self.field_of(recv, c.name, c.pos)
                if not isinstance(f.ty, FnT) and not (isinstance(f.ty, OptT) and isinstance(f.ty.elem, FnT)):
                    self.err(f"`{c.name}` is a field of {t.decl.name}, not a method", c.pos)
                return self.call_value(f, c.name, e)
            if c.name == 'clone' and is_class(t):
                return self.clone(recv, e)
            self.err(f"{tstr(recv.ty)} has no method `{c.name}`", c.pos)
        return self.call_value(self.ex(c), None, e)

    def clone(self, v, e):
        """object.clone(), which every class has."""
        pos = e.callee.pos
        if e.args:
            self.err(f"`clone` takes 0 argument(s), got {len(e.args)}", e.pos)
        if isinstance(v.ty, OptT):
            self.may_be_null(v, pos)
        if isinstance(v.ty, PtrT):
            v = self.deref(v, pos)
        if self.mod.unmanaged:
            self.err("an `unmanaged` file can't use `clone`", pos, "it makes an object, and objects are counted")
        d = v.ty.decl
        bad = self.stuck(d)
        if bad:
            self.err(f"a `{d.name}` can't be cloned: `{bad.name}` has a destructor and no `clone(from)`", pos,
                     f"`~{bad.name}` would run for both objects; write `clone(from) {{ ... }}` in `{bad.name}`, to give the copy what is its own")
        return (CallVirtual if len(d.heirs) > 1 else Call)(NamedT(d), e.pos, self.cloner(d), [self.coerce(v, NamedT(d, True), pos)])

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
            if isinstance(v.ty, PtrT) and v.ty.ro:
                self.err(f"`{f.name}` takes `self: *{tname}` and may change it, but this is a `{tstr(v.ty)}`", pos)
            if isinstance(v.ty, PtrT):
                return v
            v = self.place(v, pos)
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

    def call(self, f, args, pos, recv=None, types=None):
        given = [None] * len(args)
        if generic(f):
            f = self.fn_instance(f, types or self.infer(f, args, pos, recv is not None, given), pos)
        elif types:
            self.err(f"`{f.name}` takes no types", pos)
        self.need(f)
        params = f.rparams[1:] if recv is not None else f.rparams
        shown = f"{f.recv}.{f.name}" if f.recv else f.name
        if len(args) != len(params):
            self.err(f"`{shown}` takes {len(params)} argument(s), got {len(args)}", pos)
        vals = [recv] if recv is not None else []
        for a, (pn, pt), v in zip(args, params, given):
            v = self.ex(a, pt) if v is None else v
            if not vals and f.self_kind:                       # Name.function(object, ...)
                self.keep(f, v, a.pos)
            vals.append(self.coerce(v, pt, a.pos, f"argument `{pn}` of `{shown}`"))
        return Call(f.rret, pos, f, vals)

    # ---- generics: each use with other types is a declaration of its own, checked as if it had been written like that ----
    def set_aside(self, m):
        """Takes the generics out of the module's items. Their functions go with them. Returns the generic functions of types that aren't."""
        out, types = [], {it.name: it for it in m.items if it.kind in ('Struct', 'Enum', 'Class') and generic(it)}
        for t in types.values():
            t.fns = []
            if t.kind == 'Class' and (t.parent or t.likes):
                self.err("a generic class can't have a parent or be like another class", t.pos, "a field of that class can do it")
        items, m.items = m.items, []
        for it in items:
            if it.kind == 'Fn' and it.recv in types:
                if getattr(it, 'virt', None):
                    self.err("a generic class can't have virtual functions, because no class can come from it", it.pos)
                if getattr(it, 'access', None) is None and types[it.recv].kind == 'Class':
                    self.err("the functions of a class are written inside it", it.pos, f"move `{it.name}` into `class {it.recv} {{ }}`")
                types[it.recv].fns.append(it)
            elif it.kind == 'Fn' and it.recv and generic(it):
                if getattr(it, 'virt', None):
                    self.err("a virtual function can't be generic", it.pos)
                out.append(it)
            elif not generic(it):
                m.items.append(it)
        return out

    def type_env(self, d, args, pos):
        if len(args) != len(d.tparams):
            self.err(f"`{d.name}` takes {len(d.tparams)} type(s), got {len(args)}", pos)
        if VOID in args:
            self.err(f"`{d.name}` can't be used with void", pos)
        if len(self.extra) > 5000 or any(nesting(a) > 20 for a in args):
            self.err(f"`{d.name}` needs itself with ever bigger types, without end", pos)
        return {**d.env, **dict(zip(d.tparams, args))}

    def told(self, d, check):
        """check(), for something that was made of a generic. An error in it has to say with which types, and where they come from."""
        try:
            return check()
        except CompileError as e:
            if not getattr(e, 'told', False):
                where = f"in `{d.recv + '.' if getattr(d, 'recv', None) else ''}{d.name}`, which is used at {os.path.basename(d.used[0])}:{d.used[1]}"
                e.note, e.told = where if e.note is None else f"{e.note}\n  note: {where}", True
            raise

    def instance(self, t, args, pos):
        """A generic struct, enum or class with these types."""
        key = (t, tuple(args))
        if key in self.instances:
            return self.instances[key]
        env = self.type_env(t, args, pos)
        memo = {id(t.mod): t.mod, **{id(f.body): f.body for f in t.fns}}
        d, fns = copy.deepcopy((t, t.fns), memo)
        d.name, d.tparams, d.env, d.origin, d.targs, d.used, d.methods = f"{t.name}<{', '.join(map(tstr, args))}>", [], env, t, list(args), pos, {}
        while d.name in t.mod.scope:                          # types of two modules can have one name
            d.name += "'"
        self.instances[key] = t.mod.scope[d.name] = d
        env[t.name] = NamedT(d)                               # its own name, without types, is itself
        for f in fns:
            f.recv, f.env, f.used = d.name, env, pos
        self.extra.append(d)
        saved = self.mod, self.env
        self.mod, self.env = t.mod, env
        if d.kind == 'Class':
            d.line, d.children, d.heirs, d.kinds, d.likes, d.like_pos = [d], [d], [d], [d], [], {}

        def parts():
            self.content(d)
            if d.kind == 'Class':
                self.properties(d)
            for f in fns:
                self.mod = t.mod
                (self.generic_method if generic(f) else self.signature)(f)
            if d.kind == 'Class':
                self.virtuals(d)
        self.told(d, parts)
        self.mod, self.env = saved
        fns = [f for f in fns if not generic(f)]
        self.extra += fns
        if self.unfinished is None:
            self.finish(d, fns)
        else:
            self.unfinished.append((d, fns))
        return d

    def finish(self, d, fns):
        if d.kind == 'Class':
            self.told(d, lambda: self.defaults(d))
        for f in fns:                                         # the others are checked if something uses them
            f.waiting = True
            if '.' in f.name or f.name == '~':
                self.need(f)

    def need(self, f):
        if getattr(f, 'waiting', False):
            f.waiting = False
            self.queue.append(f)

    def generic_method(self, f):
        recv = self.mod.scope.get(f.recv)
        if recv is None or recv.kind not in ('Struct', 'Enum', 'Class'):
            self.err(f"`{f.recv}` is not a struct or enum declared in this module", f.pos, "methods live in the same module as their type")
        if f.name in recv.methods:
            self.err(f"`{f.recv}` already has a method `{f.name}`", f.pos)
        recv.methods[f.name] = f
        has_self = bool(f.params) and f.params[0][0] == 'self'
        t = f.params[0][1] if has_self else None
        f.self_kind = None if not has_self else 'ptr' if t is not None and t.kind == 'TPtr' else 'val'
        f.rparams, f.rret = [('self', NamedT(recv, recv.kind == 'Class' and f.const))] if has_self else [], None

    def fn_instance(self, g, args, pos):
        """A generic function with these types."""
        key = (g, tuple(args))
        f = self.instances.get(key)
        if f is None:
            env = self.type_env(g, args, pos)
            f = self.instances[key] = Node('Fn', g.pos)
            f.__dict__.update(g.__dict__)
            f.name, f.tparams, f.env, f.origin, f.used = f"{g.name}<{', '.join(map(tstr, args))}>", [], env, g, pos
            self.extra.append(f)
            saved = self.mod, self.env
            self.mod, self.env = g.mod, env
            self.told(f, lambda: self.signature(f))
            self.mod, self.env = saved
            self.queue.append(f)
        return f

    def infer(self, f, args, pos, bound_self, given):
        """The types for a generic function, from what it is called with. Leaves the arguments in `given`, checked."""
        params, known = f.params[1:] if bound_self else f.params, {}
        shown = f"{f.recv}.{f.name}" if f.recv else f.name
        if len(args) != len(params):
            self.err(f"`{shown}` takes {len(params)} argument(s), got {len(args)}", pos)
        late = []                                             # a literal is what the others want
        for i, (a, (_, pt, _)) in enumerate(zip(args, params)):
            if pt is None:
                continue
            open_ = any(n.kind == 'TName' and n.path[0] in f.tparams and n.path[0] not in known for n in nodes(pt))
            if not open_:
                saved = self.mod, self.env
                self.mod, self.env = f.mod, {**f.env, **known}
                t = self.rtype(pt)
                self.mod, self.env = saved
                given[i] = self.ex(a, t)
                continue
            read = None                                       # a slice or an address that is only going to be read
            if pt.kind == 'TConst' and (a.kind == 'SliceOf' or (a.kind == 'Un' and a.op == '&')):
                read = JUST_READ if a.kind == 'SliceOf' else PtrT(VOID, True)
            given[i] = v = self.ex(a, read)
            if v.ty in (UINT, UFLOAT, NULLT):
                late.append((pt, v, a))
            else:
                self.match_type(f, pt, v.ty, known)
        for pt, v, a in late:
            if v.ty != NULLT:
                self.match_type(f, pt, self.concretize(v, a.pos).ty, known)
        for name in f.tparams:
            if name not in known:
                self.err(f"can't tell what `{name}` is in `{shown}`", pos, f"say it: `{f.name}<{', '.join(['i32'] * len(f.tparams))}>(...)`")
        return [known[name] for name in f.tparams]

    def match_type(self, f, n, t, known):
        """What the types of f have to be, if n is to be a t."""
        if n.kind == 'TName':
            if n.path[0] in f.tparams and len(n.path) == 1:
                known.setdefault(n.path[0], t)
        elif n.kind == 'TConst':
            self.match_type(f, n.elem, replace(t, ro=False) if getattr(t, 'ro', False) else t, known)
        elif n.kind == 'TOpt':
            self.match_type(f, n.elem, t.elem if isinstance(t, OptT) else t, known)
        elif (n.kind, type(t)) in (('TSlice', SliceT), ('TPtr', PtrT), ('TArray', ArrT)):
            self.match_type(f, n.elem, t.elem, known)
        elif n.kind == 'TResult' and isinstance(t, ResT):
            self.match_type(f, n.val, t.val, known)
            self.match_type(f, n.err, t.err, known)
        elif n.kind == 'TFn' and isinstance(t, FnT) and len(n.params) == len(t.params):
            for a, b in zip(n.params, t.params):
                self.match_type(f, a, b, known)
            if n.ret:
                self.match_type(f, n.ret, t.ret, known)
        elif n.kind == 'TInst' and isinstance(t, NamedT) and getattr(t.decl, 'origin', None):
            saved, self.mod = self.mod, f.mod
            g = self.lookup_type_path(n.path, n.pos, True)
            self.mod = saved
            if t.decl.origin is g:
                for a, b in zip(n.args, t.decl.targs):
                    self.match_type(f, a, b, known)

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
            v = self.concretize(self.ex(a, JUST_READ if a.kind == 'SliceOf' else None), a.pos)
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
        elif spec == 's':
            if not isinstance(t, (SliceT, ArrT)) or t.elem != U8:
                self.err(f"`{{s}}` needs bytes, as a slice or an array of u8, found {tstr(t)}", pos, "a `str` is written by `{}`" if t == STR else None)
        elif re.fullmatch(r'\.[0-9]+', spec):
            if len(spec) > 5 or int(spec[1:]) > 1000:
                self.err(f"`{{{spec}}}` asks for more than 1000 decimals", pos)
            if not is_float(t):
                self.err(f"`{{{spec}}}` needs a float, found {tstr(t)}", pos)
        else:
            self.err(f"unknown format `{{{spec}}}`", pos, "C♭ v0 knows {}, {x}, {c}, {s} and {.N}")

    def builtin_print(self, e, expect):
        return Print(VOID, e.pos, self.format_parts(e, False))

    def builtin_println(self, e, expect):
        return Print(VOID, e.pos, self.format_parts(e, True))

    def builtin_format(self, e, expect):
        if self.mod.unmanaged:
            self.err("an `unmanaged` file can't use `format`", e.pos, "it makes a text, whose memory is counted")
        self.makes_texts = True
        return Format(STR, e.pos, self.format_parts(e, False))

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
        return Alloc(SliceT(t), e.pos, t, n, not (e.callee.unmanaged or self.mod.unmanaged))

    def builtin_malloc(self, e, expect):
        if len(e.args) != 1:
            self.err("malloc takes a number of bytes: `malloc(64)`", e.pos, "`alloc(T, n)` gives n elements of a type, as a []T")
        return Malloc(RAW, e.pos, self.coerce(self.ex(e.args[0], USIZE), USIZE, e.args[0].pos, "the number of bytes"))

    def builtin_free(self, e, expect):
        if len(e.args) != 1:
            self.err("free takes one object, slice or rawptr", e.pos)
        v = self.ex(e.args[0])
        if read_only(v.ty):
            self.err(f"`free` would end the object, and a {tstr(v.ty)} can only be read", e.args[0].pos)
        if is_class(v.ty.elem if isinstance(v.ty, OptT) else v.ty):
            return End(VOID, e.pos, v)
        if v.ty in (RAW, OptT(RAW)):
            x = v
            while isinstance(x, (Widen, Cast)):
                x = x.value
            if isinstance(x, (AddrOf, TextPtr)):
                self.err("this isn't memory from malloc", e.args[0].pos, "a variable goes by itself, and so does a text")
            if isinstance(x, Ticket) and read_only(x.obj.ty):
                self.err(f"`free` would end the object, and a {tstr(x.obj.ty)} can only be read", e.args[0].pos)
            return Free(VOID, e.pos, v)
        if not isinstance(v.ty, SliceT):
            self.err(f"free takes an object, a slice from alloc, or a rawptr from malloc, found {tstr(v.ty)}", e.args[0].pos,
                     "if this came from malloc, write `free(p as rawptr)`" if is_pointer(v.ty) else None)
        if v.ty.ro:
            self.err(f"`free` would end the memory, and a {tstr(v.ty)} can only be read", e.args[0].pos)
        return Free(VOID, e.pos, v)

    def builtin_reinterpret(self, e, expect):
        if len(e.args) != 2:
            self.err("reinterpret takes a type and a pointer or an address: `reinterpret(*u8, p)`", e.pos)
        to, v = self.rtype(e.args[0]), self.ex(e.args[1])
        if v.ty == UINT:
            v = self.concretize(v, e.args[1].pos)
        f, word, literal = v.ty, (USIZE, U64), isinstance(v, IntLit)
        if not is_pointer(to) and to not in word:
            self.err(f"reinterpret gives a pointer, a `usize` or a `u64`, not a {tstr(to)}", e.args[0].pos, "it is for memory; `as` converts values")
        if not is_pointer(f) and f not in word and not literal:
            self.err(f"reinterpret takes a pointer, a `usize` or a `u64`, not a {tstr(f)}", e.args[1].pos, "it is for memory; `as` converts values")
        if not is_pointer(f) and not is_pointer(to):
            self.err("reinterpret is for pointers, and there is none here", e.pos, "`as` converts numbers")
        if holds_counted(f, set()) or holds_counted(to, set()):
            self.err(f"can't reinterpret {tstr(f)} as {tstr(to)}", e.pos, self.same_memory(f, to, False))
        a, b = (t.elem if isinstance(t, OptT) else t for t in (f, to))
        if isinstance(a, PtrT) and a.ro and isinstance(b, PtrT) and not b.ro:
            self.err(f"can't reinterpret {tstr(f)} as {tstr(to)}", e.pos, "what is `const` stays `const`" + ("" if b == RAW else f": `{tstr(replace(b, ro=True))}`"))
        return Cast(to, e.pos, v)

    def builtin_pin(self, e, expect):
        if len(e.args) != 1:
            self.err("pin takes the object to keep", e.pos)
        v = self.ex(e.args[0])
        if isinstance(v.ty, OptT) and is_ref(v.ty):
            self.may_be_null(v, e.args[0].pos)
        if not is_class(v.ty):
            self.err(f"pin takes an object, found {tstr(v.ty)}", e.args[0].pos)
        return Ticket(RAW, e.pos, v, True)

    def builtin_unpin(self, e, expect):
        if len(e.args) != 1:
            self.err("unpin takes the rawptr that pin gave", e.pos)
        v = self.ex(e.args[0])
        if v.ty not in (RAW, OptT(RAW)):
            self.err(f"unpin takes the rawptr that pin gave, found {tstr(v.ty)}", e.args[0].pos)
        return Unpin(VOID, e.pos, v)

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
        if getattr(lhs, 'use', None) and lhs.use.calls:
            return self.assign_call(s, lhs.use)
        lhs = self.place(lhs, s.pos)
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
        v = self.deref_container(self.ex(s.iter, JUST_READ if s.iter.kind == 'SliceOf' else None), s.iter.pos)
        if not (v.ty == STR or isinstance(v.ty, (SliceT, ArrT))):
            self.err(f"can't loop over {tstr(v.ty)}", s.iter.pos, "for a range of numbers write `for i in 0..n`")
        et = U8 if v.ty == STR else v.ty.elem
        each = first = None
        if s.ty:                            # `foreach (T x in xs)`: each element, and then x as a T
            ty = self.rtype(s.ty)
            if ty == VOID:
                self.err("a variable can't be void", s.pos)
            if ty != et:
                each = Local('each', et, False)
                first = self.coerce(LocalRef(et, s.pos, each, lv=True, mut=False), ty, s.pos)
                et = ty
        body, (idx, var) = self.loop_again(s.body, [(s.idx or '_', USIZE), (s.var, et)])
        if each and var:
            body.stmts.insert(0, Let(s.pos, var, first))
            var = each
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
            if not any(h in c.heirs for h in d.heirs):
                self.err(f"a {c.name} is never a {d.name}", p.pos, f"`{d.name}` doesn't come from `{c.name}`")
            for x in d.kinds:
                if x in covered:
                    self.err(f"`{p.name}` is already handled by an earlier arm", p.pos,
                             f"every {d.name} is a {x.name}; put `{p.name}` first" if x is not d else None)
            covered.append(d)
            if p.binds is None:
                return d, []
            if len(p.binds) != 1:
                self.err(f"`{p.name}` is one object, so the pattern gives it one name", p.pos)
            return d, [(p.binds[0], NamedT(d, read_only(t)), None)]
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
        self.mod, self.cur_fn, self.env = f.mod, f, f.env
        owner = f.mod.scope[f.recv] if f.recv else None
        self.who = (f, owner) if owner else (f,)
        self.scopes, self.loops, self.in_defer = [{}], 0, 0
        self.known, self.never_known = set(), changed_elsewhere(f.body)
        params = [self.declare(pname, pt, False, pp) for (pname, pt), (_, _, pp) in zip(f.rparams, f.params)]
        self.self_local = params[0] if owner and owner.kind == 'Class' and f.self_kind else None
        body = Block(f.body.pos, [self.stmt(x) for x in f.body.stmts], not self.terminates(f.body))
        fr = f.rret
        if body.falls and fr != VOID and not (isinstance(fr, ResT) and fr.val == VOID):
            self.err(f"`{f.name}` can reach its end without returning a {tstr(fr)}", f.body.end)
        return Function(f, params, body)


def nesting(t):
    """How deep the types of generics are inside each other in t."""
    if isinstance(t, (PtrT, SliceT, ArrT, OptT)):
        return 1 + nesting(t.elem)
    return 1 + max(map(nesting, getattr(t.decl, 'targs', ())), default=0) if isinstance(t, NamedT) else 0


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


def holds_counted(t, seen):
    """Does a t hold objects or slices, or lead to memory that does? Those are counted, so nobody may see that memory as something else."""
    if is_view(t) or is_class(t):
        return True
    if isinstance(t, (PtrT, ArrT, OptT)):
        return holds_counted(t.elem, seen)
    if isinstance(t, ResT):
        return holds_counted(t.val, seen) or holds_counted(t.err, seen)
    if isinstance(t, FnT):
        return any(holds_counted(p, seen) for p in (*t.params, t.ret))
    if isinstance(t, NamedT) and t not in seen:
        seen.add(t)
        d = t.decl
        return any(holds_counted(ft, seen) for _, ft in (d.rfields if d.kind == 'Struct' else [f for _, fs in d.rvariants for f in fs]))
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


def check(path, **options):
    """The typed tree of the program whose entry module is at path."""
    return Checker(**options).check(path)
