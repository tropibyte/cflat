/* Tests of cflat.h, from C. Exits 0 if everything holds. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cflat.h"

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("host.c:%d: %s\n    message: %s\n", __LINE__, #cond, cflat_message(cf)); } } while (0)
#define SAYS(text) (strstr(cflat_message(cf), text) != NULL)

static char out[4096];
static size_t out_len;
static void collect(void* user, const char* bytes, size_t len)
{
    (void)user;
    if (out_len + len < sizeof out) { memcpy(out + out_len, bytes, len); out_len += len; out[out_len] = 0; }
}

static int is_text(cflat_value v, const char* s) { return v.len == strlen(s) && (!v.len || memcmp(v.data, s, v.len) == 0); }

/* ---- what the host offers ---- */
static char where[64];
static const char* go_to(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)r;
    if (n != 1 || a[0].kind != CFLAT_TEXT || a[0].len >= sizeof where) return "bad card name";
    if (a[0].len == 0) return "there is no card without a name";
    memcpy(where, a[0].data, a[0].len);
    where[a[0].len] = 0;
    return NULL;
}
static const char* field(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)a; (void)n;
    *r = cflat_text((const char*)user);
    return NULL;
}
static const char* twice(void* user, const cflat_value* a, int n, cflat_value* r)       /* calls back into the script */
{
    cflat* cf = user;
    cflat_value x;
    (void)n;
    if (cflat_call(cf, "add_one", a, 1, &x) != CFLAT_OK) return "add_one failed";
    if (cflat_call(cf, "add_one", &x, 1, r) != CFLAT_OK) return "add_one failed";
    return NULL;
}
static const char* again(void* user, const cflat_value* a, int n, cflat_value* r)
{
    cflat_status s = cflat_call(user, "ping", a, n, r);
    return s == CFLAT_OK ? NULL : "too deep";
}
static const char* wrong(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)a; (void)n;
    *r = cflat_int(300);
    return NULL;
}
static const char* handle(void* user, const cflat_value* a, int n, cflat_value* r)
{
    if (n == 0) { *r = cflat_pointer(user); return NULL; }
    if (a[0].data != user || a[0].len != 0) return "that is not my handle";
    *r = cflat_bool(1);
    return NULL;
}
/* A host that keeps what a script gives it, and hands it back later. */
static void* stored;
static const char* store(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user;
    if (n == 1) stored = a[0].data;
    else *r = cflat_pointer(stored);
    return NULL;
}
static const char* magnitude(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)n;
    *r = cflat_int(a[0].n.i < 0 ? -a[0].n.i : a[0].n.i);
    return NULL;
}
static const char* reload(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)a; (void)n; (void)r;
    return cflat_load(user, "x", "fn f() { }") == CFLAT_MISUSE ? NULL : "could replace a running script";
}

static cflat_value held;
static const char* hold(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)n;
    held = a[0];
    *r = a[0];
    return NULL;
}

static const char* nothing(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)a; (void)n;
    *r = cflat_pointer(NULL);
    return NULL;
}

static const char* const SCRIPT =
    "import card;\n"
    "struct Pt { x: i32, y: i32 }\n"
    "enum E { Small(by: i32), Bad }\n"
    "var clicks = 0;\n"
    "var kept: str = \"\";\n"
    "extern fn twice(x: i32) -> i32; extern fn again(x: i32) -> i32; extern fn wrong() -> u8;\n"
    "extern fn handle() -> rawptr; extern fn is_handle(p: rawptr) -> bool; extern fn reload();\n"
    "fn on_click() { clicks += 1; println(\"click {}\", clicks); card.go_to(\"Home\"); }\n"
    "fn add(a: i32, b: u8) -> i32 { return a + b; }\n"
    "fn half(x: f32) -> f32 { return x / 2.0; }\n"
    "fn not(b: bool) -> bool { return !b; }\n"
    "fn greet(name: str) -> str { print(\"hi {}\", name); return name[1..]; }\n"
    "fn sum(xs: []i16) -> i64 { var n: i64 = 0; for i, x in xs { n += x; xs[i] = 0; } return n; }\n"
    "fn need(n: i32) -> i32 ! E { if n < 0 { return err E.Small(-n); } return -n; }\n"
    "fn check() -> !E { return err E.Bad; }\n"
    "fn point() -> Pt { return Pt{ x: 1, y: -2 }; }\n"
    "fn Pt.sum(self) -> i32 { return self.x + self.y; }\n"
    "fn boom(i: usize) -> i32 { let xs = [1, 2, 3]; return xs[i]; }\n"
    "fn spin() { loop { } }\n"
    "fn deep(n: i64) -> i64 { return deep(n + 1) + 1; }\n"
    "fn add_one(x: i32) -> i32 { return x + 1; }\n"
    "fn use_twice(x: i32) -> i32 { let before = x * 10; return before + twice(x); }\n"
    "fn ping(x: i32) -> i32 { return again(x + 1); }\n"
    "fn use_wrong() -> u8 { return wrong(); }\n"
    "fn nowhere() { card.go_to(\"\"); }\n"
    "fn read_field() -> usize { kept = card.text(); return kept.len; }\n"
    "fn read_kept() -> u8 { return kept[0]; }\n"
    "fn handles() -> bool { return is_handle(handle()); }\n"
    "fn follow() -> u8 { return *reinterpret(*u8, handle()); }\n"
    "fn do_reload() { reload(); }\n"
    "extern fn hold(f: fn(i32) -> i32) -> fn(i32) -> i32; extern fn abs(n: i32) -> i32; fn neg(n: i32) -> i32 { return -n; }\n"
    "fn give() -> bool { let f = hold(neg); return f == neg && f(3) == -3; } fn give_abs() -> i32 { return hold(abs)(-4); }\n"
    "extern fn maybe(f: ?fn(i32) -> i32, p: ?rawptr) -> ?fn(i32) -> i32; extern fn nothing() -> rawptr;\n"
    "fn give_none() -> bool { return maybe(nullptr, nullptr) == nullptr; } fn give_some() -> i32 { let f = maybe(neg, handle()); if f != nullptr { return f(4); } return 0; }\n"
    "fn get_nothing() { nothing(); } fn opt(f: ?fn(i32) -> i32, p: ?rawptr) -> i32 { if f == nullptr { return 0; } if p == nullptr { return 1; } return f(2); }\n"
    " fn use(f: fn(i32) -> i32, n: i32) -> i32 { return f(n); } fn other() { } fn get_other() -> fn() { return other; }\n"
    "fn forge(n: usize) -> i32 { var f = neg; *reinterpret(*usize, &f) = n; return f(5); }\n"
    "var slice: []u8 = zero; fn keep_slice(s: []u8) { slice = s; } fn read_slice() -> u8 { return slice[0]; }\n"
    "struct Tree { kids: []Tree } fn knot() { let t = alloc(Tree, 1); t[0].kids = t; println(\"{}\", t[0]); }\n"
    "pub fn shown(a: []u8, b: long) -> bool ! E { return true; } pub fn quiet() { }\n";

