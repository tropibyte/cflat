// From the typed tree to instructions.
#include <algorithm>
#include <cstring>
#include <set>

#include "code.hpp"

namespace cb {

// ============================================================================
// Layout
// ============================================================================

static const uint64_t MAX_SIZE = 0xFFFFFFF0u;      // an offset in a block has 32 bits

static uint64_t round_up(uint64_t n, uint64_t a) { return (n + a - 1) / a * a; }
static uint64_t limited(uint64_t n, const Type* t)
{
    if (n > MAX_SIZE) throw CompileError{cat("`", t->str(), "` is too big: the interpreter's limit is 4 GB"), Pos(), ""};
    return n;
}

Layouts::L Layouts::fields(const std::vector<TypedField>& fs, uint64_t start)
{
    L l{start, 1};
    for (auto& f : fs) {
        L x = of(f.ty);
        l.size = limited(round_up(l.size, x.align) + x.size, f.ty);
        l.align = std::max(l.align, x.align);
    }
    return l;
}

Layouts::L Layouts::of(const Type* t)
{
    auto it = known_.find(t);
    if (it != known_.end()) return it->second;
    L l{8, 8};
    switch (t->t) {
    case T::Void: l = {0, 1}; break;
    case T::Bool: l = {1, 1}; break;
    case T::F32: l = {4, 4}; break;
    case T::F64: case T::Ptr: case T::Fn: case T::Opt: break;
    case T::Str: l = {24, 8}; break;
    case T::Slice: l = {24, 8}; break;                 // a pointer, a length, and the memory from `alloc`, or 0
    case T::Array: {
        L e = of(t->elem);
        if (e.size && t->n > MAX_SIZE / e.size) limited(UINT64_MAX, t);
        l = {t->n * e.size, e.align};
        break;
    }
    case T::Result: {
        L v = of(t->elem), e = of(t->err);
        l.align = std::max(v.align, e.align);
        l.size = round_up(limited(round_up(1, l.align) + std::max(v.size, e.size), t), l.align);
        break;
    }
    case T::Named:
        if (t->is_class()) break;
        if (t->is_struct()) {
            l = fields(t->decl->rfields, 0);
            l.size = std::max<uint64_t>(round_up(l.size, l.align), 1);
        } else {
            uint64_t size = 0, align = 1;
            for (auto& v : t->decl->rvariants) {
                L x = fields(v.fields, 0);
                size = std::max(size, round_up(x.size, x.align));
                align = std::max(align, x.align);
            }
            l.align = std::max<uint64_t>(align, 4);
            l.size = size ? round_up(limited(round_up(4, align) + size, t), l.align) : 4;
        }
        break;
    default: l.size = l.align = uint64_t(t->bits()) / 8;
    }
    return known_[t] = l;
}

uint64_t Layouts::field(const Decl* s, const std::string& name)
{
    uint64_t off = 0;
    for (auto& f : s->rfields) {
        off = round_up(off, align(f.ty));
        if (f.name == name) break;
        off += size(f.ty);
    }
    return off;
}

uint64_t Layouts::payload(const Decl* e, const std::string& variant, const std::string& field)
{
    uint64_t align_all = 1, off = 0;
    for (auto& v : e->rvariants) for (auto& f : v.fields) align_all = std::max(align_all, align(f.ty));
    for (auto& f : e->variant(variant)->fields) {
        off = round_up(off, align(f.ty));
        if (f.name == field) break;
        off += size(f.ty);
    }
    return round_up(4, align_all) + off;
}

uint64_t Layouts::content(const Type* r) { return round_up(1, std::max(align(r->elem), align(r->err))); }

std::vector<Param8> param_layout(const std::vector<const Type*>& params, Layouts& lay, uint64_t& total)
{
    std::vector<Param8> out;
    total = 0;
    for (const Type* t : params) {
        out.push_back(Param8{uint32_t(total), t});
        total = limited(total + round_up(std::max<uint64_t>(lay.size(t), 8), 8), t);
    }
    return out;
}

std::vector<Param8> param_layout(const Decl* f, Layouts& lay, uint64_t& total)
{
    std::vector<const Type*> params;
    for (auto& q : f->rfields) params.push_back(q.ty);
    return param_layout(params, lay, total);
}

// ============================================================================
// Code
// ============================================================================

namespace {

struct Place {
    enum { Frame, Global, Ptr } seg;
    uint32_t off;                  // in the frame or the globals, or from the pointer
    uint32_t reg;                  // the slot that holds the pointer
};

struct Var {
    uint32_t off;
    bool slot;                     // a number in an 8-byte slot, rather than a value in its C layout
};

using Jumps = std::vector<size_t>;                 // instructions whose target isn't known yet

// What has to be done when a scope is left: a `defer`, letting go of what a variable holds, or noting that a function of
// an object is done.
struct Exit {
    const Stmt* stmt;
    const Type* ty;                // null for the last of these
    uint32_t off;
};

struct Gen {
    Program& p;
    Unit& u;
    uint64_t data, globals;
    const StackGuard& guard;
    FnCode* fn = nullptr;
    const Type* ret_ty = nullptr;
    Pos pos;
    uint64_t top = 0;
    uint32_t old_slot = 0;
    std::unordered_map<const Local*, Var> vars;
    std::unordered_map<const Decl*, uint32_t> global_off;
    std::unordered_map<std::string, uint32_t> text_index;
    std::unordered_map<std::string, uint64_t> str_ptr;
    std::unordered_map<const Expr*, uint64_t> text_ptr;
    std::unordered_map<const Type*, uint32_t> type_index;
    std::vector<Decl*> thunks;                     // extern functions used as values
    std::unordered_map<const Decl*, uint32_t> thunk_index;
    std::set<const Local*> shared;                 // locals that something may point into
    std::vector<std::vector<Exit>> defers;
    // References that the statement being generated has in its hands, oldest first. It lets go of them when it is done, and
    // a `try` that leaves does so too. What a later step takes over is taken off the list again.
    struct Held { const Type* ty; uint32_t off; };
    std::vector<Held> held;
    bool effects = false;                          // can that statement run other code of the program?
    const Local* self = nullptr;                   // the `self` of the class function being generated
    std::unordered_map<const Expr*, bool> holds_known;
    std::unordered_map<const Decl*, uint32_t> class_index;
    struct ToDrop { uint32_t helper; const Type* ty; bool elements; };
    std::vector<ToDrop> to_drop;                   // helpers that have a number but no code yet
    std::unordered_map<const Type*, uint32_t> emptiers;          // by slice type: lets go of what the elements hold
    std::unordered_map<const Type*, uint32_t> memory_index;      // the class of memory, by the type of its elements
    const bool counts;                             // does the program have anything that is counted?
    struct LoopCtx { Jumps breaks, continues; size_t defers; };
    std::vector<LoopCtx*> loops;

    Gen(Program& prog, Unit& unit, uint64_t d, uint64_t g, const StackGuard& sg) : p(prog), u(unit), data(d), globals(g), guard(sg), counts(any_class(prog) || prog.types.any_slice()) {}
    static bool any_class(const Program& prog)
    {
        for (auto& m : prog.modules) for (auto& d : m->items) if (d->kind == Decl::Class) return true;
        return false;
    }

    uint64_t size(const Type* t) { return u.layouts.size(t); }
    static bool scalar(const Type* t) { return Layouts::scalar(t); }

    size_t emit(Op op, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, int x = 0)
    {
        fn->code.push_back(Ins{op, uint16_t(x), uint32_t(a), uint32_t(b), uint32_t(c), uint32_t(d)});
        fn->pos.push_back(pos);
        return fn->code.size() - 1;
    }
    static Op plus(Op base, int n) { return Op(int(base) + n); }

    // ---- the frame ----
    uint32_t alloc(uint64_t bytes, uint64_t align = 8)
    {
        uint64_t at = round_up(top, align);
        top = at + round_up(std::max<uint64_t>(bytes, 8), 8);
        if (top > MAX_SIZE) throw CompileError{"the variables of this function take more than 4 GB", fn->decl ? fn->decl->pos : Pos(), ""};
        fn->frame = std::max(fn->frame, uint32_t(top));
        return uint32_t(at);
    }
    uint32_t slot(int64_t want) { return want >= 0 ? uint32_t(want) : alloc(8); }
    uint32_t number(uint64_t v, int64_t want = -1)
    {
        uint32_t s = slot(want);
        emit(Op::CONST, s, v & 0xffffffffu, v >> 32);
        return s;
    }

