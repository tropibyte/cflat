#!/usr/bin/env python3
"""cbc - prototype compiler for C-flat (C♭).

C♭ source (.cb) is checked, then lowered to C11 plus two GNU extensions
(statement expressions and __builtin_*_overflow), then handed to a C compiler:
gcc or clang on Linux and macOS; clang or MinGW gcc on Windows. MSVC's cl.exe can't
compile the output yet, because it lacks those two extensions.

    python3 cbc.py run   prog.cb [args...]    build and run
    python3 cbc.py build prog.cb [-o prog]    build an executable
    python3 cbc.py c     prog.cb              print the generated C
"""
import argparse
import os
import subprocess
import sys
import tempfile
from dataclasses import dataclass

SOURCES = {}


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
        src = SOURCES.get(path, '').split('\n')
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
            'import', 'pub', 'extern', 'as', 'true', 'false', 'zero', 'loop', 'do', 'foreach', 'until'}
OPS = ['<<=', '>>=', '+%=', '-%=', '*%=',
       '+%', '-%', '*%', '..', '->', '=>', '==', '!=', '<=', '>=', '&&', '||', '<<', '>>',
       '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=',
       '+', '-', '*', '/', '%', '&', '|', '^', '~', '!', '<', '>', '=', '.', ',', ':', ';',
       '(', ')', '{', '}', '[', ']']
ASSIGN_OPS = {'=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>=', '+%=', '-%=', '*%='}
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
        if c.isalpha() or c == '_':
            j = i
            while j < n and (text[j].isalnum() or text[j] == '_'):
                j += 1
            w = text[i:j]
            toks.append(Tok('kw' if w in KEYWORDS else 'id', w, pos))
            advance(j - i)
            continue
        if c.isdigit():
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
                while j < n and (text[j].isdigit() or text[j] == '_'):
                    j += 1
                is_float = False
                if j + 1 < n and text[j] == '.' and text[j + 1].isdigit():
                    is_float = True
                    j += 1
                    while j < n and (text[j].isdigit() or text[j] == '_'):
                        j += 1
                if j < n and text[j] in 'eE':
                    k = j + 1
                    if k < n and text[k] in '+-':
                        k += 1
                    if k < n and text[k].isdigit():
                        is_float = True
                        j = k
                        while j < n and text[j].isdigit():
                            j += 1
                s = text[i:j].replace('_', '')
                tok = Tok('float', s, pos) if is_float else Tok('int', int(s), pos)
            if j < n and (text[j].isalpha() or text[j] == '_'):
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
        if c == '?':
            raise CompileError("C♭ has no `?:` operator; use if/else, or `catch` to unwrap an error union", pos)
        for op in OPS:
            if text.startswith(op, i):
                toks.append(Tok('op', op, pos))
                advance(len(op))
                break
        else:
            raise CompileError(f"unexpected character {c!r}", pos)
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


BIN_LEVELS = [('||',), ('&&',), ('==', '!=', '<', '<=', '>', '>='), ('|',), ('^',), ('&',),
              ('<<', '>>'), ('+', '-', '+%', '-%'), ('*', '/', '%', '*%')]
CMP_OPS = set(BIN_LEVELS[2])
STMT_HINTS = {
    'switch': "C♭ has no `switch`; use `match` (no fallthrough, and missing cases are compile errors)",
    'goto': "C♭ has no `goto`; use `defer` for cleanup and `break`/`return` to leave early",
    'typedef': "C♭ has no typedef; name a `struct` or `enum` and use that name directly",
}