static void language(cflat* cf)
{
    cflat_value a[2], r;
    int16_t nums[3] = {1000, -1, 5};
    CHECK(cflat_load(cf, "button", SCRIPT) == CFLAT_OK);
    CHECK(cflat_has(cf, "on_click") && cflat_has(cf, "Pt.sum") && !cflat_has(cf, "on_key") && !cflat_has(cf, "Pt") && !cflat_has(cf, "clicks"));
    CHECK(cflat_call(cf, "on_click", NULL, 0, NULL) == CFLAT_OK);
    CHECK(cflat_call(cf, "on_click", NULL, 0, &r) == CFLAT_OK && r.kind == CFLAT_VOID);
    CHECK(strcmp(out, "click 1\nclick 2\n") == 0 && strcmp(where, "Home") == 0);

    a[0] = cflat_int(-5); a[1] = cflat_uint(255);
    CHECK(cflat_call(cf, "add", a, 2, &r) == CFLAT_OK && r.kind == CFLAT_INT && r.n.i == 250);
    a[1] = cflat_int(256);
    CHECK(cflat_call(cf, "add", a, 2, &r) == CFLAT_MISUSE && SAYS("argument `b` of `add` is 256, which does not fit in u8") && r.kind == CFLAT_VOID);
    a[1] = cflat_text("x");
    CHECK(cflat_call(cf, "add", a, 2, &r) == CFLAT_MISUSE && SAYS("is text, not a u8"));
    CHECK(cflat_call(cf, "add", a, 1, &r) == CFLAT_MISUSE && SAYS("takes 2 argument(s), and was given 1"));
    CHECK(cflat_call(cf, "nope", NULL, 0, NULL) == CFLAT_MISUSE && SAYS("no function `nope`"));
    a[0] = cflat_float(3);
    CHECK(cflat_call(cf, "half", a, 1, &r) == CFLAT_OK && r.kind == CFLAT_FLOAT && r.n.f == 1.5);
    a[0] = cflat_bool(7);
    CHECK(cflat_call(cf, "not", a, 1, &r) == CFLAT_OK && r.kind == CFLAT_BOOL && r.n.i == 0);
    a[0] = cflat_text("h\xc3\xa9llo");
    out_len = 0;
    CHECK(cflat_call(cf, "greet", a, 1, &r) == CFLAT_OK && is_text(r, "\xc3\xa9llo") && strcmp(out, "hi h\xc3\xa9llo") == 0);
    a[0] = cflat_slice(nums, 3, 2);
    CHECK(cflat_call(cf, "sum", a, 1, &r) == CFLAT_OK && r.n.i == 1004 && nums[0] == 0 && nums[2] == 0);
    a[0] = cflat_slice(nums, 3, 4);
    CHECK(cflat_call(cf, "sum", a, 1, &r) == CFLAT_MISUSE);
    a[0] = cflat_slice(NULL, 0, 2);
    CHECK(cflat_call(cf, "sum", a, 1, &r) == CFLAT_OK && r.n.i == 0);

    a[0] = cflat_int(5);
    CHECK(cflat_call(cf, "need", a, 1, &r) == CFLAT_OK && r.kind == CFLAT_INT && r.n.i == -5);
    a[0] = cflat_int(-5);
    CHECK(cflat_call(cf, "need", a, 1, &r) == CFLAT_ERROR && strcmp(cflat_message(cf), "E.Small(5)") == 0);
    CHECK(cflat_call(cf, "check", NULL, 0, &r) == CFLAT_ERROR && SAYS("E.Bad"));
    CHECK(cflat_call(cf, "point", NULL, 0, &r) == CFLAT_OK && r.kind == CFLAT_OTHER && is_text(r, "Pt{x: 1, y: -2}"));
    CHECK(cflat_call(cf, "Pt.sum", a, 1, &r) == CFLAT_MISUSE);
}

