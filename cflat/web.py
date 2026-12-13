"""C♭ programs for web pages: `cbc web`. The C writer's output, with doors to JavaScript, goes through zig to WebAssembly, and into one .js file
with what lib/web has for the page. What JavaScript sees is the same as with the interpreter, cflat.js: its values are the `cflat_value` of cflat.h."""
import base64
import json
import os
import re
import shutil
import subprocess
import tempfile

from .emit_c import SEMANTIC_FLAGS, Writer, c_string
from .types import (BOOL, F32, RAW, STR, U8, VOID, ArrT, FnT, NamedT, OptT, Prim, PtrT, ResT, SliceT, bare, counted, int_range, is_float, is_int,
                    is_signed, tstr)

LIB = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'lib', 'web')
MARK = '// Made by `cbc web`.'                  # how a file begins that may be written over
# C functions that need no header, as with the interpreter (SPEC I-3). All others come from JavaScript.
C_LIBRARY = {**dict.fromkeys([f + s for f in ('sin cos tan asin acos atan sinh cosh tanh exp exp2 log log2 log10 sqrt cbrt floor ceil round trunc fabs pow atan2 '
                                             'fmod hypot fmin fmax').split() for s in ('', 'f')], 'math.h'),
             **dict.fromkeys(['abs', 'labs', 'llabs', 'atoi'], 'stdlib.h'), **dict.fromkeys(['strlen', 'strcmp'], 'string.h'), **dict.fromkeys(['puts', 'putchar'], 'stdio.h')}


def glue(name):
    """A file of lib/web, with the others that it names in it."""
    with open(os.path.join(LIB, name), encoding='utf-8') as f:
        return re.sub(r'^@(\w+\.js)@$', lambda m: glue(m.group(1)).rstrip('\n'), f.read(), flags=re.M)


def built_in():
    """The modules `page` and `canvas`: name -> text."""
    text = glue('page.js')
    return {name.lower(): re.search(f'const {name} = `(.*?)`;', text, re.S).group(1) for name in ('PAGE', 'CANVAS')}


def mentions_text(t, seen=()):
    if t == STR:
        return True
    if isinstance(t, (PtrT, SliceT, ArrT, OptT)):
        return mentions_text(t.elem, seen)
    if isinstance(t, ResT):
        return mentions_text(t.val, seen) or mentions_text(t.err, seen)
    if isinstance(t, FnT):
        return any(mentions_text(p, seen) for p in (*t.params, t.ret))
    return False


DOORS = r'''
/* ---- values between C♭ and JavaScript ---- */
typedef struct cb_value { int32_t kind; union { int64_t i; uint64_t u; double f; } n; const void* data; uint32_t len, size; } cb_value;
enum { CB_VOID, CB_BOOL, CB_INT, CB_UINT, CB_FLOAT, CB_TEXT, CB_SLICE, CB_POINTER, CB_OTHER, CB_FUNCTION };
enum { CB_OK, CB_ERROR = 3, CB_MISUSE = 4 };
CB_IMPORT("call") const char* cb_js_call(int32_t id, const cb_value* args, int32_t n, cb_value* result);
static cb_buf cb_message_text;                       /* why a call failed */
static struct cb_shown { struct cb_shown* next; char text[]; }* cb_all_shown;      /* texts that JavaScript may still look at */
CB_EXPORT("cb_message") const char* cb_message(void) { cb_w("", 0); return cb_message_text.p ? cb_message_text.p : ""; }
CB_EXPORT("cb_reset") void cb_reset(void) { cb_to = NULL; cb_in_fields = cb_draining = false; }      /* after a panic has left everything as it was */
CB_EXPORT("cb_begin") void cb_begin(void) { while (cb_all_shown) { struct cb_shown* s = cb_all_shown; cb_all_shown = s->next; free(s); } }
static void cb_say_begin(void) { cb_message_text.n = 0; cb_to = &cb_message_text; }
static void cb_say_end(void) { cb_w("", 1); cb_to = NULL; }                        /* with a zero byte */
static void cb_show(cb_value* r, cb_buf* b)          /* the text in b, for a value that JavaScript has nothing like */
{
    struct cb_shown* s = (struct cb_shown*)cb_alloc(sizeof(struct cb_shown) + b->n + 1, 1, "?");
    if (b->n) memcpy(s->text, b->p, b->n);
    s->next = cb_all_shown;
    cb_all_shown = s;
    *r = (cb_value){.kind = CB_OTHER, .data = s->text, .len = (uint32_t)b->n, .size = 1};
    free(b->p);
}
static void cb_wrong(const cb_value* v, const char* type, const char* fits)       /* what v is, and not a `type`. fits: a number, but not one of these */
{
    static const char* const kinds[] = {"nothing", "a bool", "an integer", "an integer", "a float", "text", "a slice", "a pointer", "a value", "a function"};
    if (fits && (v->kind == CB_INT || v->kind == CB_UINT)) {
        char b[24];
        snprintf(b, sizeof b, v->kind == CB_INT ? "%lld" : "%llu", (long long)v->n.i);
        cb_ws(b);
        cb_ws(", which does not fit in ");
    } else {
        cb_ws(v->kind == CB_POINTER && !v->data ? "a null pointer" : v->kind >= 0 && v->kind <= CB_FUNCTION ? kinds[v->kind] : "a broken value");
        cb_ws(", not a ");
    }
    cb_ws(type);
}
'''


