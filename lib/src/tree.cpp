#include "tree.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>

namespace cb {

bool Type::counted() const
{
    if (t == T::Opt || t == T::Array) return elem->counted();
    if (t == T::Result) return elem->counted() || err->counted();
    if (t != T::Named) return false;
    if (is_class()) return true;
    if (decl->counted < 0) {
        decl->counted = 0;                         // a type that contains itself by value is an error elsewhere
        for (auto& f : decl->rfields) if (f.ty->counted()) decl->counted = 1;
        for (auto& v : decl->rvariants) for (auto& f : v.fields) if (f.ty->counted()) decl->counted = 1;
    }
    return decl->counted == 1;
}

bool Type::goes_up(const Type* to) const
{
    if (!is_ref() || !to->is_ref() || (t == T::Opt && to->t != T::Opt)) return false;
    auto& line = object()->decl->line;
    return std::find(line.begin(), line.end(), to->object()->decl) != line.end();
}

static const char* const NAMES[] = {"i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64", "usize", "f32", "f64",
                                    "bool", "void", "str", "integer literal", "float literal", "nullptr"};

std::string Type::str() const
{
    switch (t) {
    case T::Ptr: return "*" + elem->str();
    case T::Opt: return "?" + elem->str();
    case T::Slice: return "[]" + elem->str();
    case T::Array: return cat("[", n, "]", elem->str());
    case T::Result: return (elem->is(T::Void) ? "!" : elem->str() + " ! ") + err->str();
    case T::Named: return decl->name;
    case T::Fn: {
        std::string s = "fn(";
        for (size_t i = 0; i < params.size(); i++) s += (i ? ", " : "") + params[i]->str();
        return s + (elem->is(T::Void) ? ")" : ") -> " + elem->str());
    }
    default: return NAMES[int(t)];
    }
}

Types::Types()
{
    for (int i = 0; i <= int(T::NullLiteral); i++) {
        prims_.emplace_back();
        prims_.back().t = T(i);
    }
}

const Type* Types::prim(const std::string& name) const
{
    for (int i = 0; i <= int(T::Str); i++) if (name == NAMES[i]) return &prims_[size_t(i)];
    return nullptr;
}

const Type* Types::make(T t, const Type* elem, const Type* err, uint64_t n, Decl* d)
{
    auto& slot = made_[std::make_tuple(t, elem, err, n, d)];
    if (!slot) {
        slot = std::make_unique<Type>();
        slot->t = t;
        slot->elem = elem;
        slot->err = err;
        slot->n = n;
        slot->decl = d;
    }
    return slot.get();
}

const Type* Types::fn(std::vector<const Type*> params, const Type* ret)
{
    auto& slot = fns_[{params, ret}];
    if (!slot) {
        slot = std::make_unique<Type>();
        slot->t = T::Fn;
        slot->elem = ret;
        slot->params = std::move(params);
    }
    return slot.get();
}

const Type* Types::fn(const Decl* f)
{
    std::vector<const Type*> params;
    for (auto& q : f->rfields) params.push_back(q.ty);
    return fn(std::move(params), f->rret);
}

bool widens(const Type* f, const Type* t)
{
    if (f->is_signed() == t->is_signed()) return f->bits() <= t->bits();
    return !f->is_signed() && t->is_signed() && f->bits() < t->bits();
}

BigInt wrap_int(const BigInt& v, const Type* t)
{
    BigInt r = v & (BigInt::pow2(t->bits()) - BigInt(1));
    return t->is_signed() && !(r >> (t->bits() - 1)).zero() ? r - BigInt::pow2(t->bits()) : r;
}

double float_const(double v, const Type* t) { return t->is(T::F32) ? double(float(v)) : v; }

// ============================================================================
// The tree as text
// ============================================================================

namespace {

struct Dumper {
    std::string out;
    std::map<const Local*, int> ids;

