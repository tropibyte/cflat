// The checker: from a syntax tree to the typed tree, or a CompileError. The model is cflat/check.py, and the functions
// here have the same names and order.
#include <algorithm>
#include <cmath>
#include <set>

#include "tree.hpp"

namespace cb {
namespace {

const std::set<std::string> BUILTINS = {"print", "println", "panic", "assert", "alloc", "free", "sizeof"};
const std::map<std::string, const char*> C_TYPE_HINTS = {
    {"char", "use u8 for bytes"}, {"short", "use i16"}, {"unsigned", "use u32"}, {"double", "use f64"},
    {"float", "use f32"}, {"size_t", "use usize"}, {"string", "use str"}, {"String", "use str"}, {"boolean", "use bool"}};
const char* const NO_NULL = "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node";
const std::map<std::string, std::string> NAME_HINTS = {
    {"null", NO_NULL},
    {"NULL", NO_NULL},
    {"printf", "use print/println; their format strings are checked at compile time"},
    {"malloc", "use alloc(T, n), which returns a zeroed []T"},
    {"calloc", "use alloc(T, n), which returns a zeroed []T"}};

template <class M> std::string hint(const M& m, const std::string& name)
{
    auto it = m.find(name);
    return it == m.end() ? std::string() : std::string(it->second);
}

std::string strip(const std::string& s)
{
    const char* space = " \t\r\n\f\v\x1c\x1d\x1e\x1f";
    size_t a = s.find_first_not_of(space);
    return a == std::string::npos ? "" : s.substr(a, s.find_last_not_of(space) - a + 1);
}

// Is s valid UTF-8? Optionally copies it to `out`, with U+FFFD for what isn't.
bool utf8(const std::string& s, std::string* out = nullptr)
{
    bool ok = true;
    for (size_t i = 0; i < s.size();) {
        uint8_t c = uint8_t(s[i]);
        size_t n = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        size_t have = n ? 1 : 0;
        uint8_t lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80, hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
        while (have && have < n && i + have < s.size() && uint8_t(s[i + have]) >= lo && uint8_t(s[i + have]) <= hi) {
            have++;
            lo = 0x80, hi = 0xBF;
        }
        if (n && have == n) {
            if (out) out->append(s, i, n);
            i += n;
        } else {
            ok = false;
            if (out) out->append("\xEF\xBF\xBD");
            i += have ? have : 1;
        }
    }
    return ok;
}

BigInt truncate(double v)                  // the whole part of a finite number, exactly
{
    int exp;
    double m = std::frexp(std::trunc(v), &exp);
    BigInt n(int64_t(std::ldexp(m, 53)));
    return exp >= 53 ? n << (exp - 53) : n >> (53 - exp);      // nothing is lost: the fraction is already gone
}

double float_arith(char op, double a, double b, const Type* t)
{
    a = float_const(a, t), b = float_const(b, t);
    if (op == '/' && b == 0) return a == 0 || a != a ? std::nan("") : std::copysign(HUGE_VAL, a) * std::copysign(1.0, b);
    return float_const(op == '+' ? a + b : op == '-' ? a - b : op == '*' ? a * b : a / b, t);
}

BigInt int_arith(const std::string& op, const BigInt& a, const BigInt& b)
{
    switch (op[0]) {
    case '+': return a + b;
    case '-': return a - b;
    case '*': return a * b;
    case '/': return a / b;
    case '%': return a % b;
    case '&': return a & b;
    case '|': return a | b;
    default: return a ^ b;
    }
}

template <class V> bool compare(const std::string& op, const V& a, const V& b)
{
    return op == "==" ? a == b : op == "!=" ? !(a == b) : op == "<" ? a < b : op == "<=" ? a <= b : op == ">" ? a > b : a >= b;
}

// A pointer or function type inside t whose value would be nullptr if t were all zero bits, though it may not be.
const Type* no_zero(const Type* t, std::set<const Type*>& seen)
{
    if (t->is(T::Ptr) || t->is(T::Fn) || t->is_class()) return t;
    if (t->is(T::Array)) return no_zero(t->elem, seen);
    if (t->is(T::Result)) return no_zero(t->err, seen);            // all zero bits are the error
    if (!t->is(T::Named) || !seen.insert(t).second) return nullptr;
    for (auto& f : t->is_struct() ? t->decl->rfields : t->decl->rvariants[0].fields)      // or the first variant
        if (const Type* bad = no_zero(f.ty, seen)) return bad;
    return nullptr;
}

bool mentions_class(const Type* t, std::set<const Type*>& seen)
{
    if (t->is_class()) return true;
    if (!seen.insert(t).second) return false;
    auto any = [&](const std::vector<TypedField>& fs) {
        return std::any_of(fs.begin(), fs.end(), [&](const TypedField& f) { return mentions_class(f.ty, seen); });
    };
    if (t->is(T::Named))
        return any(t->decl->rfields) || std::any_of(t->decl->rvariants.begin(), t->decl->rvariants.end(),
                                                    [&](const TypedVariant& v) { return any(v.fields); });
    return (t->elem && mentions_class(t->elem, seen)) || (t->err && mentions_class(t->err, seen))
        || std::any_of(t->params.begin(), t->params.end(), [&](const Type* q) { return mentions_class(q, seen); });
}

bool is_type(const Decl* d) { return d->kind == Decl::Struct || d->kind == Decl::Enum || d->kind == Decl::Class; }

// Calls f for every syntax node in n.
template <class F> void each_node(const Node* n, const StackGuard& guard, F& f)
{
    for (; n; n = n->c) {                      // c holds the next `else if`, so a long chain needs no C++ stack
        guard.check(n->pos);
        f(n);
        each_node(n->a, guard, f);
        each_node(n->b, guard, f);
        for (auto x : n->list) each_node(x, guard, f);
        for (auto& q : n->params) each_node(q.node, guard, f);
        for (auto& a : n->arms) each_node(a.body, guard, f);
    }
}

// Adds the names of the variables that n assigns.
void assigned(const Node* n, const StackGuard& guard, std::set<std::string>& names)
{
    auto look = [&](const Node* x) { if (x->kind == K::Assign && x->a->kind == K::Name) names.insert(x->a->name); };
    each_node(n, guard, look);
}

struct Checker {
    Program& p;
    Loader& loader;
    const StackGuard& guard;
    std::map<std::string, std::pair<Module*, std::string>> by_name;      // and what identifies its file
    bool const_ctx = false, in_extern = false;
    int in_defer = 0, loops = 0;
    Module* mod = nullptr;
    Decl* cur_fn = nullptr;
    Decl* cur_owner = nullptr;                     // the type that cur_fn belongs to. What is private to either can be used here
    std::vector<std::map<std::string, Local*>> scopes;
    std::set<Local*> known;                        // the locals of a ?*T or ?fn type that are not nullptr here (SPEC N-3)
    std::set<std::string> never_known;             // locals that something else than an assignment here can change
    const Type *VOID, *BOOL, *STR, *I32, *I64, *U8, *U16, *U64, *USIZE, *F32, *F64, *UINT, *UFLOAT, *NULLT;

    Checker(Program& prog, Loader& l, const StackGuard& g) : p(prog), loader(l), guard(g)
    {
        VOID = prim(T::Void), BOOL = prim(T::Bool), STR = prim(T::Str), I32 = prim(T::I32), I64 = prim(T::I64);
        U8 = prim(T::U8), U16 = prim(T::U16), U64 = prim(T::U64), USIZE = prim(T::Usize), F32 = prim(T::F32);
        F64 = prim(T::F64), UINT = prim(T::IntLiteral), UFLOAT = prim(T::FloatLiteral), NULLT = prim(T::NullLiteral);
    }

    const Type* prim(T t) { return p.types.prim(t); }
    [[noreturn]] void err(std::string msg, Pos pos = Pos(), std::string note = "")
    {
        throw CompileError{std::move(msg), pos, std::move(note)};
    }

    // ---- making the tree ----
    Expr* make(X kind, const Type* ty, Pos pos, Expr* a = nullptr, Expr* b = nullptr, Expr* c = nullptr)
    {
        p.exprs.emplace_back();
        Expr* e = &p.exprs.back();
        e->kind = kind;
        e->ty = ty;
        e->pos = pos;
        e->a = a;
        e->b = b;
        e->c = c;
        return e;
    }
    Expr* make_text(X kind, const Type* ty, Pos pos, const std::string& text, Expr* a = nullptr, Expr* b = nullptr)
    {
        Expr* e = make(kind, ty, pos, a, b);
        e->text = text;
        return e;
    }
    Expr* place(Expr* e, bool lv, bool mut) { e->lv = lv; e->mut = mut; return e; }
    static std::shared_ptr<Const> known_as(Const::Kind k)
    {
        auto c = std::make_shared<Const>();
        c->kind = k;
        return c;
    }
    Expr* int_lit(const Type* ty, Pos pos, const BigInt& n)
    {
        Expr* e = make(X::IntLit, ty, pos);
        e->cst = known_as(Const::Int);
        e->cst->i = n;
        return e;
    }
    static std::shared_ptr<Const> known_float(double v)
    {
        auto c = known_as(Const::Float);
        c->f = v;
        return c;
    }
    Expr* float_lit(const Type* ty, Pos pos, double v, const std::string& text)
    {
        Expr* e = make_text(X::FloatLit, ty, pos, text);
        e->cst = known_float(v);
        return e;
    }
    Expr* bool_val(bool b, Pos pos)
    {
        Expr* e = make(X::BoolLit, BOOL, pos);
        e->cst = known_as(Const::Bool);
        e->cst->b = b;
        return e;
    }
    Stmt* make_stmt(S kind, Pos pos, Expr* a = nullptr, Expr* b = nullptr, Stmt* s1 = nullptr, Stmt* s2 = nullptr)
    {
        p.stmts.emplace_back();
        Stmt* s = &p.stmts.back();
        s->kind = kind;
        s->pos = pos;
        s->a = a;
        s->b = b;
        s->s1 = s1;
        s->s2 = s2;
        return s;
    }

    // ---- driver ----
    void run(const std::string& path, const std::string& id, const std::string& text, bool need_main)
    {
        p.entry = load_text(module_name(path, Pos()), path, id, text);
        register_items();
        for (auto& m : p.modules)
            for (auto& it : m->items) if (it->kind == Decl::Fn && it->body) function(it.get());
        if (need_main) check_main(p.entry);
        check_sizes();
    }

    std::string module_name(const std::string& path, Pos from)
    {
        std::string name = base_name(path);
        size_t dot = name.rfind('.');
        if (dot != std::string::npos && dot != 0) name.erase(dot);
        bool ok = !name.empty() && !(name[0] >= '0' && name[0] <= '9');
        for (char c : name)
            ok = ok && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
        if (!ok) err(cat("module file name `", name, "` must be a valid identifier"), from);
        return name;
    }

    Module* import(const std::string& name, const std::string& from, Pos pos)
    {
        std::string path, id, text;
        bool found = loader.read(name, from, path, id, text);
        auto it = by_name.find(name);
        if (it != by_name.end()) {
            if (it->second.second != id) err(cat("two different modules are named `", name, "`"), pos);
            return it->second.first;
        }
        if (!found) err(cat("cannot open `", path, "`"), pos);
        return load_text(name, path, id, text);
    }

    Module* load_text(const std::string& name, const std::string& path, const std::string& id, const std::string& text)
    {
        int file = int(p.sources.size());
        p.sources.push_back(Source{path, {}});
        std::u32string chars = decode_source(text, file);
        p.sources.back().lines = split_lines(chars);
        auto owned = std::make_unique<Module>();
        Module* m = owned.get();
        m->name = name;
        m->path = path;
        guard.check(Pos{file, 1, 1});
        parse(*m, lex(file, chars), guard);
        p.modules.push_back(std::move(owned));
        by_name[name] = {m, id};
        for (auto& it : m->items) {
            if (it->kind != Decl::Import) continue;
            if (m->imports.count(it->name)) err(cat("`", it->name, "` is imported twice"), it->pos);
            m->imports[it->name] = import(it->name, path, it->pos);
        }
        return m;
    }