static void trouble(cflat* cf)
{
    cflat_value a[1], r;
    char bytes[1] = {'a'};
    cflat_value two[2];
    cflat_status s;
    int i;
    a[0] = cflat_uint(7);
    CHECK(cflat_call(cf, "boom", a, 1, &r) == CFLAT_PANIC && strcmp(cflat_message(cf), "panic at button.cb:18: index 7 is out of bounds for length 3") == 0);
    a[0] = cflat_uint(2);
    CHECK(cflat_call(cf, "boom", a, 1, &r) == CFLAT_OK && r.n.i == 3);          /* a panic does not end the script */
    a[0] = cflat_int(0);
    for (i = 0; i < 3; i++) CHECK(cflat_call(cf, "deep", a, 1, &r) == CFLAT_PANIC && SAYS("button.cb:20: stack overflow"));
    cflat_set_limit(cf, 100000);
    CHECK(cflat_call(cf, "spin", NULL, 0, &r) == CFLAT_PANIC && SAYS("more than 100000 times"));
    a[0] = cflat_int(4);
    CHECK(cflat_call(cf, "use_twice", a, 1, &r) == CFLAT_OK && r.n.i == 46);
    CHECK(cflat_call(cf, "ping", a, 1, &r) == CFLAT_PANIC && SAYS("too deep"));
    CHECK(cflat_call(cf, "use_wrong", NULL, 0, &r) == CFLAT_PANIC && SAYS("the host's `wrong` returned 300, which does not fit in u8"));
    CHECK(cflat_call(cf, "nowhere", NULL, 0, &r) == CFLAT_PANIC && SAYS("there is no card without a name"));
    CHECK(cflat_call(cf, "read_field", NULL, 0, &r) == CFLAT_OK && r.n.u == 9);
    for (i = 0; i < 2000; i++) {                                                 /* a text the script keeps stays */
        CHECK(cflat_call(cf, "read_kept", NULL, 0, &r) == CFLAT_OK && r.n.u == 'n');
        a[0] = cflat_text("some other text");
        CHECK(cflat_call(cf, "greet", a, 1, &r) == CFLAT_OK);
    }
    a[0] = cflat_slice(bytes, 1, 1);
    CHECK(cflat_call(cf, "keep_slice", a, 1, &r) == CFLAT_OK);                   /* a slice of the host's doesn't */
    CHECK(cflat_call(cf, "read_slice", NULL, 0, &r) == CFLAT_PANIC && SAYS("memory that is gone"));
    CHECK(cflat_call(cf, "knot", NULL, 0, &r) == CFLAT_PANIC && SAYS("nested too deeply to print"));
    CHECK(strcmp(cflat_functions(cf, NULL), "fn shown(a: []u8, b: i64) -> bool ! E\nfn quiet()\n") == 0);
    CHECK(strcmp(cflat_functions(cf, "card"), "") == 0);
    CHECK(cflat_call(cf, "handles", NULL, 0, &r) == CFLAT_OK && r.n.i == 1);
    CHECK(cflat_call(cf, "follow", NULL, 0, &r) == CFLAT_PANIC && SAYS("does not belong to the program"));
    CHECK(cflat_call(cf, "do_reload", NULL, 0, &r) == CFLAT_OK);
    CHECK(cflat_call(cf, "give", NULL, 0, &r) == CFLAT_OK && r.n.i == 1 && held.kind == CFLAT_FUNCTION);
    a[0] = cflat_int(8);
    CHECK(cflat_call_function(cf, held, a, 1, &r) == CFLAT_OK && r.n.i == -8);
    a[0] = cflat_int(INT32_MIN);
    CHECK(cflat_call_function(cf, held, a, 1, &r) == CFLAT_PANIC && SAYS("does not fit in i32"));
    CHECK(cflat_call_function(cf, held, a, 0, &r) == CFLAT_MISUSE && SAYS("`neg` takes 1 argument(s)"));
    two[0] = held; two[1] = cflat_int(6);
    CHECK(cflat_call(cf, "use", two, 2, &r) == CFLAT_OK && r.n.i == -6);
    CHECK(cflat_call(cf, "give_abs", NULL, 0, &r) == CFLAT_OK && r.n.i == 4);        /* a function of the host's, as a value */
    a[0] = cflat_int(-9);
    CHECK(cflat_call_function(cf, held, a, 1, &r) == CFLAT_OK && r.n.i == 9);
    CHECK(cflat_call(cf, "get_other", NULL, 0, &two[0]) == CFLAT_OK && two[0].kind == CFLAT_FUNCTION);
    CHECK(cflat_call(cf, "use", two, 2, &r) == CFLAT_MISUSE && SAYS("is a fn(), not a fn(i32) -> i32"));
    CHECK(cflat_call(cf, "give_some", NULL, 0, &r) == CFLAT_OK && r.n.i == -4);
    two[0] = held; two[1] = cflat_pointer(NULL);
    CHECK(cflat_call(cf, "opt", two, 2, &r) == CFLAT_OK && r.n.i == 1);               /* NULL for a ?rawptr */
    two[1] = cflat_pointer(where);
    CHECK(cflat_call(cf, "opt", two, 2, &r) == CFLAT_OK && r.n.i == -2);
    two[0].kind = CFLAT_VOID;                                                         /* nothing at all is nullptr too */
    CHECK(cflat_call(cf, "opt", two, 2, &r) == CFLAT_OK && r.n.i == 0);
    CHECK(cflat_call(cf, "give_none", NULL, 0, &r) == CFLAT_OK && r.n.i == 1 && held.n.u == 0 && cflat_call_function(cf, held, a, 1, &r) == CFLAT_MISUSE);
    two[0] = held; two[1] = cflat_int(1);
    CHECK(cflat_call(cf, "use", two, 2, &r) == CFLAT_MISUSE && SAYS("no function, which a fn(i32) -> i32 can't be"));
    CHECK(cflat_call(cf, "get_nothing", NULL, 0, &r) == CFLAT_PANIC && SAYS("the host's `nothing` returned a null pointer, which a rawptr can't be: ?rawptr can"));
    for (i = 0; i < 300; i++) {                                                  /* a made-up function value is harmless */
        a[0] = cflat_uint(i < 200 ? (uint64_t)i : (uint64_t)1 << (i % 64));
        s = cflat_call(cf, "forge", a, 1, &r);
        CHECK(s == CFLAT_PANIC || s == CFLAT_OK);                                /* OK if it is a function of that type */
    }
    CHECK(cflat_call(cf, "give", NULL, 0, &r) == CFLAT_OK);
    cflat_stop(cf);
    cflat_set_limit(cf, 0);
    CHECK(cflat_call(cf, "spin", NULL, 0, &r) == CFLAT_PANIC && SAYS("was stopped"));
}