    // ---- loading and storing ----
    static int load_kind(const Type* t)
    {
        switch (t->t) {
        case T::I8: return 0;
        case T::I16: return 1;
        case T::I32: return 2;
        case T::U8: case T::Bool: return 3;
        case T::U16: return 4;
        case T::U32: case T::F32: return 5;
        default: return 6;
        }
    }
    int store_kind(const Type* t)
    {
        uint64_t n = size(t);
        return n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
    }
    uint32_t load(Place q, const Type* t, int64_t want = -1)
    {
        uint32_t d = slot(want);
        int k = load_kind(t);
        if (q.seg == Place::Frame) emit(plus(Op::LDF_I8, k), d, q.off);
        else if (q.seg == Place::Global) emit(plus(Op::LDG_I8, k), d, q.off);
        else emit(plus(Op::LDP_I8, k), d, q.reg, q.off);
        return d;
    }
    void store(Place q, const Type* t, uint32_t s)
    {
        int k = store_kind(t);
        if (q.seg == Place::Frame) emit(plus(Op::STF_1, k), q.off, s);
        else if (q.seg == Place::Global) emit(plus(Op::STG_1, k), q.off, s);
        else emit(plus(Op::STP_1, k), q.reg, q.off, s);
    }
    void copy_in(uint32_t to, Place q, uint64_t n)                 // into the frame
    {
        if (q.seg == Place::Frame) { if (q.off != to) emit(Op::COPYF, to, q.off, n); }
        else if (q.seg == Place::Global) emit(Op::COPYFG, to, q.off, n);
        else emit(Op::COPYFP, to, q.reg, q.off, n);
    }
    void copy_out(Place q, uint32_t from, uint64_t n)
    {
        if (q.seg == Place::Frame) emit(Op::COPYF, q.off, from, n);
        else if (q.seg == Place::Global) emit(Op::COPYGF, q.off, from, n);
        else emit(Op::COPYPF, q.reg, q.off, from, n);
    }
    uint32_t address(Place q, int64_t want = -1)
    {
        uint32_t d = slot(want);
        if (q.seg == Place::Frame) emit(Op::ADDRF, d, q.off);
        else if (q.seg == Place::Global) number(globals + q.off, d);
        else if (q.off || d != q.reg) emit(Op::ADDI, d, q.reg, q.off);
        return d;
    }

    // ---- places ----
    static bool is_place(const Expr* e)
    {
        return e->kind == X::LocalRef || e->kind == X::GlobalRef || e->kind == X::Field || e->kind == X::ObjField || e->kind == X::Deref
            || e->kind == X::Index;
    }
    // The local a place lies in, or null if it is somewhere else.
    static const Local* root(const Expr* e)
    {
        while (e->kind == X::Field || (e->kind == X::Index && e->a->ty->is(T::Array))) e = e->a;
        return e->kind == X::LocalRef ? e->local : nullptr;
    }

    // now: it is read right away, and nothing else happens before. Then the reading finds out if a slice's memory was freed.
    Place place(const Expr* e, bool now = false)
    {
        guard.check(e->pos);
        if (e->kind == X::LocalRef) return Place{Place::Frame, vars.at(e->local).off, 0};
        if (e->kind == X::GlobalRef) return Place{Place::Global, global_off.at(e->decl), 0};
        if (e->kind == X::Deref) {
            uint32_t r = val(e->a);
            pos = e->pos;
            if (e->a->kind != X::AddrOf && e->a->kind != X::Known && e->a->kind != X::Answer) emit(Op::NULLCHK, r);
            return Place{Place::Ptr, 0, r};
        }
        if (e->kind == X::ObjField) {
            uint32_t s = look(e->a);
            pos = e->pos;
            if (!is_self(e->a)) emit(Op::ALIVE, s, text(e->a->ty->decl->name));
            return Place{Place::Ptr, uint32_t(u.layouts.field(e->a->ty->decl, e->text)), s};
        }
        if (e->kind == X::Field) {
            Place q = place(e->a, now);
            q.off += uint32_t(u.layouts.field(e->a->ty->decl, e->text));
            return q;
        }
        if (e->kind == X::Index) {
            const Type* ct = e->a->ty;
            uint64_t n = size(e->ty);
            if (!ct->is(T::Array)) {
                uint32_t s = ref(e->a), i = val(e->b), d = alloc(8);
                pos = e->pos;
                emit(ct->is(T::Slice) && !now ? Op::MEMIDX : Op::SLICEIDX, d, s, i, n);
                return Place{Place::Ptr, 0, d};
            }
            Place q = place(e->a, now && e->b->kind == X::IntLit);
            if (e->b->kind == X::IntLit) {
                q.off += uint32_t(e->b->cst->i.low() * n);
                return q;
            }
            uint32_t i = val(e->b);
            pos = e->pos;
            emit(Op::CHKIDX, i, ct->n);
            uint32_t base = q.seg == Place::Ptr ? q.reg : address(q), d = alloc(8);
            emit(Op::MADD, d, base, i, n);
            return Place{Place::Ptr, q.seg == Place::Ptr ? q.off : 0, d};
        }
        uint32_t t = alloc(size(e->ty));               // a value that isn't anywhere yet
        agg(e, t);
        if (e->ty->counted() && makes(e)) held.push_back(Held{e->ty, t});
        return Place{Place::Frame, t, 0};
    }

    // Where in the frame a struct, slice or the like can be read. Nothing evaluated later can change it.
    uint32_t ref(const Expr* e)
    {
        while (e->kind == X::Widen) e = e->a;          // a slice that has become `const` is the same slice
        if (is_place(e)) {
            const Local* l = root(e);
            if (l && !shared.count(l)) {
                Place q = place(e);
                if (q.seg == Place::Frame) return q.off;
                uint32_t t = alloc(size(e->ty));
                copy_in(t, q, size(e->ty));
                return t;
            }
        }
        uint32_t t = alloc(size(e->ty));
        agg(e, t);
        if (e->kind == X::StrLit) return t;            // nobody's memory
        if (e->ty->counted() && makes(e)) {
            held.push_back(Held{e->ty, t});
        } else if (e->ty->is_view() && e->ty->counted() && effects) {   // other code may change what it was read from
            keep(e->ty, t);
            held.push_back(Held{e->ty, t});
        }
        return t;
    }

    // ---- references to objects (SPEC K-9 to K-14) ----
    // Does evaluating e make new references, which someone has to let go? A place only shows the ones it holds.
    static bool makes(const Expr* e)
    {
        while (e->kind == X::Widen || e->kind == X::Cast || e->kind == X::Known || (e->kind == X::Answer && e->ty->is_ref())) e = e->a;
        return !is_place(e);
    }
    bool is_self(const Expr* e) const
    {
        while (e->kind == X::Widen || (e->kind == X::Answer && e->ty->is_ref())) e = e->a;
        return e->kind == X::LocalRef && self && e->local == self;
    }

    // Does e, or a part of it, hold references?
    bool holds(const Expr* e)
    {
        if (!e || !counts) return false;
        auto it = holds_known.find(e);
        if (it != holds_known.end()) return it->second;
        guard.check(e->pos);
        // looking into a slice that is in a variable of this function takes nothing in hand, see ref()
        bool look = (e->kind == X::Index || e->kind == X::Len || e->kind == X::SlicePtr) && e->a->kind == X::LocalRef && e->a->ty->is_view()
            && !shared.count(e->a->local);
        bool yes = e->ty->counted() || (!look && holds(e->a)) || holds(e->b) || holds(e->c);
        for (auto a : e->args) yes = yes || holds(a);
        for (auto& q : e->parts) yes = yes || holds(q.value);
        return holds_known[e] = yes;
    }

    // Can running e run other code of the program?
    bool calls(const Expr* e)
    {
        if (!e) return false;
        guard.check(e->pos);
        if (e->kind == X::Call || e->kind == X::CallVirtual || e->kind == X::CallValue || e->kind == X::End || e->kind == X::Free || e->kind == X::Unpin
            || calls(e->a) || calls(e->b) || calls(e->c)) return true;
        for (auto a : e->args) if (calls(a)) return true;
        for (auto& q : e->parts) if (calls(q.value)) return true;
        return false;
    }

    // Letting go of the value at off, which must not be needed after it.
    void drop(const Type* t, uint32_t off)
    {
        uint64_t mark = top;
        if (t->is_ref()) {
            emit(Op::DROPR, off, alloc(8, 16));
        } else if (t->is_view()) {
            emit(Op::DROPR, off + 16, alloc(8, 16));
        } else {
            uint32_t base = alloc(size(t), 16);
            emit(Op::COPYF, base, off, size(t));
            emit(Op::CALLH, dropper(t), base);
        }
        top = mark;
    }
    uint32_t helper(std::unordered_map<const Type*, uint32_t>& known, const Type* t, bool elements)
    {
        auto it = known.emplace(t, uint32_t(u.helpers.size()));
        if (it.second) {
            u.helpers.emplace_back();
            to_drop.push_back(ToDrop{it.first->second, t, elements});
        }
        return it.first->second;
    }
    uint32_t dropper(const Type* t) { return helper(u.droppers, t, false); }
    uint32_t emptier(const Type* slice) { return helper(emptiers, slice, true); }

    // The class of memory from `alloc` for elements of type t.
    uint32_t memory_class(const Type* t)
    {
        if (!t->counted()) t = nullptr;
        auto it = memory_index.emplace(t, uint32_t(u.classes.size()));
        if (it.second) {
            u.classes.push_back(Unit::Class{nullptr, 0, uint32_t(u.helpers.size()), {}, {}, t});
            u.helpers.emplace_back();
        }
        return it.first->second;
    }