    void register_items()
    {
        for (auto& m : p.modules)
            for (auto& owned : m->items) {
                Decl* it = owned.get();
                if (it->kind == Decl::Import) continue;
                it->mod = m.get();
                if (it->kind == Decl::Fn && it->has_recv) continue;
                if (BUILTINS.count(it->name)) err(cat("`", it->name, "` is a builtin and can't be redefined"), it->pos);
                if (p.types.prim(it->name) || alias(it->name))
                    err(cat("`", it->name, "` is a builtin type and can't be redefined"), it->pos);
                auto prev = m->scope.find(it->name);
                if (prev != m->scope.end())
                    err(cat("`", it->name, "` is already defined in this module"), it->pos,
                        cat("first defined on line ", prev->second->pos.line));
                if (m->imports.count(it->name))
                    err(cat("`", it->name, "` clashes with the imported module of the same name"), it->pos);
                m->scope[it->name] = it;
            }
        std::vector<Decl*> classes;
        for (auto& m : p.modules) for (auto& it : m->items) if (it->kind == Decl::Class) classes.push_back(it.get());
        parents(classes);
        for (auto& m : p.modules) {
            mod = m.get();
            for (auto& it : m->items) {
                if (it->kind == Decl::Struct || it->kind == Decl::Class) {
                    it->rfields = typed_fields(it->params);
                    it->trusted = friends(it->friends);
                    for (auto& i : it->info) {
                        i.trusted = friends(i.may);
                        i.owner = it.get();
                    }
                } else if (it->kind == Decl::Enum) {
                    std::set<std::string> seen;
                    it->unit_only = true;
                    for (auto& v : it->variants) {
                        if (!seen.insert(v.name).second) err(cat("variant `", v.name, "` appears twice"), v.pos);
                        it->rvariants.push_back(TypedVariant{v.name, typed_fields(v.fields)});
                        if (!v.fields.empty()) it->unit_only = false;
                    }
                }
            }
        }
        std::stable_sort(classes.begin(), classes.end(), [](const Decl* a, const Decl* b) { return a->line.size() < b->line.size(); });
        for (Decl* d : classes) {                      // parents first
            const Decl* q = d->parent;
            if (!q) continue;
            for (auto& f : d->params)
                if (const TypedField* old = q->field(f.name))
                    err(cat("`", q->info[size_t(old - q->rfields.data())].owner->name, "`, which `", d->name, "` comes from, already has a field `",
                            f.name, "`"), f.pos);
            d->rfields.insert(d->rfields.begin(), q->rfields.begin(), q->rfields.end());
            d->info.insert(d->info.begin(), q->info.begin(), q->info.end());
        }
        for (auto& m : p.modules) {
            mod = m.get();
            for (auto& it : m->items)
                if (it->kind == Decl::Fn || it->kind == Decl::Extern) {
                    in_extern = it->kind == Decl::Extern;
                    signature(it.get());
                    in_extern = false;
                }
        }
        for (Decl* d : classes) virtuals(d);
        for (auto& m : p.modules)
            for (auto& it : m->items) {
                if (it->kind == Decl::Global) ensure_global(it.get());
                else if (it->kind == Decl::Extern) p.setup.push_back(it.get());
                else if (it->kind == Decl::Class) defaults(it.get());
            }
    }

    static std::string join(const std::vector<std::string>& path)
    {
        std::string s;
        for (auto& w : path) s += (s.empty() ? "" : ".") + w;
        return s;
    }

    // Sets `parent`, `line` and `heirs` of every class.
    void parents(const std::vector<Decl*>& classes)
    {
        for (Decl* d : classes) {
            if (d->parent_name.path.empty()) continue;
            mod = d->mod;
            d->parent = lookup_type_path(d->parent_name.path, d->parent_name.pos);
            if (d->parent->kind != Decl::Class)
                err(cat("`", join(d->parent_name.path), "` is not a class, so it can't be a parent"), d->parent_name.pos);
        }
        for (Decl* d : classes) {
            d->line = {d};
            for (Decl* c = d->parent; c; c = c->parent) {
                if (c == d) err(cat("`", d->name, "` would be its own parent"), d->pos);
                if (std::count(d->line.begin(), d->line.end(), c)) break;        // the error is in another class
                d->line.push_back(c);
            }
        }
        for (Decl* d : classes) for (Decl* c : d->line) c->heirs.push_back(d);
    }

    // Sets `slots`, and adds what a class gets from its parent to its methods.
    void virtuals(Decl* d)
    {
        const Decl* q = d->parent;
        if (q) d->slots = q->slots;
        for (Decl* f : d->own) {
            Decl* old = q ? find(q->methods, f->name) : nullptr;
            if (!old) {
                if (f->virt == Decl::Override)
                    err(q ? cat("`", f->name, "` overrides nothing: `", q->name, "` has no function `", f->name, "`")
                          : cat("`", f->name, "` overrides nothing: `", d->name, "` has no parent"), f->pos);
                if (f->virt == Decl::Virtual) {
                    if (f->self_kind == Decl::NoSelf) err("a virtual function needs `self`: the object decides which version runs", f->pos);
                    f->slot = d->slots.size();
                    f->root = f;
                    d->slots.push_back(f);
                }
                continue;
            }
            if (old->virt == Decl::NotVirtual)
                err(cat("`", old->recv, "`, which `", d->name, "` comes from, already has a function `", f->name, "`"), f->pos,
                    "it could be replaced if it were `virtual` there");
            if (f->virt != Decl::Override)
                err(cat("`", f->name, "` is virtual in `", old->recv, "`; write `override fn ", f->name, "` to replace it"), f->pos);
            std::vector<const Type*> a, b;
            for (size_t i = 1; i < f->rfields.size(); i++) a.push_back(f->rfields[i].ty);
            for (size_t i = 1; i < old->rfields.size(); i++) b.push_back(old->rfields[i].ty);
            if (f->self_kind == Decl::NoSelf || f->rret != old->rret || a != b)
                err(cat("`", f->name, "` has to take and return the same as the one it overrides: ", p.types.fn(b, old->rret)->str(),
                        ", after `self`"), f->pos);
            if (f->said && f->access != old->access)
                err(cat("`", f->name, "` is ", old->access, " in `", old->recv, "`, and that can't change"), f->pos);
            f->access = old->access;
            f->slot = old->slot;
            f->root = old->root;
            d->slots[f->slot] = f;
        }
        if (q) for (auto& m : q->methods) if (m.first != "~") d->methods.insert(m);
    }

    // The values of fields that `new` need not give: constants, like those of globals.
    void defaults(Decl* d)
    {
        for (size_t i = 0; i < d->rfields.size(); i++) {
            Node* n = d->info[i].init;
            if (!n || d->info[i].owner != d) continue;
            mod = d->mod, const_ctx = true;
            scopes.clear();
            const TypedField& f = d->rfields[i];
            d->info[i].value = coerce(ex(n, f.ty), f.ty, n->pos, cat("field `", f.name, "`"));
            const_ctx = false;
        }
    }

    std::vector<TypedField> typed_fields(const std::vector<Param>& fields)
    {
        std::vector<TypedField> out;
        std::set<std::string> seen;
        for (auto& f : fields) {
            if (!seen.insert(f.name).second) err(cat("field `", f.name, "` appears twice"), f.pos);
            const Type* t = rtype(f.node);
            if (t == VOID) err("a field can't be void", f.pos);
            out.push_back(TypedField{f.name, t});
        }
        return out;
    }

    void signature(Decl* f)
    {
        Decl* recv = nullptr;
        if (f->has_recv) {
            recv = find(mod->scope, f->recv);
            if (recv && recv->kind == Decl::Class && f->access.empty())
                err("the functions of a class are written inside it", f->pos, cat("move `", f->name, "` into `class ", f->recv, " { }`"));
            if (!recv || !is_type(recv))
                err(cat("`", f->recv, "` is not a struct or enum declared in this module"), f->pos,
                    "methods live in the same module as their type");
            if (recv->methods.count(f->name)) err(cat("`", f->recv, "` already has a method `", f->name, "`"), f->pos);
            recv->methods[f->name] = f;
            if (recv->kind == Decl::Class && f->name != "~") recv->own.push_back(f);
        }
        std::set<std::string> seen;
        for (size_t i = 0; i < f->params.size(); i++) {
            const Param& q = f->params[i];
            const Type* t;
            if (q.name == "self") {
                if (i != 0 || !recv) err("`self` is only allowed as the first parameter of a method", q.pos);
                const Type* rt = p.types.named(recv);
                t = q.node ? rtype(q.node) : rt;
                if (t == rt) f->self_kind = Decl::SelfValue;
                else if (recv->kind == Decl::Class) err("`self` of a class is just `self`: it already refers to the object", q.pos);
                else if (t == p.types.ptr(rt)) f->self_kind = Decl::SelfPointer;
                else err(cat("`self` must be `", recv->name, "` or `*", recv->name, "`"), q.pos);
            } else {
                t = rtype(q.node);
            }
            if (seen.count(q.name) && q.name != "_") err(cat("parameter `", q.name, "` appears twice"), q.pos);
            if (t == VOID) err("a parameter can't be void", q.pos);
            seen.insert(q.name);
            f->rfields.push_back(TypedField{q.name, t});
        }
        f->rret = f->ret ? rtype(f->ret) : VOID;
        if (f->kind != Decl::Extern) return;
        std::vector<const Type*> all;
        for (auto& q : f->rfields) all.push_back(q.ty);
        all.push_back(f->rret);
        for (const Type* t : all) {
            std::set<const Type*> looked;
            if (mentions_class(t, looked))
                err(cat("a C function can't work with a ", t->str()), f->pos, "objects are counted, and C knows nothing of that");
        }
    }

    void ensure_global(Decl* g)
    {
        if (g->state == Decl::Done) return;
        if (g->state == Decl::Busy) err(cat("`", g->name, "` is defined in terms of itself"), g->pos);
        g->state = Decl::Busy;
        Module* mod0 = mod;
        bool ctx0 = const_ctx;
        auto scopes0 = std::move(scopes);
        mod = g->mod, const_ctx = true;
        scopes.clear();
        const Type* ty = g->ty ? rtype(g->ty) : nullptr;
        Expr* v = ex(g->init, ty);
        if (!ty && g->is_const && (v->ty == UINT || v->ty == UFLOAT)) {
            g->untyped = v;
        } else {
            if (!ty) ty = concretize(v, g->init->pos)->ty;
            if (ty == VOID) err("a global can't be void", g->pos);
            g->value = coerce(v, ty, g->init->pos);
            g->rty = ty;
            p.setup.push_back(g);
        }
        mod = mod0, const_ctx = ctx0;
        scopes = std::move(scopes0);
        g->state = Decl::Done;
    }

    void check_main(Module* m)
    {
        Decl* f = find(m->scope, "main");
        if (!f || f->kind != Decl::Fn) err(cat("`", m->path, "` has no `fn main`"));
        if (!f->rfields.empty() && (f->rfields.size() != 1 || f->rfields[0].ty != p.types.slice(STR)))
            err("`main` takes no parameters, or `args: []str`", f->pos);
        const Type* r = f->rret;
        if (!(r == VOID || r == I32 || (r->is(T::Result) && (r->elem == VOID || r->elem == I32))))
            err("`main` must return nothing, i32, `!E` or `i32 ! E`", f->pos);
    }

    // T-10: no type contains itself by value.
    void check_sizes()
    {
        std::map<const Type*, int> state;                      // 1 while being visited, 2 when done
        for (auto& m : p.modules)
            for (auto& d : m->items)
                if (d->kind == Decl::Struct || d->kind == Decl::Enum) visit_size(state, p.types.named(d.get()), d->pos);
    }
    void visit_size(std::map<const Type*, int>& state, const Type* t, Pos pos)
    {
        guard.check(pos);
        if ((!t->is(T::Named) && !t->is(T::Array) && !t->is(T::Result) && !t->is(T::Slice)) || t->is_class()) return;
        if (state[t] == 2) return;
        if (state[t] == 1)
            err(cat("type `", t->str(), "` contains itself by value"), pos,
                "use a pointer (`*T`) or a slice (`[]T`) to break the cycle");
        state[t] = 1;
        if (t->is_struct()) {
            for (auto& f : t->decl->rfields) visit_size(state, f.ty, pos);
        } else if (t->is_enum()) {
            for (auto& v : t->decl->rvariants) for (auto& f : v.fields) visit_size(state, f.ty, pos);
        } else if (!t->is(T::Slice)) {
            visit_size(state, t->elem, pos);
            if (t->err) visit_size(state, t->err, pos);
        }
        state[t] = 2;
    }

    // ---- types ----
    static Decl* find(const std::map<std::string, Decl*>& m, const std::string& n)
    {
        auto it = m.find(n);
        return it == m.end() ? nullptr : it->second;
    }
    Module* imported(const std::string& n)
    {
        auto it = mod->imports.find(n);
        return it == mod->imports.end() ? nullptr : it->second;
    }
    const Type* alias(const std::string& name) { return name == "int" || name == "long" ? prim(T::I64) : nullptr; }

    const Type* rtype(Node* t)
    {
        if (t->kind == K::TPtr) return p.types.ptr(rtype(t->a));
        if (t->kind == K::TOpt) {
            const Type* e = rtype(t->a);
            if (!e->is(T::Ptr) && !e->is(T::Fn) && !e->is_class())
                err(cat("only a pointer, a function or an object can be nullptr, not a ", e->str()), t->pos,
                    cat("for a value that may be missing, use an error union such as `", e->str(), " ! Error`"));
            return p.types.opt(e);
        }
        if (t->kind == K::TSlice) {
            const Type* e = rtype(t->a);
            if (e == VOID) err("a slice of void isn't a thing", t->pos);
            return p.types.slice(e);
        }
        if (t->kind == K::TArray) {
            const Type* e = rtype(t->a);
            if (e == VOID || t->val == 0) err("arrays need a non-void element type and a length above zero", t->pos);
            return p.types.array(t->val, e);
        }
        if (t->kind == K::TResult) {
            const Type* e = rtype(t->b);
            if (e == VOID) err("the error type of `T ! E` can't be void", t->pos);
            return p.types.result(rtype(t->a), e);
        }
        if (t->kind == K::TFn) {
            std::vector<const Type*> params;
            for (Node* q : t->list) params.push_back(rtype(q));
            if (std::count(params.begin(), params.end(), VOID)) err("a parameter can't be void", t->pos);
            return p.types.fn(std::move(params), t->a ? rtype(t->a) : VOID);
        }
        const std::string& name = t->names[0];
        if (t->names.size() == 1) {
            if (const Type* q = p.types.prim(name)) return q;
            if (const Type* q = alias(name)) {
                if (in_extern)
                    err(cat("`", name, "` means ", q->str(), " in C♭ and can't be used in an `extern` declaration"), t->pos,
                        name == "int" ? "C's `int` is 32 bits; write i32 if that is what the C function takes"
                                      : "C's `long` is 32 bits on Windows and 64 on Linux; write i32 or i64");
                return q;
            }
        }
        Decl* d = lookup_type_path(t->names, t->pos);
        if (is_type(d)) return p.types.named(d);
        std::string path = name;
        for (size_t i = 1; i < t->names.size(); i++) path += "." + t->names[i];
        err(cat("`", path, "` is not a type"), t->pos);
    }