static void loading(cflat* cf)
{
    const char* argv[] = {"prog", "one", ""};
    int code = -1;
    cflat_value r;
    CHECK(cflat_load(cf, "bad", "fn f() {\n    let x: u8 = 300;\n}") == CFLAT_COMPILE_ERROR
          && SAYS("bad.cb:2:17: error: integer literal 300 doesn't fit in u8") && SAYS("    2 |     let x: u8 = 300;"));
    CHECK(cflat_call(cf, "on_click", NULL, 0, NULL) == CFLAT_OK);                /* the script before it is still there */
    CHECK(cflat_load(cf, "c", "extern fn system(s: *u8) -> i32;\nfn f() { system(c\"true\"); }") == CFLAT_COMPILE_ERROR
          && SAYS("c.cb:2:16: error: nothing here provides the function `system`"));
    CHECK(cflat_load(cf, "d", "import missing_module;") == CFLAT_COMPILE_ERROR && SAYS("cannot open"));
    CHECK(cflat_load(cf, "e", "fn f() { let x = 1 \xff; }") == CFLAT_COMPILE_ERROR && SAYS("UTF-8"));
    CHECK(cflat_load(cf, "not a name", "fn f() { }") == CFLAT_COMPILE_ERROR);
    CHECK(cflat_load(cf, "m", "enum E { No(n: usize) }\nfn main(args: []str) -> i32 ! E { if args[1] != \"one\" { return err E.No(args.len); } return args.len as i32; }") == CFLAT_OK);
    CHECK(cflat_main(cf, 3, argv, &code) == CFLAT_OK && code == 3);
    CHECK(cflat_call_function(cf, held, NULL, 0, &r) == CFLAT_MISUSE && SAYS("a function of another script"));
    argv[1] = "two";
    CHECK(cflat_main(cf, 2, argv, &code) == CFLAT_ERROR && code == 1 && SAYS("E.No(2)"));
    CHECK(cflat_load(cf, "n", "fn main(x: i32) { }") == CFLAT_OK && cflat_main(cf, 0, argv, NULL) == CFLAT_MISUSE);
    CHECK(cflat_load(cf, "o", "extern fn sqrt(x: f64) -> f64; extern fn strlen(s: *u8) -> usize; extern fn puts(s: *u8) -> i32;\n"
                              "fn f() -> f64 { puts(c\"p\"); return sqrt(strlen(c\"1234567890123456\") as f64); }") == CFLAT_COMPILE_ERROR);
    cflat_provide_c_library(cf);
    out_len = 0;
    CHECK(cflat_load(cf, "o", "extern fn sqrt(x: f64) -> f64; extern fn strlen(s: *u8) -> usize; extern fn puts(s: *u8) -> i32;\n"
                              "fn f() -> f64 { puts(c\"p\"); return sqrt(strlen(c\"1234567890123456\") as f64); }") == CFLAT_OK
          && cflat_call(cf, "f", NULL, 0, &r) == CFLAT_OK && r.n.f == 4 && strcmp(out, "p\n") == 0);
}

/* A script that makes up pointers and lengths can fail, but it can't reach anything. `reinterpret` refuses slices and objects, so these
   are reached by their addresses: each lies right after a number whose address the script can have. */
