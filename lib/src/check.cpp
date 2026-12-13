// The checker: from a syntax tree to the typed tree, or a CompileError. The model is cflat/check.py, and the functions
// here have the same names and order.
#include <algorithm>
#include <cmath>
#include <functional>
#include <set>
#include <unordered_map>

#include "tree.hpp"

namespace cb {
namespace {

const std::set<std::string> BUILTINS = {"print", "println", "panic", "assert", "alloc", "free", "sizeof", "reinterpret", "pin", "unpin", "malloc", "format"};
const std::map<std::string, const char*> C_TYPE_HINTS = {
    {"char", "use u8 for bytes"}, {"short", "use i16"}, {"unsigned", "use u32"}, {"double", "use f64"},
    {"float", "use f32"}, {"size_t", "use usize"}, {"string", "use str"}, {"String", "use str"}, {"boolean", "use bool"}};
const char* const NO_NULL = "the pointer to nothing is `nullptr`, and a pointer that may be nullptr has a type like ?*Node";
const std::map<std::string, std::string> NAME_HINTS = {
    {"null", NO_NULL},
    {"NULL", NO_NULL},
    {"printf", "use print/println; their format strings are checked at compile time"},
    {"delete", "C♭ has no `delete`; use `free(p)`, or let it go out of scope"},
    {"calloc", "use alloc(T, n) for a []T, or malloc(n) for so many bytes; both are zeroed"}};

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

// Does a t hold objects or slices, or lead to memory that does? Those are counted, so nobody may see that memory as something else.
bool holds_counted(const Type* t, std::set<const Type*>& seen)
{
    if (t->is_view() || t->is_class()) return true;
    if (!seen.insert(t).second) return false;
    auto any = [&](const std::vector<TypedField>& fs) {
        return std::any_of(fs.begin(), fs.end(), [&](const TypedField& f) { return holds_counted(f.ty, seen); });
    };
    if (t->is(T::Named))
        return any(t->decl->rfields) || std::any_of(t->decl->rvariants.begin(), t->decl->rvariants.end(),
                                                    [&](const TypedVariant& v) { return any(v.fields); });
    return (t->elem && holds_counted(t->elem, seen)) || (t->err && holds_counted(t->err, seen))
        || std::any_of(t->params.begin(), t->params.end(), [&](const Type* q) { return holds_counted(q, seen); });
}
bool holds_counted(const Type* t)
{
    std::set<const Type*> seen;
    return holds_counted(t, seen);
}

bool refers(const Type* t) { return t->is_class() || t->is(T::Slice) || t->is(T::Ptr); }        // what `const` can be said of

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
    const Type *VOID, *BOOL, *STR, *I32, *I64, *U8, *U16, *U64, *USIZE, *F32, *F64, *UINT, *UFLOAT, *NULLT, *RAW;

    Checker(Program& prog, Loader& l, const StackGuard& g) : p(prog), loader(l), guard(g)
    {
        VOID = prim(T::Void), BOOL = prim(T::Bool), STR = prim(T::Str), I32 = prim(T::I32), I64 = prim(T::I64);
        U8 = prim(T::U8), U16 = prim(T::U16), U64 = prim(T::U64), USIZE = prim(T::Usize), F32 = prim(T::F32);
        F64 = prim(T::F64), UINT = prim(T::IntLiteral), UFLOAT = prim(T::FloatLiteral), NULLT = prim(T::NullLiteral);
        RAW = p.types.raw();
    }

    const Type* prim(T t) { return p.types.prim(t); }
    const Type* just_read() { return p.types.slice(VOID, true); }        // what is expected of a slice that is only looked at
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
        while (!queue.empty()) {
            Decl* f = queue.front();
            queue.pop_front();
            told(f, [&] { function(f); });
        }
        for (auto& it : extra) {
            Module* m = it->mod;
            m->items.push_back(std::move(it));
        }
        taken_over();
        only_read();
        if (const Decl* f = find(p.entry->scope, "main")) if (!f->tparams.empty()) err("`main` can't be generic", f->pos);
        if (need_main) check_main(p.entry);
        check_sizes();
        for (auto& x : made) {
            p.functions.push_back(x.second);
            x.second.decl->mod->items.push_back(std::move(x.first));
        }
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
                if (it->kind == Decl::Class && m->unmanaged)
                    err("an `unmanaged` file can't have classes", it->pos, "objects are counted; use a `struct`, or put the class in another file");
                if (it->kind == Decl::Fn && it->has_recv) continue;
                if (BUILTINS.count(it->name)) err(cat("`", it->name, "` is a builtin and can't be redefined"), it->pos);
                if (p.types.prim(it->name) || alias(it->name) || it->name == "rawptr")
                    err(cat("`", it->name, "` is a builtin type and can't be redefined"), it->pos);
                auto prev = m->scope.find(it->name);
                if (prev != m->scope.end())
                    err(cat("`", it->name, "` is already defined in this module"), it->pos,
                        cat("first defined on line ", prev->second->pos.line));
                if (m->imports.count(it->name))
                    err(cat("`", it->name, "` clashes with the imported module of the same name"), it->pos);
                m->scope[it->name] = it;
            }
        std::vector<Decl*> methods;
        for (auto& m : p.modules) set_aside(m.get(), methods);
        std::vector<Decl*> classes;
        for (auto& m : p.modules) for (auto& it : m->items) if (it->kind == Decl::Class) classes.push_back(it.get());
        std::vector<Decl*> order = classes;
        kinds(order);
        for (auto& m : p.modules) {
            mod = m.get();
            for (auto& it : m->items) {
                content(it.get());
            }
        }
        for (Decl* d : order) {
            if (const Decl* q = d->parent) {
                for (auto& f : d->params) {
                    if (const TypedField* old = q->field(f.name))
                        err(cat("`", q->info[size_t(old - q->rfields.data())].owner->name, "`, which `", d->name, "` comes from, already has a field `",
                                f.name, "`"), f.pos);
                    if (q->props.count(f.name))
                        err(cat("`", q->props.at(f.name)->info.owner->name, "`, which `", d->name, "` comes from, already has a property `", f.name, "`"), f.pos);
                }
                d->rfields.insert(d->rfields.begin(), q->rfields.begin(), q->rfields.end());
                d->info.insert(d->info.begin(), q->info.begin(), q->info.end());
            }
            properties(d);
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
        for (Decl* f : methods) {
            mod = f->mod;
            generic_method(f);
        }
        for (Decl* d : order) virtuals(d);
        for (auto& m : p.modules)
            for (auto& it : m->items) {
                if (it->kind == Decl::Global) ensure_global(it.get());
                else if (it->kind == Decl::Extern) p.setup.push_back(it.get());
                else if (it->kind == Decl::Class) defaults(it.get());
            }
        registered = true;
        for (auto& x : unfinished) finish(x.first, x.second);
    }