    Decl* lookup_type_path(const std::vector<std::string>& path, Pos pos)
    {
        if (path.size() == 1) {
            if (Decl* d = find(mod->scope, path[0])) return d;
            if (imported(path[0])) err(cat("`", path[0], "` is a module, not a type"), pos);
            err(cat("unknown type `", path[0], "`"), pos, hint(C_TYPE_HINTS, path[0]));
        }
        if (path.size() == 2) {
            Module* m = imported(path[0]);
            if (!m) err(cat("unknown module `", path[0], "`"), pos, cat("add `import ", path[0], ";` at the top of the file"));
            return member(m, path[1], pos);
        }
        err("a type path is at most `module.Type`", pos);
    }

    Decl* member(Module* m, const std::string& name, Pos pos)
    {
        Decl* d = find(m->scope, name);
        if (!d) err(cat("module `", m->name, "` has no `", name, "`"), pos);
        check_pub(d, pos);
        return d;
    }

    // The classes and functions that `friend` or `mutable` names.
    std::vector<Decl*> friends(const std::vector<Named>& names)
    {
        std::vector<Decl*> out;
        for (auto& n : names) {
            Module* m = mod;
            if (n.path.size() == 2) {
                m = imported(n.path[0]);
                if (!m) err(cat("unknown module `", n.path[0], "`"), n.pos, cat("add `import ", n.path[0], ";` at the top of the file"));
            }
            Decl* d = n.path.size() < 3 ? find(m->scope, n.path.back()) : nullptr;
            if (!d || (d->kind != Decl::Fn && !is_type(d))) {
                std::string path;
                for (auto& w : n.path) path += (path.empty() ? "" : ".") + w;
                err(cat("`", path, "` is not a class or a function"), n.pos);
            }
            check_pub(d, n.pos);
            out.push_back(d);
        }
        return out;
    }

    // Is this code in class d (heirs: or in one that comes from it), or trusted by it, be it only with this field?
    bool within(Decl* d, bool heirs, const std::vector<Decl*>& trusted = {})
    {
        auto has = [](const std::vector<Decl*>& v, const Decl* w) { return std::find(v.begin(), v.end(), w) != v.end(); };
        auto in = [&](const Decl* w, const Decl* c) { return w == c || has(c->trusted, w); };
        for (const Decl* w : {cur_fn, cur_owner}) {
            if (!w) continue;
            if (has(trusted, w) || in(w, d)) return true;
            if (heirs) for (const Decl* c : d->heirs) if (in(w, c)) return true;
        }
        return false;
    }

    // The error for changing a place that lies in a field of an object, if it does.
    void denied(const Expr* v, Pos pos)
    {
        while (v->kind == X::Field || (v->kind == X::Index && v->a->ty->is(T::Array))) v = v->a;
        if (v->kind != X::ObjField) return;
        const Decl* c = v->a->ty->decl;
        const FieldInfo& info = c->info[size_t(c->field(v->text) - c->rfields.data())];
        const Decl* d = info.owner;
        if (info.how == FieldInfo::Const)
            err(cat("access denied: `", v->text, "` is `const` in class `", d->name, "`, so it stays as `new` made it"), pos);
        std::string who = "`" + d->name + "`";
        if (d->heirs.size() > 1) who += " and its children";
        for (auto w : info.trusted) who += " and `" + w->name + "`";
        err(cat("access denied: `", v->text, "` of a `", d->name, "` can only be changed by ", who), pos);
    }

    void check_access(Decl* d, const std::string& name, const std::string& access, Pos pos, const std::vector<Decl*>& trusted = {})
    {
        if (access != "public" && !within(d, access == "protected", trusted))
            err(cat("`", name, "` is ", access, " in class `", d->name, "`"), pos,
                access == "private" ? "what is in a class is private unless it says `public`" : "");
    }

    void check_method(Decl* d, Decl* f, Pos pos)
    {
        if (d->kind == Decl::Class) check_access(find(f->mod->scope, f->recv), f->name, f->access, pos);
        else check_pub(f, pos);
    }

    void check_pub(Decl* d, Pos pos)
    {
        if (d->mod != mod && !d->pub)
            err(cat("`", d->name, "` is private to module `", d->mod->name, "`"), pos, "mark it `pub` there to export it");
    }

    // ---- coercion ----
    Expr* concretize(Expr* v, Pos pos)
    {
        if (v->ty == NULLT) err("`nullptr` needs a known type here", pos, "e.g. `let p: ?*Node = nullptr;`");
        if (v->ty == UINT) {
            for (const Type* t : {I32, I64, U64})
                if (t->min() <= v->cst->i && v->cst->i <= t->max()) return int_lit(t, v->pos, v->cst->i);
            err(cat("integer literal ", v->cst->i, " doesn't fit in any integer type"), pos);
        }
        return v->ty == UFLOAT ? coerce(v, F64, pos) : v;
    }

    Expr* coerce(Expr* v, const Type* to, Pos pos, const std::string& what = "")
    {
        const Type* f = v->ty;
        if (f == to) return v;
        if (f == UINT) {
            const BigInt& n = v->cst->i;
            if (to->is_int()) {
                if (n < to->min() || n > to->max())
                    err(cat("integer literal ", n, " doesn't fit in ", to->str(), " (range ", to->min(), "..", to->max(), ")"), pos);
                return int_lit(to, v->pos, n);
            }
            if (to->is_float()) return float_lit(to, v->pos, float_const(n.to_double(), to), n.str());
        }
        if (f == UFLOAT && to->is_float()) return float_lit(to, v->pos, float_const(v->cst->f, to), v->text);
        if (f == NULLT && to->is(T::Opt)) return make(X::Null, to, v->pos);
        if (f == NULLT && (to->is(T::Ptr) || to->is(T::Fn) || to->is_class()))
            err(cat("a ", to->str(), " can't be nullptr"), pos, cat("write ?", to->str(), " for one that may be"));
        if (f->is(T::Opt) && (f->elem == to || (to->is_class() && f->elem->goes_up(to)))) may_be_null(v, pos);
        if ((f->is_int() && to->is_int() && widens(f, to)) || (f == F32 && to == F64) || (to->is(T::Opt) && to->elem == f) || f->goes_up(to)) {
            Expr* w = make(X::Widen, to, v->pos, v);
            w->cst = v->cst;
            return w;
        }
        if (f->is_num() && to->is_num()) {
            const char* why = "int <-> float conversions are always explicit";
            if (f->is_int() && to->is_int())
                why = to->bits() < f->bits() ? "it could lose high bits" : f->is_signed() && !to->is_signed() ?
                      "a negative value has no unsigned form" : "a large unsigned value would overflow the signed type";
            else if (f->is_float() && to->is_float())
                why = "it could lose precision";
            err(cat("cannot implicitly convert ", f->str(), " to ", to->str(), " (", why, ")"), pos,
                cat("C would convert silently; in C♭ write `as ", to->str(), "` if you mean it"));
        }
        err(cat("type mismatch", what.empty() ? "" : " for ", what, ": expected ", to->str(), ", found ", f->str()), pos, down(f, to));
    }

    // What to say to someone who has an f and needs a `to`, which some of them are.
    static std::string down(const Type* f, const Type* to)
    {
        if (!f->is_ref() || !to->is_ref() || f->object() == to->object() || !to->object()->goes_up(f->object())) return "";
        return cat("`match` finds out what it is: `match ... { ", to->object()->decl->name, "(x) => { ... } _ => { } }`");
    }

    // The error for using a ?*T or ?fn as if it were there.
    [[noreturn]] void may_be_null(Expr* v, Pos pos)
    {
        bool local = v->kind == X::LocalRef;
        err(cat(local ? "`" + v->local->name + "`" : "this " + v->ty->str(), " may be nullptr"), pos,
            local && !never_known.count(v->local->name) ? cat("check it first: `if ", v->local->name, " != nullptr { ... }`")
            : "only a local variable that nothing else can change can be checked: `let x = ...; if x != nullptr { ... }`");
    }

    Expr* literal(const BigInt& n, Pos pos)
    {
        if (n.abs() >= BigInt::pow2(512)) err("this literal arithmetic goes past 512 bits", pos);
        return int_lit(UINT, pos, n);
    }

    const Type* unify(Expr* l, Expr* r, const std::string& op, Pos pos)
    {
        const Type *a = l->ty, *b = r->ty;
        bool la = a == UINT || a == UFLOAT, lb = b == UINT || b == UFLOAT;
        if (a == b) return a;
        if (la && !lb) return b;
        if (lb && !la) return a;
        if (a->is_int() && b->is_int()) {
            if (widens(a, b)) return b;
            if (widens(b, a)) return a;
            err(cat("`", op, "` mixes ", a->str(), " and ", b->str()), pos,
                "C would silently convert one side (the classic `-1 < 0u` is false); cast one side with `as`");
        }
        if (a->is_float() && b->is_float()) return F64;
        err(cat("`", op, "` can't combine ", a->str(), " and ", b->str()), pos);
    }

    // ---- scopes ----
    Local* lookup_local(const std::string& name)
    {
        for (size_t i = scopes.size(); i-- > 0;) {
            auto it = scopes[i].find(name);
            if (it != scopes[i].end()) return it->second;
        }
        return nullptr;
    }

    Local* declare(const std::string& name, const Type* ty, bool mut, Pos pos)
    {
        if (name == "_") return nullptr;
        if (scopes.back().count(name))
            err(cat("`", name, "` is already declared in this scope"), pos, "C♭ allows shadowing only from an inner block");
        p.locals.push_back(Local{name, ty, mut});
        return scopes.back()[name] = &p.locals.back();
    }

    // Does this Name/Field chain name a module or a type, rather than a value?
    struct Target {
        Module* module = nullptr;
        Decl* type = nullptr;
        explicit operator bool() const { return module || type; }
    };
    Target path_target(Node* e)
    {
        Target t;
        if (e->kind == K::Name) {
            if (lookup_local(e->name)) return t;
            if (Decl* d = find(mod->scope, e->name)) {
                if (is_type(d)) t.type = d;
            } else {
                t.module = imported(e->name);
            }
        } else if (e->kind == K::Field) {
            guard.check(e->pos);
            if (Module* m = path_target(e->a).module) {
                Decl* d = member(m, e->name, e->pos);
                if (is_type(d)) t.type = d;
            }
        }
        return t;
    }

    // ========================================================================
    // Expressions
    // ========================================================================
    Expr* ex(Node* e, const Type* expect = nullptr)
    {
        guard.check(e->pos);
        switch (e->kind) {
        case K::Int: return literal(BigInt::of_u64(e->val), e->pos);
        case K::Float: return float_lit(UFLOAT, e->pos, parse_double(e->name), e->name);
        case K::Bool: return bool_val(e->flag, e->pos);
        case K::Str: {
            Expr* s = make_text(X::StrLit, STR, e->pos, e->name);
            s->cst = known_as(Const::Str);
            s->cst->s = e->name;
            return s;
        }
        case K::CStr: return make_text(X::TextPtr, p.types.ptr(U8), e->pos, e->name);
        case K::WStr: {
            if (!utf8(e->name))
                err("this w\"...\" text isn't valid UTF-8, so it has no UTF-16 form", e->pos,
                    "write the character itself: `\\x` escapes above 7F are single bytes");
            Expr* t = make_text(X::TextPtr, p.types.ptr(U16), e->pos, e->name);
            t->flag = true;
            return t;
        }
        case K::Zero:
            if (!expect) err("`zero` needs a known type here", e->pos, "e.g. `var buf: [64]u8 = zero;`");
            if (expect == VOID) err("void has no values, so it has no zero", e->pos);
            check_zero(expect, "`zero`", e->pos);
            return const_ctx ? zero_const(expect, e->pos) : make(X::Zero, expect, e->pos);
        case K::Null: return make(X::Null, NULLT, e->pos);
        case K::Name: return ex_name(e);
        case K::Field: return ex_field(e);
        case K::Call: return ex_call(e);
        case K::Index: return ex_index(e);
        case K::SliceOf: return ex_slice_of(e);
        case K::StructLit: return ex_struct_lit(e);
        case K::New: return ex_new(e);
        case K::ArrayLit: return ex_array_lit(e, expect);
        case K::Bin: return ex_bin(e, expect);
        case K::Un: return ex_un(e, expect);
        case K::Cast: return ex_cast(e);
        case K::Try: return ex_try(e);
        case K::Catch: return ex_catch(e);
        default: err("this isn't an expression", e->pos);
        }
    }

    // All-zero bits are a fine value of most types, but not of a pointer that has to point at something.
    void check_zero(const Type* t, const char* what, Pos pos)
    {
        std::set<const Type*> seen;
        if (const Type* bad = no_zero(t, seen))
            err(cat(what, " would make a ", bad->str(), " that is nullptr"), pos, cat("write ?", bad->str(), " for one that may be"));
    }

