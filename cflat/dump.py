"""The typed tree as text. lib/src/tree.cpp writes the same text, so that the two checkers can be compared."""
import struct

from .tree import If, Tree
from .types import VOID, ArrT, FnT, NamedT, OptT, PtrT, ResT, SliceT, tstr


def quoted(b):
    return '"' + ''.join(chr(c) if 0x20 <= c < 0x7f and c not in (34, 92) else f'\\{c:02x}' for c in b) + '"'


def path(d):
    return d.mod.name + '.' + (d.recv + '.' if getattr(d, 'recv', None) else '') + d.name


def type_(t):
    if isinstance(t, PtrT):
        return ('const ' if t.ro else '') + '*' + type_(t.elem)
    if isinstance(t, OptT):
        return '?' + type_(t.elem)
    if isinstance(t, SliceT):
        return ('const ' if t.ro else '') + '[]' + type_(t.elem)
    if isinstance(t, ArrT):
        return f'[{t.n}]{type_(t.elem)}'
    if isinstance(t, FnT):
        return f"fn({','.join(type_(p) for p in t.params)})" + ('' if t.ret == VOID else '->' + type_(t.ret))
    if isinstance(t, ResT):
        return f'({type_(t.val)}!{type_(t.err)})'
    return ('const ' if t.ro else '') + path(t.decl) if isinstance(t, NamedT) else tstr(t)


class Dumper:
    def __init__(self):
        self.out, self.ids = [], {}

    def local(self, loc):
        if loc is None:
            return '_'
        n = self.ids.setdefault(loc, len(self.ids))
        return f"{loc.name}#{n}{'!' if loc.mut else ''}"

    def w(self, s):
        self.out.append(s)

    def expr(self, e):
        if e is None:
            self.w('-')
            return
        k = type(e).__name__
        self.w(f"({k}:{type_(e.ty)}@{e.pos[1]}.{e.pos[2]}{('!' if e.mut else '=') if e.lv else ''}")
        if k == 'FloatLit':
            bits = 'nan' if e.value != e.value else struct.pack('>d', e.value).hex()
            self.w(f" {bits} {e.text}")
        elif k == 'TextPtr':
            self.w((' wide ' if e.wide else ' ') + quoted(e.data))
        elif k in ('StructLit', 'New'):
            for name, v in e.values:
                self.w(f' {name}=')
                self.expr(v)
        elif k == 'EnumLit':
            self.w(' ' + e.variant)
            self.kids(e.values)
        elif k == 'SizeOf':
            self.w(' ' + type_(e.of))
        elif k == 'LocalRef':
            self.w(' ' + self.local(e.local))
        elif k == 'GlobalRef':
            self.w(' ' + path(e.decl))
        elif k in ('Field', 'ObjField'):
            self.kids([e.base if k == 'Field' else e.obj])
            self.w(' ' + e.name)
        elif k == 'Answer':
            self.kids([e.obj])
            self.w(f' {e.what}' + ''.join(f" {path(c)}={'-' if n is None else n}" for c, n in e.table))
        elif k == 'AsObject':
            self.kids([e.value])
            self.w(' ' + path(e.decl))
        elif k == 'Ticket':
            self.kids([e.obj])
            self.w(' pin' if e.pin else '')
        elif k == 'FnRef':
            self.w(' ' + path(e.fn))
        elif k in ('Call', 'CallVirtual'):
            self.w(' ' + path(e.fn))
            self.kids(e.args)
        elif k in ('Print', 'Panic', 'Format'):
            for part in e.parts:
                self.w(' ')
                if isinstance(part, bytes):
                    self.w(quoted(part))
                else:
                    self.w('{' + part[1] + ' ')
                    self.expr(part[0])
                    self.w('}')
        elif k == 'Assert':
            self.kids([e.cond])
            self.w(' ' + quoted(e.text.encode()))
        elif k == 'Alloc':
            self.w((' ' if e.managed else ' unmanaged ') + type_(e.elem))
            self.kids([e.count])
        else:      # the fields in order, each an Expr, a list of them, or a plain value
            for name in e.fields:
                v = getattr(e, name)
                if v is None or isinstance(v, Tree):
                    self.kids([v])
                elif isinstance(v, list):
                    self.kids(v)
                else:
                    self.w(' ' + (quoted(v) if isinstance(v, bytes) else str(v).lower() if isinstance(v, bool) else str(v)))
        self.w(')')

    def kids(self, es):
        for e in es:
            self.w(' ')
            self.expr(e)

    def line(self, depth, s):
        self.w('\n' + '  ' * depth + s)

    def block(self, b, d):
        self.w(' {' if b.falls else ' {.')             # `{.` when control can't reach the end
        for s in b.stmts:
            self.stmt(s, d + 1)
        self.w(' }')

    def stmt(self, s, d):
        self.line(d, f'@{s.pos[1]}.{s.pos[2]} ')
        self.bare(s, d)

    def bare(self, s, d):
        k = type(s).__name__
        if k == 'Block':
            self.w('Block')
            self.block(s, d)
        elif k == 'Let':
            self.w('Let ' + self.local(s.local))
            self.kids([s.init])
        elif k == 'Assign':
            self.w('Update' if s.compound else 'Assign')
            self.kids([s.place, s.value])
        elif k == 'ExprStmt':
            self.w('Do')
            self.kids([s.value])
        elif k == 'Return':
            self.w('Return ' + s.how)
            self.kids([s.value])
        elif k == 'If':
            self.w('If')
            self.kids([s.cond])
            self.block(s.then, d)
            if s.els is not None:
                self.w(' else ')
                (self.bare if isinstance(s.els, If) else self.block)(s.els, d)
        elif k == 'While':
            self.w('While')
            self.kids([s.cond])
            self.block(s.body, d)
        elif k == 'Loop':
            self.w('Loop')
            self.kids([s.count])
            self.w(' ' + self.local(s.var))
            self.block(s.body, d)
        elif k == 'DoWhile':
            self.w('DoUntil' if s.until else 'DoWhile')
            self.block(s.body, d)
            self.kids([s.cond])
        elif k == 'ForRange':
            self.w('ForRange ' + self.local(s.var))
            self.kids([s.lo, s.hi])
            self.block(s.body, d)
        elif k == 'ForEach':
            self.w('ForEach ' + self.local(s.index) + ' ' + self.local(s.var))
            self.kids([s.seq])
            self.block(s.body, d)
        elif k == 'Defer':
            self.w('Defer')
            self.stmt(s.body, d + 1)
        elif k == 'Match':
            self.w('Match ' + s.on)
            self.kids([s.subject])
            for a in s.arms:
                self.line(d + 1, f'@{a.pos[1]}.{a.pos[2]} =>')
                self.w(' _' if a.tests is None else ''.join(f' {t if isinstance(t, (str, int)) else path(t)}' for t in a.tests))
                for loc, what in a.binds:
                    self.w(f" ({self.local(loc)} {what or '-'})")
                self.block(a.body, d + 1)
        else:
            self.w(k)


