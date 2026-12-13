"""What belongs to an object: its fields, its properties, and what it answers as another class that it is `like` (SPEC K-28 to K-36)."""
from .syntax import Node, generic
from .tree import (Answer, Assign, Block, Call, CallVirtual, Cast, Deref, ExprStmt, Field, Function, Index, Let, Local, LocalRef,
                   New, ObjField, Panic, Return, Widen)
from .types import VOID, ArrT, FnT, NamedT, PtrT, tstr

OPEN = {'private': 0, 'protected': 1, 'public': 2}


def unique(xs):
    out = []
    for x in xs:
        if not any(x is y for y in out):
            out.append(x)
    return out


def owner(f):
    """The class that a function is written in."""
    return f.mod.scope[f.recv]


class Ans:
    """What a class has for a field of a class that it is like.
    field     (class, name) of its own field that answers, or None if functions do: get, and set or None
    rules     what has to allow a change: the property, the field
    seen      which of these says who may use it by this name"""

    def __init__(self, field, get, set_, rules, seen):
        self.field, self.get, self.set, self.rules, self.seen = field, get, set_, rules, seen


class Use:
    """A field or property of an object, as it is used somewhere.
    d         the class that the code knows the object as
    key       (class, name) of the field that is meant, or None for a property with functions of its own
    rows      [(class, its Ans, may it be changed here?)] for every class that the object can be of
    rule      what forbids a change for a plain d, or None
    kept      the object is a `const Name` here, and this isn't `mutable`"""

    def __init__(self, obj, d, key, ty, what, pos, rows, rule, plain):
        self.obj, self.d, self.key, self.ty, self.what, self.pos = obj, d, key, ty, what, pos
        self.rows, self.rule, self.plain = rows, rule, plain
        self.calls = any(not a.field for _, a, _ in rows)
        self.kept = False