    // The types of what is in a struct, enum or class, and whom it trusts.
    void content(Decl* it)
    {
        if (it->kind == Decl::Struct || it->kind == Decl::Class) {
            it->rfields = typed_fields(it->params);
            it->trusted = friends(it->friends);
            for (auto& i : it->info) {
                i.trusted = friends(i.may);
                i.owner = it;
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

    // ========================================================================
    // Generics: each use with other types is a declaration of its own, checked as if it had been written like that
    // ========================================================================
    using Env = std::map<std::string, const Type*>;
    const Env no_env;
    const Env* env = &no_env;                          // in a generic: the name of each of its types, and what it is here
    std::map<std::pair<const Decl*, std::vector<const Type*>>, Decl*> instances;
    std::vector<std::unique_ptr<Decl>> extra;          // these, in the order they were made, with their functions
    std::deque<Decl*> queue;                           // the functions of theirs that are still to be checked
    std::vector<std::pair<Decl*, std::vector<Decl*>>> unfinished;      // the ones that are waiting until everything is registered
    bool registered = false;

    // Takes the generics out of the module's items. Their functions go with them. `methods`: the generic functions of types that aren't.
    void set_aside(Module* m, std::vector<Decl*>& methods)
    {
        std::map<std::string, Decl*> types;
        for (auto& it : m->items) if (is_type(it.get()) && !it->tparams.empty()) types[it->name] = it.get();
        for (auto& it : m->items)
            if (is_type(it.get()) && !it->tparams.empty() && it->kind == Decl::Class && (!it->parent_name.path.empty() || !it->like_names.empty()))
                err("a generic class can't have a parent or be like another class", it->pos, "a field of that class can do it");
        std::vector<std::unique_ptr<Decl>> items = std::move(m->items);
        m->items.clear();
        for (auto& it : items) {
            Decl* t = it->kind == Decl::Fn && it->has_recv ? find(types, it->recv) : nullptr;
            if (t) {
                if (it->virt != Decl::NotVirtual) err("a generic class can't have virtual functions, because no class can come from it", it->pos);
                if (it->access.empty() && t->kind == Decl::Class)
                    err("the functions of a class are written inside it", it->pos, cat("move `", it->name, "` into `class ", it->recv, " { }`"));
                t->fns.push_back(it.get());
                m->generics.push_back(std::move(it));
            } else if (!it->tparams.empty()) {
                if (it->kind == Decl::Fn && it->has_recv) {
                    if (it->virt != Decl::NotVirtual) err("a virtual function can't be generic", it->pos);
                    methods.push_back(it.get());
                }
                m->generics.push_back(std::move(it));
            } else {
                m->items.push_back(std::move(it));
            }
        }
    }

    static int nesting(const Type* t)                  // how deep the types of generics are inside each other
    {
        if (t->is(T::Ptr) || t->is(T::Slice) || t->is(T::Array) || t->is(T::Opt)) return 1 + nesting(t->elem);
        int n = 0;
        if (t->is(T::Named)) {
            for (const Type* a : t->decl->targs) n = std::max(n, nesting(a));
            return n + 1;
        }
        return 0;
    }
    Env type_env(const Decl* d, const std::vector<const Type*>& args, Pos pos)
    {
        if (args.size() != d->tparams.size()) err(cat("`", d->name, "` takes ", d->tparams.size(), " type(s), got ", args.size()), pos);
        if (has(args, VOID)) err(cat("`", d->name, "` can't be used with void"), pos);
        if (extra.size() > 5000 || std::any_of(args.begin(), args.end(), [](const Type* a) { return nesting(a) > 20; }))
            err(cat("`", d->name, "` needs itself with ever bigger types, without end"), pos);
        Env out = d->env;
        for (size_t i = 0; i < args.size(); i++) out[d->tparams[i]] = args[i];
        return out;
    }
    static std::string with_types(const Decl* d, const std::vector<const Type*>& args)
    {
        std::string s = d->name + "<";
        for (size_t i = 0; i < args.size(); i++) s += (i ? ", " : "") + args[i]->str();
        return s + ">";
    }
    static std::string example(const Decl* d)          // `List<i32>`
    {
        std::string s = d->name + "<i32";
        for (size_t i = 1; i < d->tparams.size(); i++) s += ", i32";
        return s + ">";
    }
    [[noreturn]] void needs_types(const Decl* d, Pos pos) { err(cat("`", d->name, "` needs its types, as in `", example(d), "`"), pos); }

    // check(), for something that was made of a generic. An error in it has to say with which types, and where they come from.
    template <class F> void told(const Decl* d, F check)
    {
        try {
            check();
        } catch (CompileError& e) {
            if (!e.told) {
                std::string where = cat("in `", d->has_recv ? d->recv + "." : "", d->name, "`, which is used at ",
                                        base_name(p.sources[size_t(d->used.file)].path), ":", d->used.line);
                e.note = e.note.empty() ? where : e.note + "\n  note: " + where;
                e.told = true;
            }
            throw;
        }
    }
    struct Where { Module* mod; const Env* env; };
    std::vector<const Type*> types_of(const std::vector<Node*>& list)
    {
        std::vector<const Type*> out;
        for (Node* n : list) out.push_back(rtype(n));
        return out;
    }

    // A generic struct, enum or class with these types.
    Decl* instance(Decl* t, const std::vector<const Type*>& args, Pos pos)
    {
        guard.check(pos);
        auto known_one = instances.find({t, args});
        if (known_one != instances.end()) return known_one->second;
        Env types = type_env(t, args, pos);
        extra.push_back(std::make_unique<Decl>(*t));
        Decl* d = extra.back().get();
        d->name = with_types(t, args);
        while (t->mod->scope.count(d->name)) d->name += "'";             // types of two modules can have one name
        d->tparams.clear();
        d->fns.clear();
        d->origin = t;
        d->targs = args;
        d->used = pos;
        instances[{t, args}] = t->mod->scope[d->name] = d;
        types[t->name] = p.types.named(d);             // its own name, without types, is itself
        d->env = types;
        std::vector<std::unique_ptr<Decl>> owned;
        std::vector<Decl*> fns;
        std::map<const Decl*, Decl*> copies;
        auto same = [&](const Prop* q) -> const Prop* {
            for (size_t i = 0; i < t->properties.size(); i++) if (&t->properties[i] == q) return &d->properties[i];
            return q;
        };
        auto given = [&](Node* n) {                    // the type of a property that its `get` and `set` have
            if (!n || n->kind != K::TProp) return n;
            p.nodes.push_back(*n);
            p.nodes.back().prop = same(n->prop);
            return &p.nodes.back();
        };
        for (const Decl* g : t->fns) {
            owned.push_back(std::make_unique<Decl>(*g));
            Decl* f = owned.back().get();
            copies[g] = f;
            f->recv = d->name;
            f->env = types;
            f->used = pos;
            for (auto& q : f->params) q.node = given(q.node);
            f->ret = given(f->ret);
            fns.push_back(f);
        }
        auto copied = [&](Decl* g) { return g ? copies.at(g) : nullptr; };
        d->end = copied(d->end);
        d->cloner = copied(d->cloner);
        for (auto& q : d->properties) q.get = copied(q.get), q.set = copied(q.set);
        Where before{mod, env};
        mod = t->mod, env = &d->env;
        if (d->kind == Decl::Class) d->line = d->children = d->heirs = d->kinds = {d};
        std::vector<Decl*> real;
        told(d, [&] {
            content(d);
            if (d->kind == Decl::Class) properties(d);
            for (Decl* f : fns) {
                mod = t->mod;
                if (f->tparams.empty()) signature(f);
                else generic_method(f);
            }
            if (d->kind == Decl::Class) virtuals(d);
        });
        mod = before.mod, env = before.env;
        for (auto& f : owned) {
            if (f->tparams.empty()) {
                real.push_back(f.get());
                extra.push_back(std::move(f));
            } else {
                t->mod->generics.push_back(std::move(f));
            }
        }
        if (registered) finish(d, real);
        else unfinished.emplace_back(d, real);
        return d;
    }
    void finish(Decl* d, const std::vector<Decl*>& fns)
    {
        if (d->kind == Decl::Class) told(d, [&] { defaults(d); });
        for (Decl* f : fns) {                          // the others are checked if something uses them
            f->waiting = true;
            if (f->name.find('.') != std::string::npos || f->name == "~") need(f);
        }
    }
    void need(Decl* f)
    {
        if (!f->waiting) return;
        f->waiting = false;
        queue.push_back(f);
    }

    void generic_method(Decl* f)
    {
        Decl* recv = find(mod->scope, f->recv);
        if (!recv || !is_type(recv)) err(cat("`", f->recv, "` is not a struct or enum declared in this module"), f->pos, "methods live in the same module as their type");
        if (recv->methods.count(f->name)) err(cat("`", f->recv, "` already has a method `", f->name, "`"), f->pos);
        recv->methods[f->name] = f;
        if (recv->kind == Decl::Class) recv->own.push_back(f);
        if (f->params.empty() || f->params[0].name != "self") return;
        const Node* t = f->params[0].node;
        f->self_kind = t && t->kind == K::TPtr ? Decl::SelfPointer : Decl::SelfValue;
        f->rfields = {TypedField{"self", p.types.named(recv, recv->kind == Decl::Class && f->promise)}};
    }

    // A generic function with these types.
    Decl* fn_instance(Decl* g, const std::vector<const Type*>& args, Pos pos)
    {
        Decl*& f = instances[{g, args}];
        if (f) return f;
        Env types = type_env(g, args, pos);
        extra.push_back(std::make_unique<Decl>(*g));
        Decl* made_one = f = extra.back().get();
        made_one->name = with_types(g, args);
        made_one->tparams.clear();
        made_one->rfields.clear();
        made_one->self_kind = Decl::NoSelf;
        made_one->env = types;
        made_one->origin = g;
        made_one->used = pos;
        Where before{mod, env};
        mod = g->mod, env = &made_one->env;
        told(made_one, [&] { signature(made_one); });
        mod = before.mod, env = before.env;
        queue.push_back(made_one);
        return made_one;
    }

    // The types for a generic function, from what it is called with. Leaves the arguments in `given`, checked.
    std::vector<const Type*> infer(Decl* f, const std::vector<Node*>& args, Pos pos, bool bound_self, std::vector<Expr*>& given)
    {
        size_t skip = bound_self ? 1 : 0, want = f->params.size() - skip;
        std::string shown = f->has_recv ? f->recv + "." + f->name : f->name;
        if (args.size() != want) err(cat("`", shown, "` takes ", want, " argument(s), got ", args.size()), pos);
        Env types;
        struct Late { const Node* type; Expr* v; Pos pos; };
        std::vector<Late> late;                        // a literal is what the others want
        for (size_t i = 0; i < args.size(); i++) {
            Node* pt = f->params[i + skip].node;
            if (!pt) continue;
            bool open_one = false;
            auto look = [&](const Node* n) { open_one = open_one || (n->kind == K::TName && has(f->tparams, n->names[0]) && !types.count(n->names[0])); };
            each_node(pt, guard, look);
            if (!open_one) {
                Env all = f->env;
                for (auto& x : types) all[x.first] = x.second;
                Where before{mod, env};
                mod = f->mod, env = &all;
                const Type* t = rtype(pt);
                mod = before.mod, env = before.env;
                given[i] = ex(args[i], t);
                continue;
            }
            const Type* read = nullptr;                // a slice or an address that is only going to be read
            if (pt->kind == K::TConst && args[i]->kind == K::SliceOf) read = just_read();
            else if (pt->kind == K::TConst && args[i]->kind == K::Un && args[i]->name == "&") read = p.types.ptr(VOID, true);
            Expr* v = given[i] = ex(args[i], read);
            if (v->ty == UINT || v->ty == UFLOAT || v->ty == NULLT) late.push_back(Late{pt, v, args[i]->pos});
            else match_type(f, pt, v->ty, types);
        }
        for (auto& x : late) if (x.v->ty != NULLT) match_type(f, x.type, concretize(x.v, x.pos)->ty, types);
        std::vector<const Type*> out;
        for (auto& name : f->tparams) {
            if (!types.count(name)) err(cat("can't tell what `", name, "` is in `", shown, "`"), pos, cat("say it: `", example(f), "(...)`"));
            out.push_back(types.at(name));
        }
        return out;
    }
    // What the types of f have to be, if n is to be a t.
    void match_type(const Decl* f, const Node* n, const Type* t, Env& types)
    {
        guard.check(n->pos);
        switch (n->kind) {
        case K::TName: if (n->names.size() == 1 && has(f->tparams, n->names[0])) types.emplace(n->names[0], t); return;
        case K::TConst: match_type(f, n->a, t->constant() ? p.types.plain(t) : t, types); return;
        case K::TOpt: match_type(f, n->a, t->is(T::Opt) ? t->elem : t, types); return;
        case K::TSlice: if (t->is(T::Slice)) match_type(f, n->a, t->elem, types); return;
        case K::TPtr: if (t->is(T::Ptr)) match_type(f, n->a, t->elem, types); return;
        case K::TArray: if (t->is(T::Array)) match_type(f, n->a, t->elem, types); return;
        case K::TResult:
            if (!t->is(T::Result)) return;
            match_type(f, n->a, t->elem, types);
            match_type(f, n->b, t->err, types);
            return;
        case K::TFn:
            if (!t->is(T::Fn) || n->list.size() != t->params.size()) return;
            for (size_t i = 0; i < n->list.size(); i++) match_type(f, n->list[i], t->params[i], types);
            if (n->a) match_type(f, n->a, t->elem, types);
            return;
        case K::TInst: {
            if (!t->is(T::Named) || !t->decl->origin) return;
            Module* before = mod;
            mod = f->mod;
            const Decl* g = lookup_type_path(n->names, n->pos, true);
            mod = before;
            if (t->decl->origin == g)
                for (size_t i = 0; i < std::min(n->list.size(), t->decl->targs.size()); i++) match_type(f, n->list[i], t->decl->targs[i], types);
            return;
        }
        default: return;
        }
    }

    // The function that is named here, if one is.
    Decl* fn_of(Node* e)
    {
        Decl* d = nullptr;
        if (e->kind == K::Name && !lookup_local(e->name)) {
            d = find(mod->scope, e->name);
        } else if (e->kind == K::Field) {
            Target t = path_target(e->a);
            if (t.module) {
                d = find(t.module->scope, e->name);
                if (d) check_pub(d, e->pos);
            } else if (t.type) {
                d = find(t.type->methods, e->name);
                if (d) check_method(t.type, d, e->pos);
            }
        }
        return d && d->kind == Decl::Fn ? d : nullptr;
    }
    Expr* ex_inst(Node* e)
    {
        Decl* d = fn_of(e->a);
        if (!d || d->tparams.empty()) err("this isn't a generic function", e->pos);
        std::vector<const Type*> types = types_of(e->list);
        return fn_value(fn_instance(d, types, e->pos), e->pos);
    }

    static std::string join(const std::vector<std::string>& path)
    {
        std::string s;
        for (auto& w : path) s += (s.empty() ? "" : ".") + w;
        return s;
    }

    // ========================================================================
    // What belongs to an object (SPEC K-28 to K-36). The model is cflat/members.py, which says what each of these does.
    // ========================================================================
    template <class V, class E> static bool has(const V& v, const E& x) { return std::find(v.begin(), v.end(), x) != v.end(); }
    template <class V, class E> static void add(V& v, const E& x) { if (!has(v, x)) v.push_back(x); }
    static int open(const std::string& access) { return access == "private" ? 0 : access == "protected" ? 1 : 2; }
    static Decl* owner(const Decl* f) { return find(f->mod->scope, f->recv); }
    static const FieldInfo* info_of(const Decl* d, const std::string& name)       // as the class that declares it has it
    {
        const TypedField* f = d->field(name);
        if (!f) return nullptr;
        const Decl* o = d->info[size_t(f - d->rfields.data())].owner;
        return &o->info[size_t(o->field(name) - o->rfields.data())];
    }
    static std::vector<Decl*> bases(const Decl* d)
    {
        std::vector<Decl*> out;
        if (d->parent) out.push_back(d->parent);
        out.insert(out.end(), d->likes.begin(), d->likes.end());
        return out;
    }
    static Pos like_pos(const Decl* d, const Decl* c) { return d->like_names[size_t(std::find(d->likes.begin(), d->likes.end(), c) - d->likes.begin())].pos; }

    // ---- which class is what ----
    void kinds(std::vector<Decl*>& classes)            // and puts them in order, each after those it is made of
    {
        for (Decl* d : classes) {
            mod = d->mod;
            if (!d->parent_name.path.empty()) {
                d->parent = lookup_type_path(d->parent_name.path, d->parent_name.pos);
                if (d->parent->kind != Decl::Class)
                    err(cat("`", join(d->parent_name.path), "` is not a class, so it can't be a parent"), d->parent_name.pos);
            }
            for (auto& n : d->like_names) {
                Decl* c = lookup_type_path(n.path, n.pos);
                if (c->kind != Decl::Class) err(cat("`", join(n.path), "` is not a class, so nothing can be like it"), n.pos);
                if (has(d->likes, c)) err(cat("`", c->name, "` is there twice"), n.pos);
                d->likes.push_back(c);
            }
        }
        for (Decl* d : classes) {
            d->line = {d};
            for (Decl* c = d->parent; c; c = c->parent) {
                if (c == d) err(cat("`", d->name, "` would be its own parent"), d->pos);
                if (has(d->line, c)) break;            // the error is in another class
                d->line.push_back(c);
            }
        }
        std::vector<Decl*> order;
        std::map<Decl*, int> state;
        std::function<void(Decl*)> visit = [&](Decl* d) {
            guard.check(d->pos);
            if (state[d] == 2) return;
            if (state[d] == 1) err(cat("`", d->name, "` would be like itself"), d->pos);
            state[d] = 1;
            for (Decl* c : bases(d)) visit(c);
            state[d] = 2;
            d->kinds = d->line;
            for (Decl* c : d->likes)
                if (has(d->line, c)) err(cat("a `", d->name, "` already is a `", c->name, "`, because it comes from it"), like_pos(d, c));
            for (Decl* c : d->line) for (Decl* x : c->likes) for (Decl* k : x->kinds) add(d->kinds, k);
            order.push_back(d);
        };
        for (Decl* d : classes) visit(d);
        for (Decl* d : classes) {
            for (Decl* c : d->line) c->children.push_back(d);
            for (Decl* c : d->kinds) c->heirs.push_back(d);
        }
        classes = order;
    }

    // ---- properties, and answers ----
    using Given = std::map<FieldKey, Prop*>;
    void properties(Decl* d)
    {
        mod = d->mod;
        if (d->parent) d->props = d->parent->props;
        Given given;
        for (Prop& q : d->properties) {
            q.info.owner = d;
            q.info.trusted = friends(q.info.may);
            const std::string& name = q.path.back();
            if (!q.target.empty()) {
                const FieldInfo* i = info_of(d, q.target);
                if (!i) err(cat("`", d->name, "` has no field `", q.target, "`"), q.tpos, "a property names a field, or has a `get`: `property x: f64 { get { return ...; } }`");
                if (i->owner != d && i->access == "private") err(cat("`", q.target, "` is private in class `", i->owner->name, "`"), q.tpos);
            }
            if (q.path.size() == 1) {
                const FieldInfo* i = info_of(d, name);
                if (!i && d->props.count(name)) i = &d->props.at(name)->info;
                if (i)
                    err(i->owner == d ? cat("`", d->name, "` already has a field or property `", name, "`")
                        : cat("`", i->owner->name, "`, which `", d->name, "` comes from, already has a field or property `", name, "`"), q.pos);
                q.ty = q.target.empty() ? rtype(q.type) : d->field(q.target)->ty;
                if (q.ty == VOID) err("a property can't be void", q.pos);
                d->props[name] = &q;
                continue;
            }
            std::vector<std::string> path(q.path.begin(), q.path.end() - 1);
            Decl* c = lookup_type_path(path, q.pos);
            std::string shown = c->name + "." + name;
            if (c->kind != Decl::Class || !has(d->kinds, c))
                err(cat("`", d->name, "` isn't like `", c->name, "`, so it doesn't answer for it"), q.pos,
                    c->kind == Decl::Class ? cat("write `class ", d->name, " like ", c->name, "`") : "");
            const FieldInfo* i = info_of(c, name);
            if (!i) err(cat("class `", c->name, "` has no field `", name, "`"), q.pos, c->props.count(name) ? "it is a property, which works by itself" : "");
            Decl* o = i->owner;
            if (has(d->line, o))
                err(cat("`", shown, "` is a field that `", d->name, "` has itself", o != d ? ", from `" + o->name + "`" : ""), q.pos);
            if (d->parent && has(d->parent->kinds, o))
                err(cat("`", d->parent->name, "`, which `", d->name, "` comes from, already answers for `", shown, "`"), q.pos);
            if (given.count({o, name})) err(cat("`", shown, "` is answered twice"), q.pos);
            q.ty = c->field(name)->ty;
            if (!q.target.empty() && d->field(q.target)->ty != q.ty)
                err(cat("`", shown, "` is a ", q.ty->str(), ", and `", q.target, "` a ", d->field(q.target)->ty->str()), q.tpos);
            given[{o, name}] = &q;
        }
        if (d->parent) d->answers = d->parent->answers;
        for (Decl* c : d->likes)
            for (Decl* o : c->kinds) {
                if (has(d->line, o) || (d->parent && has(d->parent->kinds, o))) continue;
                for (size_t i = 0; i < o->rfields.size(); i++) if (o->info[i].owner == o) answer(d, o, o->rfields[i].name, given, c);
            }
    }

    static Ans field_answer(const FieldInfo* i, const std::string& name) { return Ans{{i->owner, name}, nullptr, nullptr, {i}, i}; }
    static Ans prop_answer(const Prop* q)
    {
        if (q->target.empty()) return Ans{{nullptr, ""}, q->get, q->set, {&q->info}, &q->info};
        const FieldInfo* i = info_of(q->info.owner, q->target);
        return Ans{{i->owner, q->target}, nullptr, nullptr, {&q->info, i}, &q->info};
    }

    Ans answer(Decl* d, Decl* o, const std::string& name, const Given& given, Decl* c)
    {
        guard.check(d->pos);
        auto known_answer = d->answers.find({o, name});
        if (known_answer != d->answers.end()) return known_answer->second;
        const Type* ty = o->field(name)->ty;
        std::string shown = o->name + "." + name;
        Ans a;
        auto g = given.find({o, name});
        if (g != given.end()) {
            a = prop_answer(g->second);
        } else {
            std::vector<Ans> via;                      // a class that it is like can be like o too, and has an answer
            for (Decl* b : d->likes) {
                if (!has(b->kinds, o) || has(b->line, o)) continue;
                Ans x = b->answers.at({o, name});
                if (x.field.first && !has(d->line, x.field.first)) {
                    Ans y = answer(d, x.field.first, x.field.second, given, b);
                    y.rules.insert(y.rules.end(), x.rules.begin(), x.rules.end());
                    y.seen = x.seen;
                    x = y;
                }
                if (std::none_of(via.begin(), via.end(), [&](const Ans& y) { return x.same(y); })) via.push_back(x);
            }
            if (via.size() > 1) err(cat("`", d->name, "` has two answers for `", shown, "`"), like_pos(d, c), cat("say which: `property ", shown, " = ...;`"));
            const FieldInfo* mine = info_of(d, name);
            const Prop* prop = !mine && d->props.count(name) ? d->props.at(name) : nullptr;
            if (prop) mine = &prop->info;
            if (!via.empty()) {
                a = via[0];
            } else if (!mine) {
                err(cat("`", d->name, "` is like `", c->name, "`, and has nothing for `", shown, "`, which is a ", ty->str()), like_pos(d, c),
                    cat("add a field `", name, ": ", ty->str(), "`, or say what answers: `property ", shown, " = ...;`"));
            } else {
                const Type* t = prop ? prop->ty : d->field(name)->ty;
                if (t != ty)
                    err(cat("`", name, "` is a ", t->str(), " in `", d->name, "` and a ", ty->str(), " in `", o->name, "`, so it can't answer for that"), like_pos(d, c),
                        cat("say what does: `property ", shown, " = ...;`"));
                const std::string& theirs = info_of(o, name)->access;
                if (open(mine->access) < open(theirs))
                    err(cat("`", name, "` is ", mine->access, " in `", d->name, "` and ", theirs, " in `", o->name, "`"), like_pos(d, c),
                        cat("if it may be read as `", shown, "`, say so: `property ", shown, " = ", name, ";`"));
                a = prop ? prop_answer(prop) : field_answer(mine, name);
            }
        }
        return d->answers[{o, name}] = a;
    }

    // ---- functions ----
    static std::vector<Decl*> nearest(const std::vector<Decl*>& fs)      // those that no other one replaces
    {
        std::vector<Decl*> out;
        for (Decl* f : fs)
            if (std::none_of(fs.begin(), fs.end(), [&](Decl* g) { return g != f && has(owner(g)->kinds, owner(f)); })) out.push_back(f);
        return out;
    }
    void new_slot(Decl* f)
    {
        f->slot = p.roots.size();
        f->root = f;
        f->roots = {f};
        p.roots.push_back(f);
    }
    static std::string listed(const std::vector<Decl*>& ds, bool recv)
    {
        std::string s;
        for (const Decl* d : ds) s += cat(s.empty() ? "`" : " and `", recv ? d->recv : d->name, "`");
        return s;
    }

    void virtuals(Decl* d)
    {
        const Decl* q = d->parent;
        std::vector<Decl*> from = bases(d);
        std::map<size_t, Decl*> mine;
        for (Decl* f : d->own) {
            Decl* old = q ? find(q->methods, f->name) : nullptr;
            if (old && old->virt == Decl::NotVirtual)
                err(cat("`", old->recv, "`, which `", d->name, "` comes from, already has a function `", f->name, "`"), f->pos,
                    "it could be replaced if it were `virtual` there");
            std::vector<Decl*> olds, plain;
            for (Decl* b : from)
                if (Decl* o = find(b->methods, f->name)) {
                    if (o->virt != Decl::NotVirtual) add(olds, o);
                    else if (o->access != "private") add(plain, o);
                }
            plain = nearest(plain);
            if (olds.empty()) {
                if (plain.size() == 1)
                    err(cat("`", plain[0]->recv, "`, which `", d->name, "` is like, already has a function `", f->name, "`"), f->pos,
                        "it could be replaced if it were `virtual` there");
                if (f->virt == Decl::Override)
                    err(cat("`", f->name, "` overrides nothing: ",
                            !plain.empty() ? "it isn't virtual in " + listed(plain, true)
                            : from.empty() ? cat("`", d->name, "` has no parent")
                            : cat(listed(from, false), from.size() == 1 ? " has" : " have", " no function `", f->name, "`")), f->pos);
                if (f->virt == Decl::Virtual) {
                    if (f->self_kind == Decl::NoSelf) err("a virtual function needs `self`: the object decides which version runs", f->pos);
                    new_slot(f);
                    mine[f->slot] = f;
                }
                continue;
            }
            old = olds[0];
            if (f->virt != Decl::Override)
                err(cat("`", f->name, "` is virtual in `", old->recv, "`; write `override fn ", f->name, "` to replace it"), f->pos);
            f->roots.clear();
            for (Decl* o : olds) {
                if (o->final) err(cat("`", f->name, "` is final in `", o->recv, "`, so `", d->name, "` can't replace it"), f->pos);
                if (o->promise && !f->promise)
                    err(cat("`", f->name, "` is `const` in `", o->recv, "`, so what replaces it has to be `const` too"), f->pos,
                        "who calls it counts on the promise to change nothing of the object");
                std::vector<const Type*> a, b;
                for (size_t i = 1; i < f->rfields.size(); i++) a.push_back(f->rfields[i].ty);
                for (size_t i = 1; i < o->rfields.size(); i++) b.push_back(o->rfields[i].ty);
                if (f->self_kind == Decl::NoSelf || f->rret != o->rret || a != b)
                    err(cat("`", f->name, "` has to take and return the same as the one it overrides: ", p.types.fn(b, o->rret)->str(),
                            ", after `self`"), f->pos);
                if (f->said && f->access != o->access)
                    err(cat("`", f->name, "` is ", o->access, " in `", o->recv, "`, and that can't change"), f->pos);
                if (o->access != old->access)
                    err(cat("`", f->name, "` is ", old->access, " in `", old->recv, "` and ", o->access, " in `", o->recv, "`, so no function can replace both"), f->pos);
                for (Decl* r : o->roots) add(f->roots, r);
            }
            f->access = old->access;
            f->root = f->roots[0];
            f->slot = f->root->slot;
            for (Decl* r : f->roots) mine[r->slot] = f;
        }
        std::map<size_t, std::vector<Decl*>> versions;
        for (Decl* b : from) for (auto& s : b->slots) add(versions[s.first], s.second);
        d->slots = mine;
        for (auto& v : versions) if (!mine.count(v.first)) d->slots[v.first] = one_of(d, v.second);
        for (Decl* b : from)
            for (auto& m : b->methods) {
                const std::string& name = m.first;
                if (d->methods.count(name) || name == "~") continue;
                std::vector<Decl*> fs, seen;
                for (Decl* x : from) if (Decl* f = find(x->methods, name)) add(fs, f);
                Decl* old = q ? find(q->methods, name) : nullptr;
                if (old && old->virt == Decl::NotVirtual) fs = {old};        // it can't be replaced, so this stays what the name means
                for (Decl* f : fs) if (f->virt != Decl::NotVirtual || f->access != "private" || has(d->line, owner(f))) seen.push_back(f);
                if (seen.empty()) seen = {fs[0]};
                d->methods[name] = one_of(d, seen);
            }
        for (Prop& x : d->properties)
            if (x.path.size() == 1 && d->methods.count(x.path[0])) err(cat("`", d->name, "` already has a function `", x.path[0], "`"), x.pos);
    }
    Decl* one_of(const Decl* d, const std::vector<Decl*>& all)
    {
        std::vector<Decl*> fs = nearest(all);
        if (fs.size() > 1) {
            const Decl *a = fs[0], *b = fs[1];
            for (const Decl* f : fs)
                if (f->final)
                    err(cat("`", a->recv, "` and `", b->recv, "` both bring a function `", a->name, "`, and it is final in `", f->recv, "`, so `", d->name, "` can't be both"), d->pos);
            bool over = a->virt != Decl::NotVirtual || b->virt != Decl::NotVirtual;
            err(cat("`", a->recv, "` and `", b->recv, "` both bring a function `", a->name, "`, so `", d->name, "` needs its own"), d->pos,
                cat("write `", over ? "override " : "", "fn ", a->name, "(...)` in `", d->name, "`; it can call `", a->recv, ".", a->name, "(self, ...)`"));
        }
        return fs[0];
    }

    void taken_over()
    {
        for (auto& m : p.modules)
            for (auto& it : m->items)
                if (it->kind == Decl::Class)
                    for (const Decl* c : it->kinds)
                        if (!has(it->line, c) && !(it->parent && has(it->parent->kinds, c))) taken_over(it.get(), c);
    }
    void taken_over(const Decl* d, const Decl* c)
    {
        for (auto& f : c->mod->items) {
            if (f->kind != Decl::Fn || !f->has_recv || f->recv != c->name || f->name == "~" || f->name == "clone.from") continue;
            bool over = f->virt != Decl::NotVirtual;
            if (over && std::none_of(f->roots.begin(), f->roots.end(), [&](const Decl* r) { return d->slots.at(r->slot) == f.get(); })) continue;      // d has another version
            Pos at;
            for (size_t i = d->likes.size(); i-- > 0;) if (has(d->likes[i]->kinds, c)) at = d->like_names[i].pos;
            std::string note = f->final ? cat("`", f->name, "` is final in `", c->name, "`, so `", d->name, "` can't have its own")
                : over ? cat("write an `override fn ", f->name, "` in `", d->name, "`") : f->name.find('.') != std::string::npos ? ""
                : cat("`", d->name, "` could have its own `", f->name, "` if it were `virtual` in `", c->name, "`");
            for (auto& ch : changes[f.get()]) {
                auto x = d->answers.find(ch.key);
                if (x == d->answers.end()) continue;
                const Ans& a = x->second;
                std::string does = cat("`", c->name, ".", f->name, "` "), what = cat("changes `", ch.key.second, "`, and `", ch.key.first->name, ".", ch.key.second, "` of a `", d->name, "` ");
                bool fixed = std::any_of(a.rules.begin(), a.rules.end(), [](const FieldInfo* r) { return r->how == FieldInfo::Const; });
                if (!(a.field.first && !fixed) && !(a.set && !ch.part)) err(cat(does, what, "can't be changed", a.set ? " in part" : ""), at, note);
                for (const FieldInfo* r : a.rules)
                    if (r->final && !trusts(f.get(), c, {r->owner}, r->trusted)) err(cat(does, what, "is final"), at, note);
                if (f->promise && !loose(a)) err(cat(does, "is `const` and ", what, "isn't `mutable`"), at, note);
            }
        }
    }

    // What is read through a `const Name` may be answered by a `get` of any class that is like it, and has to stay a promise there.
    void only_read()
    {
        for (auto& x : const_reads)
            for (const Decl* r : x.cls->heirs) {
                if (has(r->line, x.key.first)) continue;
                const Decl* get = r->answers.at(x.key).get;
                if (get && !get->promise)
                    err(cat("`", x.fn->has_recv ? x.fn->recv + "." : "", x.fn->name, "` reads `", x.key.second, "` of a `const ", x.cls->name, "`, and the `get` for `",
                            x.key.first->name, ".", x.key.second, "` in `", get->recv, "` isn't `const`"), get->pos, "write `const get { ... }`");
            }
    }

    // ---- using them ----
    struct Member { FieldKey key; const Type* ty = nullptr; std::vector<const FieldInfo*> rules; Ans ans; std::string shown; };
    struct Row { Decl* cls; Ans ans; bool ok; };
    struct Use {
        Expr* obj;
        Decl* d;                                       // the class that the code knows the object as
        FieldKey key;                                  // the field that is meant, or null for a property with functions of its own
        const Type* ty;
        std::string what;
        Pos pos;
        std::vector<Row> rows;                         // every class that the object can be of. ok: it may be changed here
        const FieldInfo* rule;                         // what forbids a change for a plain d, or null
        bool plain, calls;
        bool kept = false;                             // the object is a `const Name` here, and this isn't `mutable`
        const Ans& mine() const { for (auto& r : rows) if (r.cls == d) return r.ans; return rows[0].ans; }
    };
    struct Change { FieldKey key; bool part; };
    std::unordered_map<const Expr*, Use> uses;
    std::map<const Decl*, std::vector<Change>> changes;
    struct ConstRead { const Decl *fn, *cls; FieldKey key; };
    std::vector<ConstRead> const_reads;                // what is read through a `const Name`, and by which function
    const Local* self_local = nullptr;                 // the `self` of the class function being checked
    std::map<std::pair<FieldKey, std::string>, Decl*> accessors, directs;
    std::vector<std::pair<std::unique_ptr<Decl>, Function>> made;

    static Member field_member(const Decl* d, const FieldInfo* i, const std::string& name)
    {
        return Member{{i->owner, name}, d->field(name)->ty, {i}, field_answer(i, name), name};
    }
    static Member prop_member(const Prop* q)
    {
        Ans a = prop_answer(q);
        return Member{a.field, q->ty, a.rules, a, q->path.back()};
    }
    static bool any_member(const Decl* d, const std::string& name)
    {
        for (const Decl* k : d->kinds) if (k->field(name) || k->props.count(name)) return true;
        return false;
    }

    bool member(const Type* t, const std::string& name, Pos pos, Member& out)
    {
        const Decl* d = t->decl;
        std::vector<std::pair<const FieldInfo*, Member>> found, ok;
        if (const FieldInfo* i = info_of(d, name)) found.emplace_back(i, field_member(d, i, name));
        auto own_prop = d->props.find(name);
        if (own_prop != d->props.end()) found.emplace_back(&own_prop->second->info, prop_member(own_prop->second));
        for (Decl* c : d->kinds) {
            if (has(d->line, c)) continue;
            const FieldInfo* i = info_of(c, name);
            auto q = c->props.find(name);
            if (i && i->owner == c) {
                const Ans& a = d->answers.at({c, name});
                found.emplace_back(a.seen, Member{{c, name}, c->field(name)->ty, a.rules, a, c->name + "." + name});
            } else if (q != c->props.end() && q->second->info.owner == c) {
                found.emplace_back(&q->second->info, prop_member(q->second));
            }
        }
        if (found.empty()) return false;
        bool mine = (d->field(name) || d->props.count(name)) && usable(found[0].first);      // what it has by itself comes first
        for (auto& m : found) if (usable(m.first)) ok.push_back(m);
        if (ok.empty()) check_access(found[0].first->owner, name, found[0].first->access, pos, found[0].first->trusted);
        if (!mine)
            for (auto& m : ok)
                if (!m.second.ans.same(ok[0].second.ans)) {
                    std::string a = ok[0].second.shown, b = m.second.shown;
                    a = a.substr(0, a.find('.')), b = b.substr(0, b.find('.'));
                    err(cat("a `", d->name, "` has a `", name, "` as a `", a, "` and another one as a `", b, "`"), pos, cat("say which: `(x as ", t->read_only() ? "const " : "", a, ").", name, "`"));
                }
        out = ok[0].second;
        return true;
    }

    bool usable(const FieldInfo* i)
    {
        return i->access == "public" || within(i->access == "protected" ? i->owner->heirs : std::vector<Decl*>{i->owner}, i->trusted);
    }
    bool allows(const FieldInfo* rule, const Decl* r)
    {
        if (rule->how != FieldInfo::Immutable) return rule->how == FieldInfo::Plain;
        if (rule->final) return within({rule->owner}, rule->trusted);
        if (within(rule->owner->children, rule->trusted)) return true;
        return cur_owner && has(r->kinds, cur_owner) && !has(r->line, cur_owner);
    }

    // Is the answer a field that is `mutable`, so that a `const` function may change it?
    static bool loose(const Ans& a) { return a.field.first && info_of(a.field.first, a.field.second)->loose; }
    // Is v the object that the function being checked belongs to?
    bool own_self(const Expr* v) const
    {
        while (v->kind == X::Widen || v->kind == X::Cast) v = v->a;
        return v->kind == X::LocalRef && v->local == self_local;
    }

    Expr* use(Expr* v, Decl* d, const Member& m, Pos pos)
    {
        Use u{v, d, m.key, m.ty, "", pos, {}, nullptr, false, false};
        Ans itself;
        itself.field = m.key;
        auto answer_of = [&](Decl* r) -> const Ans& { return !m.key.first ? m.ans : has(r->line, m.key.first) ? itself : r->answers.at(m.key); };
        for (auto r : m.rules) if (!u.rule && !allows(r, d)) u.rule = r;
        for (auto r : answer_of(d).rules) if (!u.rule && !allows(r, d)) u.rule = r;
        for (Decl* r : d->heirs) {
            const Ans& a = answer_of(r);
            bool ok = !u.rule;
            for (auto x : a.rules) ok = ok && allows(x, r);
            ok = ok && (!v->ty->read_only() || loose(a));
            u.calls = u.calls || !a.field.first;
            u.rows.push_back(Row{r, a, ok});
        }
        u.what = m.shown.find('.') != std::string::npos || !m.key.first || m.rules.size() > 1 ? m.shown : d->name + "." + m.shown;
        u.plain = m.key.first && has(d->line, m.key.first) && m.rules.size() == 1;
        if (v->ty->read_only()) {
            const Ans& a = answer_of(d);
            u.kept = !loose(a);
            if (a.get && !a.get->promise)
                err(cat(own_self(v) ? cat("`", cur_fn->name, "` is `const`") : cat("this is a `", v->ty->str(), "`"), ", and the `get` of `", u.what, "` isn't",
                        own_self(v) ? "" : " `const`", ", so it may change the object"), pos,
                    "a `const get { ... }` promises not to");
            if (m.key.first) const_reads.push_back(ConstRead{cur_fn, d, m.key});
        }
        Expr* out = read(u, v);
        uses[out] = std::move(u);
        return out;
    }

    Expr* answer_expr(const Use& u, Expr* obj, const Type* ty, std::vector<std::pair<Decl*, std::string>> table)
    {
        Expr* e = make_text(X::Answer, ty, u.pos, u.what, obj);
        e->table = std::move(table);
        return e;
    }
    Expr* made_call(X kind, const Type* ty, Pos pos, Decl* f, std::vector<Expr*> args)
    {
        Expr* e = make(kind, ty, pos);
        e->decl = f;
        e->args = std::move(args);
        return e;
    }
    Expr* read(const Use& u, Expr* v)
    {
        std::vector<FieldKey> fields;
        std::vector<Decl*> gets;
        for (auto& r : u.rows) add(fields, r.ans.field), add(gets, r.ans.get);
        if (!u.calls && fields.size() == 1) return place(make_text(X::ObjField, u.ty, u.pos, fields[0].second, v), true, !u.rule);
        if (!u.calls) {
            std::vector<std::pair<Decl*, std::string>> table;
            for (auto& r : u.rows) table.emplace_back(r.cls, r.ans.field.second);
            return place(make(X::Deref, u.ty, u.pos, answer_expr(u, v, p.types.ptr(u.ty), table)), true, !u.rule);
        }
        if (gets.size() == 1) return made_call(X::Call, u.ty, u.pos, gets[0], {coerce(v, gets[0]->rfields[0].ty, u.pos)});
        Decl* f = accessor(u.key, "get");
        return made_call(X::CallVirtual, u.ty, u.pos, f, {coerce(v, p.types.named(u.key.first, v->ty->read_only()), u.pos)});
    }

    static std::string who_may(const FieldInfo* i)
    {
        std::string who = "`" + i->owner->name + "`";
        if (i->owner->children.size() > 1 && !i->final) who += " and its children";
        for (auto w : i->trusted) who += " and `" + w->name + "`";
        return who;
    }
    [[noreturn]] void refuse(const Use& u, Pos pos)
    {
        err(cat("access denied: `", u.what, "` of a `", u.d->name, "` can't be changed"), pos,
            !u.rule ? "it has no `set`" : u.rule->how == FieldInfo::Const ? "it stays as `new` made it" : "only " + who_may(u.rule) + " can");
    }

    [[noreturn]] void promised(const Use& u, Pos pos)
    {
        const std::string& field = u.mine().field.second;
        err(own_self(u.obj) ? cat("`", cur_fn->name, "` is `const`, so it can't change `", u.what, "`")
            : cat("this is a `", u.obj->ty->str(), "`, so `", u.what, "` can't be changed through it"), pos,
            u.mine().field.first ? cat("a field that `const` functions may change is `mutable ", field, ": ...`") : "");
    }

    // An array to take a slice of, and whether that can only be read. read: it is all that is asked for.
    Expr* sliced(Expr* v, Pos pos, bool read, bool& constant)
    {
        const Expr* base = v;
        while (base->kind == X::Field || (base->kind == X::Index && base->a->ty->is(T::Array))) base = base->a;
        auto it = uses.find(base);
        constant = read || !v->mut || (it != uses.end() && it->second.kept);
        return constant || it == uses.end() ? v : change_place(v, pos);
    }

    // v, as a place to change or to point at, where it lies in a field of an object that answers in different ways.
    Expr* change_place(Expr* v, Pos pos)
    {
        Expr* base = v;
        std::vector<Expr*> over;
        while (base->kind == X::Field || (base->kind == X::Index && base->a->ty->is(T::Array))) {
            over.push_back(base);
            base = base->a;
        }
        auto it = uses.find(base);
        if (it == uses.end()) return v;
        const Use& u = it->second;
        if (u.plain && u.rule) return v;               // it has an error of its own, see denied()
        if (u.rule) refuse(u, pos);
        if (!u.mine().field.first)
            err(cat("`", u.what, "` of a `", u.d->name, "` is answered by a function, so it has no address, and can only be changed as a whole"), pos);
        if (u.kept) promised(u, pos);
        changed(u, true);
        if (base->kind == X::ObjField) return v;
        std::vector<std::pair<Decl*, std::string>> table;
        for (auto& r : u.rows) table.emplace_back(r.cls, r.ok && r.ans.field.first ? r.ans.field.second : "-");
        Expr* fresh = place(make(X::Deref, u.ty, u.pos, answer_expr(u, u.obj, p.types.ptr(u.ty), table)), true, true);
        if (over.empty()) return fresh;
        over.back()->a = fresh;
        for (Expr* x : over) place(x, true, true);
        return v;
    }

    void changed(const Use& u, bool part)
    {
        if (u.key.first && own_self(u.obj)) changes[cur_fn].push_back(Change{u.key, part});
    }

    Stmt* assign_call(Node* s, const Use& u)
    {
        if (u.rule || (!u.mine().field.first && !u.mine().set)) refuse(u, s->pos);
        if (u.kept) promised(u, s->pos);
        changed(u, false);
        std::vector<std::pair<Decl*, std::string>> may;
        bool all = true;
        for (auto& r : u.rows) {
            bool ok = r.ok && (r.ans.field.first || r.ans.set);
            may.emplace_back(r.cls, ok ? "" : "-");
            all = all && ok;
        }
        Expr *obj = u.obj, *checked = all ? obj : answer_expr(u, obj, obj->ty, may), *value;
        Stmt* before = nullptr;
        if (s->name != "=" && !(obj->kind == X::LocalRef && !obj->local->mut)) {      // the object is found once
            p.locals.push_back(Local{"each", obj->ty, false});
            before = make_stmt(S::Let, s->pos, checked);
            before->local = &p.locals.back();
            obj = checked = place(make(X::LocalRef, obj->ty, u.pos), true, false);
            obj->local = before->local;
        }
        if (s->name == "=") {
            value = coerce(ex(s->b, u.ty), u.ty, s->b->pos);
        } else {
            Expr* now = read(u, obj);
            Expr* rhs = ex(s->b, u.ty);
            value = coerce(binop(s->name.substr(0, s->name.size() - 1), now, rhs, s->end, u.ty), u.ty, s->end);
        }
        std::vector<Decl*> sets;
        for (auto& r : u.rows) if (r.ok) add(sets, r.ans.set);
        Expr* call;
        if (sets.size() == 1 && sets[0]) {
            call = made_call(X::Call, VOID, s->pos, sets[0], {coerce(checked, p.types.named(owner(sets[0])), u.pos), value});
        } else {
            Decl* f = accessor(u.key, "set");
            call = made_call(X::CallVirtual, VOID, s->pos, f, {coerce(checked, p.types.named(u.key.first, obj->ty->read_only()), u.pos), value});
        }
        Stmt* st = make_stmt(S::ExprStmt, s->pos, call);
        if (!before) return st;
        Stmt* b = make_stmt(S::Block, s->pos);
        b->list = {before, st};
        b->flag = true;
        return b;
    }

    // A virtual function that reads or sets the field `key`, whatever answers for it.
    Decl* accessor(const FieldKey& key, const std::string& what)
    {
        Decl*& f = accessors[{key, what}];
        if (f) return f;
        f = direct(key, what);
        new_slot(f);
        for (Decl* r : key.first->heirs) {
            const Ans* a = has(r->line, key.first) ? nullptr : &r->answers.at(key);
            r->slots[f->slot] = !a ? f : a->field.first ? direct(a->field, what) : what == "get" ? a->get : a->set;
        }
        return f;
    }
    // ---- clone() ----
    std::map<const Decl*, Decl*> cloners;
    // The class because of which a d can't be cloned, or null: the copy would do once more what its destructor does.
    static const Decl* stuck(const Decl* d)
    {
        for (const Decl* c : d->line) if (c->end && !c->cloner) return c;
        return nullptr;
    }
    // A virtual function that makes a copy of a d, as what the object really is.
    Decl* cloner(Decl* d)
    {
        Decl*& f = cloners[d];
        if (f) return f;
        f = copier(d, d);
        new_slot(f);
        for (Decl* r : d->heirs) r->slots[f->slot] = r == d ? f : copier(r, d);
        return f;
    }
    // A function that copies an r, field by field, then runs the `clone(from)` of its classes, and gives the copy as a d.
    Decl* copier(Decl* r, Decl* d)
    {
        Pos pos = r->pos;
        auto owned = std::make_unique<Decl>();
        Decl* f = owned.get();
        f->kind = Decl::Fn;
        f->pos = pos;
        f->pub = f->has_recv = f->promise = true;
        f->name = "clone." + d->name;
        f->recv = r->name;
        f->mod = r->mod;
        f->access = "public";
        f->virt = Decl::Virtual;
        f->self_kind = Decl::SelfValue;
        f->rret = p.types.named(d);
        p.nodes.emplace_back();
        p.nodes.back().kind = K::Block;
        f->body = &p.nodes.back();
        p.locals.push_back(Local{"self", p.types.named(r, true), false});
        Local* me = &p.locals.back();
        f->rfields.push_back(TypedField{"self", me->ty});
        p.locals.push_back(Local{"copy", p.types.named(r), false});
        Local* copy = &p.locals.back();
        auto ref = [&](Local* l, const Type* t) {
            Expr* e = place(make(X::LocalRef, l->ty, pos), true, false);
            e->local = l;
            return coerce(e, t, pos);
        };
        Stmt* body = make_stmt(S::Block, pos);
        if (const Decl* bad = stuck(r)) {
            Expr* e = make(X::Panic, VOID, pos);
            e->parts.emplace_back();
            e->parts.back().text = cat("a ", r->name, " can't be cloned: ", bad->name, " has a destructor and no clone(from)");
            body->list.push_back(make_stmt(S::ExprStmt, pos, e));
        } else {
            Expr* fresh = make(X::New, copy->ty, pos);
            fresh->decl = r;
            for (auto& q : r->rfields) {
                fresh->names.push_back(q.name);
                fresh->args.push_back(place(make_text(X::ObjField, q.ty, pos, q.name, ref(me, me->ty)), true, false));
            }
            Stmt* let = make_stmt(S::Let, pos, fresh);
            let->local = copy;
            body->list.push_back(let);
            for (size_t i = r->line.size(); i-- > 0;) {
                Decl* c = r->line[i];
                if (c->cloner)
                    body->list.push_back(make_stmt(S::ExprStmt, pos, made_call(X::Call, VOID, pos, c->cloner, {ref(copy, p.types.named(c)), ref(me, p.types.named(c, true))})));
            }
            Stmt* out = make_stmt(S::Return, pos, ref(copy, f->rret));
            out->how = Stmt::Value;
            body->list.push_back(out);
        }
        made.emplace_back(std::move(owned), Function{f, {me}, body});
        return f;
    }

    // A function that reads or sets a field of a class that has it.
    Decl* direct(const FieldKey& key, const std::string& what)
    {
        Decl*& known_one = directs[{key, what}];
        if (known_one) return known_one;
        bool get = what == "get";
        Decl* c = key.first;
        size_t at = size_t(c->field(key.second) - c->rfields.data());
        const Type *ty = c->rfields[at].ty, *me = p.types.named(c);
        Pos pos = c->info[at].pos;
        auto owned = std::make_unique<Decl>();
        Decl* f = known_one = owned.get();
        f->kind = Decl::Fn;
        f->pos = pos;
        f->pub = f->has_recv = true;
        f->name = key.second + "." + what;
        f->recv = c->name;
        f->mod = c->mod;
        f->access = "public";
        f->virt = Decl::Virtual;
        f->self_kind = Decl::SelfValue;
        f->rret = get ? ty : VOID;
        p.nodes.emplace_back();
        p.nodes.back().kind = K::Block;
        f->body = &p.nodes.back();
        auto local = [&](const char* name, const Type* t) {
            p.locals.push_back(Local{name, t, false});
            f->rfields.push_back(TypedField{name, t});
            return &p.locals.back();
        };
        auto ref = [&](Local* l) {
            Expr* e = place(make(X::LocalRef, l->ty, pos), true, false);
            e->local = l;
            return e;
        };
        Local* self = local("self", me);
        Expr* field = place(make_text(X::ObjField, ty, pos, key.second, ref(self)), true, true);
        Stmt* body = make_stmt(S::Block, pos);
        std::vector<Local*> params = {self};
        if (get) {
            Stmt* r = make_stmt(S::Return, pos, field);
            r->how = Stmt::Value;
            body->list = {r};
        } else {
            params.push_back(local("value", ty));
            body->list = {make_stmt(S::Assign, pos, field, ref(params[1]))};
            body->flag = true;
        }
        made.emplace_back(std::move(owned), Function{f, params, body});
        return f;
    }

    // The values of fields that `new` need not give: constants, like those of globals.
    void defaults(Decl* d)
    {
        for (size_t i = 0; i < d->rfields.size(); i++) {
            Node* n = d->info[i].init;
            if (!n || d->info[i].owner != d) continue;
            Module* mod0 = mod;
            const Env* env0 = env;
            bool ctx0 = const_ctx;
            auto scopes0 = std::move(scopes);
            mod = d->mod, env = &d->env, const_ctx = true;
            scopes.clear();
            const TypedField& f = d->rfields[i];
            d->info[i].value = coerce(ex(n, f.ty), f.ty, n->pos, cat("field `", f.name, "`"));
            mod = mod0, env = env0, const_ctx = ctx0;
            scopes = std::move(scopes0);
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
            bool made_one = f->name.find('<') != std::string::npos;
            if (recv->methods.count(f->name) && !made_one) err(cat("`", f->recv, "` already has a method `", f->name, "`"), f->pos);
            if (f->name.find('.') == std::string::npos && !made_one) {      // the functions of a property are only for that, and those of a generic have it there
                recv->methods[f->name] = f;
                if (recv->kind == Decl::Class && f->name != "~") recv->own.push_back(f);
            }
        }
        std::set<std::string> seen;
        for (size_t i = 0; i < f->params.size(); i++) {
            const Param& q = f->params[i];
            const Type* t;
            if (q.name == "self") {
                if (i != 0 || !recv) err("`self` is only allowed as the first parameter of a method", q.pos);
                const Type* rt = p.types.named(recv, recv->kind == Decl::Class && f->promise);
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
        if (f->promise && f->self_kind == Decl::NoSelf) err("a `const fn` needs `self`: it promises to change nothing of its object", f->pos);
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
        const Env* env0 = env;
        mod = g->mod, env = &no_env, const_ctx = true;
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
        mod = mod0, env = env0, const_ctx = ctx0;
        scopes = std::move(scopes0);
        g->state = Decl::Done;
    }

    void check_main(Module* m)
    {
        Decl* f = find(m->scope, "main");
        if (!f || f->kind != Decl::Fn) err(cat("`", m->path, "` has no `fn main`"));
        if (!f->rfields.empty() && (f->rfields.size() != 1 || f->rfields[0].ty->bare != p.types.slice(STR)))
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
        if (t->kind == K::TProp) return t->prop->ty;
        if ((t->kind == K::TSlice || t->kind == K::TPtr) && t->a->kind == K::TConst) {
            const Type* e = rtype(t->a->a);
            if (!refers(e)) err("`const` goes before the whole type", t->a->pos, cat("write `const ", t->kind == K::TSlice ? "[]" : "*", e->str(), "`"));
        }
        if (t->kind == K::TPtr) {
            const Type* e = rtype(t->a);
            if (e == VOID) err("C's `void*` is `rawptr` in C♭", t->pos);
            return p.types.ptr(e);
        }
        if (t->kind == K::TOpt) {
            const Type* e = rtype(t->a);
            if (!e->is(T::Ptr) && !e->is(T::Fn) && !e->is_class())
                err(cat("only a pointer, a function or an object can be nullptr, not a ", e->str()), t->pos,
                    cat("for a value that may be missing, use an error union such as `", e->str(), " ! Error`"));
            return p.types.opt(e);
        }
        if (t->kind == K::TConst) {
            const Type* e = rtype(t->a);
            if (e == RAW || !refers(e))
                err(cat("only a class, a slice or a pointer can be `const`, and ", e->str(), " isn't one"), t->pos,
                    e == RAW ? "C can always write through a `void*`; use `const *T`" : "what is copied needs no promise; a `let` never changes");
            if (e->constant()) err("`const` is there twice", t->pos);
            return p.types.constant(e);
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
        if (t->kind == K::TInst) {
            Decl* d = lookup_type_path(t->names, t->pos, true);
            if (d->tparams.empty()) err(cat("`", join(t->names), "` takes no types"), t->pos);
            std::vector<const Type*> types = types_of(t->list);
            return p.types.named(instance(d, types, t->pos));
        }
        const std::string& name = t->names[0];
        if (t->names.size() == 1 && env->count(name)) return env->at(name);
        if (t->names.size() == 1) {
            if (name == "rawptr") return RAW;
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

    Decl* lookup_type_path(const std::vector<std::string>& path, Pos pos, bool types = false)      // types: they come after it, so it may be a generic
    {
        Decl* d = find_type_path(path, pos, types);
        if (!d->tparams.empty() && !types) needs_types(d, pos);
        return d;
    }
    Decl* find_type_path(const std::vector<std::string>& path, Pos pos, bool types)
    {
        if (path.size() == 1) {
            if (env->count(path[0]) && !(types && mod->scope.count(path[0]))) {
                const Type* t = env->at(path[0]);
                if (!t->is(T::Named)) err(cat("`", path[0], "` is a ", t->str(), " here"), pos);
                return t->decl;
            }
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

    // Is this code in one of these classes, or trusted by one, or trusted with this one field?
    bool within(const std::vector<Decl*>& classes, const std::vector<Decl*>& trusted = {})
    {
        return trusts(cur_fn, cur_owner, classes, trusted);
    }
    // The same for any function and its class.
    static bool trusts(const Decl* fn, const Decl* cls, const std::vector<Decl*>& classes, const std::vector<Decl*>& trusted)
    {
        for (const Decl* w : {fn, cls}) {
            if (!w) continue;
            if (w->origin) w = w->origin;              // all that was made of one generic can use each other's
            if (has(trusted, w)) return true;
            for (const Decl* c : classes) if (w == (c->origin ? c->origin : c) || has(c->trusted, w)) return true;
        }
        return false;
    }

    // Only a `const fn` can be called on a `const Name`.
    void keep(const Decl* f, const Expr* v, Pos pos)
    {
        if (v->ty->is_class() && v->ty->read_only() && !f->promise)
            err(cat(own_self(v) ? cat("`", cur_fn->name, "` is `const`") : cat("this is a `", v->ty->str(), "`"), ", and `", f->recv, ".", f->name, "` isn't",
                    own_self(v) ? "" : " a `const fn`", ", so it may change the object"), pos,
                cat("if it changes nothing, make it `const fn ", f->name, "`"));
    }

    // The error for changing a place that lies in a field of an object, if it does.
    void denied(const Expr* v, Pos pos)
    {
        while (v->kind == X::Field || (v->kind == X::Index && v->a->ty->is(T::Array))) v = v->a;
        if (v->kind == X::Index || v->kind == X::Deref) {
            const Type* t = v->a->ty->is(T::Opt) ? v->a->ty->elem : v->a->ty;
            if (t->constant()) err(cat("this is a `", t->str(), "`, so nothing can be changed through it"), pos);
        }
        if (v->kind != X::ObjField) return;
        const Decl* c = v->a->ty->decl;
        const FieldInfo& info = c->info[size_t(c->field(v->text) - c->rfields.data())];
        const Decl* d = info.owner;
        if (info.how == FieldInfo::Const)
            err(cat("access denied: `", v->text, "` is `const` in class `", d->name, "`, so it stays as `new` made it"), pos);
        if (info.final && within(d->children))
            err(cat("access denied: `", v->text, "` is final in class `", d->name, "`, so its children can't change it"), pos);
        err(cat("access denied: `", v->text, "` of a `", d->name, "` can only be changed by ", who_may(&info)), pos);
    }

    void check_access(Decl* d, const std::string& name, const std::string& access, Pos pos, const std::vector<Decl*>& trusted = {})
    {
        if (access != "public" && !within(access == "protected" ? d->heirs : std::vector<Decl*>{d}, trusted))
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
        if (f->is(T::Opt) && (f->elem->adds_const(to) || (to->is_class() && f->elem->goes_up(to)))) may_be_null(v, pos);
        if ((f->is_int() && to->is_int() && widens(f, to)) || (f == F32 && to == F64) || f->fits(to) || f->goes_up(to)) {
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
    std::string down(const Type* f, const Type* to)
    {
        if (f != to && (f->is(T::Slice) || f->is(T::Ptr)) && f->bare == to->bare) {
            if (f->constant() && !to->constant())
                return cat("what is `const` stays `const`; whatever only reads can take a `", p.types.constant(to)->str(), "`",
                           f->is(T::Slice) ? ", and a slice can be written to if its array is a `var`" : "");
            if (f->is(T::Slice)) return cat("somebody could put something else into it; `", p.types.constant(to)->str(), "` is only read, so it can take this");
        }
        if (!f->is_ref() || !to->is_ref()) return "";
        const Decl *x = f->object()->decl, *y = to->object()->decl;
        bool up = has(x->kinds, y), under = has(y->kinds, x);
        if (f->read_only() && !to->read_only() && (up || under))
            return cat("what is `const` stays `const`, so that nobody can change the object through it; `const ", y->name, "` is the type for one that only reads");
        if (x == y || !under) return "";
        return cat("`match` finds out what it is, and `as ?", to->object()->str(), "` is `nullptr` if it isn't one: `match ... { ", to->object()->decl->name, "(x) => { ... } _ => { } }`");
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
    Target path_target(Node* e, bool types = false)    // types: they come after it, so it may be a generic
    {
        guard.check(e->pos);
        if (e->kind == K::Inst) {
            Target t = path_target(e->a, true);
            if (!t.type) return Target();
            if (t.type->tparams.empty()) err(cat("`", t.type->name, "` takes no types"), e->pos);
            std::vector<const Type*> args = types_of(e->list);
            t.type = instance(t.type, args, e->pos);
            return t;
        }
        Target t = plain_target(e, types);
        if (t.type && !t.type->tparams.empty() && !types) needs_types(t.type, e->pos);
        return t;
    }
    Target plain_target(Node* e, bool types)
    {
        Target t;
        if (e->kind == K::Name) {
            if (lookup_local(e->name)) return t;
            if (env->count(e->name) && !(types && mod->scope.count(e->name))) {
                if (env->at(e->name)->is(T::Named)) t.type = env->at(e->name)->decl;
                return t;
            }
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
        case K::SliceOf: return ex_slice_of(e, expect);
        case K::StructLit: return ex_struct_lit(e);
        case K::New: return ex_new(e);
        case K::ArrayLit: return ex_array_lit(e, expect);
        case K::Bin: return ex_bin(e, expect);
        case K::Un: return ex_un(e, expect);
        case K::Cast: return ex_cast(e);
        case K::Inst: return ex_inst(e);
        case K::Try: return ex_try(e);
        case K::Catch: return ex_catch(e);
        default: err("this isn't an expression", e->pos);
        }
    }

    // All-zero bits are a fine value of most types, but not of a pointer that has to point at something.
    void check_zero(const Type* t, const char* what, Pos pos)
    {
        if (!env->empty()) return;                     // in a generic, a reference that was never set is as one that has ended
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
            err("a rawptr can't be followed, because it doesn't say what it points at", pos, "say it first: `reinterpret(*u8, p)` for plain memory, `p as ?Name` for an object");
        return place(make(X::Deref, v->ty->elem, pos, v), true, !v->ty->constant());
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
        if (p.types.prim(e->name) || alias(e->name) || e->name == "rawptr") err(cat("`", e->name, "` is a type, not a value"), e->pos);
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
        if (d->kind == Decl::Fn || d->kind == Decl::Extern) {
            if (!d->tparams.empty()) needs_types(d, pos);
            return fn_value(d, pos);
        }
        err(cat("`", d->name, "` is a type, not a value"), pos);
    }

    Expr* fn_value(Decl* d, Pos pos)
    {
        need(d);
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
                if (!f->tparams.empty()) needs_types(f, e->pos);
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
            Member m;
            if (!member(t, name, pos, m))
                err(cat("class `", d->name, "` has no field `", name, "`"), pos, d->methods.count(name) ? "it's a function, so call it" : "");
            return use(v, d, m, pos);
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
        if (name == "ptr" && t->is(T::Slice)) return make(X::SlicePtr, p.types.ptr(t->elem, t->constant()), pos, v);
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
        if (mod->unmanaged) err("an `unmanaged` file can't use `new`", e->pos, "objects are counted; `alloc` gives memory that nobody counts here");
        Decl* d = path_target(e->a).type;
        if (!d) err("this isn't a class", e->pos);
        if (d->kind != Decl::Class)
            err(cat("`", d->name, "` is not a class, so it needs no `new`"), e->pos,
                d->kind == Decl::Struct ? cat("a struct is a value: write `", d->name, "{...}`") : "");
        for (auto& s : d->slots) {
            const Decl* f = s.second;
            if (f && !f->body)
                err(cat("a `", d->name, "` can't be made: its function `", f->name, "` has no body"), e->pos,
                    cat("make one of a child class that has `override fn ", f->name, "`"));
        }
        Expr* s = make(X::New, p.types.named(d), e->pos);
        s->decl = d;
        auto given = [&](const std::string& n) { return std::count(s->names.begin(), s->names.end(), n) != 0; };
        for (auto& g : e->params) {
            if (given(g.name)) err(cat("field `", g.name, "` is given twice"), g.pos);
            const TypedField* f = d->field(g.name);
            if (!f) err(cat("class `", d->name, "` has no field `", g.name, "`"), g.pos, d->props.count(g.name) ? "it is a property; `new` gives values to fields" : "");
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
            if (!usable(&info) && !mine)
                err(cat("a `", d->name, "` can't be made here: `", n, "` is ", access, " in `", info.owner->name, "` and has no default"), e->pos,
                    cat("give the field a value there, as in `", n, ": ... = 0`", access == "private" ? ", or make it `protected`" : ""));
            if (!usable(&info))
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
            const Type* wanted = expect && expect->is(T::Opt) ? expect->elem : expect;
            if (wanted && wanted->is(T::Ptr) && wanted->constant()) {         // it is only going to be read
                Expr* v = ex_raw(e->a);
                if (!v->lv) err("`&` needs a variable, field or element", e->pos);
                return make(X::AddrOf, p.types.ptr(v->ty, true), e->pos, v);
            }
            Expr* v = change_place(ex_raw(e->a), e->pos);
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
        if ((op == "==" || op == "!=") && l->ty != r->ty && !l->ty->is_ref() && (l->ty->is(T::Ptr) || l->ty->is(T::Opt) || l->ty->is(T::Fn)))
            for (const Type* t : {l->ty, r->ty})
                if (l->ty->fits(t) && r->ty->fits(t)) {            // one that only reads, with one that doesn't
                    l = coerce(l, t, pos);
                    return make_text(X::Binary, BOOL, pos, op, l, coerce(r, t, pos));
                }
        if ((op == "==" || op == "!=") && ((r->ty->is(T::Opt) && r->ty->elem == l->ty) || (l->ty->is(T::Opt) && l->ty->elem == r->ty))) {
            const Type* o = r->ty->is(T::Opt) ? r->ty : l->ty;         // a *T with a ?*T
            l = coerce(l, o, pos);
            return binop(op, l, coerce(r, o, pos), pos, expect);
        }
        if ((op == "==" || op == "!=") && l->ty->is_ref() && r->ty->is_ref()) {       // of a class and one that comes from it
            const Type *a = l->ty->object(), *b = r->ty->object();
            if (a->read_only() || b->read_only()) a = p.types.named(a->decl, true), b = p.types.named(b->decl, true);
            const Type* t = a->goes_up(b) ? b : b->goes_up(a) ? a : nullptr;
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
        if (f->goes_up(to) || (f->fits(to) && !f->is(T::Opt) && !f->is(T::Fn) && f != NULLT)) return coerce(v, to, e->pos);
        bool raw = f == RAW || (f->is(T::Opt) && f->elem == RAW), to_raw = to == RAW || (to->is(T::Opt) && to->elem == RAW);
        if (f->is_ref() && to->is_ref()) {
            if (to->is(T::Opt) && (to->read_only() || !f->read_only())) {
                const Decl *c = f->object()->decl, *d = to->elem->decl;
                if (std::none_of(d->heirs.begin(), d->heirs.end(), [&](Decl* h) { return has(c->heirs, h); }))
                    err(cat("a ", c->name, " is never a ", d->name), e->pos, cat("`", d->name, "` doesn't come from `", c->name, "`"));
                return as_object(to, e->pos, v);
            }
            err(cat("can't cast ", f->str(), " to ", to->str()), e->pos, down(f, to));
        }
        if (raw && to->is_ref()) {
            if (const_ctx) err("objects can't be used in a global's initial value", e->pos);
            if (!to->is(T::Opt)) err(cat("can't cast ", f->str(), " to ", to->str()), e->pos, cat("`as ?", to->str(), "` finds out, and is `nullptr` if it isn't one"));
            return as_object(to, e->pos, v);
        }
        if (f->is_ref() && to_raw) {
            if (f->is(T::Opt) && to == RAW) may_be_null(v, e->pos);
            const Expr* x = v;
            while (x->kind == X::Widen || x->kind == X::Cast) x = x->a;
            bool copy = (x->kind == X::Call || x->kind == X::CallVirtual)
                && std::any_of(cloners.begin(), cloners.end(), [&](const std::pair<const Decl* const, Decl*>& q) { return q.second == x->decl; });
            if (x->kind == X::New || copy)
                err("nothing holds this new object, so it would end before C could use it", e->pos, "`pin(...)` keeps it until `unpin`, or put it in a variable first");
            return make(X::Ticket, to, e->pos, v);
        }
        if (f == UINT || f == UFLOAT) {
            v = concretize(v, e->pos);
            f = v->ty;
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
        if ((f->is(T::Opt) && f->elem == to) || (to->is(T::Opt) && to->elem == f)) return make(X::Cast, to, e->pos, v);      // of functions
        if (f->is_pointer() || to->is_pointer()) {
            const Type *a = f->is(T::Opt) ? f->elem : f, *b = to->is(T::Opt) ? to->elem : to;
            bool plain = !holds_counted(a) && !holds_counted(b);
            if (a->is(T::Ptr) && a->constant() && !b->constant())
                err(cat("can't cast ", f->str(), " to ", to->str()), e->pos,
                    cat("what is `const` stays `const`", b == RAW ? cat(", and C can write through a rawptr; if it only reads, declare its parameter as `", a->str(), "`") : ""));
            if (b == RAW && f->is_pointer() && plain) return make(X::Cast, to, e->pos, v);
            err(cat("can't cast ", f->str(), " to ", to->str()), e->pos, same_memory(f, to, plain));
        }
        if (f->is_unit_enum() && to->is_int()) {
            if (const_ctx) return int_const(wrap_int(known_value(v, e->pos).i, to), to, e->pos);
            return make(X::Cast, to, e->pos, v);
        }
        err(cat("can't cast ", f->str(), " to ", to->str()), e->pos);
    }

    // What to say to someone who wants a pointer to be something else.
    static std::string same_memory(const Type* f, const Type* to, bool plain)
    {
        if (!(f->is_pointer() || f->is_int()) || !(to->is_pointer() || to->is_int())) return "";
        if (!plain)
            return "objects, slices and texts are counted, and memory that holds them can't be seen as something else; what C has to give back can be an object: `object as rawptr`";
        return cat("`as` converts values; to see the same memory as another type, write `reinterpret(", to->str(), ", ...)`");
    }
    Expr* as_object(const Type* to, Pos pos, Expr* v)
    {
        Expr* e = make(X::AsObject, to, pos, v);
        e->decl = to->elem->decl;
        return e;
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
        if (t->is(T::Slice)) return place(make(X::Index, t->elem, e->pos, b, i.first), true, !t->constant());
        if (t == STR) return place(make(X::Index, U8, e->pos, b, i.first), true, false);
        if (t->is(T::Ptr))
            err("C♭ has no pointer indexing or pointer arithmetic", e->pos,
                "a pointer points at exactly one thing; use a slice (`[]T`) for many");
        err(cat("can't index ", t->str()), e->pos);
    }

    Expr* ex_slice_of(Node* e, const Type* expect)
    {
        if (const_ctx) err("slicing isn't allowed in a global's initial value", e->pos);
        Expr* b = deref_container(ex(e->a), e->pos);
        const Type* t = b->ty;
        Expr* lo = e->b ? index(e->b).first : nullptr;
        Expr* hi = e->c ? index(e->c).first : nullptr;
        if (t->is(T::Array)) {
            if (!b->lv) err("only an array variable can be sliced", e->pos, "bind it with `let` first");
            bool constant = false;
            b = sliced(b, e->pos, expect && expect->is(T::Slice) && expect->constant(), constant);
            return make(X::SliceOf, p.types.slice(t->elem, constant), e->pos, b, lo, hi);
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
        std::vector<const Type*> types;
        if (c->kind == K::Inst) {
            types = types_of(c->list);
            c = c->a;
        }
        if (const_ctx && !(c->kind == K::Name && c->name == "reinterpret")) {
            Decl* d = c->kind == K::Field ? path_target(c->a).type : nullptr;
            if (!(d && d->kind == Decl::Enum && d->variant(c->name))) err("calls aren't allowed in a global's initial value", e->pos);
        }
        if (c->kind == K::Name) {
            Local* l = lookup_local(c->name);
            Decl* d = find(mod->scope, c->name);
            if (!l && !d && BUILTINS.count(c->name)) {
                if (!types.empty()) err(cat("`", c->name, "` takes no types"), c->pos);
                return builtin(c->name, e);
            }
            if (l) return call_value(ex(c), &c->name, e);
            if (d && (d->kind == Decl::Fn || d->kind == Decl::Extern)) return call(d, e->list, e->pos, nullptr, types);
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
            return call(d, e->list, e->pos, nullptr, types);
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
            return call(f, e->list, e->pos, nullptr, types);         // this version, whatever the object is
        }
        Expr* recv = ex(c->a);
        const Type* rt = recv->ty->is(T::Opt) ? recv->ty->elem : recv->ty;
        if (rt->is(T::Ptr)) rt = rt->elem;
        if (rt->is(T::Named)) {
            if (Decl* f = find(rt->decl->methods, c->name)) {
                check_method(rt->decl, f, c->pos);
                if (f->self_kind == Decl::NoSelf)
                    err(cat("`", rt->decl->name, ".", c->name, "` has no `self`; call it as `", rt->decl->name, ".", c->name, "(...)`"), c->pos);
                keep(f, recv, c->pos);
                Expr* out = call(f, e->list, e->pos, receiver(recv, f, c->pos), types);
                auto& heirs = rt->decl->heirs;
                if (f->virt != Decl::NotVirtual && (!f->body || std::any_of(heirs.begin(), heirs.end(), [&](Decl* h) { return h->slots.at(f->slot) != f; })))
                    out->kind = X::CallVirtual;
                return out;
            }
            if ((rt->is_struct() && rt->decl->field(c->name)) || (rt->is_class() && any_member(rt->decl, c->name))) {
                Expr* f = field_of(recv, c->name, c->pos);
                if (!f->ty->is(T::Fn) && !(f->ty->is(T::Opt) && f->ty->elem->is(T::Fn))) err(cat("`", c->name, "` is a field of ", rt->decl->name, ", not a method"), c->pos);
                return call_value(f, &c->name, e);
            }
            if (c->name == "clone" && rt->is_class()) return clone(recv, e);
        }
        err(cat(recv->ty->str(), " has no method `", c->name, "`"), c->pos);
    }

    // object.clone(), which every class has.
    Expr* clone(Expr* v, Node* e)
    {
        Pos pos = e->a->pos;
        if (!e->list.empty()) err(cat("`clone` takes 0 argument(s), got ", e->list.size()), e->pos);
        if (v->ty->is(T::Opt)) may_be_null(v, pos);
        if (v->ty->is(T::Ptr)) v = deref(v, pos);
        if (mod->unmanaged) err("an `unmanaged` file can't use `clone`", pos, "it makes an object, and objects are counted");
        Decl* d = v->ty->decl;
        if (const Decl* bad = stuck(d))
            err(cat("a `", d->name, "` can't be cloned: `", bad->name, "` has a destructor and no `clone(from)`"), pos,
                cat("`~", bad->name, "` would run for both objects; write `clone(from) { ... }` in `", bad->name, "`, to give the copy what is its own"));
        Decl* f = cloner(d);
        return made_call(d->heirs.size() > 1 ? X::CallVirtual : X::Call, p.types.named(d), e->pos, f, {coerce(v, p.types.named(d, true), pos)});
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
            if (v->ty->is(T::Ptr) && v->ty->constant())
                err(cat("`", f->name, "` takes `self: *", f->recv, "` and may change it, but this is a `", v->ty->str(), "`"), pos);
            if (v->ty->is(T::Ptr)) return v;
            v = change_place(v, pos);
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

    Expr* call(Decl* f, const std::vector<Node*>& args, Pos pos, Expr* recv = nullptr, const std::vector<const Type*>& types = {})
    {
        std::vector<Expr*> given(args.size());
        if (!f->tparams.empty()) {
            std::vector<const Type*> with = types.empty() ? infer(f, args, pos, recv != nullptr, given) : types;
            f = fn_instance(f, with, pos);
        } else if (!types.empty()) {
            err(cat("`", f->name, "` takes no types"), pos);
        }
        need(f);
        size_t skip = recv ? 1 : 0, want = f->rfields.size() - skip;
        std::string shown = f->has_recv ? f->recv + "." + f->name : f->name;
        if (args.size() != want) err(cat("`", shown, "` takes ", want, " argument(s), got ", args.size()), pos);
        std::vector<Expr*> vals;
        if (recv) vals.push_back(recv);
        for (size_t i = 0; i < args.size(); i++) {
            const TypedField& q = f->rfields[i + skip];
            bool first = vals.empty() && f->self_kind != Decl::NoSelf;         // Name.function(object, ...)
            Expr* v = given[i] ? given[i] : ex(args[i], q.ty);
            if (first) keep(f, v, args[i]->pos);
            vals.push_back(coerce(v, q.ty, args[i]->pos, cat("argument `", q.name, "` of `", shown, "`")));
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
                q.value = concretize(ex(a, a->kind == K::SliceOf ? just_read() : nullptr), a->pos);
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
        } else if (spec == "s") {
            if (!(t->is(T::Slice) || t->is(T::Array)) || t->elem != U8)
                err(cat("`{s}` needs bytes, as a slice or an array of u8, found ", t->str()), pos, t == STR ? "a `str` is written by `{}`" : "");
        } else if (spec[0] == '.' && spec.size() > 1 && spec.find_first_not_of("0123456789", 1) == std::string::npos) {
            if (spec.size() > 5 || std::stoi(spec.substr(1)) > 1000) err(cat("`{", spec, "}` asks for more than 1000 decimals"), pos);
            if (!t->is_float()) err(cat("`{", spec, "}` needs a float, found ", t->str()), pos);
        } else {
            err(cat("unknown format `{", spec, "}`"), pos, "C♭ v0 knows {}, {x}, {c}, {s} and {.N}");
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
            r->flag = e->a->flag || mod->unmanaged;
            return r;
        }
        if (name == "free") {
            if (n != 1) err("free takes one object, slice or rawptr", e->pos);
            Expr* v = ex(e->list[0]);
            if (v->ty->read_only()) err(cat("`free` would end the object, and a ", v->ty->str(), " can only be read"), e->list[0]->pos);
            if (v->ty->is_ref()) return make(X::End, VOID, e->pos, v);
            if (v->ty == RAW || (v->ty->is(T::Opt) && v->ty->elem == RAW)) {
                const Expr* x = v;
                while (x->kind == X::Widen || x->kind == X::Cast) x = x->a;
                if (x->kind == X::AddrOf || x->kind == X::TextPtr) err("this isn't memory from malloc", e->list[0]->pos, "a variable goes by itself, and so does a text");
                if (x->kind == X::Ticket && x->a->ty->read_only())
                    err(cat("`free` would end the object, and a ", x->a->ty->str(), " can only be read"), e->list[0]->pos);
                return make(X::Free, VOID, e->pos, v);
            }
            if (!v->ty->is(T::Slice))
                err(cat("free takes an object, a slice from alloc, or a rawptr from malloc, found ", v->ty->str()), e->list[0]->pos,
                    v->ty->is_pointer() ? "if this came from malloc, write `free(p as rawptr)`" : "");
            if (v->ty->constant()) err(cat("`free` would end the memory, and a ", v->ty->str(), " can only be read"), e->list[0]->pos);
            return make(X::Free, VOID, e->pos, v);
        }
        if (name == "format") {
            if (mod->unmanaged) err("an `unmanaged` file can't use `format`", e->pos, "it makes a text, whose memory is counted");
            auto parts = format_parts(e, false);
            p.types.makes_texts();
            Expr* x = make(X::Format, STR, e->pos);
            x->parts = std::move(parts);
            return x;
        }
        if (name == "malloc") {
            if (n != 1) err("malloc takes a number of bytes: `malloc(64)`", e->pos, "`alloc(T, n)` gives n elements of a type, as a []T");
            return make(X::Malloc, RAW, e->pos, coerce(ex(e->list[0], USIZE), USIZE, e->list[0]->pos, "the number of bytes"));
        }
        if (name == "reinterpret") {
            if (n != 2) err("reinterpret takes a type and a pointer or an address: `reinterpret(*u8, p)`", e->pos);
            const Type* to = rtype(e->list[0]);
            Expr* v = ex(e->list[1]);
            if (v->ty == UINT) v = concretize(v, e->list[1]->pos);
            const Type* f = v->ty;
            auto word = [&](const Type* t) { return t == USIZE || t == U64; };
            if (!to->is_pointer() && !word(to))
                err(cat("reinterpret gives a pointer, a `usize` or a `u64`, not a ", to->str()), e->list[0]->pos, "it is for memory; `as` converts values");
            if (!f->is_pointer() && !word(f) && v->kind != X::IntLit)
                err(cat("reinterpret takes a pointer, a `usize` or a `u64`, not a ", f->str()), e->list[1]->pos, "it is for memory; `as` converts values");
            if (!f->is_pointer() && !to->is_pointer()) err("reinterpret is for pointers, and there is none here", e->pos, "`as` converts numbers");
            if (holds_counted(f) || holds_counted(to)) err(cat("can't reinterpret ", f->str(), " as ", to->str()), e->pos, same_memory(f, to, false));
            const Type *a = f->is(T::Opt) ? f->elem : f, *b = to->is(T::Opt) ? to->elem : to;
            if (a->is(T::Ptr) && a->constant() && b->is(T::Ptr) && !b->constant())
                err(cat("can't reinterpret ", f->str(), " as ", to->str()), e->pos, cat("what is `const` stays `const`", b == RAW ? "" : cat(": `", p.types.constant(b)->str(), "`")));
            return make(X::Cast, to, e->pos, v);
        }
        if (name == "pin") {
            if (n != 1) err("pin takes the object to keep", e->pos);
            Expr* v = ex(e->list[0]);
            if (v->ty->is(T::Opt) && v->ty->is_ref()) may_be_null(v, e->list[0]->pos);
            if (!v->ty->is_class()) err(cat("pin takes an object, found ", v->ty->str()), e->list[0]->pos);
            Expr* t = make(X::Ticket, RAW, e->pos, v);
            t->flag = true;
            return t;
        }
        if (name == "unpin") {
            if (n != 1) err("unpin takes the rawptr that pin gave", e->pos);
            Expr* v = ex(e->list[0]);
            if (v->ty != RAW && !(v->ty->is(T::Opt) && v->ty->elem == RAW)) err(cat("unpin takes the rawptr that pin gave, found ", v->ty->str()), e->list[0]->pos);
            return make(X::Unpin, VOID, e->pos, v);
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
        auto used = uses.find(lhs);
        if (used != uses.end() && used->second.calls) return assign_call(s, used->second);
        lhs = change_place(lhs, s->pos);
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
        if (s->c) {                                    // a range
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
        Expr* v = deref_container(ex(s->a, s->a->kind == K::SliceOf ? just_read() : nullptr), s->a->pos);
        if (v->ty != STR && !v->ty->is(T::Slice) && !v->ty->is(T::Array))
            err(cat("can't loop over ", v->ty->str()), s->a->pos, "for a range of numbers write `for i in 0..n`");
        const Type* et = v->ty == STR ? U8 : v->ty->elem;
        Local* each = nullptr;
        Expr* first = nullptr;
        if (!s->list.empty()) {                        // `foreach (T x in xs)`: each element, and then x as a T
            const Type* ty = rtype(s->list[0]);
            if (ty == VOID) err("a variable can't be void", s->pos);
            if (ty != et) {
                p.locals.push_back(Local{"each", et, false});
                each = &p.locals.back();
                first = place(make(X::LocalRef, et, s->pos), true, false);
                first->local = each;
                first = coerce(first, ty, s->pos);
                et = ty;
            }
        }
        Stmt* body = loop_again(s->b, {{s->name2.empty() ? "_" : s->name2, USIZE}, {s->name, et}}, &locs);
        if (each && locs[1]) {
            Stmt* l = make_stmt(S::Let, s->pos, first);
            l->local = locs[1];
            body->list.insert(body->list.begin(), l);
            locs[1] = each;
        }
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
        if (std::none_of(d->heirs.begin(), d->heirs.end(), [&](const Decl* h) { return std::find(c->heirs.begin(), c->heirs.end(), h) != c->heirs.end(); }))
            err(cat("a ", c->name, " is never a ", d->name), q->pos, cat("`", d->name, "` doesn't come from `", c->name, "`"));
        for (const Decl* x : d->kinds)
            if (has(x))
                err(cat("`", q->name, "` is already handled by an earlier arm"), q->pos,
                    x != d ? cat("every ", d->name, " is a ", x->name, "; put `", q->name, "` first") : "");
        covered.push_back(d);
        arm.classes.push_back(d);
        if (!q->flag) return;
        if (q->names.size() != 1) err(cat("`", q->name, "` is one object, so the pattern gives it one name"), q->pos);
        binds.push_back(Pre{q->names[0], p.types.named(d, t->read_only())});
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
        mod = f->mod, cur_fn = f, env = &f->env;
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
        self_local = nullptr;
        for (size_t i = 0; i < f->params.size(); i++)
            fn.params.push_back(declare(f->rfields[i].name, f->rfields[i].ty, false, f->params[i].pos));
        if (cur_owner && cur_owner->kind == Decl::Class && f->self_kind != Decl::NoSelf) self_local = fn.params[0];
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