def dump(program):
    d = Dumper()
    for s in program.setup:
        if s.kind == 'Extern':
            d.w(f'extern {path(s)} "{s.header or ""}"' + ''.join(f' {n}:{type_(t)}' for n, t in s.rparams))
            d.w(f' -> {type_(s.rret)}\n')
        else:
            d.w(f"{'const' if s.const else 'var'} {path(s)}:{type_(s.rty)} ")
            d.expr(s.value)
            d.w('\n')
    for m in program.modules.values():
        for it in m.items:
            if it.kind == 'Class':
                d.w('class ' + path(it) + (':' + path(it.parent) if it.parent else '') + ''.join(f' like {path(c)}' for c in it.kinds if c not in it.line)
                    + ''.join(f" {s}.{program.roots[s].name}={path(f) if f else '-'}" for s, f in it.slots.items())
                    + ''.join(f' {n}:{type_(t)}' for n, t in it.rfields) + '\n')
            if it.kind == 'Struct':
                d.w('struct ' + path(it) + ''.join(f' {n}:{type_(t)}' for n, t in it.rfields) + '\n')
            elif it.kind == 'Enum':
                d.w('enum ' + path(it) + ''.join(f" {v}({''.join(f' {n}:{type_(t)}' for n, t in fs)})"
                                                for v, fs in it.rvariants) + '\n')
    for f in program.functions:
        d.ids = {}
        g = f.decl
        d.w(f"fn {path(g)}@{g.pos[1]}{ {'val': ' self', 'ptr': ' *self'}.get(g.self_kind, '')}")
        d.w(''.join(f' {d.local(p)}:{type_(t)}' for p, (_, t) in zip(f.params, g.rparams)))
        d.w(f' -> {type_(g.rret)}')
        d.block(f.body, 0)
        d.w('\n')
    return ''.join(d.out)