static const char* const HOSTILE =
    "extern fn strlen(s: *u8) -> usize;\n"
    "fn good() -> usize { let s = unmanaged alloc(u8, 16); return reinterpret(usize, s.ptr); }\n"
    "struct FO { w: [3]usize, s: []?Obj } struct FB { w: [3]usize, s: []u8 } struct FW { w: [3]usize, s: [][9]u32 } struct FT { w: [3]usize, s: str } struct FR { w: usize, o: ?Obj }\n"
    "fn after(w: *[3]usize) -> *[3]usize { return reinterpret(*[3]usize, reinterpret(usize, w) + 24); }\n"
    "var kept: []?Obj = zero; class Obj { public: n: i32 = 5, ~Obj() { self.n = 0; } }\n"
    "fn counted() -> usize { kept = alloc(?Obj, 2); kept[0] = new Obj{}; var f = FO{w: zero, s: kept}; return after(&f.w)[0]; }\n"
    "fn object() -> usize { kept = alloc(?Obj, 2); kept[0] = new Obj{}; var f = FR{w: 0, o: kept[0]}; return *reinterpret(*usize, reinterpret(usize, &f.w) + 8); }\n"
    "fn forged(p: usize, n: usize, own: usize) -> []?Obj { var f: FO = zero; let w = after(&f.w); w[0] = p; w[1] = n; w[2] = own; return f.s; }\n"
    "fn forged_text(p: usize, n: usize, own: usize) -> str { var f: FT = zero; let w = after(&f.w); w[0] = p; w[1] = n; w[2] = own; return f.s; }\n"
    "fn forged_at(p: usize, n: usize, own: usize) -> i32 { let o = forged(p, n, own)[0]; if o != nullptr { return o.n; } return 0; }\n"
    "fn forged_set(p: usize, n: usize, own: usize) { forged(p, n, own)[0] = new Obj{}; }\n"
    "fn forged_show(p: usize, n: usize, own: usize) { if n < 100000 { print(\"{}\", forged(p, n, own)); } }\n"
    "fn forged_drop(p: usize, n: usize, own: usize) { free(forged(p, n, own)); }\n"
    "fn gone() -> usize { let s = alloc(u8, 16); free(s); return reinterpret(usize, s.ptr); }\n"
    "fn local() -> usize { var x: i64 = 1; return reinterpret(usize, &x); }\n"
    "fn literal() -> usize { return reinterpret(usize, c\"text\"); }\n"
    "fn peek(p: usize) -> u64 { return *reinterpret(*u64, p); }\n"
    "fn poke(p: usize) { *reinterpret(*u64, p) = 0x4141414141414141; }\n"
    "fn big(p: usize) -> [40]u64 { return *reinterpret(*[40]u64, p); }\n"
    "fn len(p: usize) -> usize { return strlen(reinterpret(*u8, p)); }\n"
    "fn redeem(p: usize) -> i32 { let o = reinterpret(rawptr, p) as ?Obj; if o != nullptr { return o.n; } return 0; }\n"
    "fn drop_raw(p: usize) { free(reinterpret(rawptr, p)); }\n"
    "fn let_go(p: usize) { unpin(reinterpret(rawptr, p)); }\n"
    "fn slice(p: usize, n: usize) -> []u8 { var f: FB = zero; let w = after(&f.w); w[0] = p; w[1] = n; return f.s; }\n"
    "fn wide(p: usize, n: usize) -> [][9]u32 { var f: FW = zero; let w = after(&f.w); w[0] = p; w[1] = n; return f.s; }\n"
    "fn text(p: usize, n: usize) -> str { return forged_text(p, n, 0); }\n"
    "fn at(p: usize, n: usize) -> u8 { return slice(p, n)[n - 1]; }\n"
    "fn at_wide(p: usize, n: usize) -> u32 { return wide(p, n)[n - 1][8]; }\n"
    "fn set_wide(p: usize, n: usize) { wide(p, n)[n - 1][8] = 7; }\n"
    "fn show(p: usize, n: usize) { if n < 100000 || n > 1000000000 { print(\"{}\", slice(p, n)); print(\"{}\", wide(p, n)); } }\n"
    "fn show_text(p: usize, n: usize) { if n < 100000 || n > 1000000000 { print(\"{}\", text(p, n)); } }\n"
    "fn same(p: usize, n: usize) -> bool { return text(p, n) == text(p + 1, n); }\n"
    "fn drop(p: usize, n: usize) { free(slice(p, n)); }\n"
    "fn tag(p: usize, n: usize) { enum_at(reinterpret(*E, p)); }\n"
    "enum E { A(x: u64), B }\n"
    "fn enum_at(p: *E) { print(\"{}\", *p); match *p { A(x) => print(\"{}\", x); B => {} } }\n";