    // A value for a fresh piece of frame, with references of its own.
    void own(const Expr* e, uint32_t off)
    {
        init(e, off);
        if (e->ty->counted() && !makes(e)) keep(e->ty, off);
    }
    void keep(const Type* t, uint32_t off)
    {
        if (t->is_ref()) emit(Op::KEEPR, off);
        else if (t->is_view()) emit(Op::KEEPR, off + 16);
        else emit(Op::KEEP, off, type(t));
    }
    // The same, for a step that has more to evaluate before it takes the value over.
    void own_held(const Expr* e, uint32_t off)
    {
        own(e, off);
        if (e->ty->counted()) held.push_back(Held{e->ty, off});
    }
    void take(uint32_t off)                            // the value there has got another owner
    {
        for (size_t i = held.size(); i-- > 0;)
            if (held[i].off == off) { held.erase(held.begin() + std::ptrdiff_t(i)); return; }
    }

    // A reference to look into. In a statement that runs other code, the object stays until the statement is done.
    uint32_t look(const Expr* e)
    {
        if (makes(e)) {
            uint32_t s = val(e);
            if (e->kind != X::Null) held.push_back(Held{e->ty, s});
            return s;
        }
        const Expr* inner = e;
        while (inner->kind == X::Known) inner = inner->a;
        if (!effects || (inner->kind == X::LocalRef && !inner->local->mut)) return val(e);      // that one holds it already
        uint32_t s = val(e, alloc(8));
        emit(Op::KEEPR, s);
        held.push_back(Held{e->ty, s});
        return s;
    }

    // A statement, or a part of one that is done before the rest.
    struct Hold { std::vector<Held> held; bool effects; };
    Hold hold(const Expr* a, const Expr* b = nullptr)
    {
        Hold h{std::move(held), effects};
        held.clear();
        effects = counts && (calls(a) || calls(b));
        return h;
    }
    void let_go()
    {
        for (size_t i = held.size(); i-- > 0;) drop(held[i].ty, held[i].off);
    }
    void done(Hold& h)
    {
        let_go();
        held = std::move(h.held);
        effects = h.effects;
    }

    // ---- literals ----
    uint64_t add_data(const std::string& bytes, size_t align)
    {
        while (u.data.size() % align) u.data += '\0';
        uint64_t at = data + u.data.size();
        u.data += bytes;
        if (u.data.size() > MAX_SIZE) throw CompileError{"this program has more than 4 GB of text in it", Pos(), ""};
        return at;
    }
    uint64_t text_pointer(const Expr* e)               // c"..." and w"...": each is one object
    {
        auto it = text_ptr.find(e);
        if (it != text_ptr.end()) return it->second;
        std::string bytes = e->flag ? utf16(e->text) : e->text;
        bytes.append(e->flag ? 2 : 1, '\0');
        return text_ptr[e] = add_data(bytes, 2);
    }
    static std::string utf16(const std::string& s)     // s is valid UTF-8: the checker made sure
    {
        std::string out;
        auto unit = [&](uint32_t x) { out += char(x & 0xFF); out += char(x >> 8); };
        for (size_t i = 0; i < s.size();) {
            uint32_t c = uint8_t(s[i]);
            int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
            if (more) c &= 0x3Fu >> more;
            for (i++; more > 0; more--) c = c << 6 | (uint8_t(s[i++]) & 0x3F);
            if (c >= 0x10000) { unit(0xD800 + ((c - 0x10000) >> 10)); unit(0xDC00 + ((c - 0x10000) & 0x3FF)); }
            else unit(c);
        }
        return out;
    }
    uint32_t text(const std::string& s)
    {
        auto it = text_index.emplace(s, uint32_t(u.texts.size()));
        if (it.second) u.texts.push_back(s);
        return it.first->second;
    }
    uint32_t type(const Type* t)
    {
        auto it = type_index.emplace(t, uint32_t(u.types.size()));
        if (it.second) u.types.push_back(t);
        return it.first->second;
    }

    // ========================================================================
    // Numbers, bools and pointers: the slot that holds the value. With `want` it goes there, written by the last
    // instruction only, so that `x = x + 1` can work in x's own slot.
    // ========================================================================
    static int int_class(const Type* t)                // the order of CFLAT_INTS
    {
        static const int c[] = {0, 1, 2, 3, 3, 4, 5, 6, 7, 7};
        return c[int(t->t)];
    }
    static Op int_op(Op first, const Type* t) { return plus(first, int_class(t) * (int(Op::ADD_I16) - int(Op::ADD_I8))); }

    uint32_t move(uint32_t s, int64_t want)
    {
        if (want < 0 || uint32_t(want) == s) return s;
        emit(Op::MOV, uint64_t(want), s);
        return uint32_t(want);
    }

    uint32_t val(const Expr* e, int64_t want = -1)
    {
        guard.check(e->pos);
        switch (e->kind) {
        case X::IntLit: return number(e->cst->i.low(), want);
        case X::BoolLit: return number(e->cst->b, want);
        case X::FloatLit: {
            uint64_t bits = 0;
            if (e->ty->is(T::F32)) { float f = float(e->cst->f); std::memcpy(&bits, &f, 4); }
            else std::memcpy(&bits, &e->cst->f, 8);
            return number(bits, want);
        }
        case X::Zero: case X::Null: return number(0, want);
        case X::Known: return val(e->a, want);
        case X::TextPtr: return number(text_pointer(e), want);
        case X::SizeOf: return number(size(e->of), want);
        case X::Old: return move(old_slot, want);
        case X::FnRef: return number(uint64_t(fn_number(e->decl, e->pos)) + 1, want);
        case X::LocalRef: {
            Var v = vars.at(e->local);
            return v.slot ? move(v.off, want) : load(Place{Place::Frame, v.off, 0}, e->ty, want);
        }
        case X::GlobalRef:
            if (e->decl->is_const && (e->decl->value->kind == X::IntLit || e->decl->value->kind == X::BoolLit)) return val(e->decl->value, want);
            return load(place(e), e->ty, want);
        case X::Field: case X::ObjField: case X::Deref: case X::Index: {
            Place q = place(e, true);
            pos = e->pos;
            return load(q, e->ty, want);
        }
        case X::AddrOf: return address(place(e->a), want);
        case X::Answer: {
            bool test = e->ty->is_ref();               // then the object itself is the value
            uint32_t o = test ? val(e->a, want) : look(e->a), d = test ? alloc(8) : slot(want);
            std::vector<uint32_t> t(class_index.size());
            for (auto& r : e->table) {
                uint32_t& at = t[class_index.at(r.first)];
                at = r.second == "-" ? 0 : test ? 1 : uint32_t(u.layouts.field(r.first, r.second)) + 1;
            }
            size_t k = size_t(std::find(u.answers.begin(), u.answers.end(), t) - u.answers.begin());
            if (k == u.answers.size()) u.answers.push_back(t);
            pos = e->pos;
            if (!is_self(e->a)) emit(Op::ALIVE, o, text(e->a->ty->decl->name));
            emit(Op::ANSWER, d, o, k, text(e->text));
            return test ? o : d;
        }
        case X::Len: {
            if (e->a->ty->is(T::Array)) {
                if (is_place(e->a)) place(e->a);
                else ref(e->a);
                return number(e->a->ty->n, want);
            }
            return move(ref(e->a) + 8, want);
        }
        case X::SlicePtr: return move(ref(e->a), want);
        case X::Widen:
            if (!e->ty->is_float()) return val(e->a, want);
            return one(Op::F2D, val(e->a), want);
        case X::Cast: return cast(e, want);
        case X::Malloc: {
            uint32_t n = val(e->a), s = alloc(24);
            pos = e->pos;
            emit(Op::ALLOC, s, n, 1, 0);               // a slice of bytes, and its pointer
            return move(s, want);
        }
        case X::AsObject: {
            bool ticket = !e->a->ty->is_ref();
            uint32_t s = ticket ? val(e->a) : look(e->a), d = slot(want);
            pos = e->pos;
            emit(ticket ? Op::REDEEM : Op::ASOBJ, d, s, class_index.at(e->decl), ticket && e->ty->read_only());
            return d;
        }
        case X::Ticket: {
            uint32_t s = look(e->a), d = slot(want);
            pos = e->pos;
            if (e->a->ty->is(T::Opt)) s = one(Op::LIVE, s, -1);          // there, what has ended is nullptr
            emit(Op::TICKET, d, s, e->a->ty->read_only(), e->flag);
            return d;
        }
        case X::Unary: return unary(e, want);
        case X::Binary: return binary(e, want);
        case X::Logic: {
            uint32_t d = alloc(8);
            Jumps no;
            branch(e, false, no);
            number(1, d);
            size_t end = emit(Op::JMP);
            land(no);
            number(0, d);
            land({end});
            return move(d, want);
        }
        case X::Try: return load(Place{Place::Frame, try_value(e), 0}, e->ty, want);
        case X::Catch: {
            uint32_t r = alloc(size(e->a->ty)), d = alloc(8);
            own(e->a, r);
            size_t bad = fails(r);
            load(Place{Place::Frame, r + uint32_t(u.layouts.content(e->a->ty)), 0}, e->ty, d);
            size_t none = emit(Op::ZEROF), end = emit(Op::JMP);
            land({bad});
            fallback(e, r, d, none);
            land({end});
            return move(d, want);
        }
        case X::Call: case X::CallVirtual: case X::CallValue: return move(call(e), want);
        case X::New: {
            std::vector<uint32_t> at;
            for (auto a : e->args) {
                at.push_back(alloc(size(a->ty)));
                own_held(a, at.back());
            }
            uint32_t d = alloc(8);
            pos = e->pos;
            emit(Op::NEWOBJ, d, class_index.at(e->decl));
            for (size_t i = 0; i < at.size(); i++) {
                Place q{Place::Ptr, uint32_t(u.layouts.field(e->decl, e->names[i])), d};
                if (scalar(e->args[i]->ty)) store(q, e->args[i]->ty, at[i]);
                else copy_out(q, at[i], size(e->args[i]->ty));
                if (e->args[i]->ty->counted()) take(at[i]);
            }
            return move(d, want);
        }
        default: throw CompileError{"internal error: this isn't a number", e->pos, ""};
        }
    }