    void quoted(const std::string& s)
    {
        out += '"';
        for (char ch : s) {
            uint8_t c = uint8_t(ch);
            if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
                out += ch;
            } else {
                char b[8];
                std::snprintf(b, sizeof b, "\\%02x", unsigned(c));
                out += b;
            }
        }
        out += '"';
    }
    std::string path(const Decl* d) { return d->mod->name + "." + (d->has_recv ? d->recv + "." : "") + d->name; }
    std::string type(const Type* t)
    {
        switch (t->t) {
        case T::Ptr: return "*" + type(t->elem);
        case T::Opt: return "?" + type(t->elem);
        case T::Slice: return "[]" + type(t->elem);
        case T::Array: return cat("[", t->n, "]", type(t->elem));
        case T::Result: return "(" + type(t->elem) + "!" + type(t->err) + ")";
        case T::Named: return path(t->decl);
        case T::Fn: {
            std::string s = "fn(";
            for (size_t i = 0; i < t->params.size(); i++) s += (i ? "," : "") + type(t->params[i]);
            return s + (t->elem->is(T::Void) ? ")" : ")->" + type(t->elem));
        }
        default: return t->str();
        }
    }
    std::string local(const Local* l)
    {
        if (!l) return "_";
        auto it = ids.find(l);
        if (it == ids.end()) it = ids.emplace(l, int(ids.size())).first;
        return cat(l->name, "#", it->second, l->mut ? "!" : "");
    }
    void kids(std::initializer_list<const Expr*> es)
    {
        for (const Expr* e : es) { out += ' '; expr(e); }
    }
    void parts(const Expr* e)
    {
        for (auto& p : e->parts) {
            out += ' ';
            if (!p.value) { quoted(p.text); continue; }
            out += "{" + p.spec + " ";
            expr(p.value);
            out += "}";
        }
    }

    void expr(const Expr* e)
    {
        static const char* const names[] = {
            "IntLit", "FloatLit", "BoolLit", "StrLit", "TextPtr", "Zero", "Null", "StructLit", "New", "EnumLit", "ArrayLit", "FnRef", "SizeOf",
            "LocalRef", "GlobalRef", "Field", "ObjField", "Deref", "Index", "Old", "AddrOf", "Len", "SlicePtr", "SliceOf", "Widen", "Known",
            "Cast", "Unary", "Binary", "Logic", "Try", "Catch", "Call", "CallVirtual", "CallValue", "Print", "Panic", "PanicStr", "Assert", "Alloc", "Free",
            "End"};
        if (!e) { out += "-"; return; }
        out += cat("(", names[int(e->kind)], ":", type(e->ty), "@", e->pos.line, ".", e->pos.col, e->lv ? e->mut ? "!" : "=" : "");
        switch (e->kind) {
        case X::IntLit: out += " " + e->cst->i.str(); break;
        case X::FloatLit: {
            uint64_t bits;
            double f = e->cst->f;
            std::memcpy(&bits, &f, 8);
            char b[20];
            std::snprintf(b, sizeof b, "%016llx", (unsigned long long)bits);
            out += cat(" ", f != f ? "nan" : b, " ", e->text);
            break;
        }
        case X::BoolLit: out += e->cst->b ? " true" : " false"; break;
        case X::StrLit: out += ' '; quoted(e->text); break;
        case X::TextPtr: out += e->flag ? " wide " : " "; quoted(e->text); break;
        case X::StructLit: case X::New:
            for (size_t i = 0; i < e->args.size(); i++) { out += " " + e->names[i] + "="; expr(e->args[i]); }
            break;
        case X::EnumLit: out += " " + e->text; for (auto a : e->args) kids({a}); break;
        case X::ArrayLit: for (auto a : e->args) kids({a}); break;
        case X::SizeOf: out += " " + type(e->of); break;
        case X::LocalRef: out += " " + local(e->local); break;
        case X::GlobalRef: case X::FnRef: out += " " + path(e->decl); break;
        case X::Field: case X::ObjField: kids({e->a}); out += " " + e->text; break;
        case X::Zero: case X::Null: case X::Old: break;
        case X::SliceOf: kids({e->a, e->b, e->c}); break;
        case X::Index: case X::Catch: kids({e->a, e->b}); break;
        case X::Unary: out += " " + e->text; kids({e->a}); break;
        case X::Binary: case X::Logic: out += " " + e->text; kids({e->a, e->b}); break;
        case X::Call: case X::CallVirtual: out += " " + path(e->decl); for (auto a : e->args) kids({a}); break;
        case X::CallValue: kids({e->a}); for (auto a : e->args) kids({a}); break;
        case X::Print: case X::Panic: parts(e); break;
        case X::Assert: kids({e->a}); out += ' '; quoted(e->text); break;
        case X::Alloc: out += " " + type(e->of); kids({e->a}); break;
        default: kids({e->a});
        }
        out += ")";
    }