    Expr* zero_const(const Type* t, Pos pos)
    {
        if (t->is_int()) return int_lit(t, pos, 0);
        if (t == BOOL) return bool_val(false, pos);
        Expr* z = make(X::Zero, t, pos);
        if (t->is_float()) {
            z->cst = known_float(0);
        } else if (t == STR) {
            z->cst = known_as(Const::Str);
        } else if (t->is_struct()) {
            z->cst = known_as(Const::Struct);
            for (auto& f : t->decl->rfields) z->cst->fields.emplace_back(f.name, zero_const(f.ty, pos));
        } else if (t->is_unit_enum()) {
            z->cst = known_as(Const::Variant);
        }
        return z;
    }

    Expr* deref(Expr* v, Pos pos)
    {
        if (v->ty->is(T::Opt)) may_be_null(v, pos);
        if (const_ctx) err("pointers can't be followed in a global's initial value", pos);
        if (v->ty->elem == VOID)
            err("a *void can't be followed, because it doesn't say what it points at", pos, "cast it first, e.g. `p as *u8`");
        return place(make(X::Deref, v->ty->elem, pos, v), true, true);
    }

    Expr* ex_name(Node* e)
    {
        if (Local* l = lookup_local(e->name)) {
            Expr* r = place(make(X::LocalRef, l->ty, e->pos), true, l->mut);
            r->local = l;
            return known.count(l) ? make(X::Known, l->ty->elem, e->pos, r) : r;
        }
        if (Decl* d = find(mod->scope, e->name)) return item_value(d, e->pos);
        if (imported(e->name))
            err(cat("`", e->name, "` is a module; name something inside it, like `", e->name, ".thing`"), e->pos);
        if (BUILTINS.count(e->name)) err(cat("`", e->name, "` is a builtin function; call it"), e->pos);
        if (p.types.prim(e->name) || alias(e->name)) err(cat("`", e->name, "` is a type, not a value"), e->pos);
        err(cat("unknown name `", e->name, "`"), e->pos, hint(NAME_HINTS, e->name));
    }

    Expr* item_value(Decl* d, Pos pos)
    {
        if (d->kind == Decl::Global) {
            ensure_global(d);
            if (d->untyped) return d->untyped;
            if (const_ctx) {
                if (!d->is_const)
                    err("a global's initial value can only use literals and constants", pos,
                        cat("`", d->name, "` is a `var`, which can change"));
                return d->value;
            }
            Expr* r = place(make(X::GlobalRef, d->rty, pos), true, !d->is_const);
            r->decl = d;
            return r;
        }
        if (d->kind == Decl::Fn || d->kind == Decl::Extern) return fn_value(d, pos);
        err(cat("`", d->name, "` is a type, not a value"), pos);
    }

    Expr* fn_value(Decl* d, Pos pos)
    {
        Expr* r = make(X::FnRef, p.types.fn(d), pos);
        r->decl = d;
        return r;
    }

    Expr* ex_field(Node* e)
    {
        Target t = path_target(e->a);
        if (t.module) return item_value(member(t.module, e->name, e->pos), e->pos);
        if (Decl* d = t.type) {
            Decl* f = find(d->methods, e->name);
            if (d->kind == Decl::Enum) {
                const TypedVariant* v = d->variant(e->name);
                if (v && !v->fields.empty())
                    err(cat("`", d->name, ".", e->name, "` carries data; write `", d->name, ".", e->name, "(...)`"), e->pos);
                if (v) return enum_value(d, e->name, {}, e->pos);
                if (!f) err(cat("enum `", d->name, "` has no variant `", e->name, "`"), e->pos);
            }
            if (f) {
                check_method(d, f, e->pos);
                has_body(f, e->pos);
                return fn_value(f, e->pos);
            }
            err(cat("type `", d->name, "` has no member `", e->name, "`"), e->pos);
        }
        return field_of(ex(e->a), e->name, e->pos);
    }

    Expr* field_of(Expr* v, const std::string& name, Pos pos)
    {
        if (v->ty->is(T::Opt) && v->ty->elem->is_class()) may_be_null(v, pos);
        if (v->ty->is(T::Ptr) || v->ty->is(T::Opt)) v = deref(v, pos);
        const Type* t = v->ty;
        if (t->is_class()) {
            Decl* d = t->decl;
            const TypedField* f = d->field(name);
            if (!f) err(cat("class `", d->name, "` has no field `", name, "`"), pos, d->methods.count(name) ? "it's a function, so call it" : "");
            const FieldInfo& info = d->info[size_t(f - d->rfields.data())];
            check_access(info.owner, name, info.access, pos, info.trusted);
            return place(make_text(X::ObjField, f->ty, pos, name, v), true,
                         info.how == FieldInfo::Plain || (info.how == FieldInfo::Immutable && within(info.owner, true, info.trusted)));
        }
        if (t->is_struct()) {
            if (const TypedField* f = t->decl->field(name)) {
                if (const_ctx) {
                    for (auto& kv : v->cst->fields) if (kv.first == name) return kv.second;
                }
                return place(make_text(X::Field, f->ty, pos, name, v), v->lv, v->mut);
            }
            err(cat("struct `", t->decl->name, "` has no field `", name, "`"), pos,
                t->decl->methods.count(name) ? "it's a method, so call it" : "");
        }
        if (name == "len" && (t == STR || t->is(T::Array)) && const_ctx)
            return int_lit(USIZE, pos, BigInt::of_u64(t == STR ? v->cst->s.size() : t->n));
        if (t->is(T::Slice) && const_ctx) err("a slice can't be read in a global's initial value", pos);
        if (name == "len" && (t == STR || t->is(T::Array) || t->is(T::Slice))) return make(X::Len, USIZE, pos, v);
        if (name == "ptr" && t->is(T::Slice)) return make(X::SlicePtr, p.types.ptr(t->elem), pos, v);
        if (t->is(T::Named)) err(cat("`", t->decl->name, "` is an enum; its payloads are read with `match`"), pos);
        err(cat(t->str(), " has no field `", name, "`"), pos);
    }

    Expr* enum_value(Decl* d, const std::string& name, std::vector<Expr*> vals, Pos pos)
    {
        Expr* e = make_text(X::EnumLit, p.types.named(d), pos, name);
        e->decl = d;
        e->args = std::move(vals);
        if (d->unit_only) {
            e->cst = known_as(Const::Variant);
            e->cst->i = BigInt(int64_t(d->variant(name) - d->rvariants.data()));
        }
        return e;
    }

    Expr* ex_struct_lit(Node* e)
    {
        Target t = path_target(e->a);
        Decl* d = t.type;
        if (!d) err("this isn't a struct type", e->pos);
        if (d->kind == Decl::Class) err(cat("`", d->name, "` is a class; make an object with `new ", d->name, "{...}`"), e->pos);
        if (d->kind != Decl::Struct) err(cat("`", d->name, "` is an enum; build one with `", d->name, ".Variant`"), e->pos);
        Expr* s = make(X::StructLit, p.types.named(d), e->pos);
        s->decl = d;
        for (auto& g : e->params) {
            if (std::count(s->names.begin(), s->names.end(), g.name)) err(cat("field `", g.name, "` is given twice"), g.pos);
            const TypedField* f = d->field(g.name);
            if (!f) err(cat("struct `", d->name, "` has no field `", g.name, "`"), g.pos);
            Expr* v = coerce(ex(g.node, f->ty), f->ty, g.node->pos, cat("field `", g.name, "`"));
            s->names.push_back(g.name);
            s->args.push_back(v);
        }
        std::string missing;
        for (auto& f : d->rfields)
            if (!std::count(s->names.begin(), s->names.end(), f.name)) missing += cat(missing.empty() ? "" : ", ", "`", f.name, "`");
        if (!missing.empty())
            err(cat("`", d->name, "` literal is missing ", missing), e->pos,
                "C♭ never leaves fields uninitialized; write `field: zero` for an explicit zero");
        if (const_ctx) {
            s->cst = known_as(Const::Struct);
            for (size_t i = 0; i < s->args.size(); i++) s->cst->fields.emplace_back(s->names[i], s->args[i]);
        }
        return s;
    }

    Expr* ex_new(Node* e)
    {
        if (const_ctx) err("`new` isn't allowed in a global's initial value", e->pos);
        Decl* d = path_target(e->a).type;
        if (!d) err("this isn't a class", e->pos);
        if (d->kind != Decl::Class)
            err(cat("`", d->name, "` is not a class, so it needs no `new`"), e->pos,
                d->kind == Decl::Struct ? cat("a struct is a value: write `", d->name, "{...}`") : "");
        for (auto f : d->slots)
            if (!f->body)
                err(cat("a `", d->name, "` can't be made: its function `", f->name, "` has no body"), e->pos,
                    cat("make one of a child class that has `override fn ", f->name, "`"));
        Expr* s = make(X::New, p.types.named(d), e->pos);
        s->decl = d;
        auto given = [&](const std::string& n) { return std::count(s->names.begin(), s->names.end(), n) != 0; };
        for (auto& g : e->params) {
            if (given(g.name)) err(cat("field `", g.name, "` is given twice"), g.pos);
            const TypedField* f = d->field(g.name);
            if (!f) err(cat("class `", d->name, "` has no field `", g.name, "`"), g.pos);
            const FieldInfo& info = d->info[size_t(f - d->rfields.data())];
            check_access(info.owner, g.name, info.access, g.pos, info.trusted);
            Expr* v = coerce(ex(g.node, f->ty), f->ty, g.node->pos, cat("field `", g.name, "`"));
            s->names.push_back(g.name);
            s->args.push_back(v);
        }
        std::string missing;
        for (size_t i = 0; i < d->rfields.size(); i++) {
            const std::string &n = d->rfields[i].name, &access = d->info[i].access;
            const FieldInfo& info = d->info[i].owner->info[i];         // a parent's fields come first
            if (given(n) || info.value) continue;
            bool mine = info.owner == d;
            if (access != "public" && !within(info.owner, access == "protected", info.trusted) && !mine)
                err(cat("a `", d->name, "` can't be made here: `", n, "` is ", access, " in `", info.owner->name, "` and has no default"), e->pos,
                    cat("give the field a value there, as in `", n, ": ... = 0`", access == "private" ? ", or make it `protected`" : ""));
            if (access != "public" && !within(info.owner, access == "protected", info.trusted))
                err(cat("only `", d->name, "`'s own functions can make one: `", n, "` is ", access, " and has no default"), e->pos,
                    cat("give the field a value, as in `", n, ": ... = 0`, or write a `public fn` in the class that makes one"));
            missing += cat(missing.empty() ? "" : ", ", "`", n, "`");
        }
        if (!missing.empty()) err(cat("`new ", d->name, "` is missing ", missing), e->pos);
        for (size_t i = 0; i < d->rfields.size(); i++) {
            if (given(d->rfields[i].name)) continue;
            s->names.push_back(d->rfields[i].name);
            s->args.push_back(d->info[i].owner->info[i].value);
        }
        return s;
    }

    Expr* ex_array_lit(Node* e, const Type* expect)
    {
        std::vector<Expr*> vals;
        const Type* et;
        if (expect && expect->is(T::Array)) {
            et = expect->elem;
            if (e->list.size() != expect->n)
                err(cat(expect->str(), " needs ", expect->n, " elements, found ", e->list.size()), e->pos);
        } else {
            if (e->list.empty()) err("an empty array literal needs a known type", e->pos);
            vals.push_back(ex(e->list[0]));
            et = concretize(vals[0], e->list[0]->pos)->ty;
            if (et == VOID) err("this produces no value, so it can't be an array element", e->list[0]->pos);
        }
        for (size_t i = vals.size(); i < e->list.size(); i++) vals.push_back(ex(e->list[i], et));
        for (size_t i = 0; i < vals.size(); i++) vals[i] = coerce(vals[i], et, e->list[i]->pos);
        Expr* a = make(X::ArrayLit, p.types.array(e->list.size(), et), e->pos);
        a->args = std::move(vals);
        return a;
    }

    Expr* ex_un(Node* e, const Type* expect)
    {
        const std::string& op = e->name;
        if (op == "&") {
            Expr* v = ex_raw(e->a);
            if (!v->lv) err("`&` needs a variable, field or element", e->pos);
            if (!v->mut) {
                denied(v, e->pos);
                err("can't take `&` of an immutable value", e->pos,
                    "`let` bindings and parameters never change; declare it with `var` to hand out a pointer");
            }
            return make(X::AddrOf, p.types.ptr(v->ty), e->pos, v);
        }
        if (op == "*") {
            Expr* v = ex(e->a);
            if (!v->ty->is(T::Ptr) && !v->ty->is(T::Opt)) err(cat("can't dereference ", v->ty->str(), "; it isn't a pointer"), e->pos);
            return deref(v, e->pos);
        }
        Expr* v = ex(e->a, expect);
        const Type* t = v->ty;
        if (op == "-") {
            if (t == UINT) return literal(-v->cst->i, e->pos);
            if (t == UFLOAT) return float_lit(UFLOAT, e->pos, -v->cst->f, cat("(-", v->text, ")"));
            if (t->is_float()) {
                Expr* u = make_text(X::Unary, t, e->pos, op, v);
                if (v->cst) u->cst = known_float(-v->cst->f);
                return u;
            }
            if (t->is_int()) {
                if (!t->is_signed()) err(cat("can't negate an unsigned ", t->str()), e->pos);
                if (const_ctx) return int_const(-known_value(v, e->pos).i, t, e->pos, cat("-(", v->cst->i, ")"));
                return make_text(X::Unary, t, e->pos, op, v);
            }
            err(cat("can't negate ", t->str()), e->pos);
        }
        if (op == "!") {
            if (t != BOOL)
                err(cat("`!` needs a bool, found ", t->str()), e->pos, "C♭ has no truthiness; compare explicitly, e.g. `x == 0`");
            return const_ctx ? bool_val(!v->cst->b, e->pos) : make_text(X::Unary, BOOL, e->pos, op, v);
        }
        if (t == UINT) {
            if (!expect || !expect->is_int())
                err("`~` on a literal needs a known integer type", e->pos, "e.g. `~(0x0F as u8)`");
            v = coerce(v, expect, e->pos);
            t = expect;
        }
        if (!t->is_int()) err(cat("`~` needs an integer, found ", t->str()), e->pos);
        if (const_ctx) return int_const(wrap_int(~known_value(v, e->pos).i, t), t, e->pos);
        return make_text(X::Unary, t, e->pos, op, v);
    }