    // Of a `catch` whose error union at r holds an error. none: the instruction that clears what this would hold, when it
    // isn't needed.
    void fallback(const Expr* e, uint32_t r, uint32_t to, size_t none)
    {
        const Type* t = e->a->ty;
        if (t->err->counted()) drop(t->err, r + uint32_t(u.layouts.content(t)));
        uint64_t start = top;
        own(e->b, to);
        fn->code[none].a = uint32_t(start);
        fn->code[none].b = holds(e->b) ? uint32_t(top - start) : 0;
    }

    uint32_t one(Op op, uint32_t a, int64_t want, int x = 0)
    {
        uint32_t d = slot(want);
        emit(op, d, a, 0, 0, x);
        return d;
    }
    uint32_t two(Op op, uint32_t a, uint32_t b, int64_t want, int x = 0)
    {
        uint32_t d = slot(want);
        emit(op, d, a, b, 0, x);
        return d;
    }

    uint32_t cast(const Expr* e, int64_t want)
    {
        const Type *f = e->a->ty, *to = e->ty;
        if (f == to) return val(e->a, want);
        if (f->is_enum()) {
            uint32_t s = load(Place{Place::Frame, ref(e->a), 0}, p.types.prim(T::I32));
            return one(int_op(Op::NORM_I8, to), s, want);
        }
        uint32_t s = val(e->a);
        pos = e->pos;
        if (f->is(T::Opt) && (to->is(T::Ptr) || to->is(T::Fn))) emit(Op::NULLCHK, s, to->is(T::Fn));     // this is where it has to be there
        if (to->is_float()) {
            if (f->is_float()) return one(to->is(T::F32) ? Op::D2F : Op::F2D, s, want);
            return one(f->is_signed() ? to->is(T::F32) ? Op::S2F : Op::S2D : to->is(T::F32) ? Op::U2F : Op::U2D, s, want);
        }
        if (f->is_float()) {
            if (f->is(T::F32)) s = one(Op::F2D, s, -1);
            return one(int_op(Op::D2I_I8, to), s, want, int(to->t));
        }
        if (to->is_int() && to->bits() < 64) return one(int_op(Op::NORM_I8, to), s, want);
        return move(s, want);                          // to 64 bits, or between pointers and integers: the bits stay
    }

    uint32_t unary(const Expr* e, int64_t want)
    {
        uint32_t s = val(e->a);
        pos = e->pos;
        if (e->text == "!") return one(Op::BNOT, s, want);
        if (e->text == "~") {
            uint32_t n = one(Op::NOT, s, -1);
            return one(int_op(Op::NORM_I8, e->ty), n, want);
        }
        if (e->ty->is_float()) return one(e->ty->is(T::F32) ? Op::NEGS : Op::NEGD, s, want);
        return two(int_op(Op::SUB_I8, e->ty), number(0), s, want, int(e->ty->t));
    }

    uint32_t binary(const Expr* e, int64_t want)
    {
        const std::string& op = e->text;
        const Type* t = e->a->ty;
        if (t->is(T::Str)) {
            uint32_t l = ref(e->a), r = ref(e->b);
            if (op == "==") return two(Op::STREQ, l, r, want);
            return one(Op::BNOT, two(Op::STREQ, l, r, -1), want);
        }
        uint32_t l, r;
        if (t->is_ref()) {
            l = look(e->a);
            r = look(e->b);
            uint32_t a = one(Op::LIVE, l, -1), b = one(Op::LIVE, r, -1);
            return two(op == "==" ? Op::EQ : Op::NE, a, b, want);
        }
        if (t->is_enum()) {
            l = load(Place{Place::Frame, ref(e->a), 0}, p.types.prim(T::I32));
            r = load(Place{Place::Frame, ref(e->b), 0}, p.types.prim(T::I32));
        } else {
            l = val(e->a);
            r = val(e->b);
        }
        pos = e->pos;
        if (t->is_float()) {
            Op first = t->is(T::F32) ? Op::ADDS : Op::ADDD;
            if (op == ">" || op == ">=") std::swap(l, r);
            int k = op == "+" ? 0 : op == "-" ? 1 : op == "*" ? 2 : op == "/" ? 3 : op == "==" ? 5 : op == "!=" ? 6
                    : op == "<" || op == ">" ? 7 : 8;
            return two(plus(first, k), l, r, want);
        }
        if (comparison_ops().count(op)) {
            if (op == ">" || op == ">=") std::swap(l, r);
            bool sign = t->is_int() && t->is_signed();
            return two(op == "==" ? Op::EQ : op == "!=" ? Op::NE : op == "<" || op == ">" ? sign ? Op::LTS : Op::LTU
                       : sign ? Op::LES : Op::LEU, l, r, want);
        }
        if (op == "&") return two(Op::AND, l, r, want);
        if (op == "|") return two(Op::OR, l, r, want);
        if (op == "^") return two(Op::XOR, l, r, want);
        if (op == "+%" || op == "-%" || op == "*%") {
            uint32_t n = two(op[0] == '+' ? Op::WADD : op[0] == '-' ? Op::WSUB : Op::WMUL, l, r, -1);
            return one(int_op(Op::NORM_I8, t), n, want);
        }
        Op first = op == "+" ? Op::ADD_I8 : op == "-" ? Op::SUB_I8 : op == "*" ? Op::MUL_I8 : op == "/" ? Op::DIV_I8
                   : op == "%" ? Op::REM_I8 : op == "<<" ? Op::SHL_I8 : Op::SHR_I8;
        return two(int_op(first, t), l, r, want, int(t->t));
    }

    // ---- jumps ----
    void land(const Jumps& js) { for (size_t j : js) fn->code[j].c = uint32_t(fn->code.size()); }
    void loop_to(const Jumps& js, size_t target) { for (size_t j : js) fn->code[j].c = uint32_t(target); }

    // Jump if e is `sense`. The jumps go on `to`.
    void branch(const Expr* e, bool sense, Jumps& to)
    {
        guard.check(e->pos);
        if (e->kind == X::Unary && e->text == "!") return branch(e->a, !sense, to);
        if (e->kind == X::Logic) {
            bool both = (e->text == "&&") == sense;    // both sides decide: the left one can only rule it out
            bool clear = holds(e->b);
            Jumps skip, out;
            branch(e->a, both ? !sense : sense, both || clear ? skip : to);
            uint64_t start = top;
            branch(e->b, sense, to);
            if (clear) {                               // without the right side, what it would hold is nothing
                out.push_back(emit(Op::JMP));
                land(skip);
                emit(Op::ZEROF, start, top - start);
                if (!both) to.push_back(emit(Op::JMP));
                land(out);
            } else {
                land(skip);
            }
            return;
        }
        const Type* t = e->kind == X::Binary ? e->a->ty : nullptr;
        if (t && comparison_ops().count(e->text) && (t->is_int() || t->is(T::Bool) || t->is(T::Ptr) || t->is(T::Fn) || (t->is(T::Opt) && !t->is_ref()))) {
            uint32_t l = val(e->a), r = val(e->b);
            pos = e->pos;
            std::string op = e->text;
            if (op == "==" || op == "!=") {
                to.push_back(emit((op == "==") == sense ? Op::JEQ : Op::JNE, l, r));
                return;
            }
            if (op == ">" || op == ">=") std::swap(l, r);
            bool less = op == "<" || op == ">";
            if (!sense) {                              // not l < r  is  r <= l
                std::swap(l, r);
                less = !less;
            }
            bool sign = t->is_signed();
            to.push_back(emit(less ? sign ? Op::JLTS : Op::JLTU : sign ? Op::JLES : Op::JLEU, l, r));
            return;
        }
        uint32_t v = val(e);
        to.push_back(emit(sense ? Op::JNZ : Op::JZ, v));
    }

    size_t fails(uint32_t r)                           // jump if the error union at r holds an error
    {
        uint32_t ok = alloc(8);
        emit(Op::LDF_U8, ok, r);
        return emit(Op::JZ, ok);
    }

