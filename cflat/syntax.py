"""From C♭ source text to a syntax tree: errors, the lexer and the parser."""

SOURCES = {}        # path -> source text, for showing the line an error is on


# ============================================================================
# Diagnostics
# ============================================================================

class CompileError(Exception):
    def __init__(self, msg, pos=None, note=None):
        super().__init__(msg)
        self.msg, self.pos, self.note = msg, pos, note


def format_error(e):
    out = []
    if e.pos:
        path, line, col = e.pos
        out.append(f"{path}:{line}:{col}: error: {e.msg}")
        src = SOURCES[path].split('\n') if path in SOURCES else []
        if 0 < line <= len(src):
            out.append(f" {line:4} | {src[line - 1].rstrip()}")
            out.append(f"      | {' ' * (col - 1)}^")
    else:
        out.append(f"error: {e.msg}")
    if e.note:
        out.append(f"  note: {e.note}")
    return '\n'.join(out)


# ============================================================================
# Lexer
# ============================================================================

KEYWORDS = {'fn', 'let', 'var', 'const', 'struct', 'enum', 'match', 'if', 'else', 'while',
            'for', 'in', 'return', 'break', 'continue', 'defer', 'try', 'catch', 'err',
            'import', 'pub', 'extern', 'as', 'true', 'false', 'zero', 'loop', 'do', 'foreach', 'until', 'nullptr'}
OPS = ['<<=', '>>=', '+%=', '-%=', '*%=',
       '+%', '-%', '*%', '..', '->', '=>', '==', '!=', '<=', '>=', '&&', '||', '<<', '>>',
       '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=',
       '+', '-', '*', '/', '%', '&', '|', '^', '~', '!', '<', '>', '=', '.', ',', ':', ';',
       '(', ')', '{', '}', '[', ']', '?']
ASSIGN_OPS = {'=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>=', '+%=', '-%=', '*%='}
DIGITS = frozenset('0123456789')
LETTERS = frozenset('ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_')
WORD = LETTERS | DIGITS
ESCAPES = {'n': 10, 't': 9, 'r': 13, '0': 0, '\\': 92, "'": 39, '"': 34}


class Tok:
    __slots__ = ('kind', 'val', 'pos')

    def __init__(self, kind, val, pos):
        self.kind, self.val, self.pos = kind, val, pos


def lex(path, text):
    toks = []
    i, line, col, n = 0, 1, 1, len(text)

    def advance(k):
        nonlocal i, line, col
        for _ in range(k):
            if text[i] == '\n':
                line, col = line + 1, 1
            else:
                col += 1
            i += 1

    def escape(j, pos):
        if j + 1 >= n:
            raise CompileError("unfinished escape sequence", pos)
        c = text[j + 1]
        if c in ESCAPES:
            return [ESCAPES[c]], j + 2
        if c == 'x':
            h = text[j + 2:j + 4]
            if len(h) == 2 and all(ch in '0123456789abcdefABCDEF' for ch in h):
                return [int(h, 16)], j + 4
            raise CompileError("\\x needs two hex digits", pos)
        raise CompileError(f"unknown escape sequence \\{c}", pos)

    def string_body(j, pos):
        data = []
        while True:
            if j >= n or text[j] == '\n':
                raise CompileError("unterminated string literal", pos)
            ch = text[j]
            if ch == '"':
                return data, j + 1
            if ch == '\\':
                bs, j = escape(j, pos)
                data += bs
                continue
            data += list(ch.encode('utf-8'))
            j += 1

    while i < n:
        c = text[i]
        if c in ' \t\r\n':
            advance(1)
            continue
        if text.startswith('//', i):
            while i < n and text[i] != '\n':
                advance(1)
            continue
        if text.startswith('/*', i):
            j = text.find('*/', i + 2)
            if j < 0:
                raise CompileError("unterminated /* comment", (path, line, col))
            advance(j + 2 - i)
            continue
        pos = (path, line, col)
        if c in 'cw' and i + 1 < n and text[i + 1] == '"':
            data, j = string_body(i + 2, pos)
            toks.append(Tok('cstr' if c == 'c' else 'wstr', data, pos))
            advance(j - i)
            continue
        if c in LETTERS:
            j = i
            while j < n and text[j] in WORD:
                j += 1
            w = text[i:j]
            toks.append(Tok('kw' if w in KEYWORDS else 'id', w, pos))
            advance(j - i)
            continue
        if c in DIGITS:
            j = i
            if text.startswith(('0x', '0X', '0b', '0B'), i):
                base = 16 if text[i + 1] in 'xX' else 2
                digits = '0123456789abcdefABCDEF_' if base == 16 else '01_'
                j = i + 2
                while j < n and text[j] in digits:
                    j += 1
                body = text[i + 2:j].replace('_', '')
                if not body:
                    raise CompileError("number literal has no digits", pos)
                tok = Tok('int', int(body, base), pos)
            else:
                while j < n and (text[j] in DIGITS or text[j] == '_'):
                    j += 1
                is_float = False
                if j + 1 < n and text[j] == '.' and text[j + 1] in DIGITS:
                    is_float = True
                    j += 1
                    while j < n and (text[j] in DIGITS or text[j] == '_'):
                        j += 1
                if j < n and text[j] in 'eE':
                    k = j + 1
                    if k < n and text[k] in '+-':
                        k += 1
                    if k < n and text[k] in DIGITS:
                        is_float = True
                        j = k
                        while j < n and text[j] in DIGITS:
                            j += 1
                s = text[i:j].replace('_', '')
                # 21 digits are already past 2^64, and Python refuses to convert very long ones
                tok = Tok('float', s, pos) if is_float else Tok('int', int(s.lstrip('0')[:21] or '0'), pos)
            if j < n and text[j] in LETTERS:
                raise CompileError("number literals take no suffix; use `as` for a type, e.g. `5 as u8`", pos)
            if tok.kind == 'int' and tok.val >= 1 << 64:
                raise CompileError("integer literal is larger than any C♭ integer type", pos)
            toks.append(tok)
            advance(j - i)
            continue
        if c == "'":
            j = i + 1
            if j < n and text[j] == '\\':
                bs, j = escape(j, pos)
                v = bs[0]
            elif j < n and text[j] not in "'\n":
                v = ord(text[j])
                j += 1
            else:
                raise CompileError("empty character literal", pos)
            if j >= n or text[j] != "'":
                raise CompileError("unterminated character literal", pos)
            toks.append(Tok('char', v, pos))
            advance(j + 1 - i)
            continue
        if c == '"':
            data, j = string_body(i + 1, pos)
            toks.append(Tok('str', data, pos))
            advance(j - i)
            continue
        for op in OPS:
            if text.startswith(op, i):
                toks.append(Tok('op', op, pos))
                advance(len(op))
                break
        else:
            shown = c if ' ' < c < '\x7f' or (c > '\xa0' and c != '\ufeff') else f"U+{ord(c):04X}"
            raise CompileError(f"unexpected character `{shown}`", pos,
                               "names use the letters A-Z and a-z, digits and `_`" if c > '\x7f' else None)
    toks.append(Tok('eof', None, (path, line, col)))
    return toks