    // ---- typed arithmetic in a global's initial value ----
    const Const& known_value(Expr* v, Pos pos)
    {
        if (!v->cst) err("this value isn't known at compile time, so a global's initial value can't compute with it", pos);
        return *v->cst;
    }

    Expr* int_const(const BigInt& n, const Type* t, Pos pos, const std::string& shown = "")
    {
        if (n < t->min() || n > t->max())
            err(cat("integer overflow in a constant: ", shown.empty() ? n.str() : shown, " does not fit in ", t->str()), pos);
        return int_lit(t, pos, n);
    }

    Expr* const_arith(const std::string& op, const BigInt& a, const BigInt& b, const Type* t, Pos pos)
    {
        if (op == "<<" || op == ">>") {
            if (b.neg() || b >= BigInt(t->bits())) err(cat("shift by ", b, " is too far for ", t->str()), pos);
            return int_const(op == "<<" ? wrap_int(a << int(b.low()), t) : a >> int(b.low()), t, pos);
        }
        if ((op == "/" || op == "%") && b.zero()) err("division by zero in a constant", pos);
        BigInt n = int_arith(op, a, b);
        return int_const(op.size() == 2 ? wrap_int(n, t) : n, t, pos, cat(a, " ", op, " ", b));
    }

    Expr* ex_bin(Node* e, const Type* expect)
    {
        const std::string& op = e->name;
        if (op == "&&" || op == "||") {
            Expr* l = ex(e->a, BOOL);
            std::set<Local*> before = known;
            facts(l, op == "&&", known);                  // what the right side can count on
            Expr* r = ex(e->b, BOOL);
            known = std::move(before);
            for (auto& side : {std::make_pair(l, e->a), std::make_pair(r, e->b)})
                if (side.first->ty != BOOL)
                    err(cat("`", op, "` needs bools, found ", side.first->ty->str()), side.second->pos,
                        "C♭ has no truthiness; compare explicitly");
            if (const_ctx) return bool_val(op == "&&" ? l->cst->b && r->cst->b : l->cst->b || r->cst->b, e->pos);
            return make_text(X::Logic, BOOL, e->pos, op, l, r);
        }
        if ((op == "==" || op == "!=") && (e->a->kind == K::Null || e->b->kind == K::Null)) {
            Expr* l = ex_raw(e->a);
            return null_test(op, l, ex_raw(e->b), e->pos);
        }
        const Type* sub = comparison_ops().count(op) || op == "<<" || op == ">>" ? nullptr : expect;
        Expr* l = ex(e->a, sub);
        Expr* r = ex(e->b, sub);
        return binop(op, l, r, e->pos, expect);
    }

    // ex(), but a local is what it was declared to be, whatever is known of it here.
    Expr* ex_raw(Node* e)
    {
        if (e->kind != K::Name) return ex(e);
        std::set<Local*> before;
        before.swap(known);
        Expr* v = ex(e);
        known.swap(before);
        return v;
    }

    Expr* null_test(const std::string& op, Expr* l, Expr* r, Pos pos)
    {
        const Type* t = l->ty == NULLT ? r->ty : l->ty;
        if (t->is(T::Ptr) || t->is(T::Fn)) err(cat("a ", t->str(), " is never nullptr"), pos, cat("?", t->str(), " is the type of one that may be"));
        if (!t->is(T::Opt) && !t->is_class()) err(cat("`", op, "` can't combine ", l->ty->str(), " and ", r->ty->str()), pos);
        if (const_ctx) known_value(l->ty == NULLT ? r : l, pos);
        if (t->is_class()) t = p.types.opt(t);         // whether an object has ended can always be asked
        l = coerce(l, t, pos);
        return make_text(X::Binary, BOOL, pos, op, l, coerce(r, t, pos));
    }

    Expr* binop(const std::string& op, Expr* l, Expr* r, Pos pos, const Type* expect)
    {
        if (op == "<<" || op == ">>") return shift(op, l, r, pos, expect);
        bool cmp = comparison_ops().count(op) != 0;
        if (l->ty == UINT && r->ty == UINT) {
            const BigInt &a = l->cst->i, &b = r->cst->i;
            if (cmp) return bool_val(compare(op, a, b), pos);
            if ((op == "/" || op == "%") && b.zero()) err("division by zero", pos);
            return literal(int_arith(op, a, b), pos);
        }
        if ((l->ty == UINT && r->ty == UFLOAT) || (l->ty == UFLOAT && r->ty == UINT))
            for (Expr** x : {&l, &r})
                if ((*x)->ty == UINT) *x = float_lit(UFLOAT, (*x)->pos, (*x)->cst->i.to_double(), cat((*x)->cst->i, ".0"));
        if (l->ty == UFLOAT && r->ty == UFLOAT) {
            if (cmp) return bool_val(compare(op, l->cst->f, r->cst->f), pos);
            if (op == "+" || op == "-" || op == "*" || op == "/")
                return float_lit(UFLOAT, pos, float_arith(op[0], l->cst->f, r->cst->f, F64), cat("(", l->text, " ", op, " ", r->text, ")"));
            err(cat("`", op, "` doesn't apply to float literals"), pos);
        }
        if ((op == "==" || op == "!=") && l->ty == r->ty) {
            const Type* t = l->ty;
            if (t == STR || t == BOOL || t->is(T::Ptr) || t->is(T::Fn) || t->is(T::Opt) || t->is_class() || t->is_unit_enum()) {
                if (!const_ctx) return make_text(X::Binary, BOOL, pos, op, l, r);
                const Const &a = known_value(l, pos), &b = known_value(r, pos);
                bool eq = t == STR ? a.s == b.s : t == BOOL ? a.b == b.b : a.i == b.i;
                return bool_val(eq == (op == "=="), pos);
            }
            if (t->is(T::Named))
                err(cat("`", op, "` isn't defined for ", t->decl->name), pos, cat("C♭ has no operator overloading; ",
                    t->is_enum() ? "use `match`" : "compare the fields, or write an `eq` method"));
        }
        if ((op == "==" || op == "!=") && ((r->ty->is(T::Opt) && r->ty->elem == l->ty) || (l->ty->is(T::Opt) && l->ty->elem == r->ty))) {
            const Type* o = r->ty->is(T::Opt) ? r->ty : l->ty;         // a *T with a ?*T
            l = coerce(l, o, pos);
            return binop(op, l, coerce(r, o, pos), pos, expect);
        }
        if ((op == "==" || op == "!=") && l->ty->is_ref() && r->ty->is_ref()) {       // of a class and one that comes from it
            const Type *a = l->ty->object(), *b = r->ty->object(), *t = a->goes_up(b) ? b : b->goes_up(a) ? a : nullptr;
            if (t) {
                if (l->ty->is(T::Opt) || r->ty->is(T::Opt)) t = p.types.opt(t);
                l = coerce(l, t, pos);
                return make_text(X::Binary, BOOL, pos, op, l, coerce(r, t, pos));
            }
        }
        const Type* t = unify(l, r, op, pos);
        l = coerce(l, t, pos), r = coerce(r, t, pos);
        if (cmp) {
            if (!t->is_num()) err(cat("`", op, "` doesn't apply to ", t->str()), pos);
            if (!const_ctx) return make_text(X::Binary, BOOL, pos, op, l, r);
            const Const &a = known_value(l, pos), &b = known_value(r, pos);
            return bool_val(t->is_int() ? compare(op, a.i, b.i) : compare(op, a.f, b.f), pos);
        }
        bool bitwise = op == "&" || op == "|" || op == "^", wraps = op == "+%" || op == "-%" || op == "*%";
        if (bitwise && t == BOOL) {
            if (!const_ctx) return make_text(X::Binary, t, pos, op, l, r);
            bool a = l->cst->b, b = r->cst->b;
            return bool_val(op == "&" ? a && b : op == "|" ? a || b : a != b, pos);
        }
        if (bitwise && !t->is_int()) err(cat("`", op, "` needs integers, found ", t->str()), pos);
        if (wraps && !t->is_int()) err(cat("wrapping `", op, "` needs integers, found ", t->str()), pos);
        if (t->is_int()) {
            if (!const_ctx) return make_text(X::Binary, t, pos, op, l, r);
            const BigInt& a = known_value(l, pos).i;
            return const_arith(op, a, known_value(r, pos).i, t, pos);
        }
        if (t->is_float()) {
            if (op == "%")
                err("`%` doesn't apply to floats", pos, "declare `extern \"math.h\" fn fmod(a: f64, b: f64) -> f64;`");
            Expr* b = make_text(X::Binary, t, pos, op, l, r);
            if (const_ctx) {
                double x = known_value(l, pos).f;
                b->cst = known_float(float_arith(op[0], x, known_value(r, pos).f, t));
            }
            return b;
        }
        err(cat("`", op, "` doesn't apply to ", t->str()), pos);
    }

    Expr* shift(const std::string& op, Expr* l, Expr* r, Pos pos, const Type* expect)
    {
        const Type* lt = l->ty;
        if (lt == UINT && r->ty == UINT) {
            const BigInt& n = r->cst->i;
            if (n.neg() || n >= BigInt(64)) err("shift amount must be 0..63", pos);
            return literal(op == "<<" ? l->cst->i << int(n.low()) : l->cst->i >> int(n.low()), pos);
        }
        if (lt == UINT) lt = expect && expect->is_int() ? expect : I32;
        if (!lt->is_int() || !(r->ty->is_int() || r->ty == UINT))
            err(cat("`", op, "` needs integers, found ", l->ty->str(), " and ", r->ty->str()), pos);
        l = coerce(l, lt, pos);
        if (r->ty == UINT) {
            if (r->cst->i.neg()) err("negative shift amount", pos);
            r = coerce(r, U64, pos);
        }
        if (const_ctx) {
            const BigInt& a = known_value(l, pos).i;
            return const_arith(op, a, known_value(r, pos).i, lt, pos);
        }
        return make_text(X::Binary, lt, pos, op, l, r);
    }

    Expr* ex_cast(Node* e)
    {
        const Type* to = rtype(e->b);
        Expr* v = ex(e->a, to);
        const Type* f = v->ty;
        if (f == to) {
            if (const_ctx) return v;
            Expr* c = make(X::Cast, to, e->pos, v);                    // a Cast is not a place
            c->cst = v->cst;
            return c;
        }
        if (f->goes_up(to)) return coerce(v, to, e->pos);
        if (f->is_ref() && to->is_ref())
            err(cat("can't cast ", f->str(), " to ", to->str()), e->pos, down(f, to));
        if (f == UINT || f == UFLOAT) {
            v = concretize(v, e->pos);
            f = v->ty;
            if (to->is_pointer() && f->is_int()) return make(X::Cast, to, e->pos, v);
        }
        if ((f->is_num() || f == BOOL) && to->is_num() && !(f == BOOL && to->is_float())) {
            if (!const_ctx) return make(X::Cast, to, e->pos, v);
            const Const& c = known_value(v, e->pos);
            if (to->is_float()) {
                Expr* r = make(X::Cast, to, e->pos, v);
                r->cst = known_float(float_const(f->is_float() ? c.f : c.i.to_double(), to));
                return r;
            }
            if (f->is_float()) {
                if (c.f != c.f || std::isinf(c.f)) err(cat(repr_double(c.f), " does not fit in ", to->str()), e->pos);
                return int_const(truncate(c.f), to, e->pos, repr_double(c.f));
            }
            return int_const(wrap_int(f == BOOL ? BigInt(c.b) : c.i, to), to, e->pos);
        }
        bool word = to == USIZE || to == U64, from_word = f == USIZE || f == U64;
        if ((f->is_pointer() && (to->is_pointer() || word)) || (from_word && to->is_pointer())) return make(X::Cast, to, e->pos, v);
        if ((f->is(T::Opt) && f->elem == to) || (to->is(T::Opt) && to->elem == f)) return make(X::Cast, to, e->pos, v);      // of functions
        if (f->is_unit_enum() && to->is_int()) {
            if (const_ctx) return int_const(wrap_int(known_value(v, e->pos).i, to), to, e->pos);
            return make(X::Cast, to, e->pos, v);
        }
        err(cat("can't cast ", f->str(), " to ", to->str()), e->pos);
    }