class WebWriter(Writer):
    web = True

    def __init__(self, program, entry):
        super().__init__(program)
        self.entry = entry
        self.js = []              # the extern functions that JavaScript has, by number
        self.doors = {}           # ('in' or 'out', type) -> the C name of what converts it
        self.fn_ids = {}          # function type -> its number, for those that JavaScript may get
        self.protos, self.defs = [], []
        self.public = [f for f in entry.items if f.kind == 'Fn' and not f.recv and not getattr(f, 'origin', None) and (f.pub or f is program.main)]
        crossing = [f for f in self.public] + [d for d in program.setup if d.kind == 'Extern']
        program.makes_texts = program.makes_texts or any(mentions_text(t) for f in crossing for t in [t for _, t in f.rparams] + [f.rret])

    # ---- C♭ calls JavaScript ----
    def extern(self, d):
        header = d.header or C_LIBRARY.get(d.name)
        if header:
            self.decl_names[d] = d.name
            if header not in self.headers:
                self.headers.append(header)
            return
        k = len(self.js)
        self.js.append(d)
        ps = ''.join(f"{self.cname(t)} p{i}, " for i, (_, t) in enumerate(d.rparams))
        head = f"static {self.cname(d.rret)} {self.decl_names[d]}({ps}const char* loc)"
        self.extern_protos.append(head + ';')
        n = len(d.rparams)
        body = [f"cb_value a[{max(n, 1)}] = {{{{0}}}}, r = {{0}};"] + [f"{self.door('out', t)}(p{i}, &a[{i}]);" for i, (_, t) in enumerate(d.rparams)]
        body += [f"const char* bad = cb_js_call({k}, a, {n}, &r);", 'if (bad) cb_panicf(loc, "%s", bad);']
        if d.rret != VOID:
            t = d.rret
            host = c_string(f"the host's `{d.name}` returned ".encode())
            body += [f"{self.cname(t)} v;", f"if (!{self.door('in', t)}(&r, &v)) {{ cb_panic_begin(loc); cb_ws({host}); {self.wrong('&r', t)} cb_panic_end(); }}", "return v;"]
        self.defs.append(f"{head}\n{{\n    " + '\n    '.join(body) + "\n}")

    def call_code(self, f, codes, pos):
        if f.kind == 'Extern' and f in self.js:
            return f"{self.decl_names[f]}({', '.join(codes + [self.loc(pos)])})"
        return super().call_code(f, codes, pos)

    def wrong(self, v, t):
        return f"cb_wrong({v}, {c_string(tstr(t).encode())}, {c_string(b'y') if is_int(t) else 'NULL'});"

    # ---- values ----
    def door(self, way, t):
        """The C function that turns a t into a cb_value, or the other way. It gives false if it can't."""
        t = bare(t)
        if (way, t) in self.doors:
            return self.doors[way, t]
        ct = self.cname(t)
        name = self.doors[way, t] = self.unique(f"cb_{way}_{self.mangle(t)}")
        head = f"static bool {name}(const cb_value* v, {ct}* x)" if way == 'in' else f"static void {name}({ct} x, cb_value* r)"
        self.protos.append(head + ';')
        body = (self.door_in if way == 'in' else self.door_out)(t, ct)
        self.defs.append(f"{head} {{ {body} }}")
        return name

    def door_in(self, t, ct):
        """The references in what comes in are new ones."""
        whole = "(v->kind == CB_INT || v->kind == CB_UINT)"
        if is_int(t):
            lo, hi = int_range(t)
            if is_signed(t):
                low = '' if lo == -(1 << 63) else f" || v->n.i < ({lo})"
                high = '' if hi == (1 << 63) - 1 else f" || v->n.i > {hi}"
            else:
                low, high = " || (v->kind == CB_INT && v->n.i < 0)", '' if hi == (1 << 64) - 1 else f" || v->n.u > {hi}u"
            big = " || (v->kind == CB_UINT && v->n.u > INT64_MAX)" if is_signed(t) else ''
            return f"if (!{whole}{big}{low}{high}) return false; *x = ({ct})v->n.i; return true;"
        if is_float(t):
            return (f"if (v->kind == CB_FLOAT) *x = ({ct})v->n.f; else if (v->kind == CB_INT) *x = ({ct})v->n.i; else if (v->kind == CB_UINT) *x = ({ct})v->n.u; "
                    "else return false; return true;")
        if t == BOOL:
            return "if (v->kind != CB_BOOL) return false; *x = v->n.i != 0; return true;"
        if t == STR:             # JavaScript's memory is only lent
            return ("if (v->kind != CB_TEXT) return false; cb_buf b = {(char*)malloc(v->len + 1u), v->len, v->len + 1u}; "
                    "if (!b.p) return false; memcpy(b.p, v->data, v->len); *x = cb_text(&b, \"?\"); return true;")
        if isinstance(t, SliceT) and not counted(t.elem):
            et = self.cname(t.elem)
            return (f"if (v->kind != CB_SLICE || v->size != sizeof({et})) return false; cb_obj* m = cb_mem_new(sizeof({et}), v->len, &cb_plain, \"?\"); "
                    f"if (v->len) memcpy(CB_DATA(m), v->data, v->len * sizeof({et})); *x = ({ct}){{({et}*)CB_DATA(m), v->len, m}}; return true;")
        if isinstance(t, OptT) and isinstance(t.elem, (PtrT, FnT)):
            return (f"if (v->kind == CB_VOID || (v->kind == CB_POINTER && !v->data) || (v->kind == CB_FUNCTION && !v->n.u)) {{ *x = NULL; return true; }} "
                    f"return {self.door('in', t.elem)}(v, x);")
        if isinstance(t, PtrT):
            return f"if (v->kind != CB_POINTER || !v->data) return false; *x = ({ct})v->data; return true;"
        if isinstance(t, FnT):
            return f"if (v->kind != CB_FUNCTION || !v->n.u || v->size != {self.fn_id(t)}) return false; *x = ({ct})(uintptr_t)v->n.u; return true;"
        return "(void)v; (void)x; return false;"

    def door_out(self, t, ct):
        if is_int(t):
            return f"*r = (cb_value){{.kind = {'CB_INT' if is_signed(t) else 'CB_UINT'}, .n.{'i' if is_signed(t) else 'u'} = x}};"
        if is_float(t):
            return "*r = (cb_value){.kind = CB_FLOAT, .n.f = (double)x};"
        if t == BOOL:
            return "*r = (cb_value){.kind = CB_BOOL, .n.i = x};"
        if t == STR:
            return "*r = (cb_value){.kind = CB_TEXT, .data = x.ptr, .len = (uint32_t)x.len, .size = 1};"
        if isinstance(t, SliceT):
            return f"*r = (cb_value){{.kind = CB_SLICE, .data = x.ptr, .len = (uint32_t)x.len, .size = sizeof({self.cname(t.elem)})}};"
        if isinstance(t, OptT) and isinstance(t.elem, (PtrT, FnT)):
            return f"{self.door('out', t.elem)}(x, r);"
        if isinstance(t, PtrT):
            return "*r = (cb_value){.kind = CB_POINTER, .data = (const void*)x};"
        if isinstance(t, FnT):
            return f"*r = (cb_value){{.kind = CB_FUNCTION, .n.u = (uintptr_t)x, .size = {self.fn_id(t)}}};"
        return f"cb_buf b = {{0}}, *to = cb_to; cb_to = &b; {self.printer(t)}(x); cb_to = to; cb_show(r, &b);"

    def fn_id(self, t):
        if t not in self.fn_ids:
            self.fn_ids[t] = len(self.fn_ids) + 1
        return self.fn_ids[t]

    # ---- JavaScript calls C♭ ----
    def caller(self, name, shown, target, params, ret):
        """A C function that calls `target` with the values at `a`. params: [(name, type)]. In `shown` they are counted if they have no name."""
        n = len(params)
        body = []
        count = c_string(f"`{shown}` takes {n} argument(s), and was given ".encode())
        body.append(f'if (n != {n}) {{ cb_say_begin(); cb_ws({count}); cb_p_i32(n); cb_say_end(); return CB_MISUSE; }}')
        after = []
        for i, (pn, t) in enumerate(params):
            what = c_string(f"argument {f'`{pn}`' if pn else i + 1} of `{shown}` is ".encode())
            body.append(f"{self.cname(t)} p{i};")
            body.append(f"if (!{self.door('in', t)}(&a[{i}], &p{i})) {{ cb_say_begin(); cb_ws({what}); {self.wrong(f'&a[{i}]', t)} cb_say_end(); return CB_MISUSE; }}")
            if isinstance(t, SliceT) and not t.ro and not counted(t.elem):         # JavaScript's array gets what C♭ has done to it
                body.append(f"CB_INC(p{i}.own->count);")
                after.append(f"if (p{i}.len) memcpy((void*)a[{i}].data, p{i}.ptr, p{i}.len * sizeof(*p{i}.ptr)); cb_drop(p{i}.own);")
        call = f"{target}({', '.join(f'p{i}' for i in range(n))})"
        if ret == VOID:
            body += [call + ';', *after, "*r = (cb_value){0};", "return CB_OK;"]
        else:
            ct = self.cname(ret)
            body += [f"{ct} v = {call};", *after]
            if counted(ret):                             # until the next call: JavaScript has read it by then
                body += [f"static {ct} last; static bool any;", f"if (any) {{ {ct} old = last; any = false; {self.drop(ret, 'old')}; }}", "last = v; any = true;"]
            if isinstance(ret, ResT):
                body.append(f"if (!v.ok) {{ cb_say_begin(); {self.printer(ret.err)}(v.err); cb_say_end(); return CB_ERROR; }}")
                body.append("*r = (cb_value){0};" if ret.val == VOID else f"{self.door('out', ret.val)}(v.val, r);")
            else:
                body.append(f"{self.door('out', ret)}(v, r);")
            body.append("return CB_OK;")
        head = f"static int32_t {name}(const cb_value* a, int32_t n, cb_value* r)"
        self.protos.append(head + ';')
        self.defs.append(f"{head}\n{{\n    " + '\n    '.join(body) + "\n}")

    def main_wrapper(self, main):
        cases, names = [], []
        for k, f in enumerate(self.public):
            name = self.unique(f"cb_call_{f.name}")
            names.append(name)
            if f is main and f.rparams:                  # `args` is empty
                self.protos.append(f"static {self.cname(f.rret)} cb_main_args(void);")
                self.defs.append(f"static {self.cname(f.rret)} cb_main_args(void) {{ {self.cname(f.rparams[0][1])} none = {{0}}; return {self.decl_names[f]}(none); }}")
                self.caller(name, f.name, 'cb_main_args', [], f.rret)
            else:
                self.caller(name, f.name, self.decl_names[f], f.rparams, f.rret)
            cases.append(f"    case {k}: return {name}(a, n, r);")
        done, fns = 0, []
        while done < len(self.fn_ids):                   # writing one can ask for others
            t, k = list(self.fn_ids.items())[done]
            done += 1
            self.protos.append(f"static {self.cname(t)} cb_fn_{k};")
            self.caller(f"cb_call_fn_{k}", tstr(t), f"cb_fn_{k}", [(None, p) for p in t.params], t.ret)
            fns.append(f"    case {k}: {{ {self.cname(t)} old = cb_fn_{k}; cb_fn_{k} = ({self.cname(t)})(uintptr_t)f->n.u; "
                       f"int32_t s = cb_call_fn_{k}(a, n, r); cb_fn_{k} = old; return s; }}")
        init = ["    setvbuf(stdout, NULL, _IONBF, 0);        /* what C prints comes out in turn with what C♭ does */"]
        init += ["    cb_stack_init();"] if self.stack_checks else []
        ends = [f"    {{ {self.cname(d.rty)} v = {self.decl_names[d]}; memset(&{self.decl_names[d]}, 0, sizeof v); {self.drop(d.rty, 'v')}; }}"
                for d in reversed(self.program.setup) if d.kind == 'Global' and not d.const and counted(d.rty)]
        exports = ['CB_EXPORT("cb_init") void cb_init(void)', "{", *init, "}",
                   '/* the globals let go, when a program is over; a page never does this */', 'CB_EXPORT("cb_globals_end") void cb_globals_end(void)', "{", *ends, "}",
                   'CB_EXPORT("cb_call") int32_t cb_call(int32_t id, const cb_value* a, int32_t n, cb_value* r)', "{", "    switch (id) {", *cases,
                   "    }", "    return CB_MISUSE;", "}",
                   'CB_EXPORT("cb_call_function") int32_t cb_call_function(const cb_value* f, const cb_value* a, int32_t n, cb_value* r)', "{",
                   "    (void)a; (void)n; (void)r;", "    switch (f->kind == CB_FUNCTION && f->n.u ? f->size : 0) {", *fns, "    }",
                   '    cb_say_begin(); cb_ws("this value is not a function"); cb_say_end();', "    return CB_MISUSE;", "}"]
        return '\n\n'.join([DOORS, '\n'.join(self.protos), '\n\n'.join(self.defs), '\n'.join(exports)])