# ============================================================================
# Parser
# ============================================================================

class Node:
    def __init__(self, kind, pos, **kw):
        self.kind = kind
        self.pos = pos
        self.__dict__.update(kw)


def tdesc(t):
    if t.kind == 'eof':
        return 'end of file'
    if t.kind in ('str', 'cstr', 'wstr'):
        return 'a string literal'
    if t.kind == 'char':
        return 'a character literal'
    return f'`{t.val}`'


def is_path(e):
    return e.kind == 'Name' or (e.kind == 'Field' and is_path(e.e))


def generic(d):
    """The names of the types that a declaration still needs, as in `class List<T>`."""
    return getattr(d, 'tparams', ())


BIN_LEVELS = [('||',), ('&&',), ('==', '!=', '<', '<=', '>', '>='), ('|',), ('^',), ('&',),
              ('<<', '>>'), ('+', '-', '+%', '-%'), ('*', '/', '%', '*%')]
CMP_OPS = set(BIN_LEVELS[2])
NOT_GENERIC = {'i8', 'i16', 'i32', 'i64', 'isize', 'u8', 'u16', 'u32', 'u64', 'usize', 'f32', 'f64', 'bool', 'void', 'str', 'int', 'long', 'rawptr'}
STMT_HINTS = {
    'switch': "C♭ has no `switch`; use `match` (no fallthrough, and missing cases are compile errors)",
    'goto': "C♭ has no `goto`; use `defer` for cleanup and `break`/`return` to leave early",
    'typedef': "C♭ has no typedef; name a `struct` or `enum` and use that name directly",
}