    // An index, and whether it was a literal.
    std::pair<Expr*, bool> index(Node* n)
    {
        Expr* v = ex(n, USIZE);
        if (v->ty == UINT) {
            if (v->cst->i.neg()) err("negative index", n->pos);
            return {coerce(v, USIZE, n->pos), true};
        }
        if (!v->ty->is_int()) err(cat("an index must be an integer, found ", v->ty->str()), n->pos);
        return {v, false};
    }

    Expr* deref_container(Expr* b, Pos pos)
    {
        const Type* t = b->ty->is(T::Opt) ? b->ty->elem : b->ty;
        if (t->is(T::Ptr) && (t->elem->is(T::Slice) || t->elem->is(T::Array) || t->elem == STR)) return deref(b, pos);
        return b;
    }

    Expr* ex_index(Node* e)
    {
        if (const_ctx) err("indexing isn't allowed in a global's initial value", e->pos);
        Expr* b = deref_container(ex(e->a), e->pos);
        const Type* t = b->ty;
        auto i = index(e->b);
        if (t->is(T::Array)) {
            if (i.second && i.first->cst->i >= BigInt::of_u64(t->n))
                err(cat("index ", i.first->cst->i, " is out of bounds for ", t->str()), e->pos);
            return place(make(X::Index, t->elem, e->pos, b, i.first), b->lv, b->mut);
        }
        if (t->is(T::Slice)) return place(make(X::Index, t->elem, e->pos, b, i.first), true, true);
        if (t == STR) return place(make(X::Index, U8, e->pos, b, i.first), true, false);
        if (t->is(T::Ptr))
            err("C♭ has no pointer indexing or pointer arithmetic", e->pos,
                "a pointer points at exactly one thing; use a slice (`[]T`) for many");
        err(cat("can't index ", t->str()), e->pos);
    }

    Expr* ex_slice_of(Node* e)
    {
        if (const_ctx) err("slicing isn't allowed in a global's initial value", e->pos);
        Expr* b = deref_container(ex(e->a), e->pos);
        const Type* t = b->ty;
        Expr* lo = e->b ? index(e->b).first : nullptr;
        Expr* hi = e->c ? index(e->c).first : nullptr;
        if (t->is(T::Array)) {
            if (!b->lv) err("only an array variable can be sliced", e->pos, "bind it with `let` first");
            return make(X::SliceOf, p.types.slice(t->elem), e->pos, b, lo, hi);
        }
        if (t->is(T::Slice) || t == STR) return make(X::SliceOf, t, e->pos, b, lo, hi);
        err(cat("can't slice ", t->str()), e->pos);
    }

    Expr* ex_try(Node* e)
    {
        if (in_defer) err("`try` can't be used inside `defer`", e->pos);
        if (const_ctx) err("`try` isn't allowed in a global's initial value", e->pos);
        Expr* v = ex(e->a);
        if (!v->ty->is(T::Result)) err(cat("`try` needs an error union (`T ! E`), found ", v->ty->str()), e->pos);
        const Type* fr = cur_fn->rret;
        if (!fr->is(T::Result))
            err(cat("`try` hands the error to the caller, but `", cur_fn->name, "` returns ", fr->str()), e->pos,
                cat("make it return `", fr->str(), " ! ", v->ty->err->str(), "`, or handle the error here with `catch` or `match`"));
        if (fr->err != v->ty->err)
            err(cat("`try` would pass up a ", v->ty->err->str(), " error, but `", cur_fn->name, "` returns ", fr->err->str(), " errors"),
                e->pos, "convert it with `match` first");
        return make(X::Try, v->ty->elem, e->pos, v);
    }

    Expr* ex_catch(Node* e)
    {
        if (const_ctx) err("`catch` isn't allowed in a global's initial value", e->pos);
        Expr* v = ex(e->a);
        if (!v->ty->is(T::Result)) err(cat("`catch` needs an error union (`T ! E`), found ", v->ty->str()), e->pos);
        const Type* t = v->ty->elem;
        if (t == VOID)
            err("`catch` supplies a fallback value, but this returns no value", e->pos,
                "use `match` with `ok`/`err` arms to handle the error");
        return make(X::Catch, t, e->pos, v, coerce(ex(e->b, t), t, e->b->pos, "the `catch` fallback"));
    }

    // ---- calls ----
    Expr* ex_call(Node* e)
    {
        Node* c = e->a;
        if (const_ctx) {
            Decl* d = c->kind == K::Field ? path_target(c->a).type : nullptr;
            if (!(d && d->kind == Decl::Enum && d->variant(c->name))) err("calls aren't allowed in a global's initial value", e->pos);
        }
        if (c->kind == K::Name) {
            Local* l = lookup_local(c->name);
            Decl* d = find(mod->scope, c->name);
            if (!l && !d && BUILTINS.count(c->name)) return builtin(c->name, e);
            if (l) return call_value(ex(c), &c->name, e);
            if (d && (d->kind == Decl::Fn || d->kind == Decl::Extern)) return call(d, e->list, e->pos);
            if (d && d->kind == Decl::Global) return call_value(ex(c), &c->name, e);
            if (d && d->kind == Decl::Struct) err(cat("build a `", d->name, "` with `", d->name, "{field: value, ...}`"), c->pos);
            if (d) err(cat("`", c->name, "` isn't a function"), c->pos);
            err(cat("unknown function `", c->name, "`"), c->pos, hint(NAME_HINTS, c->name));
        }
        if (c->kind != K::Field) return call_value(ex(c), nullptr, e);
        Target t = path_target(c->a);
        if (t.module) {
            Decl* d = member(t.module, c->name, c->pos);
            if (d->kind == Decl::Global) return call_value(ex(c), &c->name, e);
            if (d->kind != Decl::Fn && d->kind != Decl::Extern) err(cat("`", c->name, "` isn't a function"), c->pos);
            return call(d, e->list, e->pos);
        }
        if (Decl* d = t.type) {
            if (const TypedVariant* v = d->kind == Decl::Enum ? d->variant(c->name) : nullptr) {
                if (e->list.size() != v->fields.size())
                    err(cat("`", d->name, ".", v->name, "` takes ", v->fields.size(), " value(s), got ", e->list.size()), e->pos);
                std::vector<Expr*> vals;
                for (size_t i = 0; i < e->list.size(); i++) {
                    const TypedField& f = v->fields[i];
                    vals.push_back(coerce(ex(e->list[i], f.ty), f.ty, e->list[i]->pos, cat("field `", f.name, "`")));
                }
                return enum_value(d, v->name, std::move(vals), e->pos);
            }
            Decl* f = find(d->methods, c->name);
            if (!f) err(cat("`", d->name, "` has no method or variant `", c->name, "`"), c->pos);
            check_method(d, f, c->pos);
            has_body(f, c->pos);
            return call(f, e->list, e->pos);         // this version, whatever the object is
        }
        Expr* recv = ex(c->a);
        const Type* rt = recv->ty->is(T::Opt) ? recv->ty->elem : recv->ty;
        if (rt->is(T::Ptr)) rt = rt->elem;
        if (rt->is(T::Named)) {
            if (Decl* f = find(rt->decl->methods, c->name)) {
                check_method(rt->decl, f, c->pos);
                if (f->self_kind == Decl::NoSelf)
                    err(cat("`", rt->decl->name, ".", c->name, "` has no `self`; call it as `", rt->decl->name, ".", c->name, "(...)`"), c->pos);
                Expr* out = call(f, e->list, e->pos, receiver(recv, f, c->pos));
                auto& heirs = rt->decl->heirs;
                if (f->virt != Decl::NotVirtual && (!f->body || std::any_of(heirs.begin(), heirs.end(), [&](Decl* h) { return h->slots[f->slot] != f; })))
                    out->kind = X::CallVirtual;
                return out;
            }
            if (!rt->is_enum() && rt->decl->field(c->name)) {
                Expr* f = field_of(recv, c->name, c->pos);
                if (!f->ty->is(T::Fn) && !(f->ty->is(T::Opt) && f->ty->elem->is(T::Fn))) err(cat("`", c->name, "` is a field of ", rt->decl->name, ", not a method"), c->pos);
                return call_value(f, &c->name, e);
            }
        }
        err(cat(recv->ty->str(), " has no method `", c->name, "`"), c->pos);
    }

    // Call what is in a variable, a field, an array...
    Expr* call_value(Expr* f, const std::string* name, Node* e)
    {
        const Type* t = f->ty;
        if (t->is(T::Opt) && t->elem->is(T::Fn)) may_be_null(f, e->a->pos);
        if (!t->is(T::Fn)) {
            if (!name) err(cat("this is a ", t->str(), ", so it can't be called"), e->pos);
            err(cat("`", *name, "` is a ", t->str(), ", not a function"), e->a->pos);
        }
        std::string shown = name ? "`" + *name + "`" : "this " + t->str();
        if (e->list.size() != t->params.size())
            err(cat(shown, " takes ", t->params.size(), " argument(s), got ", e->list.size()), e->pos);
        std::vector<Expr*> vals;
        for (size_t i = 0; i < e->list.size(); i++)
            vals.push_back(coerce(ex(e->list[i], t->params[i]), t->params[i], e->list[i]->pos, cat("argument ", i + 1, " of ", shown)));
        Expr* c = make(X::CallValue, t->elem, e->pos, f);
        c->args = std::move(vals);
        return c;
    }

    Expr* receiver(Expr* v, Decl* f, Pos pos)
    {
        if (v->ty->is(T::Opt)) may_be_null(v, pos);
        if (f->self_kind == Decl::SelfPointer) {
            if (v->ty->is(T::Ptr)) return v;
            if (!v->lv) err(cat("`", f->name, "` takes `self: *", f->recv, "`, so it needs a variable to work on"), pos);
            if (!v->mut) {
                denied(v, pos);
                err(cat("`", f->name, "` takes `self: *", f->recv, "` and may change it, but this value is immutable"), pos,
                    "declare it with `var`");
            }
            return make(X::AddrOf, p.types.ptr(v->ty), pos, v);
        }
        if (v->ty->is(T::Ptr)) v = deref(v, pos);
        return v->ty->is_class() ? coerce(v, f->rfields[0].ty, pos) : v;
    }

    void has_body(const Decl* f, Pos pos)
    {
        if (f->kind == Decl::Fn && !f->body)
            err(cat("`", f->recv, ".", f->name, "` has no body; call it as `object.", f->name, "(...)`, and the object decides which one runs"), pos);
    }

    Expr* call(Decl* f, const std::vector<Node*>& args, Pos pos, Expr* recv = nullptr)
    {
        size_t skip = recv ? 1 : 0, want = f->rfields.size() - skip;
        std::string shown = f->has_recv ? f->recv + "." + f->name : f->name;
        if (args.size() != want) err(cat("`", shown, "` takes ", want, " argument(s), got ", args.size()), pos);
        std::vector<Expr*> vals;
        if (recv) vals.push_back(recv);
        for (size_t i = 0; i < args.size(); i++) {
            const TypedField& q = f->rfields[i + skip];
            vals.push_back(coerce(ex(args[i], q.ty), q.ty, args[i]->pos, cat("argument `", q.name, "` of `", shown, "`")));
        }
        Expr* c = make(X::Call, f->rret, pos);
        c->decl = f;
        c->args = std::move(vals);
        return c;
    }

    // ---- builtins ----
    // Splits a format string into text and placeholders.
    std::vector<std::pair<bool, std::string>> parse_fmt(Node* n)
    {
        const std::string& d = n->name;
        std::vector<std::pair<bool, std::string>> segs;
        std::string lit;
        for (size_t i = 0; i < d.size();) {
            char c = d[i];
            if ((c == '{' || c == '}') && i + 1 < d.size() && d[i + 1] == c) {
                lit += c;
                i += 2;
            } else if (c == '{') {
                size_t j = d.find('}', i);
                if (j == std::string::npos) err("unclosed `{` in format string", n->pos, "write `{{` for a literal brace");
                if (!lit.empty()) segs.emplace_back(false, lit);
                lit.clear();
                std::string spec;
                utf8(d.substr(i + 1, j - i - 1), &spec);
                segs.emplace_back(true, spec);
                i = j + 1;
            } else if (c == '}') {
                err("unmatched `}` in format string", n->pos, "write `}}` for a literal brace");
            } else {
                lit += c;
                i++;
            }
        }
        if (!lit.empty()) segs.emplace_back(false, lit);
        return segs;
    }

    std::vector<Part> format_parts(Node* e, bool newline)
    {
        if (e->list.empty() || e->list[0]->kind != K::Str)
            err("the first argument must be a string literal; its placeholders are checked at compile time", e->pos);
        auto segs = parse_fmt(e->list[0]);
        if (newline) segs.emplace_back(false, "\n");
        size_t holes = size_t(std::count_if(segs.begin(), segs.end(), [](auto& s) { return s.first; })), given = e->list.size() - 1;
        if (holes != given)
            err(cat("the format string has ", holes, " placeholder(s) but ", given, " value(s) were given"), e->list[0]->pos);
        std::vector<Part> parts;
        size_t k = 1;
        for (auto& s : segs) {
            Part q;
            if (s.first) {
                Node* a = e->list[k++];
                q.value = concretize(ex(a), a->pos);
                if (q.value->ty == VOID) err("this produces no value to print", a->pos);
                check_spec(s.second, q.value->ty, a->pos);
                q.spec = s.second;
            } else {
                q.text = s.second;
            }
            parts.push_back(std::move(q));
        }
        return parts;
    }