    uint32_t try_value(const Expr* e)                  // where the content of the error union is
    {
        const Type* t = e->a->ty;
        uint32_t r = alloc(size(t));
        own(e->a, r);
        uint32_t ok = alloc(8);
        emit(Op::LDF_U8, ok, r);
        size_t good = emit(Op::JNZ, ok);
        uint64_t mark = top;
        uint32_t out = alloc(size(ret_ty));
        emit(Op::STF_1, out, number(0));
        if (size(t->err)) emit(Op::COPYF, out + u.layouts.content(ret_ty), r + u.layouts.content(t), size(t->err));
        let_go();
        run_defers(0);
        emit(Op::RETN, out, size(ret_ty));
        top = mark;
        land({good});
        return r + uint32_t(u.layouts.content(t));
    }

    uint32_t extern_number(Decl* d, Pos at)
    {
        auto it = u.extern_index.emplace(d, uint32_t(u.externs.size()));
        if (it.second) {
            u.externs.push_back(d);
            u.extern_calls.push_back(at);
        }
        return it.first->second;
    }
    uint32_t fn_number(Decl* d, Pos at)
    {
        if (d->kind == Decl::Fn) return u.fn_index.at(d);
        extern_number(d, at);
        auto it = thunk_index.emplace(d, u.setup + 1 + uint32_t(thunks.size()));
        if (it.second) thunks.push_back(d);
        return it.first->second;
    }

    uint32_t call(const Expr* e)                       // where the result is
    {
        uint64_t total;
        uint32_t callee = 0;
        bool value = e->kind == X::CallValue;
        if (value) callee = val(e->a);
        auto params = value ? param_layout(e->a->ty->params, u.layouts, total) : param_layout(e->decl, u.layouts, total);
        // The callee's frame starts here, on top of the arguments, and its result comes back here. What this function
        // still needs is all below; the temporaries above were for the arguments.
        uint32_t base = alloc(std::max(total, size(e->ty)), 16);
        size_t before = held.size();
        for (size_t i = 0; i < params.size(); i++) own_held(e->args[i], base + params[i].off);
        if (value || e->decl->kind == Decl::Fn)        // the callee lets go of them, unless it is the host's
            for (size_t i = 0; i < params.size(); i++) if (e->args[i]->ty->counted()) take(base + params[i].off);
        if (held.size() != before) {                   // the arguments have left something above them that has to stay
            uint32_t above = alloc(std::max(total, size(e->ty)), 16);
            if (total) emit(Op::COPYF, above, base, total);
            base = above;
        }
        pos = e->pos;
        if (!value && e->decl->kind == Decl::Fn && e->decl->self_kind && e->args[0]->ty->is_class() && !is_self(e->args[0]))
            emit(Op::ALIVE, base, text(e->args[0]->ty->decl->name));       // an object that has ended can't start anything new
        if (e->kind == X::CallVirtual) emit(Op::VCALL, e->decl->slot, base, class_index.at(e->decl->root->rfields[0].ty->decl));
        else if (value) emit(Op::CALLV, callee, base, type(e->a->ty));
        else if (e->decl->kind == Decl::Fn) emit(Op::CALL, u.fn_index.at(e->decl), base);
        else emit(Op::HOST, extern_number(e->decl, e->pos), base);
        return base;
    }
    void init(const Expr* e, uint32_t off)             // a value for a fresh slot or piece of frame
    {
        if (scalar(e->ty)) val(e, off);
        else agg(e, off);
    }
    void init_field(const Expr* e, uint32_t off)       // the same, inside a bigger value
    {
        if (e->ty->counted()) own_held(e, off);
        else if (scalar(e->ty)) store(Place{Place::Frame, off, 0}, e->ty, val(e));
        else agg(e, off);
    }

    // ========================================================================
    // Everything else: written to the frame at `to`, which nothing else uses
    // ========================================================================
    void agg(const Expr* e, uint32_t to)
    {
        guard.check(e->pos);
        const Type* t = e->ty;
        switch (e->kind) {
        case X::StrLit: {
            auto it = str_ptr.find(e->text);
            if (it == str_ptr.end()) it = str_ptr.emplace(e->text, add_data(e->text, 1)).first;
            number(it->second, to);
            number(e->text.size(), to + 8);
            number(0, to + 16);
            return;
        }
        case X::Zero: emit(Op::ZEROF, to, size(t)); return;
        case X::LocalRef: case X::GlobalRef: case X::Field: case X::ObjField: case X::Deref: case X::Index: {
            Place q = place(e, true);
            pos = e->pos;
            copy_in(to, q, size(t));
            return;
        }
        case X::StructLit:
            for (size_t i = 0; i < e->args.size(); i++) init_field(e->args[i], to + uint32_t(u.layouts.field(e->decl, e->names[i])));
            for (size_t i = 0; i < e->args.size(); i++)
                if (e->args[i]->ty->counted()) take(to + uint32_t(u.layouts.field(e->decl, e->names[i])));
            return;
        case X::EnumLit: {
            auto& vs = e->decl->rvariants;
            const TypedVariant* v = e->decl->variant(e->text);
            emit(Op::STF_4, to, number(uint64_t(v - vs.data())));
            for (size_t i = 0; i < e->args.size(); i++)
                init_field(e->args[i], to + uint32_t(u.layouts.payload(e->decl, e->text, v->fields[i].name)));
            for (size_t i = 0; i < e->args.size(); i++)
                if (e->args[i]->ty->counted()) take(to + uint32_t(u.layouts.payload(e->decl, e->text, v->fields[i].name)));
            return;
        }
        case X::ArrayLit:
            for (size_t i = 0; i < e->args.size(); i++) {
                uint64_t mark = top;
                size_t before = held.size();
                init_field(e->args[i], to + uint32_t(i * size(t->elem)));
                if (held.size() == before + t->counted()) top = mark;
            }
            if (t->counted()) for (size_t i = 0; i < e->args.size(); i++) take(to + uint32_t(i * size(t->elem)));
            return;
        case X::Cast: case X::Widen: agg(e->a, to); return;             // Widen: a slice that has become `const`
        case X::Try: emit(Op::COPYF, to, try_value(e), size(t)); return;
        case X::Catch: {
            uint32_t r = alloc(size(e->a->ty));
            own(e->a, r);
            size_t bad = fails(r);
            emit(Op::COPYF, to, r + u.layouts.content(e->a->ty), size(t));
            size_t none = emit(Op::ZEROF), end = emit(Op::JMP);
            land({bad});
            fallback(e, r, to, none);
            land({end});
            return;
        }
        case X::Call: case X::CallVirtual: case X::CallValue: emit(Op::COPYF, to, call(e), size(t)); return;
        case X::SliceOf: slice_of(e, to); return;
        case X::Format: write(e); emit(Op::PTEXT, to, memory_class(p.types.prim(T::U8))); return;
        case X::Alloc: {
            uint32_t n = val(e->a);
            pos = e->pos;
            emit(Op::ALLOC, to, n, size(e->of), e->flag ? 0 : memory_class(e->of) + 1);
            return;
        }
        default: throw CompileError{"internal error: this isn't a value", e->pos, ""};
        }
    }

    void slice_of(const Expr* e, uint32_t to)
    {
        uint32_t ptr, len, mem = 0;
        uint64_t n = 1;
        if (e->a->ty->is(T::Array)) {
            n = size(e->a->ty->elem);
            ptr = address(place(e->a));
            len = number(e->a->ty->n);
        } else {
            if (e->a->ty->is(T::Slice)) n = size(e->a->ty->elem);
            uint32_t s = ref(e->a);
            ptr = s;
            len = s + 8;
            mem = s + 16;
        }
        uint32_t lo = e->b ? val(e->b) : number(0);
        uint32_t hi = e->c ? val(e->c) : len;
        pos = e->pos;
        emit(Op::CHKRANGE, lo, hi, len);
        uint32_t q = alloc(8);                         // `to` may be what is being sliced
        emit(Op::MADD, q, ptr, lo, n);
        if (e->a->ty->is_view()) {                     // a view of the same memory
            if (to + 16 != mem) emit(Op::MOV, to + 16, mem);
            if (e->ty->counted()) keep(e->ty, to);
        } else if (e->ty->is(T::Slice)) {
            number(0, to + 16);
        }
        emit(Op::SUB, to + 8, hi, lo);
        emit(Op::MOV, to, q);
    }

    void write(const Expr* e)                          // the parts of a print, panic or format
    {
        std::vector<uint32_t> at;
        for (auto& q : e->parts) {                     // every value first, then the printing
            if (!q.value) continue;
            uint32_t s = alloc(size(q.value->ty));
            own_held(q.value, s);
            at.push_back(s);
        }
        pos = e->pos;
        emit(Op::PBEGIN);
        size_t k = 0;
        for (auto& q : e->parts) {
            if (!q.value) emit(Op::PLIT, text(q.text));
            else emit(Op::PVAL, at[k++], type(q.value->ty), text(q.spec));
        }
    }