class Parser:
    def __init__(self, toks):
        self.toks, self.i, self.no_struct, self.no_as = toks, 0, False, False
        self.split = []                     # the tokens that close_types() has cut, while it may not count
        self.unmanaged = False              # does the file begin with `unmanaged;`?

    def peek(self, k=0):
        return self.toks[min(self.i + k, len(self.toks) - 1)]

    def next(self):
        t = self.toks[self.i]
        if t.kind != 'eof':
            self.i += 1
        return t

    def at(self, v):
        t = self.toks[self.i]
        return t.kind in ('op', 'kw') and t.val == v

    def accept(self, v):
        return self.next() if self.at(v) else None

    def expect(self, v, note=None):
        if self.at(v):
            return self.next()
        t = self.peek()
        raise CompileError(f"expected `{v}`, found {tdesc(t)}", t.pos, note)

    def ident(self, what='a name'):
        t = self.peek()
        if t.kind == 'id':
            self.i += 1
            return t.val
        raise CompileError(f"expected {what}, found {tdesc(t)}", t.pos)

    def pos(self):
        return self.peek().pos

    def comma_list(self, close, item):
        out = []
        while not self.accept(close):
            out.append(item())
            if not self.accept(','):
                self.expect(close)
                break
        return out

    def adjacent_twice(self, op):
        a, b = self.peek(), self.peek(1)
        return (a.kind == 'op' and a.val == op and b.kind == 'op' and b.val == op
                and a.pos[1] == b.pos[1] and b.pos[2] == a.pos[2] + 1)

    # ---- the types of a generic ----
    def close_types(self):
        """The `>` after types. In `List<List<i32>>` it is half of a `>>`."""
        t = self.peek()
        if t.kind == 'op' and t.val in ('>>', '>=', '>>='):
            self.split.append((self.i, t))
            path, line, col = t.pos
            self.toks[self.i] = Tok('op', t.val[1:], (path, line, col + 1))
        else:
            self.expect('>')

    def type_args(self):
        """What is between `<` and `>`, both included."""
        self.expect('<')
        out = [self.type()]
        while self.accept(','):
            out.append(self.type())
        self.close_types()
        return out

    def try_type_args(self):
        """The same in an expression, where `<` may also compare. It is a list of types if it can be one, and what comes after it
        couldn't come after a `>` that compares, or is a `(`."""
        start, self.split = self.i, []
        try:
            out = self.type_args()
            if any(self.at(x) for x in ('(', '.', ')', ',', ';', ']')) or (self.at('{') and not self.no_struct):
                return out
        except CompileError:
            pass
        for i, t in reversed(self.split):
            self.toks[i] = t
        self.i = start
        return None

    def type_params(self):
        out = []
        if self.accept('<'):
            while True:
                pos = self.pos()
                name = self.ident('a name for a type')
                if name in out:
                    raise CompileError(f"`{name}` is there twice", pos)
                out.append(name)
                if not self.accept(','):
                    break
            self.expect('>')
        return out

    # ---- items ----
    def module(self):
        items = []
        if self.unmanaged_line():
            self.i += 2
            self.unmanaged = True
        while self.peek().kind != 'eof':
            if self.unmanaged_line():
                raise CompileError("`unmanaged;` has to be at the top of the file", self.pos(), "it is about the whole file")
            if self.word('class', 1 if self.at('pub') else 0):
                items += self.class_decl()
            else:
                items.append(self.item())
        return items

    def unmanaged_line(self):
        t, n = self.peek(), self.peek(1)
        return t.kind == 'id' and t.val == 'unmanaged' and n.kind == 'op' and n.val == ';'

    def word(self, w, k=0):
        """Is this `w` with a name after it? `class`, `new` and others are words only there, and names elsewhere."""
        return self.peek(k).kind == 'id' and self.peek(k).val == w and self.peek(k + 1).kind == 'id'

    def class_decl(self):
        """A class, and its functions as items of their own, like the methods of a struct."""
        pos = self.pos()
        pub = bool(self.accept('pub'))
        self.next()
        name = self.ident('a class name')
        tparams = self.type_params()
        parent = None
        if self.accept(':'):
            ppos = self.pos()
            if self.peek().kind == 'id' and self.peek().val in ('public', 'protected', 'private') and self.peek(1).kind == 'id':
                raise CompileError("C♭ has one kind of parent, so it takes just a name", ppos)
            path = [self.ident('the name of a class')]
            while self.accept('.'):
                path.append(self.ident())
            parent = (path, ppos)
            if self.at(','):
                raise CompileError("a class has one parent", self.pos(), f"it can be `like` more: `class {name} : {'.'.join(path)} like ...`")
        likes = []
        if self.word('like'):
            self.next()
            while True:
                lpos, path = self.pos(), [self.ident('the name of a class')]
                while self.accept('.'):
                    path.append(self.ident())
                likes.append((path, lpos))
                if not self.accept(','):
                    break
        self.expect('{')
        fields, info, fns, access, end, friends, props, cloner = [], {}, [], 'private', None, [], [], None
        while not self.accept('}'):
            mpos, mine, may, virt, prop = self.pos(), None, [], None, False
            const = immutable = loose = final = False        # loose: `mutable` without brackets
            if self.peek().kind == 'eof':
                raise CompileError("this class is never closed", pos)
            if self.peek().kind == 'id' and self.peek().val == 'clone' and self.peek(1).kind == 'op' and self.peek(1).val == '(':
                self.next()
                if cloner:
                    raise CompileError(f"class `{name}` has two `clone(from)`", mpos)
                self.expect('(')
                vpos = self.pos()
                source = self.ident('a name for the object that is copied')
                self.expect(')', "`clone(from) { ... }` runs on the new object, and `from` is the one that was copied")
                old = Node('TConst', vpos, elem=Node('TName', vpos, path=[name]))
                cloner = Node('Fn', mpos, pub=True, name='clone.from', recv=name, params=[('self', None, mpos), (source, old, vpos)], ret=None,
                              body=self.block(), access='private', said=False, virt=None, const=False, final=False)
                fns.append(cloner)
                continue
            if self.peek().kind == 'id' and self.peek().val == 'friend' and not self.colon_next():
                self.next()
                friends += self.names('friend', ';')
                continue
            while self.peek().kind in ('id', 'kw'):          # `public`, and `const` or the like, in any order
                w = self.peek().val
                if w in ('public', 'protected', 'private') and not mine:
                    mine = self.next().val
                    if self.at(':') and not (const or immutable or may or loose or final or prop):
                        break
                elif w == 'property' and not prop and (self.peek(1).kind == 'id' or self.peek(1).val == 'const'):
                    self.next()
                    prop = True
                elif w in ('virtual', 'override') and not virt and not self.colon_next():
                    self.next()
                    virt = w
                elif w == 'const' and not const:
                    if prop:
                        raise CompileError("a property isn't `const`", self.pos(), "one that can't be changed is `immutable`, or has no `set`")
                    self.next()
                    const = True
                elif w == 'immutable' and not immutable and self.peek(1).kind in ('id', 'kw'):
                    self.next()
                    immutable = True
                elif w == 'final' and not final and (self.peek(1).kind in ('id', 'kw') or self.peek(1).val == '~'):
                    self.next()
                    final = True
                elif w == 'mutable' and not may and self.peek(1).kind == 'op' and self.peek(1).val == '(':
                    self.next()
                    self.next()
                    may = self.names('mutable', ')')
                elif w == 'mutable' and not loose and self.peek(1).kind in ('id', 'kw'):
                    self.next()
                    loose = True
                else:
                    break
            how = 'const' if const else 'immutable' if immutable or may else None
            if mine and not (how or loose or final or virt or prop) and self.accept(':'):
                access = mine
                continue
            said, mine = bool(mine), mine or access
            if virt and self.at('~'):
                raise CompileError("a destructor is always virtual, so it needs no word for it", mpos)
            if (const or final) and self.at('~'):
                raise CompileError(f"a destructor can't be `{'const' if const else 'final'}`", mpos)
            if virt and not self.at('fn'):
                raise CompileError(f"`{virt}` is for functions", mpos)
            if (immutable or may or loose) and self.at('fn'):
                raise CompileError(f"`{'immutable' if immutable else 'mutable'}` is for fields", mpos,
                                   "a function that changes nothing of its object is a `const fn`")
            if prop and const:
                raise CompileError("a property isn't `const`", mpos, "one that can't be changed is `immutable`, or has no `set`")
            if prop and loose:
                raise CompileError("a property isn't `mutable` by itself", mpos, "the field that it names can be")
            if const and (immutable or may or loose):
                raise CompileError(f"a `const` field never changes, so it can't be `{'immutable' if immutable else 'mutable'}` too", mpos)
            if final and self.at('fn') and virt != 'override':
                raise CompileError("a function can't be `virtual` and `final`: one lets children replace it, and the other doesn't" if virt else
                                   "this function isn't virtual, so no child can replace it, and `final` adds nothing", mpos,
                                   "`final override fn` replaces a parent's function, and is the last to do so")
            if final and not self.at('fn'):
                if const:
                    raise CompileError("a `const` field never changes, so `final` adds nothing", mpos)
                if not how:
                    raise CompileError("everyone who can use this may change it, so it can't be `final`", mpos,
                                       "`final immutable` is for what only the class itself changes")
                if mine == 'private':
                    raise CompileError("this is private, so children can't use it at all, and `final` adds nothing", mpos)
            if prop:
                props.append(self.property(name, mpos, mine, how, may, final, fns))
                continue
            if self.accept('fn'):
                fname = self.ident('a function name')
                ftypes = self.type_params()
                params = self.params()
                ret = self.type() if self.accept('->') else None
                body = None
                if self.at('=') or (self.at(';') and virt != 'virtual'):
                    raise CompileError("only a `virtual` function can be without a body, and it ends with `;`", self.pos())
                if not self.accept(';'):
                    body = self.block()
                fns.append(Node('Fn', mpos, pub=True, name=fname, recv=name, params=params, ret=ret, body=body, access=mine, said=said, virt=virt,
                                const=const, final=final, tparams=ftypes))
                continue
            if not (how or loose) and self.accept('~'):
                dname = self.ident('the name of the class')
                if dname != name:
                    raise CompileError(f"a destructor has the name of its class: `~{name}()`", mpos)
                if end:
                    raise CompileError(f"class `{name}` has two destructors", mpos)
                self.expect('(')
                self.expect(')')
                end = Node('Fn', mpos, pub=True, name='~', recv=name, params=[('self', None, mpos)], ret=None, body=self.block(),
                           access='private', said=False, virt=None, const=False, final=False)
                fns.append(end)
                continue
            fpos = self.pos()
            if self.peek().val == 'clone' and self.peek(1).kind == 'op' and self.peek(1).val == '(':
                raise CompileError("`clone(from)` takes no other words: whoever has the object can clone it", mpos)
            fname = self.ident('a field, a function or `}`')
            self.expect(':')
            fields.append((fname, self.type(), fpos))
            default = self.expr() if self.accept('=') else None
            info.setdefault(fname, Node('FieldInfo', fpos, access=mine, how=how, default=default, may=may, loose=loose, final=final))
            if not (self.accept(',') or self.accept(';')) and not self.at('}'):
                self.expect(',')
        return [Node('Class', pos, pub=pub, name=name, parent=parent, fields=fields, info=info, end=end, friends=friends,
                     likes=likes, properties=props, cloner=cloner, tparams=tparams)] + fns

    def property(self, cname, pos, access, how, may, final, fns):
        """`name = field;`, or `name: T { get { } set(x) { } }`, or one of these for `Class.name`. The functions go to fns.
        `const get` promises what a `const fn` does."""
        path = [self.ident('a name for the property')]
        while self.accept('.'):
            path.append(self.ident())
        p = Node('Prop', pos, path=path, access=access, how=how, may=may, final=final, target=None, tpos=pos, type=None, get=None, set=None)
        if self.accept('='):
            p.tpos, p.target = self.pos(), self.ident('the field that it names')
            if not self.accept(','):
                self.expect(';', "a property names one field, or has a `get`: `property x: f64 { get { return ...; } }`")
            return p
        if len(path) == 1:
            self.expect(':', "a property names a field, as in `property x = y;`, or has a type and a `get`")
            p.type = self.type()
        elif self.at(':'):
            raise CompileError(f"the type of `{'.'.join(path)}` is known already", self.pos(), "so it needs none here")
        self.expect('{')
        while not self.accept('}'):
            fpos, const, t = self.pos(), self.accept('const'), self.peek()
            if const and t.val == 'set':
                raise CompileError("a `set` is there to change something, so it can't be `const`", fpos)
            if t.kind != 'id' or t.val not in ('get', 'set'):
                raise CompileError(f"expected `get`, `set` or `}}`, found {tdesc(t)}", fpos, "as in `get { return self.x; } set(v) { self.x = v; }`")
            self.next()
            if getattr(p, t.val):
                raise CompileError(f"this property has two `{t.val}`", fpos)
            params, ret, given = [('self', None, fpos)], None, Node('TProp', fpos, prop=p)
            if t.val == 'get':
                ret = given
            else:
                self.expect('(', "`set` names the new value: `set(v) { ... }`")
                vpos = self.pos()
                params.append((self.ident('a name for the new value'), given, vpos))
                self.expect(')')
            f = Node('Fn', fpos, pub=True, name='.'.join(path + [t.val]), recv=cname, params=params, ret=ret, body=self.block(),
                     access=access, said=False, virt=None, const=bool(const), final=False)
            setattr(p, t.val, f)
            fns.append(f)
        if not p.get:
            raise CompileError("a property needs a `get`", pos, "what can be set can be read")
        if not self.accept(','):
            self.accept(';')
        return p

    def colon_next(self):
        return self.peek(1).kind == 'op' and self.peek(1).val == ':'

    def names(self, what, close):
        """[(path, pos)] after `friend`, or in `mutable(...)`: classes and functions."""
        out = []
        while True:
            pos = self.pos()
            if self.peek().kind in ('id', 'kw') and self.peek().val in ('class', 'struct', 'fn') and self.peek(1).kind == 'id':
                raise CompileError(f"`{what}` takes just a name, without `{self.peek().val}`", pos)
            path = [self.ident('the name of a class or function')]
            while self.accept('.'):
                path.append(self.ident())
            out.append((path, pos))
            if not self.accept(','):
                self.expect(close)
                return out

    def item(self):
        pos = self.pos()
        if self.accept('import'):
            name = self.ident('a module name')
            self.expect(';')
            return Node('Import', pos, name=name)
        pub = bool(self.accept('pub'))
        if self.accept('extern'):
            header = None
            if self.peek().kind == 'str':
                header = bytes(self.next().val).decode('utf-8', 'replace')
            self.expect('fn')
            name = self.ident('a function name')
            params = self.params()
            ret = self.type() if self.accept('->') else None
            self.expect(';')
            return Node('Extern', pos, pub=pub, name=name, header=header, params=params, ret=ret, recv=None)
        if self.accept('fn'):
            name, recv = self.ident('a function name'), None
            tpos, tparams = self.pos(), self.type_params()
            if tparams and self.at('.'):
                raise CompileError(f"the types of `{name}` are known in its functions", tpos, f"write `fn {name}.name(...)`")
            if self.accept('.'):
                recv, name = name, self.ident('a method name')
                tparams = self.type_params()
            params = self.params()
            ret = self.type() if self.accept('->') else None
            body = self.block()
            return Node('Fn', pos, pub=pub, name=name, recv=recv, params=params, ret=ret, body=body, const=False, final=False, tparams=tparams)
        if self.accept('struct'):
            name = self.ident('a struct name')
            tparams = self.type_params()
            self.expect('{')
            return Node('Struct', pos, pub=pub, name=name, tparams=tparams, fields=self.comma_list('}', self.field))
        if self.accept('enum'):
            name = self.ident('an enum name')
            tparams = self.type_params()
            self.expect('{')
            variants = self.comma_list('}', self.variant)
            if not variants:
                raise CompileError(f"enum `{name}` needs at least one variant", pos)
            return Node('Enum', pos, pub=pub, name=name, variants=variants, tparams=tparams)
        if self.at('const') or self.at('var'):
            is_const = self.next().val == 'const'
            name = self.ident()
            ty = self.type() if self.accept(':') else None
            self.expect('=', "globals always have an initial value")
            init = self.expr()
            self.expect(';')
            return Node('Global', pos, pub=pub, const=is_const, name=name, ty=ty, init=init)
        t = self.peek()
        raise CompileError(f"expected a top-level item (fn, struct, enum, const, var, import, extern), "
                           f"found {tdesc(t)}", t.pos)

    def field(self):
        pos = self.pos()
        name = self.ident('a field name')
        self.expect(':')
        return (name, self.type(), pos)

    def variant(self):
        pos = self.pos()
        name = self.ident('a variant name')
        fields = self.comma_list(')', self.field) if self.accept('(') else []
        return (name, fields, pos)

    def params(self):
        self.expect('(')
        return self.comma_list(')', self.param)

    def param(self):
        pos = self.pos()
        name = self.ident('a parameter name')
        if name == 'self' and not self.at(':'):
            return (name, None, pos)
        self.expect(':')
        return (name, self.type(), pos)

    # ---- types ----
    def type(self):
        pos = self.pos()
        if self.accept('!'):
            return Node('TResult', pos, val=Node('TName', pos, path=['void']), err=self.base_type())
        t = self.base_type()
        if self.accept('!'):
            return Node('TResult', pos, val=t, err=self.base_type())
        return t

    def base_type(self):
        pos = self.pos()
        if self.accept('*'):
            return Node('TPtr', pos, elem=self.base_type())
        if self.accept('?'):
            return Node('TOpt', pos, elem=self.base_type())
        if self.accept('const'):
            if self.at('?'):
                raise CompileError("`const` goes after the `?`", pos, "e.g. `?const Name`")
            return Node('TConst', pos, elem=self.base_type())
        if self.accept('['):
            if self.accept(']'):
                return Node('TSlice', pos, elem=self.base_type())
            t = self.next()
            if t.kind != 'int':
                raise CompileError("array length must be an integer literal", t.pos)
            self.expect(']')
            return Node('TArray', pos, n=t.val, elem=self.base_type())
        if self.accept('fn'):
            self.expect('(')
            params = self.comma_list(')', self.type)
            return Node('TFn', pos, params=params, ret=self.type() if self.accept('->') else None)
        path = [self.ident('a type')]
        while self.at('.') and self.peek(1).kind == 'id':
            self.next()
            path.append(self.ident())
        if self.at('<') and not (len(path) == 1 and path[0] in NOT_GENERIC):        # `x as i64 < y` compares
            return Node('TInst', pos, path=path, args=self.type_args())
        return Node('TName', pos, path=path)

    # ---- statements ----
    def block(self):
        pos = self.pos()
        self.expect('{')
        stmts = []
        while not self.at('}'):
            if self.peek().kind == 'eof':
                raise CompileError("this `{` is never closed", pos)
            stmts.append(self.stmt())
        end = self.next().pos
        return Node('Block', pos, stmts=stmts, end=end)

    def stmt(self):
        pos = self.pos()
        t = self.peek()
        if t.kind == 'id':
            nxt = self.peek(1)
            if t.val in STMT_HINTS and (nxt.kind in ('id', 'kw') or nxt.val in ('(', '{')):
                raise CompileError(f"`{t.val}` isn't part of C♭", pos, STMT_HINTS[t.val])
            array = nxt.kind == 'op' and nxt.val == '[' and self.peek(2).val == ']'
            if t.val == 'delete' and (nxt.kind == 'id' or array):
                k = 3 if array else 1                        # `delete x;` or `delete[] x;`: then the hint can say which
                what = self.peek(k).val if self.peek(k).kind == 'id' and self.peek(k + 1).val == ';' else 'p'
                raise CompileError("C♭ has no `delete`", pos, f"use `free({what})`, or let it go out of scope")
            if (nxt.kind == 'id' and t.val not in ('new', 'unmanaged')) or (nxt.kind == 'op' and nxt.val == '*' and self.peek(2).kind == 'id'
                                    and t.val in ('int', 'char', 'void', 'long', 'double', 'float')):
                raise CompileError("this looks like a C declaration", pos,
                                   "C♭ declares variables as `let name: type = value;` (or `var` to allow changes)")
        if t.kind == 'kw':
            v = t.val
            if v in ('let', 'var', 'const'):
                self.next()
                name = self.ident('a variable name')
                ty = self.type() if self.accept(':') else None
                if not self.at('='):
                    raise CompileError(f"`{name}` needs an initial value", self.pos(),
                                       "C♭ has no uninitialized variables: write `= zero` for all-zero bits, or give a value")
                self.next()
                init = self.expr()
                self.expect(';')
                return Node('Let', pos, mut=(v == 'var'), name=name, ty=ty, init=init)
            if v == 'return':
                self.next()
                is_err = bool(self.accept('err'))
                val = None
                if not self.at(';'):
                    val = self.expr()
                elif is_err:
                    raise CompileError("`return err` needs an error value", self.pos())
                self.expect(';')
                return Node('Return', pos, err=is_err, val=val)
            if v == 'if':
                return self.if_stmt()
            if v == 'while':
                self.next()
                cond = self.expr(no_struct=True)
                return Node('While', pos, cond=cond, body=self.block())
            if v == 'for':
                return self.for_stmt()
            if v == 'loop':
                self.next()
                count = var = None
                if not self.at('{'):
                    # `as` names the counter here, so a cast in the count needs parentheses
                    count = self.expr(no_struct=True, no_as=True)
                    if self.accept('as'):
                        var = self.ident('a counter name')
                return Node('Loop', pos, count=count, var=var, body=self.block())
            if v == 'do':
                self.next()
                body = self.block()
                until = bool(self.accept('until'))
                if not until:
                    self.expect('while', "a `do` block ends with `while condition;` or `until condition;`")
                cond = self.expr()
                self.expect(';')
                return Node('DoWhile', pos, body=body, cond=cond, until=until)
            if v == 'foreach':
                return self.foreach_stmt()
            if v == 'match':
                return self.match_stmt()
            if v == 'defer':
                self.next()
                body = self.stmt()
                if body.kind not in ('Block', 'ExprStmt', 'Assign'):
                    body = Node('Block', body.pos, stmts=[body], end=body.pos)
                return Node('Defer', pos, body=body)
            if v in ('break', 'continue'):
                self.next()
                self.expect(';')
                return Node(v.capitalize(), pos)
        if self.at('{'):
            return self.block()
        e = self.expr()
        t = self.peek()
        if t.kind == 'op' and t.val in ASSIGN_OPS:
            self.next()
            rhs = self.expr()
            self.expect(';')
            return Node('Assign', pos, op=t.val, oppos=t.pos, lhs=e, rhs=rhs)
        self.expect(';')
        return Node('ExprStmt', pos, e=e)

    def if_stmt(self):
        pos = self.pos()
        self.expect('if')
        cond = self.expr(no_struct=True)
        then = self.block()
        els = None
        if self.accept('else'):
            els = self.if_stmt() if self.at('if') else self.block()
        return Node('If', pos, cond=cond, then=then, els=els)

    def for_stmt(self):
        pos = self.pos()
        self.expect('for')
        a = self.ident('a loop variable')
        b = self.ident('a loop variable') if self.accept(',') else None
        self.expect('in')
        it = self.expr(no_struct=True)
        hi = self.expr(no_struct=True) if self.accept('..') else None
        body = self.block()
        if hi is not None and b is not None:
            raise CompileError("a range loop has one variable: `for i in lo..hi`", pos)
        return Node('For', pos, idx=a if b else None, var=b if b else a, ty=None, iter=it, hi=hi, body=body)

    def foreach_stmt(self):
        """As in C#: `foreach (var x in xs) { }`, or with a type in place of `var`."""
        pos, form = self.pos(), "write `foreach (var x in xs) { ... }`, or a type in place of `var`"
        self.expect('foreach')
        self.expect('(', form)
        ty = None
        if not self.accept('var'):
            if self.at('let') or (self.peek().kind == 'id' and self.peek(1).val in ('in', ',')):
                raise CompileError("`foreach` needs `var` or a type before its variable", self.pos(), form)
            ty = self.type()
        var = self.ident('a loop variable')
        if self.at(','):
            raise CompileError("`foreach` has one variable", self.pos(), "for the index as well, write `for i, x in xs { ... }`")
        self.expect('in')
        it = self.expr()
        if self.at('..'):
            raise CompileError("`foreach` goes through the elements of something", self.pos(), "for a range of numbers write `for i in 0..n { ... }`")
        self.expect(')')
        return Node('For', pos, idx=None, var=var, ty=ty, iter=it, hi=None, body=self.block())

    def match_stmt(self):
        pos = self.pos()
        self.expect('match')
        subj = self.expr(no_struct=True)
        self.expect('{')
        arms = []
        while not self.accept('}'):
            apos = self.pos()
            pats = [self.pattern()]
            while self.accept('|'):
                pats.append(self.pattern())
            self.expect('=>')
            body = self.block() if self.at('{') else self.stmt()
            self.accept(',')
            arms.append(Node('Arm', apos, pats=pats, body=body))
        return Node('Match', pos, subj=subj, arms=arms)

    def pattern(self):
        pos = self.pos()
        t = self.peek()
        if t.kind == 'id' and t.val == '_':
            self.next()
            return Node('PWild', pos)
        if t.kind in ('int', 'char') or (t.kind == 'op' and t.val == '-'):
            neg = bool(self.accept('-'))
            t = self.next()
            if t.kind not in ('int', 'char'):
                raise CompileError("expected an integer pattern", t.pos)
            return Node('PInt', pos, val=-t.val if neg else t.val)
        if self.accept('err'):
            return Node('PErr', pos, bind=self.one_bind())
        if self.accept('nullptr'):
            return Node('PNull', pos)
        name = self.ident('a pattern')
        if name == 'ok':
            return Node('POk', pos, bind=self.one_bind())
        path = [name]
        while self.accept('.'):
            path.append(self.ident())
        binds = self.comma_list(')', lambda: self.ident('a binding name')) if self.accept('(') else None
        return Node('PVariant', pos, name='.'.join(path), path=path, binds=binds)

    def one_bind(self):
        if not self.accept('('):
            return None
        b = self.ident('a binding name')
        self.expect(')')
        return b

    # ---- expressions ----
    def expr(self, no_struct=False, no_as=False):
        saved = (self.no_struct, self.no_as)
        self.no_struct, self.no_as = no_struct, no_as
        try:
            return self.catch_expr()
        finally:
            self.no_struct, self.no_as = saved

    def catch_expr(self):
        e = self.binary(0)
        while self.at('catch'):
            pos = self.next().pos
            e = Node('Catch', pos, e=e, fallback=self.binary(0))
        return e

    def binary(self, lvl):
        if lvl == len(BIN_LEVELS):
            return self.cast_expr()
        left = self.binary(lvl + 1)
        count = 0
        while self.peek().kind == 'op' and self.peek().val in BIN_LEVELS[lvl]:
            t = self.next()
            if lvl == 2 and count:
                raise CompileError("comparisons don't chain in C♭; write `a < b && b < c`", t.pos)
            left = Node('Bin', t.pos, op=t.val, l=left, r=self.binary(lvl + 1))
            count += 1
        return left

    def cast_expr(self):
        e = self.unary()
        while self.at('as') and not self.no_as:
            pos = self.next().pos
            e = Node('Cast', pos, e=e, ty=self.base_type())
        return e

    def unary(self):
        t = self.peek()
        if self.adjacent_twice('+') or self.adjacent_twice('-'):
            raise CompileError("C♭ has no ++ or --; write `x += 1`", t.pos)
        if t.kind == 'op' and t.val in ('-', '!', '~', '&', '*'):
            self.next()
            return Node('Un', t.pos, op=t.val, e=self.unary())
        if t.kind == 'kw' and t.val == 'try':
            self.next()
            return Node('Try', t.pos, e=self.unary())
        return self.postfix()

    def postfix(self):
        e = self.primary()
        while True:
            t = self.peek()
            if t.kind != 'op':
                return e
            v = t.val
            if v == '(':
                self.next()
                typed = e.kind == 'Name' and e.name in ('alloc', 'sizeof', 'reinterpret')
                args = []
                while not self.accept(')'):
                    args.append(self.type() if typed and not args else self.expr())
                    if not self.accept(','):
                        self.expect(')')
                        break
                e = Node('Call', t.pos, callee=e, args=args)
            elif v == '[':
                self.next()
                lo = None if self.at('..') else self.expr()
                if self.accept('..'):
                    hi = None if self.at(']') else self.expr()
                    self.expect(']')
                    e = Node('SliceOf', t.pos, e=e, lo=lo, hi=hi)
                else:
                    self.expect(']')
                    e = Node('Index', t.pos, e=e, i=lo)
            elif v == '.':
                self.next()
                npos = self.pos()
                e = Node('Field', npos, e=e, name=self.ident('a field or method name'))
            elif v == '?':
                raise CompileError("C♭ has no `?:` operator; use if/else, or `catch` to unwrap an error union", t.pos)
            elif v == '->':
                raise CompileError("C♭ has no `->`; `.` reaches through pointers by itself", t.pos)
            elif v == '<' and (is_path(e) or e.kind == 'Field') and (args := self.try_type_args()) is not None:
                e = Node('Inst', e.pos, e=e, args=args)
            elif v == '{' and not self.no_struct and (is_path(e) or (e.kind == 'Inst' and is_path(e.e))):
                e = self.struct_lit(e)
            elif self.adjacent_twice('+') or self.adjacent_twice('-'):
                raise CompileError("C♭ has no ++ or --; write `x += 1`", t.pos)
            else:
                return e

    def struct_lit(self, path):
        self.expect('{')

        def fld():
            pos = self.pos()
            name = self.ident('a field name')
            self.expect(':')
            return (name, self.expr(), pos)
        return Node('StructLit', path.pos, path=path, fields=self.comma_list('}', fld))

    def primary(self):
        t = self.next()
        pos = t.pos
        if t.kind in ('int', 'char'):
            return Node('Int', pos, val=t.val)
        if t.kind == 'float':
            return Node('Float', pos, text=t.val)
        if t.kind == 'str':
            return Node('Str', pos, data=t.val)
        if t.kind == 'cstr':
            return Node('CStr', pos, data=t.val)
        if t.kind == 'wstr':
            return Node('WStr', pos, data=t.val)
        if t.kind == 'id' and t.val == 'new' and self.peek().kind == 'id':
            path = Node('Name', self.pos(), name=self.ident(), unmanaged=False)
            while self.accept('.'):
                path = Node('Field', self.pos(), e=path, name=self.ident())
            if self.at('<'):
                path = Node('Inst', path.pos, e=path, args=self.type_args())
            lit = self.struct_lit(path)
            return Node('New', pos, path=path, fields=lit.fields)
        if t.kind == 'id' and t.val == 'unmanaged' and self.peek().kind == 'id':
            if self.peek().val != 'alloc' or self.peek(1).val != '(' or self.peek(1).kind != 'op':
                raise CompileError("`unmanaged` goes before `alloc`", pos, "e.g. `unmanaged alloc(u8, 64)`")
            t = self.next()
            return Node('Name', t.pos, name=t.val, unmanaged=True)
        if t.kind == 'id':
            return Node('Name', pos, name=t.val, unmanaged=False)
        if t.kind == 'kw':
            if t.val in ('true', 'false'):
                return Node('Bool', pos, val=t.val == 'true')
            if t.val == 'zero':
                return Node('Zero', pos)
            if t.val == 'nullptr':
                return Node('Null', pos)
        if t.kind == 'op':
            if t.val == '(':
                e = self.expr()
                self.expect(')')
                return e
            if t.val == '[':
                return Node('ArrayLit', pos, elems=self.comma_list(']', self.expr))
        raise CompileError(f"expected an expression, found {tdesc(t)}", pos)