static void tickets(cflat* cf)
{
    cflat_value r;
    cflat_provide(cf, "store", store, NULL);
    cflat_provide(cf, "fetch", store, NULL);
    CHECK(cflat_load(cf, "tickets", "extern fn store(p: rawptr); extern fn fetch() -> ?rawptr;\n"
        "class Job { public: n: i32, ~Job() { gone += 1; } } class Other { }\n"
        "var gone: i32 = 0; var kept: ?Job = nullptr;\n"
        "fn lend() { let j = new Job{n: 5}; kept = j; store(j as rawptr); } fn lend_const() { let j = kept; if j != nullptr { store((j as const Job) as rawptr); } }\n"
        "fn give() { store(pin(new Job{n: 6})); } fn forget() { kept = nullptr; } fn take() { let t = fetch(); unpin(t); }\n"
        "fn look() -> i32 { if fetch() as ?Other != nullptr { return -2; } let j = fetch() as ?Job; if j == nullptr { return -1; } return j.n; }\n"
        "fn ended() -> i32 { return gone; }") == CFLAT_OK);
#define LOOK(want) CHECK(cflat_call(cf, "look", NULL, 0, &r) == CFLAT_OK && r.n.i == (want))
    CHECK(cflat_call(cf, "lend", NULL, 0, NULL) == CFLAT_OK && stored);
    LOOK(5);
    CHECK(cflat_call(cf, "lend_const", NULL, 0, NULL) == CFLAT_OK);
    LOOK(-1);                                                                      /* it was `const`, and stays so */
    CHECK(cflat_call(cf, "lend", NULL, 0, NULL) == CFLAT_OK);
    CHECK(cflat_call(cf, "forget", NULL, 0, NULL) == CFLAT_OK);
    LOOK(-1);
    CHECK(cflat_call(cf, "give", NULL, 0, NULL) == CFLAT_OK);
    LOOK(6);
    CHECK(cflat_call(cf, "take", NULL, 0, NULL) == CFLAT_OK);
    LOOK(-1);
    CHECK(cflat_call(cf, "ended", NULL, 0, &r) == CFLAT_OK && r.n.i == 3);
    CHECK(cflat_call(cf, "take", NULL, 0, NULL) == CFLAT_PANIC && SAYS("unpin: this isn't pinned"));
    stored = &r;                                                                   /* anything else that the host has */
    LOOK(-1);
}

static uint64_t rnd(void)
{
    static uint64_t x = 88172645463325252u;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return x;
}

static void hostile(cflat* cf)
{
    static const char* const sources[] = {"good", "gone", "local", "literal"};
    static const char* const one[] = {"peek", "poke", "big", "len", "redeem", "let_go", "drop_raw"};
    static const char* const two[] = {"slice", "wide", "text", "at", "at_wide", "set_wide", "show", "show_text", "same", "drop", "tag"};
    uint64_t seeds[4];
    cflat_value a[2], r;
    int i, ok = 0, stopped = 0, other = 0;
    cflat_status s;
    CHECK(cflat_load(cf, "hostile", HOSTILE) == CFLAT_OK);
    cflat_set_limit(cf, 1000000);
    for (i = 0; i < 300000; i++) {
        uint64_t p, n;
        if (i % 64 == 0) { int k; for (k = 0; k < 4; k++) { CHECK(cflat_call(cf, sources[k], NULL, 0, &r) == CFLAT_OK); seeds[k] = r.n.u; } }
        p = seeds[rnd() % 4];
        switch (rnd() % 9) {
        case 0: p = rnd(); break;
        case 1: p ^= (uint64_t)1 << (rnd() % 64); break;
        case 2: p += rnd() % 64; break;
        case 3: p -= rnd() % 64; break;
        case 4: p = rnd() % 64 ? p + ((rnd() % 8) << 32) : 0; break;
        case 5: p = (p & ~(uint64_t)0xFFFFFFFF) | (rnd() & 0xFFFFFFFF); break;
        case 6: p = ((rnd() & 0xFF) << 56) | ((rnd() % 600) << 32) | (rnd() % 300); break;
        default: break;
        }
        n = rnd() % 3 ? rnd() % 40 : rnd() >> (rnd() % 64);
        a[0] = cflat_uint(p);
        a[1] = cflat_uint(n);
        out_len = 0;
        if (rnd() % 3 == 0) s = cflat_call(cf, one[rnd() % 7], a, 1, &r);
        else s = cflat_call(cf, two[rnd() % 11], a, 2, &r);
        if (s == CFLAT_OK) ok++;
        else if (s == CFLAT_PANIC) stopped++;
        else other++;
        if (s == CFLAT_OK && (r.kind == CFLAT_TEXT || r.kind == CFLAT_SLICE) && r.len) {      /* what it says is there, is */
            volatile char c = ((char*)r.data)[0];
            c = ((char*)r.data)[r.len * r.size - 1];
            (void)c;
        }
    }
    CHECK(other == 0 && ok > 1000 && stopped > 1000);
    ok = stopped = other = 0;
    for (i = 0; i < 300000; i++) {                                               /* the same, with a made up owner of the memory */
        static const char* const from[] = {"good", "gone", "counted", "object"};
        static const char* const three[] = {"forged", "forged_at", "forged_set", "forged_show", "forged_drop", "forged_text"};
        cflat_value b[3];
        int k;
        if (i % 64 == 0) for (k = 0; k < 4; k++) { seeds[k] = 0; if (cflat_call(cf, from[k], NULL, 0, &r) == CFLAT_OK) seeds[k] = r.n.u; }
        if (i % 4096 == 0) CHECK(cflat_load(cf, "hostile", HOSTILE) == CFLAT_OK);
        b[0] = cflat_uint(seeds[rnd() % 4] + (rnd() % 3 ? 0 : rnd() % 32));
        b[1] = cflat_uint(rnd() % 3 ? rnd() % 4 : rnd() >> (rnd() % 64));
        b[2] = cflat_uint(rnd() % 8 ? seeds[rnd() % 4] : rnd() % 2 ? 0 : seeds[rnd() % 4] ^ (uint64_t)1 << (rnd() % 64));
        out_len = 0;
        s = cflat_call(cf, three[rnd() % 6], b, 3, &r);
        if (s == CFLAT_OK) ok++;
        else if (s == CFLAT_PANIC) stopped++;
        else other++;
        if (s == CFLAT_OK && (r.kind == CFLAT_SLICE || r.kind == CFLAT_TEXT) && r.len) {
            volatile char c = ((char*)r.data)[0];
            c = ((char*)r.data)[r.len * r.size - 1];
            (void)c;
        }
    }
    CHECK(other == 0 && ok > 1000 && stopped > 1000);
    CHECK(cflat_load(cf, "hostile", HOSTILE) == CFLAT_OK);
    CHECK(cflat_call(cf, "good", NULL, 0, &r) == CFLAT_OK);
}