class Parser:
    def __init__(self, toks):
        self.toks, self.i, self.no_struct, self.no_as = toks, 0, False, False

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

    # ---- items ----
    def module(self):
        items = []
        while self.peek().kind != 'eof':
            items.append(self.item())
        return items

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
                header = bytes(self.next().val).decode()
            self.expect('fn')
            name = self.ident('a function name')
            params = self.params()
            ret = self.type() if self.accept('->') else None
            self.expect(';')
            return Node('Extern', pos, pub=pub, name=name, header=header, params=params, ret=ret, recv=None)
        if self.accept('fn'):
            name, recv = self.ident('a function name'), None
            if self.accept('.'):
                recv, name = name, self.ident('a method name')
            params = self.params()
            ret = self.type() if self.accept('->') else None
            body = self.block()
            return Node('Fn', pos, pub=pub, name=name, recv=recv, params=params, ret=ret, body=body)
        if self.accept('struct'):
            name = self.ident('a struct name')
            self.expect('{')
            return Node('Struct', pos, pub=pub, name=name, fields=self.comma_list('}', self.field))
        if self.accept('enum'):
            name = self.ident('an enum name')
            self.expect('{')
            variants = self.comma_list('}', self.variant)
            if not variants:
                raise CompileError(f"enum `{name}` needs at least one variant", pos)
            return Node('Enum', pos, pub=pub, name=name, variants=variants)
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
        if self.accept('['):
            if self.accept(']'):
                return Node('TSlice', pos, elem=self.base_type())
            t = self.next()
            if t.kind != 'int':
                raise CompileError("array length must be an integer literal", t.pos)
            self.expect(']')
            return Node('TArray', pos, n=t.val, elem=self.base_type())
        path = [self.ident('a type')]
        while self.at('.') and self.peek(1).kind == 'id':
            self.next()
            path.append(self.ident())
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
            if nxt.kind == 'id' or (nxt.kind == 'op' and nxt.val == '*' and self.peek(2).kind == 'id'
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
                raise CompileError("`foreach` is reserved, but its form isn't decided yet", pos,
                                   "for now write `for x in xs { ... }`")
            if v == 'match':
                return self.match_stmt()
            if v == 'defer':
                self.next()
                if self.at('{'):
                    body = self.block()
                else:
                    ep = self.pos()
                    e = self.expr()
                    self.expect(';')
                    body = Node('ExprStmt', ep, e=e)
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
        return Node('For', pos, idx=a if b else None, var=b if b else a, iter=it, hi=hi, body=body)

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
        name = self.ident('a pattern')
        if name == 'ok':
            return Node('POk', pos, bind=self.one_bind())
        binds = self.comma_list(')', lambda: self.ident('a binding name')) if self.accept('(') else None
        return Node('PVariant', pos, name=name, binds=binds)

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
                typed = e.kind == 'Name' and e.name in ('alloc', 'sizeof')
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
            elif v == '->':
                raise CompileError("C♭ has no `->`; `.` reaches through pointers by itself", t.pos)
            elif v == '{' and not self.no_struct and is_path(e):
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
        if t.kind == 'id':
            return Node('Name', pos, name=t.val)
        if t.kind == 'kw':
            if t.val in ('true', 'false'):
                return Node('Bool', pos, val=t.val == 'true')
            if t.val == 'zero':
                return Node('Zero', pos)
        if t.kind == 'op':
            if t.val == '(':
                e = self.expr()
                self.expect(')')
                return e
            if t.val == '[':
                return Node('ArrayLit', pos, elems=self.comma_list(']', self.expr))
        raise CompileError(f"expected an expression, found {tdesc(t)}", pos)


# ============================================================================
# Types
# ============================================================================

@dataclass(frozen=True)
class Prim:
    name: str


@dataclass(frozen=True)
class PtrT:
    elem: object


@dataclass(frozen=True)
class SliceT:
    elem: object


@dataclass(frozen=True)
class ArrT:
    n: int
    elem: object


@dataclass(frozen=True)
class ResT:
    val: object
    err: object


@dataclass(frozen=True)
class NamedT:
    decl: object      # Struct or Enum node, compared by identity


INT_INFO = {'i8': (True, 8), 'i16': (True, 16), 'i32': (True, 32), 'i64': (True, 64), 'isize': (True, 64),
            'u8': (False, 8), 'u16': (False, 16), 'u32': (False, 32), 'u64': (False, 64), 'usize': (False, 64)}
CPRIM = {'i8': 'int8_t', 'i16': 'int16_t', 'i32': 'int32_t', 'i64': 'int64_t', 'isize': 'ptrdiff_t',
         'u8': 'uint8_t', 'u16': 'uint16_t', 'u32': 'uint32_t', 'u64': 'uint64_t', 'usize': 'size_t',
         'f32': 'float', 'f64': 'double', 'bool': 'bool', 'void': 'void', 'str': 'cb_str'}
PRIMS = set(CPRIM)
# Other names for i64. They are refused in `extern` declarations, where C means something else by them.
ALIASES = {'int': 'i64', 'long': 'i64'}
EXTERN_ALIAS_WHY = {
    'int': "C's `int` is 32 bits; write i32 if that is what the C function takes",
    'long': "C's `long` is 32 bits on Windows and 64 on Linux; write i32 or i64",
}
MIN_C = {'i8': 'INT8_MIN', 'i16': 'INT16_MIN', 'i32': 'INT32_MIN', 'i64': 'INT64_MIN', 'isize': 'PTRDIFF_MIN'}

UINT, UFLOAT = Prim('{integer}'), Prim('{float}')
VOID, BOOL, STR = Prim('void'), Prim('bool'), Prim('str')
I32, I64, U8, U16, U64, USIZE = Prim('i32'), Prim('i64'), Prim('u8'), Prim('u16'), Prim('u64'), Prim('usize')
F32, F64 = Prim('f32'), Prim('f64')

BUILTINS = {'print', 'println', 'panic', 'assert', 'alloc', 'free', 'sizeof'}
C_TYPE_HINTS = {
    'char': "use u8 for bytes", 'short': "use i16", 'unsigned': "use u32",
    'double': "use f64", 'float': "use f32", 'size_t': "use usize", 'string': "use str",
    'String': "use str", 'boolean': "use bool",
}
NAME_HINTS = {
    'null': "C♭ v0 has no null: a pointer always points at something. For C interop, `0 as *void` is the explicit escape hatch",
    'NULL': "C♭ v0 has no null: a pointer always points at something. For C interop, `0 as *void` is the explicit escape hatch",
    'nullptr': "C♭ v0 has no null: a pointer always points at something",
    'printf': "use print/println; their format strings are checked at compile time",
    'malloc': "use alloc(T, n), which returns a zeroed []T",
    'calloc': "use alloc(T, n), which returns a zeroed []T",
}
C_RESERVED = set("""auto break case char const continue default do double else enum extern float for goto
if inline int long register restrict return short signed sizeof static struct switch typedef union unsigned
void volatile while bool true false main NULL errno stdin stdout stderr""".split())


def is_int(t):
    return isinstance(t, Prim) and t.name in INT_INFO


def is_float(t):
    return t in (F32, F64)


def is_num(t):
    return is_int(t) or is_float(t) or t in (UINT, UFLOAT)


def is_signed(t):
    return INT_INFO[t.name][0]


def int_range(t):
    s, b = INT_INFO[t.name]
    return (-(1 << (b - 1)), (1 << (b - 1)) - 1) if s else (0, (1 << b) - 1)


def widens(f, t):
    """Can integer type f convert to t without losing anything?"""
    sf, bf = INT_INFO[f.name]
    st, bt = INT_INFO[t.name]
    if sf == st:
        return bf <= bt
    return (not sf) and st and bf < bt


def tstr(t):
    if isinstance(t, Prim):
        return {'{integer}': 'integer literal', '{float}': 'float literal'}.get(t.name, t.name)
    if isinstance(t, PtrT):
        return '*' + tstr(t.elem)
    if isinstance(t, SliceT):
        return '[]' + tstr(t.elem)
    if isinstance(t, ArrT):
        return f'[{t.n}]' + tstr(t.elem)
    if isinstance(t, ResT):
        return ('!' if t.val == VOID else tstr(t.val) + ' ! ') + tstr(t.err)
    return t.decl.name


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


def cid(name):
    return name + '_' if name in C_RESERVED or name.startswith('cb_') else name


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
    for ch in bytes(data).decode('utf-8', errors='replace'):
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


def trunc_div(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


class Val:
    """A lowered expression: its C code, its C♭ type, and what it allows."""
    __slots__ = ('code', 'ty', 'lv', 'mut', 'const')

    def __init__(self, code, ty, lv=False, mut=False, const=None):
        self.code, self.ty, self.lv, self.mut, self.const = code, ty, lv, mut, const


class Local:
    __slots__ = ('cname', 'ty', 'mut')

    def __init__(self, cname, ty, mut):
        self.cname, self.ty, self.mut = cname, ty, mut


class Module:
    def __init__(self, name, path, items):
        self.name, self.path, self.items = name, path, items
        self.scope, self.imports = {}, {}


# ============================================================================
# Checker + C code generator
# ============================================================================

class Compiler:
    def __init__(self):
        self.modules = {}
        self.composites = {}      # C name -> slice / array / result type
        self.headers = []
        self.printers = {}        # C name -> type
        self.extern_protos, self.globals_c, self.fn_protos, self.fn_defs = [], [], [], []
        self.ntmp = 0
        self.const_ctx = False
        self.in_extern = False
        self.in_defer = 0
        self.mod = self.cur_fn = None
        self.scopes, self.defers, self.loops, self.lines = [], [], [], []
        self.used_names = set()
        self.ind = 0

    # ---- small helpers ----
    def err(self, msg, pos, note=None):
        raise CompileError(msg, pos, note)

    def tmp(self, base):
        self.ntmp += 1
        return f'_cb{base}{self.ntmp}'

    def emit(self, s):
        self.lines.append('    ' * self.ind + s)

    def loc(self, pos):
        return f'"{os.path.basename(pos[0])}:{pos[1]}"'

    def decl(self, ty, name, mut):
        return f"{self.cname(ty)}{'' if mut else ' const'} {name}"

    # ---- driver ----
    def compile(self, path):
        entry = self.load(path)
        self.register()
        for m in self.modules.values():
            for it in m.items:
                if it.kind == 'Fn':
                    self.lower_fn(it)
        main_c = self.main_wrapper(entry)
        return self.assemble(main_c)

    def load(self, path, from_pos=None):
        name = os.path.splitext(os.path.basename(path))[0]
        if name in self.modules:
            m = self.modules[name]
            if os.path.abspath(m.path) != os.path.abspath(path):
                self.err(f"two different modules are named `{name}`", from_pos)
            return m
        if not name.isidentifier():
            self.err(f"module file name `{name}` must be a valid identifier", from_pos)
        try:
            with open(path, encoding='utf-8') as f:
                text = f.read()
        except OSError:
            self.err(f"cannot open `{path}`", from_pos)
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
                it.cname = it.name if it.kind == 'Extern' else f'{m.name}__{it.name}'
                if it.kind in ('Struct', 'Enum'):
                    it.methods = {}
                if it.kind == 'Global':
                    it.state, it.untyped, it.cval_code, it.cval = None, None, None, None
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                if it.kind == 'Struct':
                    it.rfields, seen = [], set()
                    for fname, ft, fp in it.fields:
                        if fname in seen:
                            self.err(f"field `{fname}` appears twice", fp)
                        seen.add(fname)
                        t = self.rtype(ft)
                        if t == VOID:
                            self.err("a field can't be void", fp)
                        it.rfields.append((fname, t))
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
                            rf.append((fname, self.rtype(ft)))
                        it.rvariants.append((vname, rf))
                    it.unit_only = all(not fs for _, fs in it.rvariants)
        for m in self.modules.values():
            self.mod = m
            for it in m.items:
                if it.kind in ('Fn', 'Extern'):
                    self.in_extern = it.kind == 'Extern'
                    self.signature(it)
                    self.in_extern = False
        for m in self.modules.values():
            for it in m.items:
                if it.kind == 'Global':
                    self.ensure_global(it)
                elif it.kind == 'Extern':
                    if it.header:
                        if it.header not in self.headers:
                            self.headers.append(it.header)
                    else:
                        ps = ', '.join(self.cname(t) for _, t in it.rparams) or 'void'
                        self.extern_protos.append(f"{self.cname(it.rret)} {it.name}({ps});")

    def signature(self, f):
        recv = None
        if f.recv:
            recv = self.mod.scope.get(f.recv)
            if recv is None or recv.kind not in ('Struct', 'Enum'):
                self.err(f"`{f.recv}` is not a struct or enum declared in this module", f.pos,
                         "methods live in the same module as their type")
            if f.name in recv.methods:
                self.err(f"`{f.recv}` already has a method `{f.name}`", f.pos)
            recv.methods[f.name] = f
            f.cname = f'{self.mod.name}__{f.recv}__{f.name}'
        f.self_kind, f.rparams, seen = None, [], set()
        for idx, (pname, pt, pp) in enumerate(f.params):
            if pname == 'self':
                if idx != 0 or recv is None:
                    self.err("`self` is only allowed as the first parameter of a method", pp)
                rt = NamedT(recv)
                t = rt if pt is None else self.rtype(pt)
                if t == rt:
                    f.self_kind = 'val'
                elif t == PtrT(rt):
                    f.self_kind = 'ptr'
                else:
                    self.err(f"`self` must be `{recv.name}` or `*{recv.name}`", pp)
            else:
                t = self.rtype(pt)
            if pname in seen:
                self.err(f"parameter `{pname}` appears twice", pp)
            if t == VOID:
                self.err("a parameter can't be void", pp)
            seen.add(pname)
            f.rparams.append((pname, t))
        f.rret = self.rtype(f.ret) if f.ret else VOID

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
                code, ty = self.concretize(v, g.init.pos)
            else:
                code = self.coerce(v, ty, g.init.pos)
            g.rty = ty
            if g.const and v.ty == UINT:
                g.cval_code, g.cval = code, v.const
            self.globals_c.append(f"static {self.decl(ty, g.cname, not g.const)} = {code};")
        finally:
            self.mod, self.const_ctx, self.scopes = saved
        g.state = 'done'

    # ---- types ----
    def rtype(self, t):
        k = t.kind
        if k == 'TPtr':
            return PtrT(self.rtype(t.elem))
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
        if len(t.path) == 1 and t.path[0] in PRIMS:
            return Prim(t.path[0])
        if len(t.path) == 1 and t.path[0] in ALIASES and t.path[0] not in self.mod.scope:
            name = t.path[0]
            if self.in_extern:
                self.err(f"`{name}` means {ALIASES[name]} in C♭ and can't be used in an `extern` declaration",
                         t.pos, EXTERN_ALIAS_WHY[name])
            return Prim(ALIASES[name])
        d = self.lookup_type_path(t.path, t.pos)
        if d.kind in ('Struct', 'Enum'):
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

    def check_pub(self, d, pos):
        if d.mod is not self.mod and not d.pub:
            self.err(f"`{d.name}` is private to module `{d.mod.name}`", pos, "mark it `pub` there to export it")

    def mangle(self, t):
        if isinstance(t, Prim):
            return t.name
        if isinstance(t, PtrT):
            return 'ptr_' + self.mangle(t.elem)
        if isinstance(t, NamedT):
            return t.decl.cname
        if isinstance(t, SliceT):
            return 'slice_' + self.mangle(t.elem)
        if isinstance(t, ArrT):
            return f'arr{t.n}_' + self.mangle(t.elem)
        return f'res_{self.mangle(t.val)}_or_{self.mangle(t.err)}'

    def cname(self, t):
        if isinstance(t, Prim):
            return CPRIM[t.name]
        if isinstance(t, PtrT):
            return self.cname(t.elem) + '*'
        if isinstance(t, NamedT):
            return t.decl.cname
        if isinstance(t, SliceT):
            self.cname(t.elem)
        elif isinstance(t, ArrT):
            self.cname(t.elem)
        else:
            self.cname(t.val)
            self.cname(t.err)
        n = 'cb_' + self.mangle(t)
        self.composites.setdefault(n, t)
        return n

    # ---- coercion ----
    def concretize(self, v, pos):
        if v.ty == UINT:
            for t in (I32, I64, U64):
                lo, hi = int_range(t)
                if lo <= v.const <= hi:
                    return int_lit(v.const, t), t
            self.err(f"integer literal {v.const} doesn't fit in any integer type", pos)
        if v.ty == UFLOAT:
            return v.code, F64
        return v.code, v.ty

    def coerce(self, v, to, pos, what=None):
        f = v.ty
        if f == to:
            return v.code
        if f == UINT:
            if is_int(to):
                lo, hi = int_range(to)
                if not lo <= v.const <= hi:
                    self.err(f"integer literal {v.const} doesn't fit in {to.name} (range {lo}..{hi})", pos)
                return int_lit(v.const, to)
            if is_float(to):
                return f"{v.const}.0" + ('f' if to == F32 else '')
        if f == UFLOAT and is_float(to):
            return v.code if to == F64 else f"((float){v.code})"
        if is_int(f) and is_int(to) and widens(f, to):
            return v.code
        if f == F32 and to == F64:
            return v.code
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
        self.err(f"type mismatch{where}: expected {tstr(to)}, found {tstr(f)}", pos)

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
        base = cid(name)
        cn, k = base, 1
        while cn in self.used_names:
            k += 1
            cn = f"{base}_{k}"
        self.used_names.add(cn)
        self.scopes[-1][name] = Local(cn, ty, mut)
        return cn

    def all_defers(self, depth=0):
        return [d for sc in self.defers[depth:] for d in sc]

    def emit_defers(self, ds):
        for d in reversed(ds):
            for line in d:
                self.emit(line)

    def path_target(self, e):
        """Does this Name/Field chain name a module or a type (rather than a value)?"""
        if e.kind == 'Name':
            if self.lookup_local(e.name):
                return None
            d = self.mod.scope.get(e.name)
            if d is not None:
                return ('type', d) if d.kind in ('Struct', 'Enum') else None
            m = self.mod.imports.get(e.name)
            return ('module', m) if m else None
        if e.kind == 'Field':
            t = self.path_target(e.e)
            if t and t[0] == 'module':
                d = t[1].scope.get(e.name)
                if d is None:
                    self.err(f"module `{t[1].name}` has no `{e.name}`", e.pos)
                self.check_pub(d, e.pos)
                if d.kind in ('Struct', 'Enum'):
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
        return Val(str(e.val), UINT, const=e.val)

    def ex_Float(self, e, expect):
        return Val(e.text, UFLOAT)

    def ex_Bool(self, e, expect):
        return Val('true' if e.val else 'false', BOOL)

    def ex_Str(self, e, expect):
        body = f"(const uint8_t*){c_string(e.data)}, {len(e.data)}"
        return Val(f"{{{body}}}" if self.const_ctx else f"((cb_str){{{body}}})", STR)

    def ex_CStr(self, e, expect):
        return Val(f"((uint8_t*){c_string(e.data)})", PtrT(U8))

    def ex_WStr(self, e, expect):
        return Val(f"((uint16_t*){c_wstring(e.data)})", PtrT(U16))

    def ex_Zero(self, e, expect):
        if expect is None:
            self.err("`zero` needs a known type here", e.pos, "e.g. `var buf: [64]u8 = zero;`")
        return Val('{0}' if self.const_ctx else f"(({self.cname(expect)}){{0}})", expect)

    def ex_Name(self, e, expect):
        loc = self.lookup_local(e.name)
        if loc:
            return Val(loc.cname, loc.ty, lv=True, mut=loc.mut)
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
                return Val(d.untyped.code, d.untyped.ty, const=d.untyped.const)
            if self.const_ctx:
                if d.cval_code is None:
                    self.err("a global's initial value can only use literals and literal constants", pos)
                return Val(d.cval_code, d.rty)
            return Val(d.cname, d.rty, lv=True, mut=not d.const)
        if d.kind in ('Fn', 'Extern'):
            self.err(f"`{d.name}` is a function; C♭ v0 has no function values, so call it", pos)
        self.err(f"`{d.name}` is a type, not a value", pos)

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
                        return self.enum_value(obj, vname, [])
                self.err(f"enum `{obj.name}` has no variant `{e.name}`", e.pos)
            if e.name in obj.methods:
                self.err(f"`{obj.name}.{e.name}` is a function; call it", e.pos)
            self.err(f"type `{obj.name}` has no member `{e.name}`", e.pos)
        return self.field_of(self.ex(e.e), e.name, e.pos)

    def field_of(self, v, name, pos):
        if isinstance(v.ty, PtrT):
            v = Val(f"(*{v.code})", v.ty.elem, lv=True, mut=True)
        t = v.ty
        if isinstance(t, NamedT) and t.decl.kind == 'Struct':
            for fname, ft in t.decl.rfields:
                if fname == name:
                    return Val(f"{v.code}.{cid(fname)}", ft, lv=v.lv, mut=v.mut)
            hint = "it's a method, so call it" if name in t.decl.methods else None
            self.err(f"struct `{t.decl.name}` has no field `{name}`", pos, hint)
        if isinstance(t, SliceT) or t == STR:
            if name == 'len':
                return Val(f"{v.code}.len", USIZE)
            if name == 'ptr' and t != STR:
                return Val(f"{v.code}.ptr", PtrT(t.elem))
        if isinstance(t, ArrT) and name == 'len':
            return Val(int_lit(t.n, USIZE), USIZE)
        if isinstance(t, NamedT):
            self.err(f"`{t.decl.name}` is an enum; its payloads are read with `match`", pos)
        self.err(f"{tstr(t)} has no field `{name}`", pos)

    def enum_value(self, d, vname, codes):
        tag = f"{d.cname}__{vname}"
        payload = f", .as.{cid(vname)} = {{{', '.join(codes)}}}" if codes else ""
        body = f"{{.tag = {tag}{payload}}}"
        return Val(body if self.const_ctx else f"(({d.cname}){body})", NamedT(d))

    def ex_StructLit(self, e, expect):
        tgt = self.path_target(e.path)
        if not tgt or tgt[0] != 'type':
            self.err("this isn't a struct type", e.pos)
        d = tgt[1]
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
        inits = ', '.join(f".{cid(f)} = {given[f]}" for f, _ in d.rfields) or '0'
        return Val(f"{{{inits}}}" if self.const_ctx else f"(({d.cname}){{{inits}}})", NamedT(d))

    def ex_ArrayLit(self, e, expect):
        if isinstance(expect, ArrT):
            et = expect.elem
            if len(e.elems) != expect.n:
                self.err(f"{tstr(expect)} needs {expect.n} elements, found {len(e.elems)}", e.pos)
        else:
            if not e.elems:
                self.err("an empty array literal needs a known type", e.pos)
            _, et = self.concretize(self.ex(e.elems[0]), e.elems[0].pos)
        at = ArrT(len(e.elems), et)
        inner = '{' + ', '.join(self.coerce(self.ex(x, et), et, x.pos) for x in e.elems) + '}'
        return Val('{' + inner + '}' if self.const_ctx else f"(({self.cname(at)}){{{inner}}})", at)

    def ex_Un(self, e, expect):
        op = e.op
        if op == '&':
            v = self.ex(e.e)
            if not v.lv:
                self.err("`&` needs a variable, field or element", e.pos)
            if not v.mut:
                self.err("can't take `&` of an immutable value", e.pos,
                         "`let` bindings and parameters never change; declare it with `var` to hand out a pointer")
            return Val(f"(&{v.code})", PtrT(v.ty))
        if op == '*':
            v = self.ex(e.e)
            if not isinstance(v.ty, PtrT):
                self.err(f"can't dereference {tstr(v.ty)}; it isn't a pointer", e.pos)
            return Val(f"(*{v.code})", v.ty.elem, lv=True, mut=True)
        v = self.ex(e.e, expect)
        t = v.ty
        if op == '-':
            if t == UINT:
                return Val(str(-v.const), UINT, const=-v.const)
            if t == UFLOAT or is_float(t):
                return Val(f"(-{v.code})", t)
            if is_int(t):
                if not is_signed(t):
                    self.err(f"can't negate an unsigned {t.name}", e.pos)
                if self.const_ctx:
                    return Val(f"(-{v.code})", t)
                return Val(f"cb_sub_{t.name}(0, {v.code}, {self.loc(e.pos)})", t)
            self.err(f"can't negate {tstr(t)}", e.pos)
        if op == '!':
            if t != BOOL:
                self.err(f"`!` needs a bool, found {tstr(t)}", e.pos,
                         "C♭ has no truthiness; compare explicitly, e.g. `x == 0`")
            return Val(f"(!{v.code})", BOOL)
        if t == UINT:
            if not is_int(expect):
                self.err("`~` on a literal needs a known integer type", e.pos, "e.g. `~(0x0F as u8)`")
            v, t = Val(self.coerce(v, expect, e.pos), expect), expect
        if not is_int(t):
            self.err(f"`~` needs an integer, found {tstr(t)}", e.pos)
        return Val(f"(({self.cname(t)})~{v.code})", t)

    def ex_Bin(self, e, expect):
        op = e.op
        if op in ('&&', '||'):
            l, r = self.ex(e.l, BOOL), self.ex(e.r, BOOL)
            for side, node in ((l, e.l), (r, e.r)):
                if side.ty != BOOL:
                    self.err(f"`{op}` needs bools, found {tstr(side.ty)}", node.pos,
                             "C♭ has no truthiness; compare explicitly")
            return Val(f"({l.code} {op} {r.code})", BOOL)
        sub = expect if op not in CMP_OPS and op not in ('<<', '>>') else None
        return self.binop(op, self.ex(e.l, sub), self.ex(e.r, sub), e.pos, expect)

    def binop(self, op, l, r, pos, expect=None):
        L = self.loc(pos)
        if op in ('<<', '>>'):
            lt = l.ty
            if lt == UINT and r.ty == UINT:
                if r.const < 0 or r.const >= 64:
                    self.err("shift amount must be 0..63", pos)
                v = l.const << r.const if op == '<<' else l.const >> r.const
                return Val(str(v), UINT, const=v)
            if lt == UINT:
                lt = expect if is_int(expect) else I32
            if not is_int(lt) or not (is_int(r.ty) or r.ty == UINT):
                self.err(f"`{op}` needs integers, found {tstr(l.ty)} and {tstr(r.ty)}", pos)
            lc = self.coerce(l, lt, pos)
            if r.ty == UINT and r.const < 0:
                self.err("negative shift amount", pos)
            rc = str(r.const) if r.ty == UINT else r.code
            if self.const_ctx:
                return Val(f"({lc} {op} {rc})", lt)
            return Val(f"cb_{'shl' if op == '<<' else 'shr'}_{lt.name}({lc}, {rc}, {L})", lt)
        if l.ty == UINT and r.ty == UINT:
            a, b = l.const, r.const
            if op in ('/', '%') and b == 0:
                self.err("division by zero", pos)
            base = op.rstrip('%') if op in ('+%', '-%', '*%') else op
            v = {'+': lambda: a + b, '-': lambda: a - b, '*': lambda: a * b,
                 '/': lambda: trunc_div(a, b), '%': lambda: a - b * trunc_div(a, b),
                 '&': lambda: a & b, '|': lambda: a | b, '^': lambda: a ^ b,
                 '==': lambda: a == b, '!=': lambda: a != b, '<': lambda: a < b,
                 '<=': lambda: a <= b, '>': lambda: a > b, '>=': lambda: a >= b}[base]()
            if isinstance(v, bool):
                return Val('true' if v else 'false', BOOL)
            return Val(str(v), UINT, const=v)
        if {l.ty, r.ty} == {UINT, UFLOAT}:
            l, r = [Val(f"{x.const}.0", UFLOAT) if x.ty == UINT else x for x in (l, r)]
        if l.ty == UFLOAT and r.ty == UFLOAT:
            if op in CMP_OPS:
                return Val(f"({l.code} {op} {r.code})", BOOL)
            if op in ('+', '-', '*', '/'):
                return Val(f"({l.code} {op} {r.code})", UFLOAT)
            self.err(f"`{op}` doesn't apply to float literals", pos)
        if op in ('==', '!='):
            a, b = l.ty, r.ty
            if a == STR and b == STR:
                return Val(f"({'!' if op == '!=' else ''}cb_str_eq({l.code}, {r.code}))", BOOL)
            if a == BOOL and b == BOOL:
                return Val(f"({l.code} {op} {r.code})", BOOL)
            if isinstance(a, PtrT) and a == b:
                return Val(f"({l.code} {op} {r.code})", BOOL)
            if isinstance(a, NamedT) and a == b:
                if a.decl.kind == 'Enum' and a.decl.unit_only:
                    return Val(f"({l.code}.tag {op} {r.code}.tag)", BOOL)
                how = "use `match`" if a.decl.kind == 'Enum' else "compare the fields, or write an `eq` method"
                self.err(f"`{op}` isn't defined for {a.decl.name}", pos,
                         f"C♭ has no operator overloading; {how}")
        t = self.unify(l, r, op, pos)
        lc, rc = self.coerce(l, t, pos), self.coerce(r, t, pos)
        ct = self.cname(t)
        if op in CMP_OPS:
            if not is_num(t):
                self.err(f"`{op}` doesn't apply to {tstr(t)}", pos)
            return Val(f"({lc} {op} {rc})", BOOL)
        if op in ('&', '|', '^'):
            if t == BOOL:
                return Val(f"({lc} {op} {rc})", BOOL)
            if not is_int(t):
                self.err(f"`{op}` needs integers, found {tstr(t)}", pos)
            return Val(f"(({ct})({lc} {op} {rc}))", t)
        if op in ('+%', '-%', '*%'):
            if not is_int(t):
                self.err(f"wrapping `{op}` needs integers, found {tstr(t)}", pos)
            return Val(f"(({ct})((uint64_t)({lc}) {op[0]} (uint64_t)({rc})))", t)
        if is_float(t):
            if op == '%':
                self.err("`%` doesn't apply to floats", pos, 'declare `extern "math.h" fn fmod(a: f64, b: f64) -> f64;`')
            return Val(f"({lc} {op} {rc})", t)
        if is_int(t):
            if self.const_ctx:
                return Val(f"({lc} {op} {rc})", t)
            name = {'+': 'add', '-': 'sub', '*': 'mul', '/': 'div', '%': 'rem'}[op]
            return Val(f"cb_{name}_{t.name}({lc}, {rc}, {L})", t)
        self.err(f"`{op}` doesn't apply to {tstr(t)}", pos)

    def ex_Cast(self, e, expect):
        to = self.rtype(e.ty)
        v = self.ex(e.e, to)
        f = v.ty
        ct = self.cname(to)
        if f == to:
            return v
        if f == UINT:
            code, f = self.concretize(v, e.pos)
            if isinstance(to, PtrT):
                return Val(f"(({ct})(uintptr_t){code})", to)
            v = Val(code, f)
        if f == UFLOAT:
            v, f = Val(v.code, F64), F64
        if (is_num(f) or f == BOOL) and is_num(to) and not (f == BOOL and is_float(to)):
            if is_float(f) and is_int(to) and not self.const_ctx:
                return Val(f"cb_ftoi_{to.name}((double)({v.code}), {self.loc(e.pos)})", to)
            return Val(f"(({ct})({v.code}))", to)
        if isinstance(f, PtrT) and isinstance(to, PtrT):
            return Val(f"(({ct})({v.code}))", to)
        if isinstance(f, PtrT) and to in (USIZE, U64):
            return Val(f"(({ct})(uintptr_t)({v.code}))", to)
        if f in (USIZE, U64) and isinstance(to, PtrT):
            return Val(f"(({ct})(uintptr_t)({v.code}))", to)
        if isinstance(f, NamedT) and f.decl.kind == 'Enum' and f.decl.unit_only and is_int(to):
            return Val(f"(({ct})({v.code}).tag)", to)
        self.err(f"can't cast {tstr(f)} to {tstr(to)}", e.pos)

    def index_code(self, node):
        v = self.ex(node, USIZE)
        if v.ty == UINT:
            if v.const < 0:
                self.err("negative index", node.pos)
            return int_lit(v.const, USIZE), v.const
        if not is_int(v.ty):
            self.err(f"an index must be an integer, found {tstr(v.ty)}", node.pos)
        return v.code, None

    def deref_container(self, b):
        t = b.ty
        if isinstance(t, PtrT) and (isinstance(t.elem, (SliceT, ArrT)) or t.elem == STR):
            return Val(f"(*{b.code})", t.elem, lv=True, mut=True)
        return b

    @staticmethod
    def is_simple(e):
        return e.kind == 'Name' or (e.kind == 'Field' and Compiler.is_simple(e.e))

    def ex_Index(self, e, expect):
        if self.const_ctx:
            self.err("indexing isn't allowed in a global's initial value", e.pos)
        b = self.deref_container(self.ex(e.e))
        t = b.ty
        ic, const = self.index_code(e.i)
        L = self.loc(e.pos)
        if isinstance(t, ArrT):
            if const is not None and const >= t.n:
                self.err(f"index {const} is out of bounds for {tstr(t)}", e.pos)
            return Val(f"{b.code}.a[cb_idx({ic}, {t.n}, {L})]", t.elem, lv=b.lv, mut=b.mut)
        if isinstance(t, SliceT) or t == STR:
            elem, mut = (U8, False) if t == STR else (t.elem, True)
            if self.is_simple(e.e):
                return Val(f"{b.code}.ptr[cb_idx({ic}, {b.code}.len, {L})]", elem, lv=True, mut=mut)
            s = self.tmp('s')
            return Val(f"(*({{ {self.cname(t)} {s} = {b.code}; &{s}.ptr[cb_idx({ic}, {s}.len, {L})]; }}))",
                       elem, lv=True, mut=mut)
        if isinstance(t, PtrT):
            self.err("C♭ has no pointer indexing or pointer arithmetic", e.pos,
                     "a pointer points at exactly one thing; use a slice (`[]T`) for many")
        self.err(f"can't index {tstr(t)}", e.pos)

    def ex_SliceOf(self, e, expect):
        if self.const_ctx:
            self.err("slicing isn't allowed in a global's initial value", e.pos)
        b = self.deref_container(self.ex(e.e))
        t = b.ty
        L = self.loc(e.pos)
        lo = self.index_code(e.lo)[0] if e.lo else '0'
        lo_t, hi_t = self.tmp('lo'), self.tmp('hi')
        if isinstance(t, ArrT):
            if not b.lv:
                self.err("only an array variable can be sliced", e.pos, "bind it with `let` first")
            st = SliceT(t.elem)
            sc, ac, a = self.cname(st), self.cname(t), self.tmp('a')
            hi = self.index_code(e.hi)[0] if e.hi else str(t.n)
            return Val(f"({{ {ac}* {a} = ({ac}*)&{b.code}; size_t {lo_t} = {lo}, {hi_t} = {hi}; "
                       f"cb_range({lo_t}, {hi_t}, {t.n}, {L}); ({sc}){{{a}->a + {lo_t}, {hi_t} - {lo_t}}}; }})", st)
        if isinstance(t, SliceT) or t == STR:
            sc, s = self.cname(t), self.tmp('s')
            hi = self.index_code(e.hi)[0] if e.hi else f"{s}.len"
            return Val(f"({{ {sc} {s} = {b.code}; size_t {lo_t} = {lo}, {hi_t} = {hi}; "
                       f"cb_range({lo_t}, {hi_t}, {s}.len, {L}); ({sc}){{{s}.ptr + {lo_t}, {hi_t} - {lo_t}}}; }})", t)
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
        t = self.tmp('r')
        defers = ' '.join(line.strip() for d in reversed(self.all_defers()) for line in d)
        val = f"{t}.val" if v.ty.val != VOID else "(void)0"
        code = (f"({{ {self.cname(v.ty)} {t} = {v.code}; if (!{t}.ok) {{ {defers + ' ' if defers else ''}"
                f"return ({self.cname(fr)}){{.ok = false, .err = {t}.err}}; }} {val}; }})")
        return Val(code, v.ty.val)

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
        fc = self.coerce(fb, v.ty.val, e.fallback.pos, "the `catch` fallback")
        t = self.tmp('r')
        return Val(f"({{ {self.cname(v.ty)} {t} = {v.code}; {t}.ok ? {t}.val : {fc}; }})", v.ty.val)

    # ---- calls ----
    def ex_Call(self, e, expect):
        if self.const_ctx:
            self.err("calls aren't allowed in a global's initial value", e.pos)
        c = e.callee
        if c.kind == 'Name':
            if not self.lookup_local(c.name) and c.name not in self.mod.scope and c.name in BUILTINS:
                return getattr(self, 'builtin_' + c.name)(e, expect)
            loc = self.lookup_local(c.name)
            if loc:
                self.err(f"`{c.name}` is a {tstr(loc.ty)}, not a function", c.pos)
            d = self.mod.scope.get(c.name)
            if d and d.kind in ('Fn', 'Extern'):
                return self.call(d, e.args, e.pos)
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
                            codes = [self.coerce(self.ex(a, ft), ft, a.pos, f"field `{fn}`")
                                     for a, (fn, ft) in zip(e.args, fields)]
                            return self.enum_value(decl, vname, codes)
                f = decl.methods.get(c.name)
                if f is None:
                    self.err(f"`{decl.name}` has no method or variant `{c.name}`", c.pos)
                self.check_pub(f, c.pos)
                return self.call(f, e.args, e.pos)
            recv = self.ex(c.e)
            t = recv.ty.elem if isinstance(recv.ty, PtrT) else recv.ty
            if isinstance(t, NamedT) and c.name in t.decl.methods:
                f = t.decl.methods[c.name]
                self.check_pub(f, c.pos)
                if f.self_kind is None:
                    self.err(f"`{t.decl.name}.{c.name}` has no `self`; call it as `{t.decl.name}.{c.name}(...)`", c.pos)
                return self.call(f, e.args, e.pos, self.receiver(recv, f, c.pos))
            if isinstance(t, NamedT) and t.decl.kind == 'Struct' and c.name in dict(t.decl.rfields):
                self.err(f"`{c.name}` is a field of {t.decl.name}, not a method", c.pos)
            self.err(f"{tstr(recv.ty)} has no method `{c.name}`", c.pos)
        self.err("this can't be called", e.pos)

    def receiver(self, v, f, pos):
        tname = f.recv
        if f.self_kind == 'ptr':
            if isinstance(v.ty, PtrT):
                return v.code
            if not v.lv:
                self.err(f"`{f.name}` takes `self: *{tname}`, so it needs a variable to work on", pos)
            if not v.mut:
                self.err(f"`{f.name}` takes `self: *{tname}` and may change it, but this value is immutable", pos,
                         "declare it with `var`")
            return f"(&{v.code})"
        return f"(*{v.code})" if isinstance(v.ty, PtrT) else v.code

    def call(self, f, args, pos, recv_code=None):
        params = f.rparams[1:] if recv_code is not None else f.rparams
        shown = f"{f.recv}.{f.name}" if f.recv else f.name
        if len(args) != len(params):
            self.err(f"`{shown}` takes {len(params)} argument(s), got {len(args)}", pos)
        codes = [recv_code] if recv_code is not None else []
        for a, (pn, pt) in zip(args, params):
            code = self.coerce(self.ex(a, pt), pt, a.pos, f"argument `{pn}` of `{shown}`")
            # C♭ has checked this against the extern declaration; C gets a void* so that
            # *u8 meets char* and *u16 meets wchar_t* without warnings.
            codes.append(f"(void*)({code})" if f.kind == 'Extern' and isinstance(pt, PtrT) else code)
        code = f"{f.cname}({', '.join(codes)})"
        if f.kind == 'Extern' and isinstance(f.rret, PtrT):
            code = f"(({self.cname(f.rret)})(void*){code})"
        return Val(code, f.rret)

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
                segs.append(('arg', bytes(data[i + 1:j]).decode()))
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

    def format_parts(self, e, first, newline):
        if len(e.args) <= first or e.args[first].kind != 'Str':
            self.err("the first argument must be a string literal; its placeholders are checked at compile time",
                     e.pos)
        segs = self.parse_fmt(e.args[first])
        if newline:
            segs.append(('lit', b'\n'))
        holes = sum(1 for k, _ in segs if k == 'arg')
        given = len(e.args) - first - 1
        if holes != given:
            self.err(f"the format string has {holes} placeholder(s) but {given} value(s) were given", e.args[first].pos)
        # Evaluate every value first, left to right, so nothing is printed if one of them
        # traps or `try`s out, then print. (C's own argument order is unspecified.)
        temps, parts, ai = [], [], first + 1
        for kind, x in segs:
            if kind == 'lit':
                parts.append(f"cb_w({c_string(x)}, {len(x)});")
                continue
            a = e.args[ai]
            ai += 1
            code, t = self.concretize(self.ex(a), a.pos)
            if t == VOID:
                self.err("this produces no value to print", a.pos)
            tv = self.tmp('v')
            temps.append(f"{self.cname(t)} {tv} = {code};")
            parts.append(self.print_call(tv, t, x, a.pos) + ';')
        return temps, parts

    def print_call(self, code, t, spec, pos):
        if spec == '':
            if t == VOID:
                self.err("this produces no value to print", pos)
            return f"{self.printer(t)}({code})"
        if spec in ('x', 'c'):
            if not is_int(t):
                self.err(f"`{{{spec}}}` needs an integer, found {tstr(t)}", pos)
            if spec == 'c':
                return f"cb_pc((uint32_t)({code}))"
            return f"cb_px((uint64_t)(uint{INT_INFO[t.name][1]}_t)({code}))"
        if spec.startswith('.') and spec[1:].isdigit():
            if not is_float(t):
                self.err(f"`{{{spec}}}` needs a float, found {tstr(t)}", pos)
            return f"cb_pf((double)({code}), {int(spec[1:])})"
        self.err(f"unknown format `{{{spec}}}`", pos, "C♭ v0 knows {}, {x}, {c} and {.N}")

    def builtin_print(self, e, expect, newline=False):
        temps, parts = self.format_parts(e, 0, newline)
        return Val('({ ' + ' '.join(temps + parts) + ' (void)0; })', VOID)

    def builtin_println(self, e, expect):
        return self.builtin_print(e, expect, True)

    def builtin_panic(self, e, expect):
        L = self.loc(e.pos)
        if e.args and e.args[0].kind == 'Str':
            temps, parts = self.format_parts(e, 0, False)
            return Val('({ ' + ' '.join(temps + [f"cb_panic_begin({L});"] + parts) + ' cb_panic_end(); })', VOID)
        if len(e.args) != 1:
            self.err("panic takes a format string and values, or one str", e.pos)
        v = self.ex(e.args[0], STR)
        return Val(f"cb_panic_str({self.coerce(v, STR, e.args[0].pos)}, {L})", VOID)

    def builtin_assert(self, e, expect):
        if len(e.args) != 1:
            self.err("assert takes one bool", e.pos)
        v = self.ex(e.args[0], BOOL)
        if v.ty != BOOL:
            self.err(f"assert needs a bool, found {tstr(v.ty)}", e.args[0].pos)
        text = SOURCES[e.pos[0]].split('\n')[e.pos[1] - 1].strip()
        return Val(f"cb_assert({v.code}, {c_string(('assertion failed: ' + text).encode())}, {self.loc(e.pos)})", VOID)

    def builtin_alloc(self, e, expect):
        if len(e.args) != 2:
            self.err("alloc takes a type and a count: `alloc(u8, 64)`", e.pos)
        t = self.rtype(e.args[0])
        if t == VOID:
            self.err("can't allocate void", e.pos)
        n = self.coerce(self.ex(e.args[1], USIZE), USIZE, e.args[1].pos, "the count")
        st, ct, k = SliceT(t), self.cname(t), self.tmp('n')
        return Val(f"({{ size_t {k} = {n}; ({self.cname(st)}){{({ct}*)cb_alloc(sizeof({ct}), {k}, "
                   f"{self.loc(e.pos)}), {k}}}; }})", st)

    def builtin_free(self, e, expect):
        if len(e.args) != 1:
            self.err("free takes the slice that alloc returned", e.pos)
        v = self.ex(e.args[0])
        if not isinstance(v.ty, SliceT):
            self.err(f"free takes a slice from alloc, found {tstr(v.ty)}", e.args[0].pos)
        return Val(f"cb_free({v.code}.ptr)", VOID)

    def builtin_sizeof(self, e, expect):
        if len(e.args) != 1:
            self.err("sizeof takes one type", e.pos)
        return Val(f"sizeof({self.cname(self.rtype(e.args[0]))})", USIZE)

    # ---- printers, generated per type ----
    def printer(self, t, nested=False):
        if isinstance(t, Prim):
            if t == STR:
                return 'cb_p_strq' if nested else 'cb_p_str'
            return f"cb_p_{t.name}"
        if isinstance(t, PtrT):
            return 'cb_p_ptr'
        name = f"cb_print_{self.mangle(t)}"
        if name not in self.printers:
            self.printers[name] = t
            self.cname(t)
        return name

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
                w(f"{self.printer(ft, True)}(v.{cid(fname)});")
            w(lit('}'))
        elif isinstance(t, NamedT):
            d = t.decl
            w("switch (v.tag) {")
            for vname, fs in d.rvariants:
                w(f"case {d.cname}__{vname}:")
                w("    " + lit(f"{d.name}.{vname}" + ('(' if fs else '')))
                for i, (fname, ft) in enumerate(fs):
                    if i:
                        w("    " + lit(', '))
                    w(f"    {self.printer(ft, True)}(v.as.{cid(vname)}.{cid(fname)});")
                if fs:
                    w("    " + lit(')'))
                w("    break;")
            w("}")
        elif isinstance(t, (SliceT, ArrT)):
            ptr, n = ('v.ptr', 'v.len') if isinstance(t, SliceT) else ('v.a', str(t.n))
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
        getattr(self, 'st_' + s.kind)(s)

    def block(self, b, pre=()):
        self.emit('{')
        self.ind += 1
        self.scopes.append({})
        self.defers.append([])
        for name, ty, code, mut in pre:
            cn = self.declare(name, ty, mut, b.pos)
            if cn:
                self.emit(f"{self.decl(ty, cn, mut)} = {code};")
        for st in b.stmts:
            self.stmt(st)
        if not self.terminates(b):
            self.emit_defers(self.defers[-1])
        self.defers.pop()
        self.scopes.pop()
        self.ind -= 1
        self.emit('}')

    def st_Block(self, s):
        self.block(s)

    def cond(self, e):
        v = self.ex(e, BOOL)
        if v.ty != BOOL:
            self.err(f"a condition must be a bool, found {tstr(v.ty)}", e.pos,
                     "C♭ has no truthiness; compare explicitly, e.g. `n != 0`")
        return v.code

    def st_Let(self, s):
        ty = self.rtype(s.ty) if s.ty else None
        v = self.ex(s.init, ty)
        if ty is None:
            code, ty = self.concretize(v, s.init.pos)
            if ty == VOID:
                self.err("this produces no value to bind", s.init.pos)
        else:
            code = self.coerce(v, ty, s.init.pos)
        cn = self.declare(s.name, ty, s.mut, s.pos)
        if cn:
            self.emit(f"{self.decl(ty, cn, s.mut)} = {code};")
        else:
            self.emit(f"(void)({code});")

    def st_Assign(self, s):
        lhs = self.ex(s.lhs)
        if not lhs.lv:
            self.err("can't assign to this", s.pos)
        if not lhs.mut:
            what = f"`{s.lhs.name}`" if s.lhs.kind == 'Name' else "this"
            self.err(f"can't assign to {what}; it's immutable", s.pos,
                     "`let` bindings, parameters and str bytes never change; use `var` for something that does")
        rhs = self.ex(s.rhs, lhs.ty)
        if s.op == '=':
            self.emit(f"{lhs.code} = {self.coerce(rhs, lhs.ty, s.rhs.pos)};")
            return
        op = s.op[:-1]
        if self.is_simple(s.lhs):
            v = self.binop(op, Val(lhs.code, lhs.ty), rhs, s.oppos, lhs.ty)
            self.emit(f"{lhs.code} = {self.coerce(v, lhs.ty, s.oppos)};")
            return
        p = self.tmp('p')
        v = self.binop(op, Val(f"(*{p})", lhs.ty), rhs, s.oppos, lhs.ty)
        self.emit(f"{{ {self.cname(lhs.ty)}* {p} = &{lhs.code}; *{p} = {self.coerce(v, lhs.ty, s.oppos)}; }}")

    def st_ExprStmt(self, s):
        v = self.ex(s.e)
        if isinstance(v.ty, ResT):
            self.err(f"this error is ignored: the call returns {tstr(v.ty)}", s.pos,
                     "pass it up with `try`, supply a fallback with `catch`, or handle it with `match`")
        if s.e.kind not in ('Call', 'Try', 'Catch'):
            self.err("this expression does nothing", s.e.pos, "did you mean `=` instead of `==`?")
        self.emit(f"{v.code};")

    def st_Return(self, s):
        if self.in_defer:
            self.err("`return` can't be used inside `defer`", s.pos)
        fr, name = self.cur_fn.rret, self.cur_fn.name
        rc = self.cname(fr)
        if s.err:
            if not isinstance(fr, ResT):
                self.err(f"`return err` needs a function that returns `T ! E`; `{name}` returns {tstr(fr)}", s.pos)
            v = self.ex(s.val, fr.err)
            code = f"({rc}){{.ok = false, .err = {self.coerce(v, fr.err, s.val.pos, 'the error')}}}"
        elif s.val is None:
            if fr == VOID:
                code = None
            elif isinstance(fr, ResT) and fr.val == VOID:
                code = f"({rc}){{.ok = true}}"
            else:
                self.err(f"`{name}` must return a {tstr(fr)}", s.pos)
        else:
            if fr == VOID:
                self.err(f"`{name}` returns nothing, but a value was given", s.val.pos)
            v = self.ex(s.val, fr.val if isinstance(fr, ResT) else fr)
            if isinstance(fr, ResT):
                if v.ty == fr:
                    code = v.code
                elif fr.val == VOID:
                    self.err(f"`{name}` returns `{tstr(fr)}`, which carries no value; write `return;`", s.val.pos)
                else:
                    code = f"({rc}){{.ok = true, .val = {self.coerce(v, fr.val, s.val.pos, 'the return value')}}}"
            else:
                code = self.coerce(v, fr, s.val.pos, "the return value")
        ds = self.all_defers()
        if not ds:
            self.emit(f"return {code};" if code else "return;")
            return
        if code is None:
            self.emit('{')
            self.ind += 1
            self.emit_defers(ds)
            self.emit('return;')
        else:
            r = self.tmp('ret')
            self.emit('{')
            self.ind += 1
            self.emit(f"{rc} {r} = {code};")
            self.emit_defers(ds)
            self.emit(f"return {r};")
        self.ind -= 1
        self.emit('}')

    def st_If(self, s, chained=False):
        self.emit(f"{'else ' if chained else ''}if ({self.cond(s.cond)})")
        self.block(s.then)
        if s.els is not None:
            if s.els.kind == 'If':
                self.st_If(s.els, chained=True)
            else:
                self.emit('else')
                self.block(s.els)

    def loop_body(self, body, pre):
        self.loops.append(len(self.defers))
        self.block(body, pre)
        self.loops.pop()

    def st_While(self, s):
        self.emit(f"while ({self.cond(s.cond)})")
        self.loop_body(s.body, ())

    def st_Loop(self, s):
        if s.count is None:
            self.emit("for (;;)")
            self.loop_body(s.body, ())
            return
        v = self.ex(s.count)
        code, t = self.concretize(v, s.count.pos)
        if not is_int(t):
            self.err(f"`loop` needs an integer count, found {tstr(t)}", s.count.pos)
        i, end, ct = self.tmp('i'), self.tmp('end'), self.cname(t)
        self.emit(f"for ({ct} {i} = 0, {end} = {code}; {i} < {end}; {i}++)")
        self.loop_body(s.body, [(s.var, t, i, False)] if s.var else ())

    def st_DoWhile(self, s):
        self.emit("do")
        self.loop_body(s.body, ())
        c = self.cond(s.cond)
        self.emit(f"while ({'!' + c if s.until else c});")

    def st_For(self, s):
        i = self.tmp('i')
        if s.hi is not None:
            lo, hi = self.ex(s.iter), self.ex(s.hi)
            if lo.ty == UINT and hi.ty == UINT:
                t = I32 if all(int_range(I32)[0] <= x <= int_range(I32)[1] for x in (lo.const, hi.const)) else I64
            else:
                t = self.unify(lo, hi, '..', s.pos)
            if not is_int(t):
                self.err(f"a range needs integer bounds, found {tstr(t)}", s.iter.pos)
            end, ct = self.tmp('end'), self.cname(t)
            self.emit(f"for ({ct} {i} = {self.coerce(lo, t, s.iter.pos)}, {end} = {self.coerce(hi, t, s.hi.pos)}; "
                      f"{i} < {end}; {i}++)")
            self.loop_body(s.body, [(s.var, t, i, False)])
            return
        v = self.deref_container(self.ex(s.iter))
        t, it = v.ty, self.tmp('it')
        self.emit('{')
        self.ind += 1
        if isinstance(t, SliceT) or t == STR:
            ct = self.cname(t)
            self.emit(f"{ct} {it} = {v.code};")
            n, get, elem = f"{it}.len", f"{it}.ptr[{i}]", (U8 if t == STR else t.elem)
        elif isinstance(t, ArrT):
            ct = self.cname(t)
            if v.lv:
                self.emit(f"{ct}* {it} = ({ct}*)&{v.code};")
                get = f"{it}->a[{i}]"
            else:
                self.emit(f"{ct} {it} = {v.code};")
                get = f"{it}.a[{i}]"
            n, elem = str(t.n), t.elem
        else:
            self.err(f"can't loop over {tstr(t)}", s.iter.pos, "for a range of numbers write `for i in 0..n`")
        self.emit(f"for (size_t {i} = 0; {i} < {n}; {i}++)")
        pre = ([(s.idx, USIZE, i, False)] if s.idx else []) + [(s.var, elem, get, False)]
        self.loop_body(s.body, pre)
        self.ind -= 1
        self.emit('}')

    def st_Break(self, s, word='break'):
        if self.in_defer:
            self.err(f"`{word}` can't be used inside `defer`", s.pos)
        if not self.loops:
            self.err(f"`{word}` outside a loop", s.pos)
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
        self.in_defer += 1
        try:
            self.stmt(s.body)
        finally:
            captured = self.lines
            self.lines, self.ind = saved
            self.in_defer -= 1
        self.defers[-1].append(captured)

    def st_Match(self, s):
        v = self.ex(s.subj)
        code, t = self.concretize(v, s.subj.pos)
        if isinstance(t, PtrT) and isinstance(t.elem, NamedT):
            code, t = f"(*{code})", t.elem
        kind = ('enum' if isinstance(t, NamedT) and t.decl.kind == 'Enum' else
                'res' if isinstance(t, ResT) else 'int' if is_int(t) else None)
        if kind is None:
            self.err(f"can't match on {tstr(t)}", s.subj.pos, "match works on enums, error unions and integers")
        m = self.tmp('m')
        self.emit('{')
        self.ind += 1
        self.emit(f"{self.cname(t)} {m} = {code};")
        covered, wild, first = [], False, True
        for arm in s.arms:
            if wild:
                self.err("this arm can never run: the `_` arm above matches everything", arm.pos)
            conds, binds = [], []
            for p in arm.pats:
                if p.kind == 'PWild':
                    wild = True
                    break
                c, b = self.pattern(p, t, kind, m, covered)
                conds.append(c)
                binds += b
            if len(arm.pats) > 1 and binds:
                self.err("an arm with `|` alternatives can't bind payload values", arm.pos)
            body = arm.body if arm.body.kind == 'Block' else Node('Block', arm.body.pos, stmts=[arm.body],
                                                                    end=arm.body.pos)
            if wild:
                if not first:
                    self.emit('else')
            else:
                self.emit(f"{'if' if first else 'else if'} ({' || '.join(conds)})")
            self.block(body, binds)
            first = False
        if not wild:
            if kind == 'enum':
                missing = [vn for vn, _ in t.decl.rvariants if vn not in covered]
                if missing:
                    self.err(f"match on {t.decl.name} isn't exhaustive: missing {', '.join(missing)}", s.pos,
                             "add the missing arms, or a `_ =>` arm")
            elif kind == 'res':
                missing = [w for w in ('ok', 'err') if w not in covered]
                if missing:
                    self.err(f"match on {tstr(t)} isn't exhaustive: missing {' and '.join(missing)}", s.pos)
            else:
                self.err(f"a match on {tstr(t)} needs a `_ =>` arm", s.pos)
        self.ind -= 1
        self.emit('}')

    def pattern(self, p, t, kind, m, covered):
        if p.kind == 'PInt':
            if kind != 'int':
                self.err(f"an integer pattern can't match {tstr(t)}", p.pos)
            lo, hi = int_range(t)
            if not lo <= p.val <= hi:
                self.err(f"{p.val} can never be a {t.name}", p.pos)
            return f"{m} == {int_lit(p.val, t)}", []
        if p.kind == 'PVariant':
            if kind == 'res':
                self.err("a match on an error union uses `ok(x)` and `err(e)` arms", p.pos)
            if kind != 'enum':
                self.err(f"`{p.name}` can't match {tstr(t)}", p.pos)
            fields = dict(t.decl.rvariants).get(p.name)
            if fields is None:
                self.err(f"`{t.decl.name}` has no variant `{p.name}`", p.pos)
            if p.name in covered:
                self.err(f"`{p.name}` is already handled by an earlier arm", p.pos)
            covered.append(p.name)
            binds = []
            if p.binds is not None:
                if len(p.binds) != len(fields):
                    self.err(f"`{p.name}` has {len(fields)} field(s), but the pattern names {len(p.binds)}", p.pos)
                for bname, (fname, ft) in zip(p.binds, fields):
                    binds.append((bname, ft, f"{m}.as.{cid(p.name)}.{cid(fname)}", False))
            return f"{m}.tag == {t.decl.cname}__{p.name}", binds
        which = 'ok' if p.kind == 'POk' else 'err'
        if kind != 'res':
            self.err(f"`{which}` patterns match error unions, not {tstr(t)}", p.pos)
        if which in covered:
            self.err(f"`{which}` is already handled by an earlier arm", p.pos)
        covered.append(which)
        bt = t.val if which == 'ok' else t.err
        binds = []
        if p.bind:
            if bt == VOID and p.bind != '_':
                self.err("`ok` of a `!E` carries no value; write just `ok`", p.pos)
            binds.append((p.bind, bt, f"{m}.{'val' if which == 'ok' else 'err'}", False))
        return (f"{m}.ok" if which == 'ok' else f"!{m}.ok"), binds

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
            return s.cond.kind == 'Bool' and s.cond.val and not self.has_break(s.body)
        if k == 'Loop':
            return s.count is None and not self.has_break(s.body)
        if k == 'DoWhile':
            return not self.has_break(s.body) and (
                self.terminates(s.body) or (s.cond.kind == 'Bool' and s.cond.val != s.until))
        return False

    def has_break(self, s):
        k = s.kind
        if k == 'Break':
            return True
        if k in ('While', 'For', 'Loop', 'DoWhile'):
            return False
        if k == 'Block':
            return any(self.has_break(x) for x in s.stmts)
        if k == 'If':
            return self.has_break(s.then) or (s.els is not None and self.has_break(s.els))
        if k == 'Match':
            return any(self.has_break(a.body) for a in s.arms)
        return False

    # ---- functions ----
    def lower_fn(self, f):
        self.mod, self.cur_fn = f.mod, f
        self.lines, self.ind = [], 1
        self.scopes, self.defers, self.loops = [{}], [[]], []
        self.used_names, self.in_defer = set(), 0
        params = []
        for (pname, pt), (_, _, pp) in zip(f.rparams, f.params):
            cn = self.declare(pname, pt, False, pp) or self.tmp('unused')
            params.append(self.decl(pt, cn, False))
        for st in f.body.stmts:
            self.stmt(st)
        fr = f.rret
        if self.terminates(f.body):
            if fr != VOID:
                self.emit("CB_UNREACHABLE();")
        else:
            self.emit_defers(self.defers[0])
            if isinstance(fr, ResT) and fr.val == VOID:
                self.emit(f"return ({self.cname(fr)}){{.ok = true}};")
            elif fr != VOID:
                self.err(f"`{f.name}` can reach its end without returning a {tstr(fr)}", f.body.end)
        sig = f"static {self.cname(fr)} {f.cname}({', '.join(params) or 'void'})"
        self.fn_protos.append(sig + ';')
        self.fn_defs.append(sig + '\n{\n' + '\n'.join(self.lines) + '\n}')

    def main_wrapper(self, m):
        f = m.scope.get('main')
        if f is None or f.kind != 'Fn':
            self.err(f"`{m.path}` has no `fn main`")
        self.mod = m
        out = ["int main(int argc, char** argv)", "{", "    (void)argc; (void)argv;"]
        if f.rparams:
            if len(f.rparams) != 1 or f.rparams[0][1] != SliceT(STR):
                self.err("`main` takes no parameters, or `args: []str`", f.pos)
            sc = self.cname(SliceT(STR))
            out += [f"    {sc} args = {{(cb_str*)cb_alloc(sizeof(cb_str), (size_t)argc, \"main\"), (size_t)argc}};",
                    "    for (int i = 0; i < argc; i++) "
                    "args.ptr[i] = (cb_str){(const uint8_t*)argv[i], strlen(argv[i])};"]
            call = f"{f.cname}(args)"
        else:
            call = f"{f.cname}()"
        r = f.rret
        if r == VOID:
            out += [f"    {call};", "    return 0;"]
        elif r == I32:
            out += [f"    return {call};"]
        elif isinstance(r, ResT) and r.val in (VOID, I32):
            out += [f"    {self.cname(r)} r = {call};",
                    "    if (!r.ok) {",
                    "        fflush(stdout);",
                    "        cb_out = stderr;",
                    f"        cb_w(\"error: \", 7); {self.printer(r.err)}(r.err); cb_w(\"\\n\", 1);",
                    "        return 1;",
                    "    }",
                    f"    return {'r.val' if r.val == I32 else '0'};"]
        else:
            self.err("`main` must return nothing, i32, `!E` or `i32 ! E`", f.pos)
        return '\n'.join(out) + '\n}'

    # ---- output ----
    def type_def(self, t):
        k = self.cname(t)
        if isinstance(t, NamedT) and t.decl.kind == 'Struct':
            fields = ''.join(f"    {self.cname(ft)} {cid(fn)};\n" for fn, ft in t.decl.rfields) or "    char cb_empty;\n"
            return f"struct {k} {{\n{fields}}};"
        if isinstance(t, NamedT):
            d = t.decl
            s = f"enum {{ {', '.join(f'{k}__{vn}' for vn, _ in d.rvariants)} }};\nstruct {k} {{\n    int32_t tag;\n"
            payload = [(vn, fs) for vn, fs in d.rvariants if fs]
            if payload:
                s += "    union {\n"
                for vn, fs in payload:
                    members = ' '.join(f"{self.cname(ft)} {cid(fn)};" for fn, ft in fs)
                    s += f"        struct {{ {members} }} {cid(vn)};\n"
                s += "    } as;\n"
            return s + "};"
        if isinstance(t, SliceT):
            return f"struct {k} {{ {self.cname(t.elem)}* ptr; size_t len; }};"
        if isinstance(t, ArrT):
            return f"struct {k} {{ {self.cname(t.elem)} a[{t.n}]; }};"
        if t.val == VOID:
            return f"struct {k} {{ bool ok; {self.cname(t.err)} err; }};"
        return f"struct {k} {{ bool ok; union {{ {self.cname(t.val)} val; {self.cname(t.err)} err; }}; }};"

    def gen_types(self):
        order, state = [], {}

        def by_value(t):
            if isinstance(t, NamedT):
                d = t.decl
                fs = ([ft for _, ft in d.rfields] if d.kind == 'Struct'
                      else [ft for _, fl in d.rvariants for _, ft in fl])
            elif isinstance(t, ArrT):
                fs = [t.elem]
            elif isinstance(t, ResT):
                fs = [x for x in (t.val, t.err) if x != VOID]
            else:
                fs = []
            return [x for x in fs if isinstance(x, (NamedT, ArrT, ResT, SliceT))]

        def visit(t, pos):
            k = self.cname(t)
            if state.get(k) == 'done':
                return
            if state.get(k) == 'busy':
                self.err(f"type `{tstr(t)}` contains itself by value", pos,
                         "use a pointer (`*T`) or a slice (`[]T`) to break the cycle")
            state[k] = 'busy'
            for d in by_value(t):
                visit(d, pos)
            order.append((k, self.type_def(t)))
            state[k] = 'done'

        for m in self.modules.values():
            for d in m.items:
                if d.kind in ('Struct', 'Enum'):
                    visit(NamedT(d), d.pos)
        while True:
            pending = [t for k, t in list(self.composites.items()) if state.get(k) != 'done']
            if not pending:
                break
            for t in pending:
                visit(t, None)
        return [f"typedef struct {k} {k};" for k, _ in order], [d for _, d in order]

    def assemble(self, main_c):
        pprotos, pdefs, done = [], [], set()
        while len(done) < len(self.printers):
            for name in list(self.printers):
                if name not in done:
                    done.add(name)
                    p, d = self.gen_printer(name, self.printers[name])
                    pprotos.append(p)
                    pdefs.append(d)
        fwd, defs = self.gen_types()
        sections = [runtime_c(self.headers),
                    "/* ---- types ---- */", '\n'.join(fwd), '\n\n'.join(defs),
                    "/* ---- C functions declared with extern ---- */", '\n'.join(self.extern_protos),
                    "/* ---- globals ---- */", '\n'.join(self.globals_c),
                    "/* ---- prototypes: declaration order never matters in C♭ ---- */",
                    '\n'.join(self.fn_protos), '\n'.join(pprotos),
                    "/* ---- functions ---- */", '\n\n'.join(self.fn_defs),
                    "/* ---- printers generated for {} ---- */", '\n\n'.join(pdefs),
                    "/* ---- entry point ---- */", main_c]
        return '\n\n'.join(s for s in sections if s) + '\n'


# ============================================================================
# Runtime (emitted at the top of every generated C file)
# ============================================================================

RUNTIME = r'''
typedef struct cb_str { const uint8_t* ptr; size_t len; } cb_str;
static FILE* cb_out;
#define CB_OUT (cb_out ? cb_out : stdout)
#define CB_UNREACHABLE() __builtin_unreachable()

__attribute__((noreturn, format(printf, 2, 3)))
static void cb_panicf(const char* loc, const char* fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "panic at %s: ", loc);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(101);
}
static inline void cb_panic_begin(const char* loc) { fflush(stdout); cb_out = stderr; fprintf(stderr, "panic at %s: ", loc); }
__attribute__((noreturn)) static inline void cb_panic_end(void) { fputc('\n', stderr); exit(101); }
__attribute__((noreturn)) static inline void cb_panic_str(cb_str m, const char* loc) { cb_panicf(loc, "%.*s", (int)m.len, (const char*)m.ptr); }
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
    if (size && n > SIZE_MAX / size) cb_panicf(loc, "allocating %llu x %llu bytes overflows", (unsigned long long)n, (unsigned long long)size);
    void* p = calloc(n ? n : 1, size ? size : 1);
    if (!p) cb_panicf(loc, "out of memory (%llu x %llu bytes)", (unsigned long long)n, (unsigned long long)size);
    return p;
}
static inline void cb_free(void* p) { free(p); }
static inline bool cb_str_eq(cb_str a, cb_str b) { return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0); }
static inline void cb_w(const char* s, size_t n) { fwrite(s, 1, n, CB_OUT); }
static inline void cb_p_str(cb_str s) { if (s.len) fwrite(s.ptr, 1, s.len, CB_OUT); }
static inline void cb_p_strq(cb_str s) { fputc('"', CB_OUT); cb_p_str(s); fputc('"', CB_OUT); }
static inline void cb_p_bool(bool v) { fputs(v ? "true" : "false", CB_OUT); }
static inline void cb_p_ptr(const void* p) { fprintf(CB_OUT, "%p", p); }
static inline void cb_p_flt(double v, int digits)
{
    char b[48];
    snprintf(b, sizeof b, "%.*g", digits, v);
    if (!strpbrk(b, ".eEnN")) strcat(b, ".0");
    fputs(b, CB_OUT);
}
static inline void cb_p_f64(double v) { cb_p_flt(v, 15); }
static inline void cb_p_f32(float v) { cb_p_flt((double)v, 7); }
static inline void cb_px(uint64_t v) { fprintf(CB_OUT, "%llx", (unsigned long long)v); }
static inline void cb_pf(double v, int prec) { fprintf(CB_OUT, "%.*f", prec, v); }
static inline void cb_pc(uint32_t c)
{
    unsigned char b[4];
    size_t n;
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
    if (c < 0x80) { b[0] = (unsigned char)c; n = 1; }
    else if (c < 0x800) { b[0] = (unsigned char)(0xC0 | (c >> 6)); b[1] = (unsigned char)(0x80 | (c & 0x3F)); n = 2; }
    else if (c < 0x10000) { b[0] = (unsigned char)(0xE0 | (c >> 12)); b[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); b[2] = (unsigned char)(0x80 | (c & 0x3F)); n = 3; }
    else { b[0] = (unsigned char)(0xF0 | (c >> 18)); b[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F)); b[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (unsigned char)(0x80 | (c & 0x3F)); n = 4; }
    fwrite(b, 1, n, CB_OUT);
}
'''


def runtime_c(headers):
    out = ["/* Generated by cbc, the C-flat prototype compiler. */",
           "#include <stdint.h>", "#include <stddef.h>", "#include <stdbool.h>", "#include <stdio.h>",
           "#include <stdlib.h>", "#include <string.h>", "#include <stdarg.h>"]
    out += [f"#include <{h}>" for h in headers]
    out.append(RUNTIME)
    out.append("/* checked integer operations: C♭ traps where C would wrap or invoke UB */")
    for name, (signed, bits) in INT_INFO.items():
        T = CPRIM[name]
        fmt, cast = ('%lld', 'long long') if signed else ('%llu', 'unsigned long long')
        out.append(f'static inline void cb_p_{name}({T} v) {{ fprintf(CB_OUT, "{fmt}", ({cast})v); }}')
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
        lo = f"v >= {-(2.0 ** (bits - 1))!r}" if signed else "v > -1.0"
        hi = repr(2.0 ** (bits - 1) if signed else 2.0 ** bits)
        out.append(f'static inline {T} cb_ftoi_{name}(double v, const char* loc) {{ if (!({lo} && v < {hi})) '
                   f'cb_panicf(loc, "%g does not fit in {name}", v); return ({T})v; }}')
    return '\n'.join(out)


# ============================================================================
# Command line
# ============================================================================

# -Wno-parentheses-equality: the generated C parenthesizes every comparison, which clang remarks on
CFLAGS = ['-std=gnu11', '-O2', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
          '-Wno-parentheses-equality']


def build(csrc, out, cc):
    with tempfile.TemporaryDirectory() as d:
        cfile = os.path.join(d, 'out.c')
        with open(cfile, 'w', encoding='utf-8') as f:
            f.write(csrc)
        libs = [] if os.name == 'nt' else ['-lm']      # the C runtime on Windows already has the maths
        p = subprocess.run([cc, *CFLAGS, cfile, '-o', out, *libs], capture_output=True, text=True)
        if p.returncode != 0:
            sys.stderr.write("cbc: internal error: the C compiler rejected the generated code\n")
            sys.stderr.write(p.stdout + p.stderr)
            return False
        if p.stderr.strip():
            sys.stderr.write("cbc: note: the C compiler warned about the generated code:\n" + p.stderr)
        return True


def main(argv=None):
    ap = argparse.ArgumentParser(prog='cbc', description='C♭ (C-flat) prototype compiler')
    sub = ap.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('build', help='compile to an executable')
    b.add_argument('file')
    b.add_argument('-o', '--output')
    b.add_argument('--emit-c', metavar='PATH', help='also write the generated C here')
    r = sub.add_parser('run', help='compile and run')
    r.add_argument('file')
    r.add_argument('args', nargs=argparse.REMAINDER)
    c = sub.add_parser('c', help='print the generated C')
    c.add_argument('file')
    for p in (b, r):
        p.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    a = ap.parse_args(argv)
    try:
        csrc = Compiler().compile(a.file)
    except CompileError as e:
        sys.stderr.write(format_error(e) + '\n')
        return 1
    if a.cmd == 'c':
        sys.stdout.write(csrc)
        return 0
    if a.cmd == 'build':
        if a.emit_c:
            with open(a.emit_c, 'w', encoding='utf-8') as f:
                f.write(csrc)
        out = a.output or os.path.splitext(os.path.basename(a.file))[0] + ('.exe' if os.name == 'nt' else '')
        return 0 if build(csrc, out, a.cc) else 2
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, 'prog.exe' if os.name == 'nt' else 'prog')
        if not build(csrc, exe, a.cc):
            return 2
        args = a.args[1:] if a.args[:1] == ['--'] else a.args
        sys.stdout.flush()
        return subprocess.run([exe, *args]).returncode


if __name__ == '__main__':
    sys.exit(main())