def signature(f):
    return {'name': f.name, 'params': [tstr(t) for _, t in f.rparams], 'result': tstr(f.rret.val if isinstance(f.rret, ResT) else f.rret)}


def write_web(program, entry):
    """(the C code, what the JavaScript has to know)"""
    w = WebWriter(program, entry)
    csrc = w.write()
    return csrc, {'name': entry.name, 'public': [{**signature(f), 'pub': f.pub} for f in w.public], 'needs': [{**signature(d), 'module': d.mod.name} for d in w.js]}


def find_zig():
    try:
        import ziglang
        return os.path.join(os.path.dirname(ziglang.__file__), 'zig.exe' if os.name == 'nt' else 'zig')
    except ImportError:
        return shutil.which('zig')


def build_wasm(csrc):
    """(the WebAssembly, None), or (None, what is wrong)"""
    zig = find_zig()
    if not zig:
        return None, "this needs zig, to make WebAssembly\n  note: pip install ziglang"
    with tempfile.TemporaryDirectory() as d:
        src, out = os.path.join(d, 'out.c'), os.path.join(d, 'out.wasm')
        with open(src, 'w', encoding='utf-8') as f:
            f.write(csrc)
        flags = [x for x in SEMANTIC_FLAGS] + ['-O2', '-s', '-w', '-fbracket-depth=1000000', '-target', 'wasm32-wasi', '-mexec-model=reactor',
                                               '-Wl,-z,stack-size=1048576', '-Wl,--max-memory=2147483648', '-Wl,--export=malloc', '-Wl,--export=free',
                                               '-Wl,--export=__stack_pointer']
        p = subprocess.run([zig, 'cc', *flags, src, '-o', out], capture_output=True, encoding='utf-8', errors='replace')
        missing = re.search(r"fatal error: '?([^':]+)'? file not found", p.stderr)
        if missing:
            return None, f"a web page has no C header `{missing.group(1)}`, which an `extern` names"
        if p.returncode != 0:
            return None, "internal error: zig rejected the generated code\n" + p.stderr
        with open(out, 'rb') as f:
            return f.read(), None


def make_js(wasm, about):
    js = glue('compiled.src.js')
    for mark, text in (('@WASM@', base64.b64encode(wasm).decode()), ('@ABOUT@', json.dumps(about, ensure_ascii=False))):
        assert js.count(mark) == 1, mark
        js = js.replace(mark, text)
    return MARK + js