    // ---- expressions that are run for what they do ----
    void effect(const Expr* e)
    {
        if (scalar(e->ty)) { val(e); return; }
        if (!e->ty->is(T::Void)) { agg(e, alloc(size(e->ty))); return; }
        switch (e->kind) {
        case X::Call: case X::CallVirtual: case X::CallValue: call(e); return;
        case X::Try: try_value(e); return;
        case X::Print: case X::Panic: {
            write(e);
            emit(e->kind == X::Print ? Op::PEND : Op::PANICEND);
            return;
        }
        case X::PanicStr: { uint32_t s = ref(e->a); pos = e->pos; emit(Op::PANICSTR, s); return; }
        case X::Assert: { uint32_t s = val(e->a); pos = e->pos; emit(Op::ASSERT, s, text("assertion failed: " + e->text)); return; }
        case X::Free: {
            if (!e->a->ty->is(T::Slice)) { uint32_t p = val(e->a); pos = e->pos; emit(Op::FREERAW, p, alloc(8, 16)); return; }
            uint32_t s = ref(e->a);
            pos = e->pos;
            size_t unmanaged = emit(Op::JZ, s + 16);
            uint64_t mark = top;
            emit(Op::CHKMEM, s);
            emit(Op::ENDOBJ, s + 16, alloc(8, 16));
            top = mark;
            size_t end = emit(Op::JMP);
            land({unmanaged});
            if (e->a->ty->elem->counted()) {
                uint32_t base = alloc(24, 16);
                emit(Op::COPYF, base, s, 24);
                emit(Op::CALLH, emptier(e->a->ty), base);
                top = mark;
            }
            emit(Op::FREE, s);
            land({end});
            return;
        }
        case X::Unpin: {
            uint32_t s = val(e->a), o = alloc(8);
            pos = e->pos;
            emit(Op::UNPIN, o, s);
            emit(Op::DROPR, o, alloc(8, 16));
            return;
        }
        case X::End: { uint32_t s = look(e->a); pos = e->pos; emit(Op::ENDOBJ, s, alloc(8, 16)); return; }
        default: throw CompileError{"internal error: this does nothing", e->pos, ""};
        }
    }

    // ========================================================================
    // Statements
    // ========================================================================
    void run_defers(size_t depth)                      // of the scopes from `depth` inward, last in first out
    {
        for (size_t i = defers.size(); i-- > depth;) {
            auto list = defers[i];
            for (size_t k = list.size(); k-- > 0;) {
                const Exit& x = list[k];
                if (x.stmt) { stmt(x.stmt); continue; }
                if (x.ty) { drop(x.ty, x.off); continue; }
                uint64_t mark = top;
                emit(Op::IDLE, x.off, alloc(8, 16));
                top = mark;
            }
        }
    }
    bool any_defers() const { return std::any_of(defers.begin(), defers.end(), [](auto& d) { return !d.empty(); }); }

    uint32_t declare(const Local* l)
    {
        bool in_slot = scalar(l->ty) && !shared.count(l);
        uint32_t off = alloc(in_slot ? 8 : size(l->ty));
        vars[l] = Var{off, in_slot};
        return off;
    }
    void define(const Local* l, const Expr* e)
    {
        uint32_t off = declare(l);
        uint64_t mark = top;
        Hold h = hold(e);
        if (scalar(l->ty) && !vars[l].slot && !l->ty->counted()) store(Place{Place::Frame, off, 0}, l->ty, val(e));
        else own(e, off);
        done(h);
        top = mark;
        drop_later(l->ty, off);
    }
    void drop_later(const Type* t, uint32_t off)       // when the scope ends, or is left, in turn with its `defer`s
    {
        if (t->counted()) defers.back().push_back(Exit{nullptr, t, off});
    }

    template <class F> void scope(const Stmt* b, F before)
    {
        uint64_t mark = top;
        defers.emplace_back();
        before();
        for (const Stmt* s : b->list) stmt(s);
        if (b->flag) run_defers(defers.size() - 1);
        defers.pop_back();
        top = mark;
    }
    void block(const Stmt* b) { scope(b, [] {}); }

    void stmt(const Stmt* s)
    {
        guard.check(s->pos);
        pos = s->pos;
        if (s->kind == S::Let && s->local) { define(s->local, s->a); return; }
        if (s->kind == S::Defer) { defers.back().push_back(Exit{s->s1, nullptr, 0}); return; }
        uint64_t mark = top;
        switch (s->kind) {
        case S::Block: block(s); break;
        case S::Let: case S::ExprStmt: {
            Hold h = hold(s->a);
            if (s->a->ty->counted()) {
                uint32_t t = alloc(size(s->a->ty));
                own(s->a, t);
                done(h);
                drop(s->a->ty, t);
                break;
            }
            effect(s->a);
            done(h);
            break;
        }
        case S::Assign: assign(s); break;
        case S::Return: st_return(s); break;
        case S::If: st_if(s); break;
        case S::While: {
            size_t skip = emit(Op::JMP), start = fn->code.size();
            LoopCtx l{{}, {}, defers.size()};
            body(l, s->s1);
            land(l.continues);
            land({skip});
            again(s->a, true, start);
            land(l.breaks);
            break;
        }
        case S::DoWhile: {
            size_t start = fn->code.size();
            LoopCtx l{{}, {}, defers.size()};
            body(l, s->s1);
            land(l.continues);
            again(s->a, !s->flag, start);
            land(l.breaks);
            break;
        }
        case S::Loop: {
            if (s->a) { counted(nullptr, s->a, s->local, s->s1); break; }
            size_t start = fn->code.size();
            LoopCtx l{{}, {}, defers.size()};
            body(l, s->s1);
            land(l.continues);
            emit(Op::TICK);
            emit(Op::JMP, 0, 0, start);
            land(l.breaks);
            break;
        }
        case S::ForRange: counted(s->a, s->b, s->local, s->s1); break;
        case S::ForEach: for_each(s); break;
        case S::Break: run_defers(loops.back()->defers); loops.back()->breaks.push_back(emit(Op::JMP)); break;
        case S::Continue: run_defers(loops.back()->defers); loops.back()->continues.push_back(emit(Op::JMP)); break;
        case S::Match: match(s); break;
        case S::Defer: break;
        }
        top = mark;
    }

    template <class F> void body(LoopCtx& l, const Stmt* b, F before)
    {
        loops.push_back(&l);
        scope(b, before);
        loops.pop_back();
    }
    void body(LoopCtx& l, const Stmt* b) { body(l, b, [] {}); }
    void again(const Expr* cond, bool sense, size_t start)
    {
        emit(Op::TICK);
        uint64_t mark = top;
        Jumps back;
        test(cond, sense, back);
        loop_to(back, start);
        top = mark;
    }

    // A whole condition, which lets go of what it holds before anything else happens.
    void test(const Expr* e, bool sense, Jumps& to)
    {
        if (!holds(e)) { branch(e, sense, to); return; }
        Hold h = hold(e);
        uint32_t v = val(e, alloc(8));
        done(h);
        to.push_back(emit(sense ? Op::JNZ : Op::JZ, v));
    }
    void whole(const Expr* e, uint32_t off)            // the same, for a value
    {
        Hold h = hold(e);
        own(e, off);
        done(h);
    }

    void counted(const Expr* lo, const Expr* hi, const Local* var, const Stmt* b)
    {
        uint32_t i = alloc(8), end = alloc(8);
        uint64_t mark = top;
        if (lo) whole(lo, i);
        else number(0, i);
        whole(hi, end);
        top = mark;
        if (var) vars[var] = Var{i, true};             // nothing can change it, so it can be the counter itself
        size_t skip = emit(Op::JMP), start = fn->code.size();
        LoopCtx l{{}, {}, defers.size()};
        body(l, b);
        land(l.continues);
        emit(Op::ADDI, i, i, 1);
        land({skip});
        emit(Op::TICK);
        emit(hi->ty->is_signed() ? Op::JLTS : Op::JLTU, i, end, start);
        land(l.breaks);
    }

    void for_each(const Stmt* s)
    {
        const Type* t = s->a->ty;
        const Type* et = t->is(T::Str) ? p.types.prim(T::U8) : t->elem;
        uint32_t h = alloc(24), i = alloc(8);          // the slice being walked, or the pointer and length of something else
        bool kept = t->is_view() && t->counted() && !(s->a->kind == X::LocalRef && !s->a->local->mut);      // otherwise the local holds its memory
        Hold outer = hold(nullptr);                    // what it is found through stays for the whole loop
        effects = true;
        if (t->is(T::Array)) {
            address(place(s->a), h);
            number(t->n, h + 8);
        } else {
            if (kept) own(s->a, h);
            else agg(s->a, h);
        }
        defers.emplace_back();
        for (auto& x : held) drop_later(x.ty, x.off);
        if (kept) drop_later(t, h);
        held = std::move(outer.held);
        effects = outer.effects;
        number(0, i);
        size_t skip = emit(Op::JMP), start = fn->code.size();
        LoopCtx l{{}, {}, defers.size()};
        body(l, s->s1, [&] {
            if (s->local2) vars[s->local2] = Var{i, true};
            if (!s->local) return;
            uint32_t v = declare(s->local), q = alloc(8);
            pos = s->pos;
            emit(Op::SLICEIDX, q, h, i, size(et));
            Place at{Place::Ptr, 0, q};
            if (vars[s->local].slot) load(at, et, v);
            else copy_in(v, at, size(et));
            if (et->counted()) { keep(et, v); drop_later(et, v); }
        });
        land(l.continues);
        emit(Op::ADDI, i, i, 1);
        land({skip});
        emit(Op::TICK);
        emit(Op::JLTU, i, h + 8, start);
        land(l.breaks);
        run_defers(defers.size() - 1);
        defers.pop_back();
    }