/* Objects: what the host gets of them, and how they end. */
static void objects(cflat* cf)
{
    static const char* const src =
        "class Button {\n"
        "    clicks: i32 = 0,\n"
        "public:\n"
        "    label: str,\n"
        "    fn click(self) -> i32 { self.clicks += 1; if self.clicks == 3 { panic(\"broken\"); } return self.clicks; }\n"
        "    ~Button() { println(\"bye {}\", self.label); }\n"
        "}\n"
        "enum Oops { Lost(b: Button) }\n"
        "var kept: ?Button = nullptr;\n"
        "fn make() { kept = new Button{label: \"OK\"}; }\n"
        "fn click() -> i32 { let b = kept; if b != nullptr { return b.click(); } return -1; }\n"
        "fn end() { free(kept); }\n"
        "fn there() -> bool { return kept != nullptr; }\n"
        "fn get() -> ?Button { return kept; }\n"
        "fn fresh() -> Button { return new Button{label: \"fresh\"}; }\n"
        "fn some() -> [2]Button { return [fresh(), fresh()]; }\n"
        "fn fails() -> Button ! Oops { return err Oops.Lost(fresh()); }\n"
        "fn show(b: Button) { println(\"{}\", b); }\n"
        "fn maybe(b: ?Button) -> bool { return b == nullptr; }\n"
        "fn many(n: i32) { for i in 0..n { let b = new Button{label: \"x\"}; free(b); } }\n"
        "fn main() { make(); }\n";
    cflat_value r, v = cflat_int(1), none;
    int i, code;
    memset(&none, 0, sizeof none);
    CHECK(cflat_load(cf, "objects", src) == CFLAT_OK);
    CHECK(cflat_call(cf, "get", NULL, 0, &r) == CFLAT_OK && is_text(r, "nullptr"));
    CHECK(cflat_call(cf, "make", NULL, 0, NULL) == CFLAT_OK);
    CHECK(cflat_call(cf, "click", NULL, 0, &r) == CFLAT_OK && r.n.i == 1);
    CHECK(cflat_call(cf, "get", NULL, 0, &r) == CFLAT_OK && r.kind == CFLAT_OTHER && is_text(r, "Button{clicks: 1, label: \"OK\"}"));
    out_len = 0; out[0] = 0;
    CHECK(cflat_call(cf, "fresh", NULL, 0, &r) == CFLAT_OK && is_text(r, "Button{clicks: 0, label: \"fresh\"}") && !strcmp(out, "bye fresh\n"));
    out_len = 0; out[0] = 0;
    CHECK(cflat_call(cf, "some", NULL, 0, &r) == CFLAT_OK && is_text(r, "[Button, Button]") && !strcmp(out, "bye fresh\nbye fresh\n"));
    out_len = 0; out[0] = 0;
    CHECK(cflat_call(cf, "fails", NULL, 0, &r) == CFLAT_ERROR && SAYS("Oops.Lost(Button)") && !strcmp(out, "bye fresh\n"));
    CHECK(cflat_call(cf, "show", &v, 1, NULL) == CFLAT_MISUSE && SAYS("not a Button"));
    CHECK(cflat_call(cf, "maybe", &none, 1, &r) == CFLAT_OK && r.n.i == 1);
    CHECK(cflat_call(cf, "click", NULL, 0, &r) == CFLAT_OK && r.n.i == 2);
    CHECK(cflat_call(cf, "click", NULL, 0, &r) == CFLAT_PANIC && SAYS("broken"));       /* in one of its own functions */
    CHECK(cflat_call(cf, "there", NULL, 0, &r) == CFLAT_OK && r.n.i == 1);
    out_len = 0; out[0] = 0;
    CHECK(cflat_call(cf, "end", NULL, 0, NULL) == CFLAT_OK && !strcmp(out, "bye OK\n"));  /* and it can still end */
    CHECK(cflat_call(cf, "end", NULL, 0, NULL) == CFLAT_OK && !strcmp(out, "bye OK\n"));
    CHECK(cflat_call(cf, "there", NULL, 0, &r) == CFLAT_OK && r.n.i == 0);
    v = cflat_int(100000);
    CHECK(cflat_call(cf, "many", &v, 1, NULL) == CFLAT_OK);
    for (i = 0; i < 3; i++) {
        out_len = 0; out[0] = 0;
        CHECK(cflat_main(cf, 0, NULL, &code) == CFLAT_OK && code == 0 && !strcmp(out, "bye OK\n"));     /* globals end with main */
    }
}