    void line(int depth, const std::string& s) { out += "\n" + std::string(size_t(depth) * 2, ' ') + s; }
    void block(const Stmt* b, int d)
    {
        out += b->flag ? " {" : " {.";                 // `{.` when control can't reach the end
        for (auto s : b->list) stmt(s, d + 1);
        out += " }";
    }
    void stmt(const Stmt* s, int d)
    {
        line(d, cat("@", s->pos.line, ".", s->pos.col, " "));
        bare(s, d);
    }
    void bare(const Stmt* s, int d)
    {
        auto e = [&](const Expr* x) { out += ' '; expr(x); };
        switch (s->kind) {
        case S::Block: out += "Block"; block(s, d); break;
        case S::Let: out += "Let " + local(s->local); e(s->a); break;
        case S::Assign: out += s->flag ? "Update" : "Assign"; e(s->a); e(s->b); break;
        case S::ExprStmt: out += "Do"; e(s->a); break;
        case S::Return:
            out += s->how == Stmt::Value ? "Return value" : s->how == Stmt::Ok ? "Return ok" : s->how == Stmt::Err ? "Return err" : "Return none";
            e(s->a);
            break;
        case S::If:
            out += "If";
            e(s->a);
            block(s->s1, d);
            if (s->s2) {
                out += " else ";
                if (s->s2->kind == S::If) bare(s->s2, d);
                else block(s->s2, d);
            }
            break;
        case S::While: out += "While"; e(s->a); block(s->s1, d); break;
        case S::Loop: out += "Loop"; e(s->a); out += " " + local(s->local); block(s->s1, d); break;
        case S::DoWhile: out += s->flag ? "DoUntil" : "DoWhile"; block(s->s1, d); e(s->a); break;
        case S::ForRange: out += "ForRange " + local(s->local); e(s->a); e(s->b); block(s->s1, d); break;
        case S::ForEach: {
            std::string index = local(s->local2);      // first, because numbers are given out in order
            out += "ForEach " + index + " " + local(s->local);
            e(s->a);
            block(s->s1, d);
            break;
        }
        case S::Break: out += "Break"; break;
        case S::Continue: out += "Continue"; break;
        case S::Defer: out += "Defer"; stmt(s->s1, d + 1); break;
        case S::Match:
            out += s->on == Stmt::Enum ? "Match enum" : s->on == Stmt::Result ? "Match result" : s->on == Stmt::Class ? "Match class" : "Match int";
            e(s->a);
            for (auto& a : s->arms) {
                line(d + 1, cat("@", a.pos.line, ".", a.pos.col, " =>"));
                if (a.wild) out += " _";
                for (auto& n : a.names) out += " " + n;
                for (auto& i : a.ints) out += " " + i.str();
                for (auto c : a.classes) out += " " + (c ? path(c) : "nullptr");
                for (auto& b : a.binds) out += " (" + local(b.first) + " " + (b.second.empty() ? "-" : b.second) + ")";
                block(a.body, d + 1);
            }
            break;
        }
    }
};

}  // namespace

std::string dump(const Program& p)
{
    Dumper d;
    for (const Decl* s : p.setup) {
        if (s->kind == Decl::Extern) {
            d.out += cat("extern ", d.path(s), " \"", s->header, "\"");
            for (auto& f : s->rfields) d.out += " " + f.name + ":" + d.type(f.ty);
            d.out += " -> " + d.type(s->rret) + "\n";
        } else {
            d.out += cat(s->is_const ? "const " : "var ", d.path(s), ":", d.type(s->rty), " ");
            d.expr(s->value);
            d.out += "\n";
        }
    }
    for (auto& m : p.modules)
        for (auto& it : m->items) {
            if (it->kind == Decl::Struct || it->kind == Decl::Class) {
                d.out += (it->kind == Decl::Class ? "class " : "struct ") + d.path(it.get());
                if (it->parent) d.out += ":" + d.path(it->parent);
                for (auto f : it->slots) d.out += " " + f->name + "=" + d.path(f);
                for (auto& f : it->rfields) d.out += " " + f.name + ":" + d.type(f.ty);
                d.out += "\n";
            } else if (it->kind == Decl::Enum) {
                d.out += "enum " + d.path(it.get());
                for (auto& v : it->rvariants) {
                    d.out += " " + v.name + "(";
                    for (auto& f : v.fields) d.out += " " + f.name + ":" + d.type(f.ty);
                    d.out += ")";
                }
                d.out += "\n";
            }
        }
    for (auto& f : p.functions) {
        d.ids.clear();
        d.out += cat("fn ", d.path(f.decl), "@", f.decl->pos.line, f.decl->self_kind == Decl::SelfValue ? " self" :
                     f.decl->self_kind == Decl::SelfPointer ? " *self" : "");
        for (size_t i = 0; i < f.params.size(); i++) d.out += " " + d.local(f.params[i]) + ":" + d.type(f.decl->rfields[i].ty);
        d.out += " -> " + d.type(f.decl->rret);
        d.block(f.body, 0);
        d.out += "\n";
    }
    return std::move(d.out);
}

}  // namespace cb