class Members:
    # ---- which class is what ----
    def kinds(self, classes):
        """Sets, for every class: `parent`; `line` (the class, its parent and so on); `children` (every class that has it in its line);
        `likes`; `kinds` (all that it answers as: its line first); and `heirs` (every class that answers as it). Returns the
        classes in an order where each comes after those it is made of."""
        for d in classes:
            self.mod, d.heirs, d.children = d.mod, [], []
            if d.parent:
                path, pos = d.parent
                d.parent = self.lookup_type_path(path, pos)
                if d.parent.kind != 'Class':
                    self.err(f"`{'.'.join(path)}` is not a class, so it can't be a parent", pos)
            d.like_pos, likes = {}, []
            for path, pos in d.likes:
                c = self.lookup_type_path(path, pos)
                if c.kind != 'Class':
                    self.err(f"`{'.'.join(path)}` is not a class, so nothing can be like it", pos)
                if c in likes:
                    self.err(f"`{c.name}` is there twice", pos)
                likes.append(c)
                d.like_pos[c] = pos
            d.likes = likes
        for d in classes:
            d.line, c = [d], d.parent
            while c:
                if c is d:
                    self.err(f"`{d.name}` would be its own parent", d.pos)
                if c in d.line:
                    break                            # the error is in another class
                d.line.append(c)
                c = c.parent
        order, state = [], {}

        def visit(d):
            if state.get(d) == 'done':
                return
            if state.get(d) == 'busy':
                self.err(f"`{d.name}` would be like itself", d.pos)
            state[d] = 'busy'
            for c in self.bases(d):
                visit(c)
            state[d] = 'done'
            d.kinds = list(d.line)
            for c in d.likes:
                if c in d.line:
                    self.err(f"a `{d.name}` already is a `{c.name}`, because it comes from it", d.like_pos[c])
            for c in d.line:
                for x in c.likes:
                    d.kinds += [k for k in x.kinds if k not in d.kinds]
            order.append(d)
        for d in classes:
            visit(d)
        for d in classes:
            for c in d.line:
                c.children.append(d)
            for c in d.kinds:
                c.heirs.append(d)
        return order

    @staticmethod
    def bases(d):
        return ([d.parent] if d.parent else []) + d.likes

    # ---- properties, and answers ----
    def properties(self, d):
        """Sets `props`, the properties a class has by a name of its own, and `answers`: (class, field) -> Ans, for every field of the
        classes that it is like."""
        self.mod, d.props, given = d.mod, dict(d.parent.props) if d.parent else {}, {}
        for p in d.properties:
            p.owner, p.trusted = d, self.friends(p.may)
            name = p.path[-1]
            if p.target:
                info = d.info.get(p.target)
                if info is None:
                    self.err(f"`{d.name}` has no field `{p.target}`", p.tpos, "a property names a field, or has a `get`: "
                             "`property x: f64 { get { return ...; } }`")
                if info.owner is not d and info.access == 'private':
                    self.err(f"`{p.target}` is private in class `{info.owner.name}`", p.tpos)
            if len(p.path) == 1:
                if name in d.info or name in d.props:
                    o = (d.info.get(name) or d.props[name]).owner
                    self.err(f"`{d.name}` already has a field or property `{name}`" if o is d else
                             f"`{o.name}`, which `{d.name}` comes from, already has a field or property `{name}`", p.pos)
                p.ty = dict(d.rfields)[p.target] if p.target else self.rtype(p.type)
                if p.ty == VOID:
                    self.err("a property can't be void", p.pos)
                d.props[name] = p
                continue
            c = self.lookup_type_path(p.path[:-1], p.pos)
            shown = f"{c.name}.{name}"
            if c.kind != 'Class' or c not in d.kinds:
                self.err(f"`{d.name}` isn't like `{c.name}`, so it doesn't answer for it", p.pos, f"write `class {d.name} like {c.name}`"
                         if c.kind == 'Class' else None)
            if name not in c.info:
                self.err(f"class `{c.name}` has no field `{name}`", p.pos, "it is a property, which works by itself" if name in c.props else None)
            o = c.info[name].owner
            if o in d.line:
                self.err(f"`{shown}` is a field that `{d.name}` has itself" + (f", from `{o.name}`" if o is not d else ""), p.pos)
            if d.parent and o in d.parent.kinds:
                self.err(f"`{d.parent.name}`, which `{d.name}` comes from, already answers for `{shown}`", p.pos)
            if (o, name) in given:
                self.err(f"`{shown}` is answered twice", p.pos)
            p.ty = dict(c.rfields)[name]
            if p.target and dict(d.rfields)[p.target] != p.ty:
                self.err(f"`{shown}` is a {tstr(p.ty)}, and `{p.target}` a {tstr(dict(d.rfields)[p.target])}", p.tpos)
            given[o, name] = p
        d.answers = dict(d.parent.answers) if d.parent else {}
        for c in d.likes:
            for o in c.kinds:
                if o not in d.line and not (d.parent and o in d.parent.kinds):
                    for name, info in o.info.items():
                        if info.owner is o:
                            self.answer(d, o, name, given, c)

    def answer(self, d, o, name, given, c):
        """The Ans of class d for a field of class o, which it has to answer for because it is like c."""
        if (o, name) in d.answers:
            return d.answers[o, name]
        p, ty, shown = given.get((o, name)), dict(o.rfields)[name], f"{o.name}.{name}"
        if p:
            info = d.info.get(p.target)
            a = Ans((info.owner, p.target), None, None, [p, info], p) if p.target else Ans(None, p.get, p.set, [p], p)
        else:
            via = []                                 # a class that it is like can be like o too, and has an answer
            for b in d.likes:
                if o in b.kinds and o not in b.line:
                    x = b.answers[o, name]
                    if x.field and x.field[0] not in d.line:
                        y = self.answer(d, *x.field, given, b)
                        x = Ans(y.field, y.get, y.set, y.rules + x.rules, x.seen)
                    if not any((x.field, x.get) == (y.field, y.get) for y in via):
                        via.append(x)
            mine = d.info.get(name) or d.props.get(name)
            if len(via) > 1:
                self.err(f"`{d.name}` has two answers for `{shown}`", d.like_pos[c], f"say which: `property {shown} = ...;`")
            if via:
                a = via[0]
            elif mine is None:
                self.err(f"`{d.name}` is like `{c.name}`, and has nothing for `{shown}`, which is a {tstr(ty)}", d.like_pos[c],
                         f"add a field `{name}: {tstr(ty)}`, or say what answers: `property {shown} = ...;`")
            else:
                t = mine.ty if name in d.props else dict(d.rfields)[name]
                if t != ty:
                    self.err(f"`{name}` is a {tstr(t)} in `{d.name}` and a {tstr(ty)} in `{o.name}`, so it can't answer for that", d.like_pos[c],
                             f"say what does: `property {shown} = ...;`")
                if OPEN[mine.access] < OPEN[o.info[name].access]:
                    self.err(f"`{name}` is {mine.access} in `{d.name}` and {o.info[name].access} in `{o.name}`", d.like_pos[c],
                             f"if it may be read as `{shown}`, say so: `property {shown} = {name};`")
                if name in d.info:
                    a = Ans((mine.owner, name), None, None, [mine], mine)
                elif mine.target:
                    info = d.info[mine.target]
                    a = Ans((info.owner, mine.target), None, None, [mine, info], mine)
                else:
                    a = Ans(None, mine.get, mine.set, [mine], mine)
        d.answers[o, name] = a
        return a

    # ---- functions ----
    @staticmethod
    def nearest(fs):
        """Of the versions of a function, those that no other one replaces."""
        return [f for f in fs if not any(g is not f and owner(f) in owner(g).kinds for g in fs)]

    def new_slot(self, f):
        f.slot, f.root, f.roots = len(self.roots), f, [f]
        self.roots.append(f)

    def virtuals(self, d):
        """Sets `slots` (for each virtual function, the version that objects of the class have: number -> function), and adds to the
        methods what it gets from its parent and from the classes it is like."""
        p, bases, mine = d.parent, self.bases(d), {}
        for f in [f for f in d.methods.values() if f.name != '~']:
            old = p.methods.get(f.name) if p else None
            if old and not old.virt:
                self.err(f"`{old.recv}`, which `{d.name}` comes from, already has a function `{f.name}`", f.pos,
                         "it could be replaced if it were `virtual` there")
            olds = unique(b.methods[f.name] for b in bases if f.name in b.methods)
            plain = self.nearest([o for o in olds if not o.virt and o.access != 'private'])
            olds = [o for o in olds if o.virt]
            if not olds:
                if len(plain) == 1:
                    self.err(f"`{plain[0].recv}`, which `{d.name}` is like, already has a function `{f.name}`", f.pos,
                             "it could be replaced if it were `virtual` there")
                if f.virt == 'override':
                    self.err(f"`{f.name}` overrides nothing: " + (
                        f"it isn't virtual in {' and '.join(f'`{o.recv}`' for o in plain)}" if plain else
                        f"`{d.name}` has no parent" if not bases else
                        ' and '.join(f'`{b.name}`' for b in bases) + f" ha{'s' if len(bases) == 1 else 've'} no function `{f.name}`"), f.pos)
                if f.virt:
                    if f.self_kind is None:
                        self.err("a virtual function needs `self`: the object decides which version runs", f.pos)
                    self.new_slot(f)
                    mine[f.slot] = f
                continue
            old = olds[0]
            if f.virt != 'override':
                self.err(f"`{f.name}` is virtual in `{old.recv}`; write `override fn {f.name}` to replace it", f.pos)
            for o in olds:
                if o.final:
                    self.err(f"`{f.name}` is final in `{o.recv}`, so `{d.name}` can't replace it", f.pos)
                if o.const and not f.const:
                    self.err(f"`{f.name}` is `const` in `{o.recv}`, so what replaces it has to be `const` too", f.pos,
                             "who calls it counts on the promise to change nothing of the object")
                if f.self_kind is None or f.rret != o.rret or [t for _, t in f.rparams[1:]] != [t for _, t in o.rparams[1:]]:
                    t = FnT(tuple(t for _, t in o.rparams[1:]), o.rret)
                    self.err(f"`{f.name}` has to take and return the same as the one it overrides: {tstr(t)}, after `self`", f.pos)
                if f.said and f.access != o.access:
                    self.err(f"`{f.name}` is {o.access} in `{o.recv}`, and that can't change", f.pos)
                if o.access != old.access:
                    self.err(f"`{f.name}` is {old.access} in `{old.recv}` and {o.access} in `{o.recv}`, so no function can replace both", f.pos)
            f.access, f.roots = old.access, unique(r for o in olds for r in o.roots)
            f.slot, f.root = f.roots[0].slot, f.roots[0]
            mine.update({r.slot: f for r in f.roots})
        d.slots = dict(mine)
        for s in sorted({s for b in bases for s in b.slots}):
            if s not in mine:
                d.slots[s] = self.one_of(d, unique(b.slots[s] for b in bases if s in b.slots))
        d.slots = dict(sorted(d.slots.items()))
        for b in bases:
            for name in sorted(b.methods):
                if name in d.methods or name == '~':
                    continue
                fs = unique(x.methods[name] for x in bases if name in x.methods)
                if p and name in p.methods and not p.methods[name].virt:
                    fs = [p.methods[name]]           # it can't be replaced, so this stays what the name means
                fs = [f for f in fs if f.virt or f.access != 'private' or owner(f) in d.line] or fs[:1]
                d.methods[name] = self.one_of(d, fs)
        for p in d.properties:
            if len(p.path) == 1 and p.path[0] in d.methods:
                self.err(f"`{d.name}` already has a function `{p.path[0]}`", p.pos)

    def one_of(self, d, fs):
        fs = self.nearest(fs)
        if len(fs) > 1:
            a, b = fs[:2]
            last = next((f for f in fs if f.final), None)
            if last:
                self.err(f"`{a.recv}` and `{b.recv}` both bring a function `{a.name}`, and it is final in `{last.recv}`, so `{d.name}` can't be both", d.pos)
            self.err(f"`{a.recv}` and `{b.recv}` both bring a function `{a.name}`, so `{d.name}` needs its own", d.pos,
                     f"write `{'override ' if a.virt or b.virt else ''}fn {a.name}(...)` in `{d.name}`; it can call `{a.recv}.{a.name}(self, ...)`")
        return fs[0]

    def taken_over(self, classes):
        """A class gets the functions of the classes that it is like. They have to be able to change what they change, also where they
        are `const`."""
        for d in classes:
            for c in d.kinds:
                if c in d.line or (d.parent and c in d.parent.kinds):
                    continue
                fns = [f for f in c.mod.items if f.kind == 'Fn' and f.recv == c.name and f.name not in ('~', 'clone.from') and not generic(f)]
                for f in fns:
                    if getattr(f, 'virt', None) and all(d.slots[r.slot] is not f for r in f.roots):
                        continue                     # d has another version
                    pos = next(p for b, p in d.like_pos.items() if c in b.kinds)
                    note = (f"`{f.name}` is final in `{c.name}`, so `{d.name}` can't have its own" if f.final else
                            f"write an `override fn {f.name}` in `{d.name}`" if f.virt else
                            None if '.' in f.name else f"`{d.name}` could have its own `{f.name}` if it were `virtual` in `{c.name}`")
                    for key, part in self.changes.get(f, ()):
                        a = d.answers.get(key)
                        if a is None:
                            continue
                        name, shown = key[1], f"`{key[0].name}.{key[1]}` of a `{d.name}`"
                        if not ((a.field and all(r.how != 'const' for r in a.rules)) or (a.set and not part)):
                            self.err(f"`{c.name}.{f.name}` changes `{name}`, and {shown} can't be changed" + (" in part" if a.set else ""), pos, note)
                        if any(r.final and not self.trusts(r, [r.owner], (f, c)) for r in a.rules):
                            self.err(f"`{c.name}.{f.name}` changes `{name}`, and {shown} is final", pos, note)
                        if f.const and not self.loose(a):
                            self.err(f"`{c.name}.{f.name}` is `const` and changes `{name}`, and {shown} isn't `mutable`", pos, note)

    def only_read(self):
        """What is read through a `const Name` may be answered by a `get` of any class that is like it, and has to stay a promise there."""
        for f, d, key in self.const_reads:
            for r in d.heirs:
                a = None if key[0] in r.line else r.answers[key]
                if a and a.get and not a.get.const:
                    self.err(f"`{f.recv + '.' if f.recv else ''}{f.name}` reads `{key[1]}` of a `const {d.name}`, and the `get` for `{key[0].name}.{key[1]}` in "
                             f"`{a.get.recv}` isn't `const`", a.get.pos, "write `const get { ... }`")

    # ---- using them ----
    def member(self, t, name, pos):
        """What `object.name` means for an object of type t: (key or None, type, rules, Ans, shown). None if there is nothing."""
        d = t.decl

        def cands():
            if name in d.info:
                i = d.info[name]
                yield i, (i.owner, name), [i], Ans((i.owner, name), None, None, [i], i), name
            if name in d.props:
                yield self.property_member(d, d.props[name])
            for c in d.kinds:
                if c not in d.line:
                    if name in c.info and c.info[name].owner is c:
                        a = d.answers[c, name]
                        yield a.seen, (c, name), a.rules, a, f"{c.name}.{name}"
                    elif name in c.props and c.props[name].owner is c:
                        yield self.property_member(d, c.props[name])
        found = list(cands())
        if not found:
            return None
        ok = [m for m in found if self.usable(m[0])]
        if not ok:
            i = found[0][0]
            self.check_access(i.owner, name, i.access, pos, i.trusted)
        first = ok[0]
        if not ((name in d.info or name in d.props) and first is found[0]):      # what it has by itself comes before that
            for m in ok[1:]:
                if (m[3].field, m[3].get) != (first[3].field, first[3].get):
                    a, b = first[4].split('.')[0], m[4].split('.')[0]
                    self.err(f"a `{d.name}` has a `{name}` as a `{a}` and another one as a `{b}`", pos, f"say which: `(x as {'const ' if t.ro else ''}{a}).{name}`")
        return first[1:]

    def property_member(self, d, p):
        if p.target:
            i = p.owner.info[p.target]
            return p, (i.owner, p.target), [p, i], Ans((i.owner, p.target), None, None, [p, i], p), p.path[-1]
        return p, None, [p], Ans(None, p.get, p.set, [p], p), p.path[-1]

    def usable(self, i):
        return i.access == 'public' or self.within(i.owner, i.owner.heirs if i.access == 'protected' else [i.owner], i.trusted)

    def allows(self, rule, r):
        """May this code change what `rule` is about, in an object of class r? The functions of a class that r is like count as its own,
        but not where it is `final`."""
        if rule.how != 'immutable':
            return rule.how is None
        if rule.final:
            return self.within(rule.owner, [rule.owner], rule.trusted)
        return self.within(rule.owner, rule.owner.children, rule.trusted) or any(w in r.kinds and w not in r.line for w in self.who)

    @staticmethod
    def trusts(rule, classes, who):
        """Is `who`, a function and its class, in one of these classes, or trusted by one, or trusted with what `rule` is about?"""
        return any(w in rule.trusted or any(w is c or w in c.trusted for c in classes) for w in who)

    @staticmethod
    def loose(a):
        """Is the answer a field that is `mutable`, so that a `const` function may change it?"""
        return bool(a.field) and a.field[0].info[a.field[1]].loose

    def own_self(self, v):
        """Is v the object that the function being checked belongs to?"""
        while isinstance(v, (Widen, Cast)):
            v = v.value
        return isinstance(v, LocalRef) and v.local is self.self_local

    def use(self, v, d, key, ty, rules, ans, shown, pos):
        """The value of a field or property of the object v, which is a d. What it takes to change it is in `use` of the result."""
        def answer(r):
            return ans if not key else Ans(key, None, None, [], None) if key[0] in r.line else r.answers[key]
        rule = next((r for r in rules + answer(d).rules if not self.allows(r, d)), None)
        rows = [(r, answer(r), rule is None and all(self.allows(x, r) for x in answer(r).rules)
                 and (not v.ty.ro or self.loose(answer(r)))) for r in d.heirs]
        what = shown if '.' in shown or not key or len(rules) > 1 else f"{d.name}.{shown}"
        u = Use(v, d, key, ty, what, pos, rows, rule, key is not None and key[0] in d.line and len(rules) == 1)
        if v.ty.ro:
            u.kept = not self.loose(answer(d))
            if answer(d).get and not answer(d).get.const:
                self.err((f"`{self.cur_fn.name}` is `const`" if self.own_self(v) else f"this is a `{tstr(v.ty)}`")
                         + f", and the `get` of `{what}` isn't{'' if self.own_self(v) else ' `const`'}, so it may change the object", pos,
                         "a `const get { ... }` promises not to")
            if key:
                self.const_reads.append((self.cur_fn, d, key))
        out = self.read(u, v)
        out.use = u
        return out

    def read(self, u, v):
        fields, gets = unique_values(a.field for _, a, _ in u.rows), unique(a.get for _, a, _ in u.rows)
        if not u.calls and len(fields) == 1:
            return ObjField(u.ty, u.pos, v, fields[0][1], lv=True, mut=u.rule is None)
        if not u.calls:
            return Deref(u.ty, u.pos, Answer(PtrT(u.ty), u.pos, v, u.what, [(r, a.field[1]) for r, a, _ in u.rows]), lv=True, mut=u.rule is None)
        if len(gets) == 1:
            return Call(u.ty, u.pos, gets[0], [self.coerce(v, gets[0].rparams[0][1], u.pos)])
        return CallVirtual(u.ty, u.pos, self.accessor(u.key, 'get'), [self.coerce(v, NamedT(u.key[0], v.ty.ro), u.pos)])

    def refuse(self, u, pos):
        a = next(a for r, a, _ in u.rows if r is u.d)
        note = ("it has no `set`" if u.rule is None else "it stays as `new` made it" if u.rule.how == 'const' else
                "only " + self.who_may(u.rule) + " can")
        self.err(f"access denied: `{u.what}` of a `{u.d.name}` can't be changed", pos, note)

    def promised(self, u, pos):
        field = next(a for r, a, _ in u.rows if r is u.d).field
        self.err(f"`{self.cur_fn.name}` is `const`, so it can't change `{u.what}`" if self.own_self(u.obj) else
                 f"this is a `{tstr(u.obj.ty)}`, so `{u.what}` can't be changed through it", pos,
                 f"a field that `const` functions may change is `mutable {field[1]}: ...`" if field else None)

    def who_may(self, i):
        return ' and '.join([f"`{i.owner.name}`"] + ["its children"] * (len(i.owner.children) > 1 and not i.final) + [f"`{w.name}`" for w in i.trusted])

    def sliced(self, v, pos, read):
        """An array to take a slice of, and whether that can only be read. read: it is all that is asked for."""
        base = v
        while isinstance(base, Field) or (isinstance(base, Index) and isinstance(base.base.ty, ArrT)):
            base = base.base
        u = getattr(base, 'use', None)
        if read or not v.mut or (u and u.kept):
            return v, True
        return self.place(v, pos) if u else v, False

    def place(self, v, pos):
        """v, as a place to change or to point at, where it lies in a field of an object that answers in different ways."""
        base, over = v, []
        while isinstance(base, Field) or (isinstance(base, Index) and isinstance(base.base.ty, ArrT)):
            over.append(base)
            base = base.base
        u = getattr(base, 'use', None)
        if u is None or (u.plain and u.rule):        # the second has an error of its own, see denied()
            return v
        if u.rule:
            self.refuse(u, pos)
        if not next(a for r, a, _ in u.rows if r is u.d).field:
            self.err(f"`{u.what}` of a `{u.d.name}` is answered by a function, so it has no address, and can only be changed as a whole", pos)
        if u.kept:
            self.promised(u, pos)
        self.changed(u, True)
        if isinstance(base, ObjField):
            return v
        table = [(r, a.field[1] if ok and a.field else None) for r, a, ok in u.rows]
        new = Deref(u.ty, u.pos, Answer(PtrT(u.ty), u.pos, u.obj, u.what, table), lv=True, mut=True)
        if not over:
            return new
        over[-1].base = new
        for x in over:
            x.lv = x.mut = True
        return v

    def changed(self, u, part):
        """Notes what the function being checked changes of its own object, for taken_over()."""
        if u.key and self.own_self(u.obj):
            self.changes.setdefault(self.cur_fn, []).append((u.key, part))

    def assign_call(self, s, u):
        """An assignment to something that a function answers for, at least in some objects."""
        if u.rule:
            self.refuse(u, s.pos)
        mine = next(a for r, a, _ in u.rows if r is u.d)
        if not mine.field and not mine.set:
            self.refuse(u, s.pos)
        if u.kept:
            self.promised(u, s.pos)
        self.changed(u, False)
        may = [(r, '' if ok and (a.field or a.set) else None) for r, a, ok in u.rows]
        obj, before = u.obj, []
        checked = obj if all(n is not None for _, n in may) else Answer(obj.ty, u.pos, obj, u.what, may)
        if s.op != '=' and not (isinstance(obj, LocalRef) and not obj.local.mut):       # the object is found once
            loc = Local('each', obj.ty, False)
            before = [Let(s.pos, loc, checked)]
            obj = checked = LocalRef(obj.ty, u.pos, loc, lv=True)
        if s.op == '=':
            value = self.coerce(self.ex(s.rhs, u.ty), u.ty, s.rhs.pos)
        else:
            now = self.read(u, obj)
            value = self.coerce(self.binop(s.op[:-1], now, self.ex(s.rhs, u.ty), s.oppos, u.ty), u.ty, s.oppos)
        sets = unique(a.set for _, a, ok in u.rows if ok)
        if len(sets) == 1 and sets[0]:
            call = Call(VOID, s.pos, sets[0], [self.coerce(checked, NamedT(owner(sets[0])), u.pos), value])
        else:
            call = CallVirtual(VOID, s.pos, self.accessor(u.key, 'set'), [self.coerce(checked, NamedT(u.key[0], obj.ty.ro), u.pos), value])
        call = ExprStmt(s.pos, call)
        return Block(s.pos, before + [call], True) if before else call

    def accessor(self, key, what):
        """A virtual function that reads or sets the field `key`, whatever answers for it."""
        f = self.accessors.get((key, what))
        if f is None:
            f = self.accessors[key, what] = self.direct(key, what)
            self.new_slot(f)
            for r in key[0].heirs:
                a = None if key[0] in r.line else r.answers[key]
                r.slots[f.slot] = f if a is None else self.direct(a.field, what) if a.field else a.get if what == 'get' else a.set
        return f

    # ---- clone() ----
    @staticmethod
    def stuck(d):
        """The class because of which a d can't be cloned, or None: the copy would do once more what its destructor does."""
        return next((c for c in d.line if c.end and not c.cloner), None)

    def cloner(self, d):
        """A virtual function that makes a copy of a d, as what the object really is."""
        f = self.cloners.get(d)
        if f is None:
            f = self.cloners[d] = self.copier(d, d)
            self.new_slot(f)
            for r in d.heirs:
                r.slots[f.slot] = f if r is d else self.copier(r, d)
        return f

    def copier(self, r, d):
        """A function that copies an r, field by field, then runs the `clone(from)` of its classes, and gives the copy as a d."""
        pos, me, new, bad = r.pos, Local('self', NamedT(r, True), False), Local('copy', NamedT(r), False), self.stuck(r)

        def ref(x, t):
            return self.coerce(LocalRef(x.ty, pos, x, lv=True), t, pos)
        f = Node('Fn', pos, pub=True, name='clone.' + d.name, recv=r.name, mod=r.mod, access='public', virt='virtual', const=True, final=False,
                 self_kind='val', rparams=[('self', me.ty)], rret=NamedT(d), body=Node('Block', pos, stmts=[], end=pos))
        if bad:
            sts = [ExprStmt(pos, Panic(VOID, pos, [f"a {r.name} can't be cloned: {bad.name} has a destructor and no clone(from)".encode()]))]
        else:
            sts = [Let(pos, new, New(new.ty, pos, r, [(n, ObjField(t, pos, ref(me, me.ty), n, lv=True)) for n, t in r.rfields]))]
            sts += [ExprStmt(pos, Call(VOID, pos, c.cloner, [ref(new, NamedT(c)), ref(me, NamedT(c, True))])) for c in reversed(r.line) if c.cloner]
            sts.append(Return(pos, 'value', ref(new, NamedT(d))))
        self.made.append(Function(f, [me], Block(pos, sts, False)))
        return f

    def direct(self, key, what):
        """A function that reads or sets a field of a class that has it."""
        f = self.directs.get((key, what))
        if f is None:
            c, name = key
            ty, pos, me = dict(c.rfields)[name], c.info[name].pos, Local('self', NamedT(c), False)
            value = Local('value', ty, False)
            place = ObjField(ty, pos, LocalRef(me.ty, pos, me, lv=True), name, lv=True, mut=True)
            locs = [me] if what == 'get' else [me, value]
            f = self.directs[key, what] = Node(
                'Fn', pos, pub=True, name=f"{name}.{what}", recv=c.name, mod=c.mod, access='public', virt='virtual', const=False, final=False, self_kind='val',
                rparams=[(x.name, x.ty) for x in locs], rret=ty if what == 'get' else VOID, body=Node('Block', pos, stmts=[], end=pos))
            st = Return(pos, 'value', place) if what == 'get' else Assign(pos, place, LocalRef(ty, pos, value, lv=True), False)
            self.made.append(Function(f, locs, Block(pos, [st], what == 'set')))
        return f


def unique_values(xs):
    out = []
    for x in xs:
        if x not in out:
            out.append(x)
    return out