    void assign(const Stmt* s)
    {
        const Type* t = s->a->ty;
        const Local* l = s->a->kind == X::LocalRef ? s->a->local : nullptr;
        Hold h = hold(s->a, s->b);
        if (t->counted()) {                            // the new value first, and the old one let go last: it can hold the new one
            Place q = place(s->a);
            uint32_t v = alloc(size(t)), old = alloc(size(t));
            own(s->b, v);
            pos = s->pos;
            copy_in(old, q, size(t));
            copy_out(q, v, size(t));
            drop(t, old);
            done(h);
            return;
        }
        if (l && vars.at(l).slot) {
            old_slot = vars.at(l).off;
            val(s->b, old_slot);
            done(h);
            return;
        }
        Place q = place(s->a);                         // S-3: found once, before the right side runs
        if (s->flag) {
            pos = s->a->pos;
            old_slot = load(q, t);
        }
        if (scalar(t)) {
            uint32_t v = val(s->b);
            pos = s->pos;
            store(q, t, v);
        } else {
            uint32_t v = alloc(size(t));
            agg(s->b, v);
            pos = s->pos;
            copy_out(q, v, size(t));
        }
        done(h);
    }

    void st_if(const Stmt* s)
    {
        Jumps ends;
        for (;; s = s->s2) {
            Jumps no;
            pos = s->pos;
            uint64_t mark = top;
            test(s->a, false, no);
            top = mark;
            block(s->s1);
            if (!s->s2) { land(no); break; }
            if (s->s1->flag) ends.push_back(emit(Op::JMP));
            land(no);
            if (s->s2->kind != S::If) { block(s->s2); break; }
        }
        land(ends);
    }

    void st_return(const Stmt* s)
    {
        if (s->how == Stmt::None) {
            run_defers(0);
            emit(Op::RET);
            return;
        }
        bool later = any_defers() || holds(s->a);      // then the value has to be safe from what they do
        if (s->how == Stmt::Value && scalar(ret_ty)) {
            uint32_t v;
            if (later) whole(s->a, v = alloc(8));
            else v = val(s->a);
            run_defers(0);
            emit(Op::RET8, v);
            return;
        }
        uint32_t v;
        if (s->how == Stmt::Value) {
            if (later) whole(s->a, v = alloc(size(ret_ty)));
            else v = ref(s->a);
        } else {
            v = alloc(size(ret_ty));
            if (s->a) {
                Hold h = hold(s->a);
                uint32_t at = v + uint32_t(u.layouts.content(ret_ty));
                init_field(s->a, at);
                if (s->a->ty->counted()) take(at);
                done(h);
            }
            emit(Op::STF_1, v, number(s->how == Stmt::Ok));
        }
        run_defers(0);
        emit(Op::RETN, v, size(ret_ty));
    }

    void match(const Stmt* s)
    {
        const Type* t = s->a->ty;
        uint32_t at = 0, v;
        defers.emplace_back();
        if (s->on == Stmt::Int) {
            whole(s->a, v = alloc(8));
        } else if (s->on == Stmt::Class) {
            whole(s->a, at = alloc(8));
            drop_later(t, at);
            pos = s->pos;
            if (t->is_class()) emit(Op::ALIVE, at, text(t->decl->name));
            emit(Op::LIVE, v = alloc(8), at);
        } else {
            if (holds(s->a)) {
                whole(s->a, at = alloc(size(t)));
                drop_later(t, at);
            } else {
                at = ref(s->a);
            }
            v = alloc(8);
            emit(s->on == Stmt::Enum ? Op::LDF_I32 : Op::LDF_U8, v, at);
        }
        uint32_t k = alloc(8);
        Jumps ends;
        for (const Arm& a : s->arms) {
            Jumps yes, no;
            auto test = [&](uint64_t n) {
                number(n, k);
                yes.push_back(emit(Op::JEQ, v, k));
            };
            for (auto& n : a.names)
                test(s->on == Stmt::Result ? n == "ok" : uint64_t(t->decl->variant(n) - t->decl->rvariants.data()));
            for (auto& n : a.ints) test(n.low());
            for (auto c : a.classes) {
                if (!c) { test(0); continue; }
                emit(Op::IS, k, v, class_index.at(c));
                yes.push_back(emit(Op::JNZ, k));
            }
            if (!a.wild) no.push_back(emit(Op::JMP));
            land(yes);
            scope(a.body, [&] {
                for (auto& b : a.binds) {
                    const Local* l = b.first;
                    uint32_t from = s->on == Stmt::Class ? v : at + uint32_t(s->on == Stmt::Result ? u.layouts.content(t)
                                                  : u.layouts.payload(t->decl, a.names[0], b.second));
                    uint32_t to = declare(l);
                    if (vars[l].slot) load(Place{Place::Frame, from, 0}, l->ty, to);
                    else emit(Op::COPYF, to, from, size(l->ty));
                    if (l->ty->counted()) { keep(l->ty, to); drop_later(l->ty, to); }
                }
            });
            if (a.body->flag) ends.push_back(emit(Op::JMP));
            land(no);
        }
        land(ends);
        run_defers(defers.size() - 1);
        defers.pop_back();
    }

    // ---- which locals can be pointed into ----
    void scan(const Expr* e)
    {
        if (!e) return;
        guard.check(e->pos);
        if (e->kind == X::AddrOf || (e->kind == X::SliceOf && e->a->ty->is(T::Array)))
            if (const Local* l = root(e->a)) shared.insert(l);
        scan(e->a);
        scan(e->b);
        scan(e->c);
        for (auto a : e->args) scan(a);
        for (auto& q : e->parts) scan(q.value);
    }
    void scan(const Stmt* s)
    {
        for (; s; s = s->s2) {
            guard.check(s->pos);
            scan(s->a);
            scan(s->b);
            scan(s->s1);
            for (auto x : s->list) scan(x);
            for (auto& a : s->arms) scan(a.body);
        }
    }

    // ---- functions ----
    void begin(FnCode& f, Decl* d)
    {
        fn = &f;
        f.decl = d;
        top = 0;
        vars.clear();
        shared.clear();
        defers.assign(1, {});
        held.clear();
        effects = false;
        self = nullptr;
        loops.clear();
    }

    void function(const Function& f)
    {
        begin(u.fns[u.fn_index.at(f.decl)], f.decl);
        fn->type = p.types.fn(f.decl);
        pos = f.decl->pos;
        ret_ty = f.decl->rret;
        scan(f.body);
        uint64_t total;
        auto params = param_layout(f.decl, u.layouts, total);
        alloc(std::max(total, size(ret_ty)));
        for (size_t i = 0; i < params.size(); i++)
            if (f.params[i]) vars[f.params[i]] = Var{params[i].off, scalar(params[i].ty)};
        bool ends = f.decl->name == "~";
        if (!ends) for (auto& q : params) drop_later(q.ty, q.off);         // a caller hands over its arguments; a destructor only gets a look
        if (f.decl->self_kind && params[0].ty->is_class()) {
            self = f.params[0];
            if (!ends) {                               // an object stays whole while one of its functions runs, also if that ends it
                emit(Op::BUSY, params[0].off, text(params[0].ty->decl->name));
                defers.back().push_back(Exit{nullptr, nullptr, params[0].off});
            }
        }
        for (const Stmt* s : f.body->list) stmt(s);
        if (f.body->flag) {
            run_defers(0);
            if (ret_ty->is(T::Result)) {               // reaching the end of a `!E` function is success
                uint32_t v = alloc(size(ret_ty));
                emit(Op::STF_1, v, number(1));
                emit(Op::RETN, v, size(ret_ty));
            } else {
                emit(Op::RET);
            }
        }
        pos = f.decl->pos;
        emit(Op::UNREACHABLE);
    }

    // ---- helpers ----
    void finisher(const Unit::Class& c)                // ends the object in the first slot
    {
        const Decl* d = c.decl;
        std::vector<Decl*> ends;                       // its own destructor, and then those of its parents
        for (Decl* x : d->line) if (x->end) ends.push_back(x->end);
        begin(u.helpers[c.finish], ends.empty() ? const_cast<Decl*>(d) : ends[0]);
        pos = d->pos;
        uint32_t o = alloc(8);
        emit(Op::FBEGIN, o);
        for (Decl* end : ends) {
            uint64_t mark = top;
            uint32_t base = alloc(8, 16);
            emit(Op::MOV, base, o);
            emit(Op::CALL, u.fn_index.at(end), base);
            top = mark;
        }
        emit(Op::FUNBUSY, o);
        bool any = false;
        for (auto& f : d->rfields) {
            if (!f.ty->counted()) continue;
            if (!any) emit(Op::FFIELDS, 0, 1);
            any = true;
            uint64_t mark = top;
            Place q{Place::Ptr, uint32_t(u.layouts.field(d, f.name)), o};
            uint32_t v = alloc(size(f.ty)), none = alloc(size(f.ty));
            copy_in(v, q, size(f.ty));
            emit(Op::ZEROF, none, size(f.ty));
            copy_out(q, none, size(f.ty));
            drop(f.ty, v);
            top = mark;
        }
        if (any) emit(Op::FFIELDS, 0, 0);
        finished(o);
    }
    void finished(uint32_t o)
    {
        emit(Op::FEND, o);
        size_t busy = emit(Op::DRAIN), again = fn->code.size();      // a long list ends one by one here, and not by ever deeper calls
        size_t none = emit(Op::NEXTDEAD, o);
        emit(Op::FINISH, o, alloc(8, 16));
        emit(Op::JMP, 0, 0, again);
        land({busy, none});
        emit(Op::RET);
    }