    void check_spec(const std::string& spec, const Type* t, Pos pos)
    {
        if (spec.empty()) return;
        if (spec == "x" || spec == "c") {
            if (!t->is_int()) err(cat("`{", spec, "}` needs an integer, found ", t->str()), pos);
        } else if (spec[0] == '.' && spec.size() > 1 && spec.find_first_not_of("0123456789", 1) == std::string::npos) {
            if (spec.size() > 5 || std::stoi(spec.substr(1)) > 1000) err(cat("`{", spec, "}` asks for more than 1000 decimals"), pos);
            if (!t->is_float()) err(cat("`{", spec, "}` needs a float, found ", t->str()), pos);
        } else {
            err(cat("unknown format `{", spec, "}`"), pos, "C♭ v0 knows {}, {x}, {c} and {.N}");
        }
    }

    Expr* builtin(const std::string& name, Node* e)
    {
        size_t n = e->list.size();
        if (name == "print" || name == "println") {
            auto parts = format_parts(e, name == "println");
            Expr* r = make(X::Print, VOID, e->pos);
            r->parts = std::move(parts);
            return r;
        }
        if (name == "panic") {
            if (n && e->list[0]->kind == K::Str) {
                auto parts = format_parts(e, false);
                Expr* r = make(X::Panic, VOID, e->pos);
                r->parts = std::move(parts);
                return r;
            }
            if (n != 1) err("panic takes a format string and values, or one str", e->pos);
            return make(X::PanicStr, VOID, e->pos, coerce(ex(e->list[0], STR), STR, e->list[0]->pos));
        }
        if (name == "assert") {
            if (n != 1) err("assert takes one bool", e->pos);
            Expr* v = ex(e->list[0], BOOL);
            if (v->ty != BOOL) err(cat("assert needs a bool, found ", v->ty->str()), e->list[0]->pos);
            return make_text(X::Assert, VOID, e->pos, strip(p.sources[size_t(e->pos.file)].lines[size_t(e->pos.line) - 1]), v);
        }
        if (name == "alloc") {
            if (n != 2) err("alloc takes a type and a count: `alloc(u8, 64)`", e->pos);
            const Type* t = rtype(e->list[0]);
            if (t == VOID) err("can't allocate void", e->pos);
            check_zero(t, "`alloc` gives all-zero elements, which", e->pos);
            Expr* r = make(X::Alloc, p.types.slice(t), e->pos, coerce(ex(e->list[1], USIZE), USIZE, e->list[1]->pos, "the count"));
            r->of = t;
            return r;
        }
        if (name == "free") {
            if (n != 1) err("free takes the slice that alloc returned", e->pos);
            Expr* v = ex(e->list[0]);
            if (v->ty->is_ref()) return make(X::End, VOID, e->pos, v);
            if (!v->ty->is(T::Slice)) err(cat("free takes an object, or a slice from alloc, found ", v->ty->str()), e->list[0]->pos);
            return make(X::Free, VOID, e->pos, v);
        }
        if (n != 1) err("sizeof takes one type", e->pos);
        const Type* t = rtype(e->list[0]);
        if (t == VOID) err("void has no size", e->pos);
        Expr* r = make(X::SizeOf, USIZE, e->pos);
        r->of = t;
        return r;
    }

    // ========================================================================
    // Statements
    // ========================================================================
    struct Pre { std::string name; const Type* ty; };              // a local a block starts with

    Stmt* block(Node* b, const std::vector<Pre>& pre = {}, std::vector<Local*>* locs = nullptr)
    {
        scopes.emplace_back();
        for (auto& q : pre) {
            Local* l = declare(q.name, q.ty, false, b->pos);
            if (locs) locs->push_back(l);
        }
        Stmt* s = statements(b);
        scopes.pop_back();
        return s;
    }
    Stmt* statements(Node* b)
    {
        std::vector<Stmt*> list;
        for (Node* x : b->list) list.push_back(stmt(x));
        Stmt* s = make_stmt(S::Block, b->pos);
        s->list = std::move(list);
        s->flag = !terminates(b);
        return s;
    }

    Stmt* stmt(Node* s)
    {
        guard.check(s->pos);
        switch (s->kind) {
        case K::Block: return block(s);
        case K::Let: return st_let(s);
        case K::Assign: return st_assign(s);
        case K::ExprStmt: return st_expr(s);
        case K::Return: return st_return(s);
        case K::If: return st_if(s);
        case K::While: {
            forget(s->b);
            Expr* c = cond(s->a);
            std::set<Local*> before = known;
            facts(c, true, known);
            Stmt* w = make_stmt(S::While, s->pos, c, nullptr, loop_body(s->b));
            known = std::move(before);
            if (!has_jump(s->b, K::Break)) facts(c, false, known);
            return w;
        }
        case K::Loop: return st_loop(s);
        case K::DoWhile: {
            forget(s->b);
            std::set<Local*> before = known;
            Stmt* body = loop_body(s->b);
            if (has_jump(s->b, K::Continue)) known = before;
            Stmt* d = make_stmt(S::DoWhile, s->pos, cond(s->a), nullptr, body);
            d->flag = s->flag;
            if (has_jump(s->b, K::Break)) known = before;
            else facts(d->a, s->flag, known);
            return d;
        }
        case K::For: return st_for(s);
        case K::Break: return jump(s, "break", S::Break);
        case K::Continue: return jump(s, "continue", S::Continue);
        case K::Defer: {
            in_defer++;
            std::set<Local*> before = known;           // it runs later, when a variable may hold something else
            for (auto it = known.begin(); it != known.end();) it = (*it)->mut ? known.erase(it) : std::next(it);
            Stmt* body = stmt(s->a);
            known = std::move(before);
            in_defer--;
            return make_stmt(S::Defer, s->pos, nullptr, nullptr, body);
        }
        default: return st_match(s);
        }
    }

    Expr* cond(Node* e)
    {
        Expr* v = ex(e, BOOL);
        if (v->ty != BOOL)
            err(cat("a condition must be a bool, found ", v->ty->str()), e->pos, "C♭ has no truthiness; compare explicitly, e.g. `n != 0`");
        return v;
    }

    Stmt* st_let(Node* s)
    {
        const Type* ty = s->b ? rtype(s->b) : nullptr;
        Expr* v = ex(s->a, ty);
        if (!ty) {
            v = concretize(v, s->a->pos);
            if (v->ty == VOID) err("this produces no value to bind", s->a->pos);
        } else {
            if (ty == VOID) err("a variable can't be void", s->pos);
            v = coerce(v, ty, s->a->pos);
        }
        Stmt* l = make_stmt(S::Let, s->pos, v);
        l->local = declare(s->name, v->ty, s->flag, s->pos);
        learn(l->local, v);
        return l;
    }

    // ---- what is known about ?*T and ?fn locals (SPEC N-3) ----
    void learn(Local* l, Expr* v)                      // l now holds v
    {
        known.erase(l);
        if (l && v->kind == X::Widen && l->ty->is(T::Opt) && !never_known.count(l->name)) known.insert(l);
    }

    // Adds the locals that are not nullptr if the condition v is `holds`.
    void facts(Expr* v, bool holds, std::set<Local*>& out)
    {
        guard.check(v->pos);
        if (v->kind == X::Unary && v->text == "!") {
            facts(v->a, !holds, out);
        } else if (v->kind == X::Logic && (v->text == "&&") == holds) {
            facts(v->a, holds, out);
            facts(v->b, holds, out);
        } else if (v->kind == X::Binary && (v->text == "==" || v->text == "!=") && (v->text == "!=") == holds) {
            Expr* a = v->b->kind == X::Null ? v->a : v->a->kind == X::Null ? v->b : nullptr;
            if (a && a->kind == X::LocalRef && !never_known.count(a->local->name)) out.insert(a->local);
        }
    }

    void forget(Node* loop)                            // what a loop assigns may have changed by its next pass
    {
        std::set<std::string> names;
        assigned(loop, guard, names);
        for (auto it = known.begin(); it != known.end();) it = names.count((*it)->name) ? known.erase(it) : std::next(it);
    }

    // After a fork: what holds on every way that goes on.
    struct Meet {
        bool any = false;
        std::set<Local*> all;
        void way(const std::set<Local*>& k, bool goes_on)
        {
            if (!goes_on) return;
            if (!any) all = k;
            else for (auto it = all.begin(); it != all.end();) it = k.count(*it) ? std::next(it) : all.erase(it);
            any = true;
        }
        std::set<Local*> result(const std::set<Local*>& before) { return any ? std::move(all) : before; }
    };

    bool leaves(Node* s)                               // like terminates(), but counts break and continue too
    {
        guard.check(s->pos);
        if (s->kind == K::Break || s->kind == K::Continue) return true;
        if (s->kind == K::Block) return std::any_of(s->list.begin(), s->list.end(), [&](Node* x) { return leaves(x); });
        if (s->kind == K::If) return s->c && leaves(s->b) && leaves(s->c);
        if (s->kind == K::Match) return std::all_of(s->arms.begin(), s->arms.end(), [&](SynArm& a) { return leaves(a.body); });
        return terminates(s);
    }

    Stmt* st_assign(Node* s)
    {
        Expr* lhs = ex_raw(s->a);
        if (!lhs->lv) err("can't assign to this", s->pos);
        if (!lhs->mut) denied(lhs, s->pos);
        if (!lhs->mut)
            err(cat("can't assign to ", s->a->kind == K::Name ? "`" + s->a->name + "`" : "this", "; it's immutable"), s->pos,
                "`let` bindings, parameters and str bytes never change; use `var` for something that does");
        Expr* rhs = ex(s->b, lhs->ty);
        if (s->name == "=") {
            Expr* v = coerce(rhs, lhs->ty, s->b->pos);
            if (lhs->kind == X::LocalRef) learn(lhs->local, v);
            return make_stmt(S::Assign, s->pos, lhs, v);
        }
        Expr* v = binop(s->name.substr(0, s->name.size() - 1), make(X::Old, lhs->ty, s->a->pos), rhs, s->end, lhs->ty);
        Stmt* a = make_stmt(S::Assign, s->pos, lhs, coerce(v, lhs->ty, s->end));
        a->flag = true;
        return a;
    }

    Stmt* st_expr(Node* s)
    {
        Expr* v = ex(s->a);
        if (v->ty->is(T::Result))
            err(cat("this error is ignored: the call returns ", v->ty->str()), s->pos,
                "pass it up with `try`, supply a fallback with `catch`, or handle it with `match`");
        if (s->a->kind != K::Call && s->a->kind != K::Try && s->a->kind != K::Catch)
            err("this expression does nothing", s->a->pos, "did you mean `=` instead of `==`?");
        return make_stmt(S::ExprStmt, s->pos, v);
    }

    Stmt* ret(Node* s, Stmt::How how, Expr* v)
    {
        Stmt* r = make_stmt(S::Return, s->pos, v);
        r->how = how;
        return r;
    }

    Stmt* st_return(Node* s)
    {
        if (in_defer) err("`return` can't be used inside `defer`", s->pos);
        const Type* fr = cur_fn->rret;
        const std::string& name = cur_fn->name;
        if (s->flag) {
            if (!fr->is(T::Result))
                err(cat("`return err` needs a function that returns `T ! E`; `", name, "` returns ", fr->str()), s->pos);
            return ret(s, Stmt::Err, coerce(ex(s->a, fr->err), fr->err, s->a->pos, "the error"));
        }
        if (!s->a) {
            if (fr == VOID) return ret(s, Stmt::None, nullptr);
            if (fr->is(T::Result) && fr->elem == VOID) return ret(s, Stmt::Ok, nullptr);
            err(cat("`", name, "` must return a ", fr->str()), s->pos);
        }
        if (fr == VOID) err(cat("`", name, "` returns nothing, but a value was given"), s->a->pos);
        Expr* v = ex(s->a, fr->is(T::Result) ? fr->elem : fr);
        if (!fr->is(T::Result) || v->ty == fr) return ret(s, Stmt::Value, coerce(v, fr, s->a->pos, "the return value"));
        if (fr->elem == VOID) err(cat("`", name, "` returns `", fr->str(), "`, which carries no value; write `return;`"), s->a->pos);
        return ret(s, Stmt::Ok, coerce(v, fr->elem, s->a->pos, "the return value"));
    }

    Stmt* st_if(Node* s)
    {
        Stmt *first = nullptr, *last = nullptr;
        Meet meet;
        std::set<Local*> start;
        for (bool begun = false;; s = s->c, begun = true) {
            Expr* c = cond(s->a);
            std::set<Local*> before = known;
            if (!begun) start = before;
            facts(c, true, known);
            Stmt* i = make_stmt(S::If, s->pos, c, nullptr, block(s->b));
            meet.way(known, !leaves(s->b));
            known = std::move(before);
            facts(c, false, known);
            if (last) last->s2 = i;
            else first = i;
            last = i;
            if (s->c && s->c->kind == K::If) continue;
            if (s->c) i->s2 = block(s->c);
            meet.way(known, !s->c || !leaves(s->c));
            known = meet.result(start);
            return first;
        }
    }

    Stmt* loop_body(Node* body, const std::vector<Pre>& pre = {}, std::vector<Local*>* locs = nullptr)
    {
        loops++;
        Stmt* b = block(body, pre, locs);
        loops--;
        return b;
    }