/* Memory from alloc: a slice that a call returns stays until the next one, and what the host is given is let go. */
static const char* look(void* user, const cflat_value* a, int n, cflat_value* r)
{
    (void)user; (void)n;
    *r = cflat_int(a[0].kind == CFLAT_SLICE && a[0].len ? ((int32_t*)a[0].data)[a[0].len - 1] : -1);
    return NULL;
}
static void memory(cflat* cf)
{
    static const char* const src =
        "extern fn look(xs: []i32) -> i32;\n"
        "class Tag { public: n: i32, ~Tag() { print(\"bye {} \", self.n); } }\n"
        "var kept: []i32 = zero;\n"
        "fn make(n: i32) -> []i32 { let s = alloc(i32, 3); for i in 0..3 { s[i as usize] = n + i; } return s; }\n"
        "fn maybe(n: i32) -> []i32 ! i32 { if n < 0 { return err n; } return make(n)[1..]; }\n"
        "fn give(n: i32) -> []?Tag { let t = alloc(?Tag, 1); t[0] = new Tag{n: n}; return t; }\n"
        "fn ask(n: i32) -> i32 { let f = look; return look(make(n)) + f(make(n * 10)); }\n"
        "fn keep(n: i32) { kept = make(n); }\n"
        "fn get() -> []i32 { return kept; }\n"
        "fn end() { free(kept); }\n"
        "fn big() -> []i32 { return alloc(i32, 1000000); }\n"
        "fn quiet() { }\n";
    cflat_value v = cflat_int(7), r;
    int i;
    cflat_provide(cf, "look", look, NULL);
    cflat_set_limit(cf, 0);
    CHECK(cflat_load(cf, "memory", src) == CFLAT_OK);
    CHECK(cflat_call(cf, "make", &v, 1, &r) == CFLAT_OK && r.kind == CFLAT_SLICE && r.len == 3 && r.size == 4 && ((int32_t*)r.data)[2] == 9);
    CHECK(cflat_call(cf, "maybe", &v, 1, &r) == CFLAT_OK && r.len == 2 && ((int32_t*)r.data)[1] == 9);
    v = cflat_int(-4);
    CHECK(cflat_call(cf, "maybe", &v, 1, &r) == CFLAT_ERROR && SAYS("-4"));
    v = cflat_int(2);
    CHECK(cflat_call(cf, "ask", &v, 1, &r) == CFLAT_OK && r.n.i == 4 + 22);
    out_len = 0; out[0] = 0;
    CHECK(cflat_call(cf, "give", &v, 1, &r) == CFLAT_OK && r.kind == CFLAT_SLICE && !strcmp(out, ""));
    CHECK(cflat_call(cf, "quiet", NULL, 0, NULL) == CFLAT_OK && !strcmp(out, "bye 2 "));
    CHECK(cflat_call(cf, "keep", &v, 1, NULL) == CFLAT_OK);
    for (i = 0; i < 3; i++) CHECK(cflat_call(cf, "get", NULL, 0, &r) == CFLAT_OK && r.len == 3 && ((int32_t*)r.data)[0] == 2);
    CHECK(cflat_call(cf, "end", NULL, 0, NULL) == CFLAT_OK);
    CHECK(cflat_call(cf, "get", NULL, 0, &r) == CFLAT_PANIC && SAYS("memory that was freed"));
    for (i = 0; i < 2000; i++) CHECK(cflat_call(cf, "big", NULL, 0, &r) == CFLAT_OK && r.len == 1000000);       /* 8 GB, if it stayed */
}

int main(void)
{
    cflat* cf = cflat_new();
    cflat_set_output(cf, collect, NULL);
    cflat_add_module(cf, "card", "pub extern fn go_to(name: str); pub extern fn text() -> str;");
    cflat_provide(cf, "card.go_to", go_to, NULL);
    cflat_provide(cf, "card.text", field, "nine char");
    cflat_provide(cf, "twice", twice, cf);
    cflat_provide(cf, "again", again, cf);
    cflat_provide(cf, "wrong", wrong, NULL);
    cflat_provide(cf, "handle", handle, where);
    cflat_provide(cf, "is_handle", handle, where);
    cflat_provide(cf, "reload", reload, cf);
    cflat_provide(cf, "hold", hold, NULL);
    cflat_provide(cf, "abs", magnitude, NULL);
    cflat_provide(cf, "maybe", hold, NULL);
    cflat_provide(cf, "nothing", nothing, NULL);
    CHECK(cflat_call(cf, "f", NULL, 0, NULL) == CFLAT_MISUSE && SAYS("no script is loaded"));
    language(cf);
    trouble(cf);
    loading(cf);
    tickets(cf);
    hostile(cf);
    objects(cf);
    memory(cf);
    cflat_free(cf);
    printf("%d of %d host checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