    void memory_finisher(const Unit::Class& c, Decl* at)      // the same, for memory from `alloc`
    {
        begin(u.helpers[c.finish], at);
        pos = at->pos;
        uint32_t o = alloc(8);
        emit(Op::FBEGIN, o);
        emit(Op::FUNBUSY, o);
        if (c.elem) {
            emit(Op::FFIELDS, 0, 1);
            uint32_t i = alloc(8), n = alloc(8), v = alloc(size(c.elem));
            emit(Op::MEMLEN, n, o, size(c.elem));
            number(0, i);
            size_t skip = emit(Op::JMP), start = fn->code.size();
            emit(Op::MEMTAKE, v, o, i, size(c.elem));
            drop(c.elem, v);
            emit(Op::ADDI, i, i, 1);
            land({skip});
            emit(Op::JLTU, i, n, start);
            emit(Op::FFIELDS, 0, 0);
        }
        finished(o);
    }
    template <class F> void each_element(uint32_t h, const Type* t, F f)       // of the pointer and length at h
    {
        uint32_t i = alloc(8), q = alloc(8);
        number(0, i);
        size_t skip = emit(Op::JMP), start = fn->code.size();
        emit(Op::SLICEIDX, q, h, i, size(t));
        uint64_t mark = top;
        f(Place{Place::Ptr, 0, q});
        top = mark;
        emit(Op::ADDI, i, i, 1);
        land({skip});
        emit(Op::JLTU, i, h + 8, start);
    }

    void drop_at(Place q, const Type* t)               // what is there, in its C layout
    {
        uint64_t mark = top;
        uint32_t v = alloc(size(t));
        copy_in(v, q, size(t));
        drop(t, v);
        top = mark;
    }
    void drop_body(const Type* t, bool elements, Decl* d)      // lets go of the value at the start of the frame, or of a slice's elements
    {
        pos = d->pos;
        uint32_t v = alloc(size(t));
        auto each = [&](const std::vector<TypedField>& fs, auto off) {
            for (auto& f : fs) if (f.ty->counted()) drop_at(Place{Place::Frame, v + uint32_t(off(f.name)), 0}, f.ty);
        };
        if (t->is(T::Array) || elements) {
            uint32_t h = v;
            if (t->is(T::Array)) {
                h = alloc(16);
                address(Place{Place::Frame, v, 0}, h);
                number(t->n, h + 8);
            }
            each_element(h, t->elem, [&](Place q) { drop_at(q, t->elem); });
        } else if (t->is(T::Result)) {
            uint32_t ok = alloc(8);
            emit(Op::LDF_U8, ok, v);
            size_t bad = emit(Op::JZ, ok);
            Place q{Place::Frame, v + uint32_t(u.layouts.content(t)), 0};
            if (t->elem->counted()) drop_at(q, t->elem);
            size_t end = emit(Op::JMP);
            land({bad});
            if (t->err->counted()) drop_at(q, t->err);
            land({end});
        } else if (t->is_struct()) {
            each(t->decl->rfields, [&](const std::string& n) { return u.layouts.field(t->decl, n); });
        } else if (t->is_enum()) {
            uint32_t tag = alloc(8), k = alloc(8);
            emit(Op::LDF_I32, tag, v);
            auto& vs = t->decl->rvariants;
            for (size_t i = 0; i < vs.size(); i++) {
                if (std::none_of(vs[i].fields.begin(), vs[i].fields.end(), [](const TypedField& f) { return f.ty->counted(); })) continue;
                number(i, k);
                size_t no = emit(Op::JNE, tag, k);
                each(vs[i].fields, [&](const std::string& n) { return u.layouts.payload(t->decl, vs[i].name, n); });
                land({no});
            }
        } else {
            drop(t, v);                                // a reference: for the machine, which has a result to let go
        }
        emit(Op::RET);
    }

    void helpers()
    {
        for (auto& f : p.functions) if (f.decl->rret->counted()) dropper(f.decl->rret);
        std::vector<const Decl*> globals_held;
        for (const Decl* d : p.setup) if (d->kind == Decl::Global && !d->is_const && d->rty->counted()) globals_held.push_back(d);
        // what a stack overflow in one of these is blamed on, if there is nothing better
        Decl* at = !p.functions.empty() ? p.functions[0].decl : !globals_held.empty() ? const_cast<Decl*>(globals_held[0]) : nullptr;
        for (auto& c : u.classes) if (c.decl) at = const_cast<Decl*>(c.decl);
        for (auto& c : u.classes) {
            if (c.decl) finisher(c);
            else memory_finisher(c, at);
        }
        if (!globals_held.empty()) {
            u.teardown = int64_t(u.helpers.size());
            u.helpers.emplace_back();
            begin(u.helpers.back(), const_cast<Decl*>(globals_held[0]));
            for (size_t i = globals_held.size(); i-- > 0;) {
                const Type* t = globals_held[i]->rty;
                Place q{Place::Global, global_off[globals_held[i]], 0};
                uint64_t mark = top;
                pos = globals_held[i]->pos;
                uint32_t v = alloc(size(t)), none = alloc(size(t));
                copy_in(v, q, size(t));
                emit(Op::ZEROF, none, size(t));
                copy_out(q, none, size(t));
                drop(t, v);
                top = mark;
            }
            emit(Op::RET);
        }
        for (size_t i = 0; i < to_drop.size(); i++) {  // writing one can ask for others
            auto x = to_drop[i];
            begin(u.helpers[x.helper], at);
            drop_body(x.ty, x.elements, at);
        }
    }

    void run()
    {
        for (auto& m : p.modules)
            for (auto& d : m->items)
                if (d->kind == Decl::Class) {
                    class_index[d.get()] = uint32_t(u.classes.size());
                    u.classes.push_back(Unit::Class{d.get(), u.layouts.object(d.get()), uint32_t(u.helpers.size()), {}, {}});
                    u.helpers.emplace_back();
                }
        for (auto& f : p.functions) {
            uint32_t i = uint32_t(u.fn_index.size());
            u.fn_index[f.decl] = i;
        }
        for (auto& c : u.classes) {
            for (auto k : c.decl->kinds) c.kinds.push_back(class_index.at(k));
            for (auto& s : c.decl->slots) {
                if (c.slots.size() <= s.first) c.slots.resize(s.first + 1);
                c.slots[s.first] = {class_index.at(p.roots[s.first]->rfields[0].ty->decl), s.second && s.second->body ? u.fn_index.at(s.second) + 1 : 0};
            }
        }
        u.setup = uint32_t(p.functions.size());
        u.fns.resize(u.setup + 1);
        for (const Decl* d : p.setup) {
            if (d->kind != Decl::Global) continue;
            u.globals = round_up(u.globals, 8);
            global_off[d] = uint32_t(u.globals);
            u.globals += size(d->rty);
            if (u.globals > MAX_SIZE) throw CompileError{"the globals of this program take more than 4 GB", d->pos, ""};
        }
        for (auto& f : p.functions) function(f);
        helpers();
        begin(u.fns[u.setup], nullptr);
        for (const Decl* d : p.setup) {
            if (d->kind != Decl::Global) continue;
            top = 0;
            pos = d->pos;
            Place q{Place::Global, global_off[d], 0};
            if (scalar(d->rty)) {
                store(q, d->rty, val(d->value));
            } else {
                uint32_t t = alloc(size(d->rty));
                agg(d->value, t);
                copy_out(q, t, size(d->rty));
            }
        }
        emit(Op::RET);
        u.fns.resize(u.setup + 1 + thunks.size());
        for (size_t i = 0; i < thunks.size(); i++) {   // its arguments are where the extern function wants them
            Decl* d = thunks[i];
            begin(u.fns[u.setup + 1 + i], d);
            fn->type = p.types.fn(d);
            pos = d->pos;
            uint64_t total;
            auto params = param_layout(d, u.layouts, total);
            uint32_t at = alloc(std::max(total, size(d->rret)));
            bool any = std::any_of(params.begin(), params.end(), [](const Param8& q) { return q.ty->counted(); });
            if (any) {                                 // they are let go here, so the result has to go somewhere else
                at = alloc(std::max(total, size(d->rret)), 16);
                emit(Op::COPYF, at, 0, total);
            }
            emit(Op::HOST, u.extern_index.at(d), at);
            for (auto& q : params) if (q.ty->counted()) drop(q.ty, q.off);
            emit(Op::RETN, at, scalar(d->rret) ? 8 : size(d->rret));
        }
    }
};

}  // namespace

void generate(Program& p, Unit& u, uint64_t data, uint64_t globals, const StackGuard& guard)
{
    Gen(p, u, data, globals, guard).run();
}

}  // namespace cb
