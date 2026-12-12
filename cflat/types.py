"""C♭'s types, and the arithmetic that depends on them."""
import math
import struct
from dataclasses import dataclass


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


@dataclass(frozen=True)
class FnT:
    params: tuple
    ret: object


@dataclass(frozen=True)
class OptT:
    elem: object      # a PtrT or FnT


INT_INFO = {'i8': (True, 8), 'i16': (True, 16), 'i32': (True, 32), 'i64': (True, 64), 'isize': (True, 64),
            'u8': (False, 8), 'u16': (False, 16), 'u32': (False, 32), 'u64': (False, 64), 'usize': (False, 64)}
PRIMS = set(INT_INFO) | {'f32', 'f64', 'bool', 'void', 'str'}
# Other names for i64. They are refused in `extern` declarations, where C means something else by them.
ALIASES = {'int': 'i64', 'long': 'i64'}
EXTERN_ALIAS_WHY = {
    'int': "C's `int` is 32 bits; write i32 if that is what the C function takes",
    'long': "C's `long` is 32 bits on Windows and 64 on Linux; write i32 or i64",
}

# The types of literals that have not met a type yet (SPEC V-1, V-2). A finished typed tree has none of these.
UINT, UFLOAT, NULLT = Prim('{integer}'), Prim('{float}'), Prim('{nullptr}')
VOID, BOOL, STR = Prim('void'), Prim('bool'), Prim('str')
I32, I64, U8, U16, U64, USIZE = Prim('i32'), Prim('i64'), Prim('u8'), Prim('u16'), Prim('u64'), Prim('usize')
F32, F64 = Prim('f32'), Prim('f64')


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
        return {'{integer}': 'integer literal', '{float}': 'float literal', '{nullptr}': 'nullptr'}.get(t.name, t.name)
    if isinstance(t, PtrT):
        return '*' + tstr(t.elem)
    if isinstance(t, OptT):
        return '?' + tstr(t.elem)
    if isinstance(t, SliceT):
        return '[]' + tstr(t.elem)
    if isinstance(t, ArrT):
        return f'[{t.n}]' + tstr(t.elem)
    if isinstance(t, ResT):
        return ('!' if t.val == VOID else tstr(t.val) + ' ! ') + tstr(t.err)
    if isinstance(t, FnT):
        return f"fn({', '.join(tstr(p) for p in t.params)})" + ('' if t.ret == VOID else ' -> ' + tstr(t.ret))
    return t.decl.name


def is_class(t):
    """A class type: a counted reference to an object."""
    return isinstance(t, NamedT) and t.decl.kind == 'Class'


def is_ref(t):
    """That, or one that may be nullptr."""
    return is_class(t) or (isinstance(t, OptT) and is_class(t.elem))


def goes_up(f, t):
    """Can a reference of type f be used as a t, because a child is also what its parents are, or because t may be nullptr?"""
    if not is_ref(f) or not is_ref(t) or (isinstance(f, OptT) and not isinstance(t, OptT)):
        return False
    f, t = (x.elem if isinstance(x, OptT) else x for x in (f, t))
    return t.decl in f.decl.line


def counted(t):
    """Does a value of type t hold references to objects, itself or in a field, an element or a payload?"""
    if isinstance(t, (OptT, ArrT)):
        return counted(t.elem)
    if isinstance(t, ResT):
        return counted(t.val) or counted(t.err)
    if isinstance(t, NamedT):
        d = t.decl
        if d.kind == 'Class':
            return True
        if getattr(d, 'counted', None) is None:
            d.counted = False                 # a type that contains itself by value is an error elsewhere
            fs = d.rfields if d.kind == 'Struct' else [f for _, fl in d.rvariants for f in fl]
            d.counted = any(counted(ft) for _, ft in fs)
        return d.counted
    return False


def trunc_div(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


def float_const(x, t):
    """x as a float of type t (Python's floats are f64)."""
    try:
        x = float(x)
        return struct.unpack('f', struct.pack('f', x))[0] if t == F32 else x
    except OverflowError:
        return math.copysign(math.inf, x)


def wrap_int(v, t):
    signed, bits = INT_INFO[t.name]
    v &= (1 << bits) - 1
    return v - (1 << bits) if signed and v >> (bits - 1) else v