    // The body of a loop that can run any number of times.
    Stmt* loop_again(Node* body, const std::vector<Pre>& pre = {}, std::vector<Local*>* locs = nullptr)
    {
        forget(body);
        std::set<Local*> before = known;
        Stmt* b = loop_body(body, pre, locs);
        known = std::move(before);
        return b;
    }

    Stmt* st_loop(Node* s)
    {
        if (!s->a) return make_stmt(S::Loop, s->pos, nullptr, nullptr, loop_again(s->b));
        Expr* n = concretize(ex(s->a), s->a->pos);
        if (!n->ty->is_int()) err(cat("`loop` needs an integer count, found ", n->ty->str()), s->a->pos);
        std::vector<Local*> locs;
        Stmt* body = loop_again(s->b, {{s->name.empty() ? "_" : s->name, n->ty}}, &locs);
        Stmt* l = make_stmt(S::Loop, s->pos, n, nullptr, body);
        l->local = locs[0];
        return l;
    }

    Stmt* st_for(Node* s)
    {
        std::vector<Local*> locs;
        if (s->c) {
            Expr* lo = ex(s->a);
            Expr* hi = ex(s->c);
            const Type* t;
            if (lo->ty == UINT && hi->ty == UINT) {
                auto fits = [&](Expr* e) { return I32->min() <= e->cst->i && e->cst->i <= I32->max(); };
                t = fits(lo) && fits(hi) ? I32 : I64;
            } else {
                t = unify(lo, hi, "..", s->pos);
            }
            if (!t->is_int()) err(cat("a range needs integer bounds, found ", t->str()), s->a->pos);
            lo = coerce(lo, t, s->a->pos), hi = coerce(hi, t, s->c->pos);
            Stmt* body = loop_again(s->b, {{s->name, t}}, &locs);
            Stmt* f = make_stmt(S::ForRange, s->pos, lo, hi, body);
            f->local = locs[0];
            return f;
        }
        Expr* v = deref_container(ex(s->a), s->a->pos);
        if (v->ty != STR && !v->ty->is(T::Slice) && !v->ty->is(T::Array))
            err(cat("can't loop over ", v->ty->str()), s->a->pos, "for a range of numbers write `for i in 0..n`");
        Stmt* body = loop_again(s->b, {{s->name2.empty() ? "_" : s->name2, USIZE}, {s->name, v->ty == STR ? U8 : v->ty->elem}}, &locs);
        Stmt* f = make_stmt(S::ForEach, s->pos, v, nullptr, body);
        f->local2 = locs[0], f->local = locs[1];
        return f;
    }

    Stmt* jump(Node* s, const char* word, S kind)
    {
        if (in_defer) err(cat("`", word, "` can't be used inside `defer`"), s->pos);
        if (!loops) err(cat("`", word, "` outside a loop"), s->pos);
        return make_stmt(kind, s->pos);
    }

    Stmt* st_match(Node* s)
    {
        Expr* v = concretize(ex(s->a), s->a->pos);
        const Type* pt = v->ty->is(T::Opt) ? v->ty->elem : v->ty;
        if (pt->is(T::Ptr) && pt->elem->is(T::Named)) v = deref(v, s->a->pos);
        const Type* t = v->ty;
        if (!t->is_enum() && !t->is(T::Result) && !t->is_int() && !t->is_ref())
            err(cat("can't match on ", t->str()), s->a->pos, "match works on enums, error unions, integers and objects");
        Stmt* m = make_stmt(S::Match, s->pos, v);
        m->on = t->is_enum() ? Stmt::Enum : t->is_int() ? Stmt::Int : t->is_ref() ? Stmt::Class : Stmt::Result;
        std::vector<std::string> covered;
        std::vector<const Decl*> objects;              // the same, for classes; null for `nullptr`
        bool wild = false;
        const std::set<Local*> before = known;
        Meet meet;
        for (auto& arm : s->arms) {
            if (wild) err("this arm can never run: the `_` arm above matches everything", arm.pos);
            Arm a;
            a.pos = arm.pos;
            std::vector<Pre> binds;
            std::vector<std::string> what;
            for (Node* q : arm.pats) {
                if (q->kind == K::PWild) { wild = true; break; }
                if (q->kind == K::PNull || (q->kind == K::PVariant && m->on == Stmt::Class)) object_pattern(q, t, objects, a, binds, what);
                else pattern(q, t, m->on, covered, a, binds, what);
            }
            if (arm.pats.size() > 1 && !binds.empty()) err("an arm with `|` alternatives can't bind payload values", arm.pos);
            Node one;
            Node* body = arm.body;
            if (body->kind != K::Block) {
                one.kind = K::Block;
                one.pos = one.end = body->pos;
                one.list = {body};
                body = &one;
            }
            std::vector<Local*> locs;
            known = before;
            a.body = block(body, binds, &locs);
            meet.way(known, !leaves(arm.body));
            for (size_t i = 0; i < locs.size(); i++) if (locs[i]) a.binds.emplace_back(locs[i], what[i]);
            if (wild) {
                a.wild = true;
                a.names.clear();
                a.ints.clear();
                a.classes.clear();
            }
            m->arms.push_back(std::move(a));
        }
        if (!wild) {
            auto has = [&](const std::string& n) { return std::count(covered.begin(), covered.end(), n) != 0; };
            std::string missing;
            if (m->on == Stmt::Enum) {
                for (auto& q : t->decl->rvariants) if (!has(q.name)) missing += (missing.empty() ? "" : ", ") + q.name;
                if (!missing.empty())
                    err(cat("match on ", t->decl->name, " isn't exhaustive: missing ", missing), s->pos, "add the missing arms, or a `_ =>` arm");
            } else if (m->on == Stmt::Result) {
                for (const char* w : {"ok", "err"}) if (!has(w)) missing += (missing.empty() ? "" : " and ") + std::string(w);
                if (!missing.empty()) err(cat("match on ", t->str(), " isn't exhaustive: missing ", missing), s->pos);
            } else if (m->on == Stmt::Class) {
                if (t->is(T::Opt) && !std::count(objects.begin(), objects.end(), nullptr))
                    err(cat("a match on ", t->str(), " needs a `nullptr =>` arm or a `_ =>` arm"), s->pos);
                if (!std::count(objects.begin(), objects.end(), t->object()->decl))
                    err(cat("a match on ", t->str(), " needs a `_ =>` arm"), s->pos, cat("any class can come from `", t->object()->decl->name, "`"));
            } else {
                err(cat("a match on ", t->str(), " needs a `_ =>` arm"), s->pos);
            }
        }
        known = meet.result(before);
        return m;
    }

    void object_pattern(Node* q, const Type* t, std::vector<const Decl*>& covered, Arm& arm, std::vector<Pre>& binds, std::vector<std::string>& what)
    {
        auto has = [&](const Decl* d) { return std::count(covered.begin(), covered.end(), d) != 0; };
        if (q->kind == K::PNull) {
            if (!t->is(T::Opt)) err(cat("`nullptr` can't match ", t->str()), q->pos);
            if (has(nullptr)) err("`nullptr` is already handled by an earlier arm", q->pos);
            covered.push_back(nullptr);
            arm.classes.push_back(nullptr);
            return;
        }
        std::vector<std::string> path{""};
        for (char c : q->name) {
            if (c == '.') path.emplace_back();
            else path.back() += c;
        }
        const Decl* c = t->object()->decl;
        Decl* d = lookup_type_path(path, q->pos);
        if (d->kind != Decl::Class) err(cat("`", q->name, "` is not a class"), q->pos);
        if (!std::count(d->line.begin(), d->line.end(), c))
            err(cat("a ", c->name, " is never a ", d->name), q->pos, cat("`", d->name, "` doesn't come from `", c->name, "`"));
        for (const Decl* x : d->line)
            if (has(x))
                err(cat("`", q->name, "` is already handled by an earlier arm"), q->pos,
                    x != d ? cat("every ", d->name, " is a ", x->name, "; put `", q->name, "` first") : "");
        covered.push_back(d);
        arm.classes.push_back(d);
        if (!q->flag) return;
        if (q->names.size() != 1) err(cat("`", q->name, "` is one object, so the pattern gives it one name"), q->pos);
        binds.push_back(Pre{q->names[0], p.types.named(d)});
        what.push_back("");
    }

    void pattern(Node* q, const Type* t, Stmt::On on, std::vector<std::string>& covered, Arm& arm, std::vector<Pre>& binds,
                 std::vector<std::string>& what)
    {
        auto cover = [&](const std::string& name) {
            if (std::count(covered.begin(), covered.end(), name)) err(cat("`", name, "` is already handled by an earlier arm"), q->pos);
            covered.push_back(name);
            arm.names.push_back(name);
        };
        if (q->kind == K::PInt) {
            if (on != Stmt::Int) err(cat("an integer pattern can't match ", t->str()), q->pos);
            BigInt n = BigInt::of_u64(q->val);
            if (q->flag) n = -n;
            if (n < t->min() || n > t->max()) err(cat(n, " can never be a ", t->str()), q->pos);
            arm.ints.push_back(n);
        } else if (q->kind == K::PVariant) {
            if (on == Stmt::Result) err("a match on an error union uses `ok(x)` and `err(e)` arms", q->pos);
            if (on != Stmt::Enum) err(cat("`", q->name, "` can't match ", t->str()), q->pos);
            const TypedVariant* v = t->decl->variant(q->name);
            if (!v) err(cat("`", t->decl->name, "` has no variant `", q->name, "`"), q->pos);
            cover(q->name);
            if (!q->flag) return;
            if (q->names.size() != v->fields.size())
                err(cat("`", q->name, "` has ", v->fields.size(), " field(s), but the pattern names ", q->names.size()), q->pos);
            for (size_t i = 0; i < q->names.size(); i++) {
                binds.push_back(Pre{q->names[i], v->fields[i].ty});
                what.push_back(v->fields[i].name);
            }
        } else {
            std::string which = q->kind == K::POk ? "ok" : "err";
            if (on != Stmt::Result) err(cat("`", which, "` patterns match error unions, not ", t->str()), q->pos);
            cover(which);
            const Type* bt = which == "ok" ? t->elem : t->err;
            if (q->name.empty()) return;
            if (bt == VOID && q->name != "_") err("`ok` of a `!E` carries no value; write just `ok`", q->pos);
            binds.push_back(Pre{q->name, bt});
            what.push_back("");
        }
    }

    // ---- flow analysis ----
    bool terminates(Node* s)
    {
        guard.check(s->pos);
        switch (s->kind) {
        case K::Return: return true;
        case K::Block: return std::any_of(s->list.begin(), s->list.end(), [&](Node* x) { return terminates(x); });
        case K::If: return s->c && terminates(s->b) && terminates(s->c);
        case K::Match: return std::all_of(s->arms.begin(), s->arms.end(), [&](SynArm& a) { return terminates(a.body); });
        case K::ExprStmt: return s->a->kind == K::Call && s->a->a->kind == K::Name && s->a->a->name == "panic";
        case K::While: return s->a->kind == K::Bool && s->a->flag && !has_jump(s->b, K::Break);
        case K::Loop: return !s->a && !has_jump(s->b, K::Break);
        case K::DoWhile:                  // `continue` goes to the test, so with one the body's `return` may never be reached
            return !has_jump(s->b, K::Break) && ((terminates(s->b) && !has_jump(s->b, K::Continue))
                                                 || (s->a->kind == K::Bool && s->a->flag != s->flag));
        default: return false;
        }
    }

    bool has_jump(Node* s, K kind)
    {
        guard.check(s->pos);
        if (s->kind == kind) return true;
        if (s->kind == K::Block) return std::any_of(s->list.begin(), s->list.end(), [&](Node* x) { return has_jump(x, kind); });
        if (s->kind == K::If) return has_jump(s->b, kind) || (s->c && has_jump(s->c, kind));
        if (s->kind == K::Match) return std::any_of(s->arms.begin(), s->arms.end(), [&](SynArm& a) { return has_jump(a.body, kind); });
        return false;
    }

    // ---- functions ----
    void function(Decl* f)
    {
        mod = f->mod, cur_fn = f;
        cur_owner = f->has_recv ? find(f->mod->scope, f->recv) : nullptr;
        scopes.assign(1, {});
        loops = in_defer = 0;
        known.clear();
        never_known.clear();
        auto elsewhere = [&](const Node* n) {          // through a pointer, or by `defer`
            if (n->kind == K::Un && n->name == "&" && n->a->kind == K::Name) never_known.insert(n->a->name);
            if (n->kind == K::Defer) assigned(n->a, guard, never_known);
        };
        each_node(f->body, guard, elsewhere);
        Function fn{f, {}, nullptr};
        for (size_t i = 0; i < f->params.size(); i++)
            fn.params.push_back(declare(f->rfields[i].name, f->rfields[i].ty, false, f->params[i].pos));
        fn.body = statements(f->body);
        const Type* fr = f->rret;
        if (fn.body->flag && fr != VOID && !(fr->is(T::Result) && fr->elem == VOID))
            err(cat("`", f->name, "` can reach its end without returning a ", fr->str()), f->body->end);
        p.functions.push_back(std::move(fn));
    }
};

}  // namespace

void check(Program& p, const std::string& path, const std::string& id, const std::string& text, Loader& loader,
           const StackGuard& guard, bool need_main)
{
    Checker(p, loader, guard).run(path, id, text, need_main);
}

}  // namespace cb
