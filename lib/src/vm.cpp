#include "vm.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace cb {

// ============================================================================
// Memory
// ============================================================================

Memory::Memory() { blocks_.push_back(Block{nullptr, 0, 0, 0, Borrowed}); }      // block 0: so that 0 is never a good pointer

Memory::~Memory()
{
    for (Block& b : blocks_) give_back(b);
}

void Memory::give_back(const Block& b)
{
    if (b.kind == Owned) std::free(b.base);
    else if (b.kind == Obj) std::free(b.base - sizeof(Object));
}

void Memory::bad_object(uint64_t ref, Pos pos) const            // only a pointer trick can make one
{
    if (block(ref).tag != ref >> 56) bad(ref, pos);
    throw Trap{"this is not an object", pos};
}

uint64_t Memory::add(uint8_t* base, uint64_t size, Kind kind)
{
    uint32_t i;
    if (free_.size() > 4096 || blocks_.size() > 0xFFFFFF) {
        if (free_.empty()) return 0;
        i = free_.front();
        free_.pop_front();
    } else {
        i = uint32_t(blocks_.size());
        blocks_.push_back(Block{nullptr, 0, 0, 0, Borrowed});
    }
    Block& b = blocks_[i];
    b = Block{base, size, uint8_t(128 | b.next), uint8_t((b.next + 1) & 127), kind};
    return uint64_t(b.tag) << 56 | uint64_t(i) << 32;
}

void Memory::set(uint64_t ptr, uint8_t* base, uint64_t size)
{
    Block& b = blocks_[ptr >> 32 & 0xFFFFFF];
    b.base = base;
    b.size = size;
}

void Memory::drop(uint64_t ptr)
{
    uint32_t i = ptr >> 32 & 0xFFFFFF;
    Block& b = blocks_[i];
    give_back(b);
    b = Block{nullptr, 0, 0, b.next, Borrowed};
    free_.push_back(i);
}

void Memory::release(uint64_t ptr, Pos pos, bool raw)
{
    if (ptr == 0) return;                                                 // an empty slice from `zero`
    const Block& b = block(ptr);
    if (b.tag != ptr >> 56 && ptr >> 63) throw Trap{"free: this memory was already freed", pos};
    if (b.tag != ptr >> 56 || b.kind != Owned || uint32_t(ptr) != 0)
        throw Trap{raw ? "free: this isn't memory from malloc" : "free: this slice is not one that alloc returned", pos};
    drop(ptr);
}

uint64_t Memory::room(uint64_t ptr) const
{
    const Block& b = block(ptr);
    return b.tag == ptr >> 56 && uint32_t(ptr) <= b.size ? b.size - uint32_t(ptr) : 0;
}

void Memory::mark(const uint8_t* p, uint64_t n, std::vector<bool>& seen) const
{
    for (uint64_t i = 0; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        size_t k = v >> 32 & 0xFFFFFF;
        if (v >> 63 && k < seen.size() && blocks_[k].tag == v >> 56) seen[k] = true;
    }
}

void Memory::mark_owned(std::vector<bool>& seen) const
{
    seen.resize(blocks_.size());
    for (const Block& b : blocks_) if (b.kind != Borrowed) mark(b.base, b.size, seen);
}

void Memory::bad(uint64_t ptr, Pos pos) const
{
    if (uint32_t(ptr) == ptr && ptr < 4096) throw Trap{"null pointer", pos};
    if (!(ptr >> 63)) throw Trap{"this pointer does not belong to the program", pos};
    const Block& b = block(ptr);
    if (b.tag == ptr >> 56 && b.kind == Obj && b.size == 0 && reinterpret_cast<const Object*>(b.base - sizeof(Object))->ended)
        throw Trap{"this leads to memory that was freed", pos};
    if (b.tag != ptr >> 56)
        throw Trap{"this pointer leads to memory that is gone (freed, or a variable of a function that ended)", pos};
    throw Trap{"this pointer leads past the end of what it points into", pos};
}

// ============================================================================
// Tickets
// ============================================================================

// Each ticket is the address of a byte that nothing else uses, and is never used again. So it fits wherever a pointer does, also where
// those have 32 bits, it can't be mistaken for an address of the host's, and an old one stands for nothing.
static const size_t CHUNK = 4096;
static std::atomic_flag ticket_lock = ATOMIC_FLAG_INIT;      // several programs can run at once, each on its thread. A web page has no std::mutex
static std::vector<const char*>& chunks()             // of such bytes. They stay until the very end
{
    static auto* v = new std::vector<const char*>;
    return *v;
}
static uint64_t ticket_number()
{
    static char *next = nullptr, *end = nullptr;
    while (ticket_lock.test_and_set(std::memory_order_acquire)) { }
    if (next == end) {
        next = static_cast<char*>(std::malloc(CHUNK));
        end = next ? next + CHUNK : nullptr;
        if (next) chunks().push_back(next);
    }
    uint64_t t = next ? uint64_t(reinterpret_cast<uintptr_t>(next++)) : 0;
    ticket_lock.clear(std::memory_order_release);
    return t;
}
static uint64_t no_ticket()                           // for an object that had ended already
{
    static const char nothing = 0;
    return uint64_t(reinterpret_cast<uintptr_t>(&nothing));
}
static bool is_ticket(uint64_t t)                     // is it one, or was it?
{
    if (t == no_ticket()) return true;
    while (ticket_lock.test_and_set(std::memory_order_acquire)) { }
    bool yes = false;
    for (const char* c : chunks()) yes = yes || t - uint64_t(reinterpret_cast<uintptr_t>(c)) < CHUNK;
    ticket_lock.clear(std::memory_order_release);
    return yes;
}

bool Machine::is_kind(const Object* o, uint32_t cls) const
{
    const auto& kinds = u_.classes[o->cls].kinds;
    return std::find(kinds.begin(), kinds.end(), cls) != kinds.end();
}

void Machine::gone(uint64_t ref, Pos pos)
{
    for (uint64_t t : mem.object(ref, pos)->ticket) if (t) tickets_.erase(t);
    mem.drop(ref);
}

// ============================================================================
// Printing values, as cbc's generated C does
// ============================================================================

namespace {

template <class V> V get(const uint8_t* p)
{
    V v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
template <class V> void put(uint8_t* p, V v) { std::memcpy(p, &v, sizeof v); }

int64_t signed_value(const Type* t, const uint8_t* v)
{
    switch (t->bits()) {
    case 8: return get<int8_t>(v);
    case 16: return get<int16_t>(v);
    case 32: return get<int32_t>(v);
    default: return get<int64_t>(v);
    }
}
uint64_t unsigned_value(const Type* t, const uint8_t* v)
{
    switch (t->bits()) {
    case 8: return get<uint8_t>(v);
    case 16: return get<uint16_t>(v);
    case 32: return get<uint32_t>(v);
    default: return get<uint64_t>(v);
    }
}

std::string float_text(double v, int digits)
{
    std::string s = format_double("%.*g", digits, v);
    if (s.find_first_of(".en") == std::string::npos) s += ".0";        // inf and nan have an `n`
    return s;
}

}  // namespace

void Machine::show(std::string& out, const Type* t, const uint8_t* v, const std::string& spec, int depth)
{
    bool nested = depth > 0;
    if (depth > 400) throw Trap{"this value is nested too deeply to print", Pos()};       // maybe it contains itself
    if (spec == "x") {
        char b[24];
        std::snprintf(b, sizeof b, "%llx", (unsigned long long)unsigned_value(t, v));
        out += b;
        return;
    }
    if (spec == "c") {
        uint32_t c = uint32_t(t->is_signed() ? uint64_t(signed_value(t, v)) : unsigned_value(t, v));
        put_utf8(out, c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF) ? 0xFFFD : c);
        return;
    }
    if (spec == "s") {
        bool slice = t->is(T::Slice);
        uint64_t n = slice ? get<uint64_t>(v + 8) : t->n;
        if (n) out.append(reinterpret_cast<const char*>(slice ? mem.at(get<uint64_t>(v), n) : v), size_t(n));
        return;
    }
    if (!spec.empty()) {
        out += format_double("%.*f", std::atoi(spec.c_str() + 1), t->is(T::F32) ? double(get<float>(v)) : get<double>(v));
        return;
    }
    switch (t->t) {
    case T::F32: out += float_text(double(get<float>(v)), 7); return;
    case T::F64: out += float_text(get<double>(v), 15); return;
    case T::Bool: out += *v ? "true" : "false"; return;
    case T::Str: {
        uint64_t n = get<uint64_t>(v + 8);
        if (nested) out += '"';
        if (n) out.append(reinterpret_cast<const char*>(mem.at(get<uint64_t>(v), n)), n);
        if (nested) out += '"';
        return;
    }
    case T::Opt:
        if (t->elem->is_class()) { show(out, t->elem, v, "", depth); return; }
        if (get<uint64_t>(v)) show(out, t->elem, v, "", depth + 1);
        else out += "nullptr";
        return;
    case T::Fn: out += "fn"; return;
    case T::Ptr: {
        char b[24];
        std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)get<uint64_t>(v));
        out += b;
        return;
    }
    case T::Slice: case T::Array: {
        bool slice = t->is(T::Slice);
        uint64_t n = slice ? get<uint64_t>(v + 8) : t->n, size = u_.layouts.size(t->elem);
        if (slice) {
            const Object* o = mem.object(get<uint64_t>(v + 16), Pos());
            if (o && o->ended) { out += "nullptr"; return; }
        }
        if (slice && n > UINT32_MAX) throw Trap{"this slice has an impossible length", Pos()};
        const uint8_t* e = slice ? n ? mem.at(get<uint64_t>(v), n * size) : nullptr : v;
        out += '[';
        for (uint64_t i = 0; i < n; i++) {
            if (i) out += ", ";
            show(out, t->elem, e + i * size, "", depth + 1);
        }
        out += ']';
        return;
    }
    case T::Result: {
        bool ok = *v != 0;
        out += ok ? "ok(" : "err(";
        const Type* c = ok ? t->elem : t->err;
        if (!c->is(T::Void)) show(out, c, v + u_.layouts.content(t), "", depth + 1);
        out += ')';
        return;
    }
    case T::Named: {
        const Decl* d = t->decl;
        if (d->kind == Decl::Class) {                  // inside another value, an object is only named
            uint64_t ref = get<uint64_t>(v);
            const Object* o = mem.object(ref, Pos());
            if (!o || o->ended) { out += "nullptr"; return; }
            d = u_.classes[o->cls].decl;               // as what it really is
            if (!d) throw Trap{"this is not an object", Pos()};
            out += d->name;
            if (nested) return;
            out += "{";
            for (size_t i = 0; i < d->rfields.size(); i++) {
                const TypedField& f = d->rfields[i];
                out += (i ? ", " : "") + f.name + ": ";
                show(out, f.ty, mem.at(ref, u_.layouts.field(d, f.name), u_.layouts.size(f.ty), Pos()), "", depth + 1);
            }
            out += '}';
            return;
        }
        if (d->kind == Decl::Struct) {
            out += d->name + "{";
            for (size_t i = 0; i < d->rfields.size(); i++) {
                out += (i ? ", " : "") + d->rfields[i].name + ": ";
                show(out, d->rfields[i].ty, v + u_.layouts.field(d, d->rfields[i].name), "", depth + 1);
            }
            out += '}';
            return;
        }
        uint32_t tag = get<uint32_t>(v);
        if (tag >= d->rvariants.size()) return;
        const TypedVariant& q = d->rvariants[tag];
        out += d->name + "." + q.name;
        if (q.fields.empty()) return;
        for (size_t i = 0; i < q.fields.size(); i++) {
            out += i ? ", " : "(";
            show(out, q.fields[i].ty, v + u_.layouts.payload(d, q.name, q.fields[i].name), "", depth + 1);
        }
        out += ')';
        return;
    }
    default: out += t->is_signed() ? std::to_string(signed_value(t, v)) : std::to_string(unsigned_value(t, v));
    }
}

// ============================================================================
// The machine
// ============================================================================

// CFLAT_PORTABLE: use only standard C++, as for compilers other than gcc and clang. For testing that path with them.
static const int MAX_NESTING = 64;         // of calls from the host into the program, from inside calls to the host

Machine::Machine(const Program& p, Unit& u, Host& h, size_t stack_bytes) : p_(p), u_(u), host_(h)
{
    mem.add(nullptr, 0, Memory::Borrowed);            // DATA
    mem.add(nullptr, 0, Memory::Borrowed);            // GLOBALS
    stack_ = static_cast<uint8_t*>(std::malloc(stack_bytes + 16));
    if (!stack_) throw Trap{"out of memory for the stack", Pos()};
    top_ = stack_ + (16 - uintptr_t(stack_) % 16) % 16;
    end_ = stack_ + stack_bytes;
}

Machine::~Machine() { std::free(stack_); }

void Machine::start()
{
    globals_.assign(size_t(u_.globals) + 1, 0);
    mem.set(first_pointer(DATA), reinterpret_cast<uint8_t*>(&u_.data[0]), u_.data.size());
    mem.set(first_pointer(GLOBALS), globals_.data(), u_.globals);
    run(&u_.fns[u_.setup], top_);
}

uint8_t* Machine::prepare(uint32_t f)
{
    const FnCode& fn = u_.fns[f];
    if (fn.frame > size_t(end_ - top_) || depth_ >= MAX_NESTING) throw Trap{"stack overflow", fn.decl->pos};
    return top_;
}

void Machine::call(uint32_t f)
{
    if (depth_ == 0) spent_ = ticks_ = 0;
    run(&u_.fns[f], top_);
}

void Machine::let_go(const Type* t, const uint8_t* v)            // by a copy on the machine's stack
{
    const FnCode& f = u_.helpers[u_.droppers.at(t)];
    if (f.frame > size_t(end_ - top_)) throw Trap{"stack overflow", f.decl->pos};
    std::memmove(top_, v, size_t(u_.layouts.size(t)));
    run(&f, top_);
}

void Machine::let_go_globals()
{
    if (u_.teardown < 0) return;
    const FnCode& f = u_.helpers[size_t(u_.teardown)];
    if (f.frame > size_t(end_ - top_)) throw Trap{"stack overflow", f.decl->pos};
    run(&f, top_);
}

// One more reference to every object in v.
void Machine::keep(const Type* t, const uint8_t* v, Pos pos)
{
    if (!t->counted()) return;
    Layouts& lay = u_.layouts;
    if (t->is_ref()) {
        if (Object* o = mem.object(get<uint64_t>(v), pos)) o->count++;
    } else if (t->is_view()) {
        if (Object* o = mem.object(get<uint64_t>(v + 16), pos)) o->count++;
    } else if (t->is(T::Array)) {
        for (uint64_t i = 0, n = lay.size(t->elem); i < t->n; i++) keep(t->elem, v + i * n, pos);
    } else if (t->is(T::Result)) {
        keep(*v ? t->elem : t->err, v + lay.content(t), pos);
    } else if (t->is_struct()) {
        for (auto& f : t->decl->rfields) keep(f.ty, v + lay.field(t->decl, f.name), pos);
    } else {
        uint32_t tag = get<uint32_t>(v);
        if (tag >= t->decl->rvariants.size()) return;
        const TypedVariant& q = t->decl->rvariants[tag];
        for (auto& f : q.fields) keep(f.ty, v + lay.payload(t->decl, q.name, f.name), pos);
    }
}

std::string Machine::trap_text(const Trap& t) const
{
    if (t.pos.file < 0) return "panic: " + t.msg;
    return cat("panic at ", base_name(p_.sources[size_t(t.pos.file)].path), ":", t.pos.line, ": ", t.msg);
}

void Machine::slow_tick(Pos pos)
{
    const uint64_t chunk = 10000;
    if (stop.exchange(false)) throw Trap{"the program was stopped", pos};
    if (limit && spent_ >= limit) throw Trap{cat("the program went through its loops more than ", limit, " times, which is the limit set for it"), pos};
    ticks_ = limit ? std::min(chunk, limit - spent_) : chunk;
    spent_ += ticks_;
}

namespace {

// Integer arithmetic on T. The operands are 64-bit slots; the names are as SPEC section 5 has them.
template <class I> [[noreturn]] void overflow(I a, const char* op, I b, const char* type, Pos pos)
{
    throw Trap{cat("integer overflow: ", std::to_string(a), " ", op, " ", std::to_string(b), " does not fit in ", type), pos};
}

#if defined(__GNUC__) && !defined(CFLAT_PORTABLE)
template <class I> bool add_over(I a, I b, I* r) { return __builtin_add_overflow(a, b, r); }
template <class I> bool sub_over(I a, I b, I* r) { return __builtin_sub_overflow(a, b, r); }
template <class I> bool mul_over(I a, I b, I* r) { return __builtin_mul_overflow(a, b, r); }
#else
template <class I> bool add_over(I a, I b, I* r)
{
    using U = typename std::make_unsigned<I>::type;
    *r = I(U(U(a) + U(b)));
    return std::is_signed<I>::value ? (b < 0) != (*r < a) : *r < a;
}
template <class I> bool sub_over(I a, I b, I* r)
{
    using U = typename std::make_unsigned<I>::type;
    *r = I(U(U(a) - U(b)));
    return std::is_signed<I>::value ? (b > 0) != (*r < a) : a < b;
}
template <class I> bool mul_over(I a, I b, I* r)
{
    using L = std::numeric_limits<I>;
    *r = I(uint64_t(a) * uint64_t(b));
    if (a == 0 || b == 0) return false;
    if (!std::is_signed<I>::value) return a > L::max() / b;
    if (a == I(-1)) return b == L::min();
    if (b == I(-1)) return a == L::min();
    return (a > 0) == (b > 0) ? (a > 0 ? a > L::max() / b : a < L::max() / b) : (a > 0 ? b < L::min() / a : a < L::min() / b);
}
#endif

template <class I> I divide(I a, I b, const char* type, Pos pos)
{
    if (b == 0) throw Trap{"division by zero", pos};
    if (std::is_signed<I>::value && a == std::numeric_limits<I>::min() && b == I(-1)) overflow(a, "/", b, type, pos);
    return I(a / b);
}
template <class I> I remainder(I a, I b, Pos pos)
{
    if (b == 0) throw Trap{"remainder by zero", pos};
    return std::is_signed<I>::value && b == I(-1) ? I(0) : I(a % b);
}
template <class I> void check_shift(uint64_t n, const char* type, Pos pos)
{
    if (n >= sizeof(I) * 8) throw Trap{cat("shift by ", std::to_string(n), " is too far for ", type), pos};
}
template <class I> I to_int(double v, const char* type, Pos pos)
{
    // The fraction is dropped first, so -128.5 fits in i8.
    double hi = std::ldexp(1.0, std::numeric_limits<I>::digits);
    bool fits = v < hi && (!std::is_signed<I>::value ? v > -1.0 : sizeof(I) == 8 ? v >= -hi : v > -hi - 1.0);
    if (!fits) throw Trap{cat(format_double("%.*g", 6, v), " does not fit in ", type), pos};
    return I(v);
}

const char* const TYPE_NAMES[] = {"i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64", "usize"};

}  // namespace

#if defined(__GNUC__) && !defined(CFLAT_PORTABLE)
#define CFLAT_GOTO 1
#endif

void Machine::run(const FnCode* fn, uint8_t* fp)
{
    const Ins* pc = fn->code.data();
    const size_t base = calls_.size();
    uint8_t* const outer_top = top_;
    uint8_t* const globals = globals_.data();
    calls_.push_back(Call{fn, nullptr, fp, 0, 0});
    depth_++;
    // Whatever way this ends, the frames above are gone and so are the pointers into them.
    struct Unwind {
        Machine& m;
        size_t base;
        uint8_t* top;
        bool in_fields, draining;
        ~Unwind()
        {
            if (m.calls_.size() > base) { m.in_fields_ = in_fields; m.draining_ = draining; }       // a trap
            while (m.calls_.size() > base) {
                const Call& c = m.calls_.back();
                if (Object* o = c.busy ? m.mem.find_object(c.busy) : nullptr) o->busy--;       // it stays as it is, but it can be ended later
                if (c.block) m.mem.drop(c.block);
                m.calls_.pop_back();
            }
            m.top_ = top;
            m.depth_--;
        }
    } unwind{*this, base, outer_top, in_fields_, draining_};
    uint64_t dead;                          // the object to finish next,
    uint32_t dead_frame;                    // and where the frame for that starts

#define R64(off) (*reinterpret_cast<uint64_t*>(fp + (off)))
#define RI(off) (*reinterpret_cast<int64_t*>(fp + (off)))
#define RD(off) (*reinterpret_cast<double*>(fp + (off)))
#define RF(off) (*reinterpret_cast<float*>(fp + (off)))
#define POS fn->pos[size_t(pc - fn->code.data())]
#define SETF(off, v) do { float f_ = (v); R64(off) = 0; RF(off) = f_; } while (0)

#ifdef CFLAT_GOTO
    static const void* const labels[] = {
#define LABEL(name) &&L_##name,
        CFLAT_OPS(LABEL)
#undef LABEL
    };
#define CASE(name) L_##name:
#define NEXT do { pc++; goto *labels[size_t(pc->op)]; } while (0)
#define GO goto *labels[size_t(pc->op)]
    GO;
#else
#define CASE(name) case Op::name:
#define NEXT do { pc++; goto again; } while (0)
#define GO goto again
again:
    switch (pc->op) {
#endif

    CASE(CONST) R64(pc->a) = pc->b | uint64_t(pc->c) << 32; NEXT;
    CASE(MOV) R64(pc->a) = R64(pc->b); NEXT;
    CASE(COPYF) std::memmove(fp + pc->a, fp + pc->b, pc->c); NEXT;
    CASE(ZEROF) std::memset(fp + pc->a, 0, pc->b); NEXT;

#define LOADS(_) _(I8, int8_t, int64_t) _(I16, int16_t, int64_t) _(I32, int32_t, int64_t) _(U8, uint8_t, uint64_t) \
                 _(U16, uint16_t, uint64_t) _(U32, uint32_t, uint64_t) _(W, uint64_t, uint64_t)
#define LOAD(K, M, W) \
    CASE(LDF_##K) R64(pc->a) = uint64_t(W(get<M>(fp + pc->b))); NEXT; \
    CASE(LDG_##K) R64(pc->a) = uint64_t(W(get<M>(globals + pc->b))); NEXT; \
    CASE(LDP_##K) R64(pc->a) = uint64_t(W(get<M>(mem.at(R64(pc->b), pc->c, sizeof(M), POS)))); NEXT;
    LOADS(LOAD)
#define STORES(_) _(1, uint8_t) _(2, uint16_t) _(4, uint32_t) _(8, uint64_t)
#define STORE(K, M) \
    CASE(STF_##K) put<M>(fp + pc->a, M(R64(pc->b))); NEXT; \
    CASE(STG_##K) put<M>(globals + pc->a, M(R64(pc->b))); NEXT; \
    CASE(STP_##K) put<M>(mem.at(R64(pc->a), pc->b, sizeof(M), POS), M(R64(pc->c))); NEXT;
    STORES(STORE)
    CASE(COPYFG) std::memcpy(fp + pc->a, globals + pc->b, pc->c); NEXT;
    CASE(COPYGF) std::memcpy(globals + pc->a, fp + pc->b, pc->c); NEXT;
    CASE(COPYFP) std::memmove(fp + pc->a, mem.at(R64(pc->b), pc->c, pc->d, POS), pc->d); NEXT;
    CASE(COPYPF) std::memmove(mem.at(R64(pc->a), pc->b, pc->d, POS), fp + pc->c, pc->d); NEXT;

    CASE(ADDRF) {
        Call& c = calls_.back();
        if (!c.block && !(c.block = mem.add(fp, fn->frame, Memory::Borrowed))) throw Trap{"out of memory", POS};
        R64(pc->a) = c.block + pc->b;
        NEXT;
    }
    CASE(NULLCHK) if (R64(pc->a) == 0) throw Trap{pc->b ? "null function" : "null pointer", POS}; NEXT;
    CASE(ADDI) R64(pc->a) = R64(pc->b) + pc->c; NEXT;
#define BAD_INDEX(i, len) do { \
        if (int64_t(i) < 0) throw Trap{cat("index ", std::to_string(int64_t(i)), " is negative"), POS}; \
        throw Trap{cat("index ", std::to_string(i), " is out of bounds for length ", std::to_string(len)), POS}; } while (0)
    CASE(CHKIDX) if (R64(pc->a) >= pc->b) BAD_INDEX(R64(pc->a), uint64_t(pc->b)); NEXT;
    CASE(MADD) R64(pc->a) = R64(pc->b) + R64(pc->c) * pc->d; NEXT;
    CASE(SLICEIDX) {
        uint64_t i = R64(pc->c), len = R64(pc->b + 8);
        if (i >= len) BAD_INDEX(i, len);
        R64(pc->a) = R64(pc->b) + i * pc->d;
        NEXT;
    }
    CASE(MEMIDX) {
        uint64_t i = R64(pc->c), len = R64(pc->b + 8);
        if (i >= len) BAD_INDEX(i, len);
        if (uint64_t own = R64(pc->b + 16)) if (mem.object(own, POS)->ended) throw Trap{"this leads to memory that was freed", POS};
        R64(pc->a) = R64(pc->b) + i * pc->d;
        NEXT;
    }
    CASE(CHKRANGE)
        if (R64(pc->a) > R64(pc->b) || R64(pc->b) > R64(pc->c))
            throw Trap{cat("slice [", std::to_string(R64(pc->a)), "..", std::to_string(R64(pc->b)), "] is out of bounds for length ",
                           std::to_string(R64(pc->c))), POS};
        NEXT;
    CASE(SUB) R64(pc->a) = R64(pc->b) - R64(pc->c); NEXT;

#define NAME TYPE_NAMES[pc->x]
#define WIDE(I, v) (std::is_signed<I>::value ? uint64_t(int64_t(v)) : uint64_t(v))
#define ARITH(K, I) \
    CASE(ADD_##K) { I a = I(R64(pc->b)), b = I(R64(pc->c)), r; if (add_over<I>(a, b, &r)) overflow<I>(a, "+", b, NAME, POS); R64(pc->a) = WIDE(I, r); NEXT; } \
    CASE(SUB_##K) { I a = I(R64(pc->b)), b = I(R64(pc->c)), r; if (sub_over<I>(a, b, &r)) overflow<I>(a, "-", b, NAME, POS); R64(pc->a) = WIDE(I, r); NEXT; } \
    CASE(MUL_##K) { I a = I(R64(pc->b)), b = I(R64(pc->c)), r; if (mul_over<I>(a, b, &r)) overflow<I>(a, "*", b, NAME, POS); R64(pc->a) = WIDE(I, r); NEXT; } \
    CASE(DIV_##K) R64(pc->a) = WIDE(I, divide<I>(I(R64(pc->b)), I(R64(pc->c)), NAME, POS)); NEXT; \
    CASE(REM_##K) R64(pc->a) = WIDE(I, remainder<I>(I(R64(pc->b)), I(R64(pc->c)), POS)); NEXT; \
    CASE(SHL_##K) check_shift<I>(R64(pc->c), NAME, POS); R64(pc->a) = WIDE(I, I(R64(pc->b) << R64(pc->c))); NEXT; \
    CASE(SHR_##K) check_shift<I>(R64(pc->c), NAME, POS); R64(pc->a) = WIDE(I, I(I(R64(pc->b)) >> R64(pc->c))); NEXT; \
    CASE(D2I_##K) R64(pc->a) = WIDE(I, to_int<I>(RD(pc->b), NAME, POS)); NEXT; \
    CASE(NORM_##K) R64(pc->a) = WIDE(I, I(R64(pc->b))); NEXT;
    CFLAT_INTS(ARITH)

    CASE(WADD) R64(pc->a) = R64(pc->b) + R64(pc->c); NEXT;
    CASE(WSUB) R64(pc->a) = R64(pc->b) - R64(pc->c); NEXT;
    CASE(WMUL) R64(pc->a) = R64(pc->b) * R64(pc->c); NEXT;
    CASE(AND) R64(pc->a) = R64(pc->b) & R64(pc->c); NEXT;
    CASE(OR) R64(pc->a) = R64(pc->b) | R64(pc->c); NEXT;
    CASE(XOR) R64(pc->a) = R64(pc->b) ^ R64(pc->c); NEXT;
    CASE(NOT) R64(pc->a) = ~R64(pc->b); NEXT;
    CASE(BNOT) R64(pc->a) = !R64(pc->b); NEXT;
    CASE(EQ) R64(pc->a) = R64(pc->b) == R64(pc->c); NEXT;
    CASE(NE) R64(pc->a) = R64(pc->b) != R64(pc->c); NEXT;
    CASE(LTS) R64(pc->a) = RI(pc->b) < RI(pc->c); NEXT;
    CASE(LES) R64(pc->a) = RI(pc->b) <= RI(pc->c); NEXT;
    CASE(LTU) R64(pc->a) = R64(pc->b) < R64(pc->c); NEXT;
    CASE(LEU) R64(pc->a) = R64(pc->b) <= R64(pc->c); NEXT;

    CASE(ADDD) RD(pc->a) = RD(pc->b) + RD(pc->c); NEXT;
    CASE(SUBD) RD(pc->a) = RD(pc->b) - RD(pc->c); NEXT;
    CASE(MULD) RD(pc->a) = RD(pc->b) * RD(pc->c); NEXT;
    CASE(DIVD) RD(pc->a) = RD(pc->b) / RD(pc->c); NEXT;
    CASE(NEGD) RD(pc->a) = -RD(pc->b); NEXT;
    CASE(EQD) R64(pc->a) = RD(pc->b) == RD(pc->c); NEXT;
    CASE(NED) R64(pc->a) = RD(pc->b) != RD(pc->c); NEXT;
    CASE(LTD) R64(pc->a) = RD(pc->b) < RD(pc->c); NEXT;
    CASE(LED) R64(pc->a) = RD(pc->b) <= RD(pc->c); NEXT;
    CASE(ADDS) SETF(pc->a, RF(pc->b) + RF(pc->c)); NEXT;
    CASE(SUBS) SETF(pc->a, RF(pc->b) - RF(pc->c)); NEXT;
    CASE(MULS) SETF(pc->a, RF(pc->b) * RF(pc->c)); NEXT;
    CASE(DIVS) SETF(pc->a, RF(pc->b) / RF(pc->c)); NEXT;
    CASE(NEGS) SETF(pc->a, -RF(pc->b)); NEXT;
    CASE(EQS) R64(pc->a) = RF(pc->b) == RF(pc->c); NEXT;
    CASE(NES) R64(pc->a) = RF(pc->b) != RF(pc->c); NEXT;
    CASE(LTS_F) R64(pc->a) = RF(pc->b) < RF(pc->c); NEXT;
    CASE(LES_F) R64(pc->a) = RF(pc->b) <= RF(pc->c); NEXT;
    CASE(S2D) RD(pc->a) = double(RI(pc->b)); NEXT;
    CASE(U2D) RD(pc->a) = double(R64(pc->b)); NEXT;
    CASE(S2F) SETF(pc->a, float(RI(pc->b))); NEXT;
    CASE(U2F) SETF(pc->a, float(R64(pc->b))); NEXT;
    CASE(F2D) RD(pc->a) = double(RF(pc->b)); NEXT;
    CASE(D2F) SETF(pc->a, float(RD(pc->b))); NEXT;
    CASE(STREQ) {
        uint64_t n = R64(pc->b + 8);
        R64(pc->a) = n == R64(pc->c + 8) && (n == 0 || std::memcmp(mem.at(R64(pc->b), n, POS), mem.at(R64(pc->c), n, POS), n) == 0);
        NEXT;
    }

#define JUMP_IF(cond) if (cond) { pc = fn->code.data() + pc->c; GO; } NEXT
    CASE(JMP) pc = fn->code.data() + pc->c; GO;
    CASE(JZ) JUMP_IF(!R64(pc->a));
    CASE(JNZ) JUMP_IF(R64(pc->a));
    CASE(JEQ) JUMP_IF(R64(pc->a) == R64(pc->b));
    CASE(JNE) JUMP_IF(R64(pc->a) != R64(pc->b));
    CASE(JLTS) JUMP_IF(RI(pc->a) < RI(pc->b));
    CASE(JLES) JUMP_IF(RI(pc->a) <= RI(pc->b));
    CASE(JLTU) JUMP_IF(R64(pc->a) < R64(pc->b));
    CASE(JLEU) JUMP_IF(R64(pc->a) <= R64(pc->b));
    CASE(TICK)
        if (ticks_ == 0) slow_tick(POS);
        ticks_--;
        NEXT;

    CASE(CALLV)
    CASE(VCALL)
    CASE(CALL) {
        uint64_t n = pc->a;
        if (pc->op == Op::VCALL) {
            const Object* o = mem.object(R64(pc->b), POS);
            const auto* c = o ? &u_.classes[o->cls] : nullptr;
            if (!c || n >= c->slots.size() || c->slots[size_t(n)].root != pc->c || !c->slots[size_t(n)].fn)      // only a pointer trick can do that
                throw Trap{"this object does not have that function", POS};
            n = c->slots[size_t(n)].fn - 1;
        }
        if (pc->op == Op::CALLV) {
            n = R64(pc->a);
            if (n == 0) throw Trap{"null function", POS};
            // Only a pointer trick can make such a value. It still has to be harmless.
            if (n > u_.fns.size() || !u_.fns[size_t(n) - 1].type || u_.fns[size_t(n) - 1].type->bare != u_.types[pc->c]->bare) throw Trap{"this is not a function of the right type", POS};
            n--;
        }
        const FnCode* f = &u_.fns[size_t(n)];
        uint8_t* nfp = fp + pc->b;
        if (f->frame > size_t(end_ - nfp)) throw Trap{"stack overflow", f->decl->pos};
        calls_.back().pc = pc;
        calls_.push_back(Call{f, nullptr, nfp, 0, 0});
        fn = f;
        fp = nfp;
        pc = f->code.data();
        GO;
    }
    CASE(HOST) {
        // The host may call back into the program: what is above this function's frame is free for that.
        top_ = fp + fn->frame;
        top_ += (16 - uintptr_t(top_) % 16) % 16;
        host_.call(u_.externs[pc->a], fp + pc->b, POS);
        NEXT;
    }
    CASE(RET8) R64(0) = R64(pc->a); goto leave;
    CASE(RETN) std::memmove(fp, fp + pc->a, pc->b); goto leave;
    CASE(RET)
    leave: {
        if (calls_.back().block) mem.drop(calls_.back().block);
        calls_.back().block = 0;
        calls_.pop_back();
        if (calls_.size() == base) return;
        const Call& c = calls_.back();
        fn = c.fn;
        fp = c.fp;
        pc = c.pc;
        NEXT;
    }

    CASE(ALLOC) {
        uint64_t n = R64(pc->b), size = pc->c;
        if (size && n > UINT64_MAX / size) throw Trap{cat("allocating ", std::to_string(n), " x ", std::to_string(size), " bytes overflows"), POS};
        size_t head = pc->d ? sizeof(Object) : 0;
        uint8_t* q = n * size <= 0xFFFFFF00u ? static_cast<uint8_t*>(std::calloc(1, head + std::max<size_t>(size_t(n * size), 1))) : nullptr;
        uint64_t block = q ? mem.add(q + head, n * size, head ? Memory::Obj : Memory::Owned) : 0;
        if (!block) {
            std::free(q);
            throw Trap{cat("out of memory (", std::to_string(n), " x ", std::to_string(size), " bytes)"), POS};
        }
        if (head) {
            reinterpret_cast<Object*>(q)->count = 1;
            reinterpret_cast<Object*>(q)->cls = pc->d - 1;
            reinterpret_cast<Object*>(q)->bytes = uint32_t(n * size);
        }
        R64(pc->a) = block;
        R64(pc->a + 8) = n;
        R64(pc->a + 16) = head ? block : 0;
        NEXT;
    }
    CASE(FREE) mem.release(R64(pc->a), POS); NEXT;
    CASE(FREERAW) {
        uint64_t p = R64(pc->a), ref = 0;
        auto it = tickets_.find(p);
        if (it != tickets_.end()) {
            if (it->second.ro) throw Trap{"free: this ticket was made from a `const` reference, so the object can only be read", POS};
            ref = it->second.ref;
        } else if (is_ticket(p)) {
            NEXT;                                      // of an object that is gone
        } else if (const Object* o = mem.find_object(p)) {
            if (!u_.classes[o->cls].decl) ref = p;
        }
        if (!ref) { mem.release(p, POS, true); NEXT; }
        Object* o = mem.object(ref, POS);
        if (o->ended) NEXT;
        o->ended = true;
        if (!u_.classes[o->cls].decl) mem.set(ref, reinterpret_cast<uint8_t*>(o) + sizeof(Object), 0);
        if (o->busy) NEXT;
        dead = ref;
        dead_frame = pc->b;
        goto finish;
    }
    CASE(CHKMEM) if (R64(pc->a) != R64(pc->a + 16)) throw Trap{"free: this slice is not one that alloc returned", POS}; NEXT;
    CASE(MEMLEN) R64(pc->a) = mem.object(R64(pc->b), POS)->bytes / pc->c; NEXT;
    CASE(MEMTAKE) {
        uint8_t* from = reinterpret_cast<uint8_t*>(mem.object(R64(pc->b), POS)) + sizeof(Object) + R64(pc->c) * pc->d;
        std::memcpy(fp + pc->a, from, pc->d);
        std::memset(from, 0, pc->d);
        NEXT;
    }

    CASE(PBEGIN) out_.clear(); NEXT;
    CASE(PLIT) out_ += u_.texts[pc->a]; NEXT;
    CASE(PVAL)
        try {
            show(out_, u_.types[pc->b], fp + pc->a, u_.texts[pc->c]);
        } catch (Trap& t) {
            t.pos = POS;
            throw;
        }
        NEXT;
    CASE(PEND) host_.write(out_); NEXT;
    CASE(PTEXT) {
        size_t n = out_.size();
        uint8_t* q = n < 0xFFFFFF00u ? static_cast<uint8_t*>(std::calloc(1, sizeof(Object) + n + 1)) : nullptr;
        uint64_t block = q ? mem.add(q + sizeof(Object), n + 1, Memory::Obj) : 0;
        if (!block) {
            std::free(q);
            throw Trap{cat("out of memory (a text of ", std::to_string(n), " bytes)"), POS};
        }
        Object* o = reinterpret_cast<Object*>(q);
        o->count = 1;
        o->cls = pc->b;
        o->bytes = uint32_t(n + 1);
        std::memcpy(q + sizeof(Object), out_.data(), n);
        R64(pc->a) = block;
        R64(pc->a + 8) = n;
        R64(pc->a + 16) = block;
        NEXT;
    }
    CASE(PANICEND) throw Trap{out_, POS};
    CASE(PANICSTR) {
        uint64_t n = R64(pc->a + 8);
        throw Trap{n ? std::string(reinterpret_cast<char*>(mem.at(R64(pc->a), n, POS)), size_t(n)) : "", POS};
    }
    CASE(ASSERT) if (!R64(pc->a)) throw Trap{u_.texts[pc->b], POS}; NEXT;
    CASE(UNREACHABLE) throw Trap{"a `match` met a value that its type doesn't have", POS};

    CASE(NEWOBJ) {
        uint64_t size = u_.classes[pc->b].size;
        uint8_t* q = static_cast<uint8_t*>(std::calloc(1, sizeof(Object) + size_t(size)));
        uint64_t ref = q ? mem.add(q + sizeof(Object), size, Memory::Obj) : 0;
        if (!ref) {
            std::free(q);
            throw Trap{cat("out of memory (1 x ", std::to_string(size), " bytes)"), POS};
        }
        Object* o = reinterpret_cast<Object*>(q);
        o->count = 1;
        o->cls = pc->b;
        R64(pc->a) = ref;
        NEXT;
    }
    CASE(KEEPR) if (Object* o = mem.object(R64(pc->a), POS)) o->count++; NEXT;
    CASE(KEEP) keep(u_.types[pc->b], fp + pc->a, POS); NEXT;
    CASE(DROPR) {
        uint64_t ref = R64(pc->a);
        Object* o = mem.object(ref, POS);
        if (!o || --o->count != 0) NEXT;
        if (o->ended) { if (o->done) gone(ref, POS); NEXT; }
        o->ended = true;
        if (!in_fields_) { dead = ref; dead_frame = pc->b; goto finish; }
        if (waiting_) mem.object(last_waiting_, POS)->next = ref;
        else waiting_ = ref;
        last_waiting_ = ref;
        NEXT;
    }
    CASE(ENDOBJ) {
        Object* o = mem.object(R64(pc->a), POS);
        if (!o || o->ended) NEXT;
        o->ended = true;
        if (!u_.classes[o->cls].decl) mem.set(R64(pc->a), reinterpret_cast<uint8_t*>(o) + sizeof(Object), 0);      // memory: nothing can be read there now
        if (o->busy) NEXT;
        dead = R64(pc->a);
        dead_frame = pc->b;
        goto finish;
    }
    CASE(FINISH) dead = R64(pc->a); dead_frame = pc->b; goto finish;
    CASE(ALIVE) {
        const Object* o = mem.object(R64(pc->a), POS);
        if (!o || o->ended) throw Trap{cat("this ", u_.texts[pc->b], " has ended"), POS};
        NEXT;
    }
    CASE(IS) {
        const Object* o = mem.object(R64(pc->b), POS);
        bool yes = false;
        if (o) for (uint32_t k : u_.classes[o->cls].kinds) yes = yes || k == pc->c;
        R64(pc->a) = yes;
        NEXT;
    }
    CASE(ASOBJ) {
        Object* o = mem.object(R64(pc->b), POS);
        bool yes = o && !o->ended && is_kind(o, pc->c);
        if (yes) o->count++;
        R64(pc->a) = yes ? R64(pc->b) : 0;
        NEXT;
    }
    CASE(TICKET) {
        uint64_t ref = R64(pc->b);
        Object* o = mem.object(ref, POS);
        uint64_t t = !o ? 0 : o->ended ? no_ticket() : o->ticket[pc->c];
        if (o && !t) {
            if (!(t = o->ticket[pc->c] = ticket_number())) throw Trap{"out of memory", POS};
            tickets_[t] = Entry{ref, 0, pc->c != 0};
        }
        if (pc->d && o && !o->ended) { o->count++; tickets_[t].pins++; }
        R64(pc->a) = t;
        NEXT;
    }
    CASE(REDEEM) {
        auto it = tickets_.find(R64(pc->b));
        Object* o = it == tickets_.end() || (it->second.ro && !pc->d) ? nullptr : mem.object(it->second.ref, POS);
        bool yes = o && !o->ended && is_kind(o, pc->c);
        if (yes) o->count++;
        R64(pc->a) = yes ? it->second.ref : 0;
        NEXT;
    }
    CASE(UNPIN) {
        auto it = tickets_.find(R64(pc->b));
        if (it != tickets_.end() && it->second.pins) {
            it->second.pins--;
            R64(pc->a) = it->second.ref;
        } else if (R64(pc->b) && R64(pc->b) != no_ticket()) {
            throw Trap{"unpin: this isn't pinned", POS};
        } else {
            R64(pc->a) = 0;
        }
        NEXT;
    }
    CASE(ANSWER) {
        const Object* o = mem.object(R64(pc->b), POS);
        const auto& t = u_.answers[pc->c];
        uint32_t at = o && o->cls < t.size() ? t[o->cls] : 0;
        if (!at) {
            const Decl* d = o ? u_.classes[o->cls].decl : nullptr;
            throw Trap{cat("access denied: `", u_.texts[pc->d], "` of a `", d ? d->name : "?", "` can't be changed"), POS};
        }
        R64(pc->a) = R64(pc->b) + at - 1;
        NEXT;
    }
    CASE(LIVE) {
        const Object* o = mem.object(R64(pc->b), POS);
        R64(pc->a) = o && !o->ended ? R64(pc->b) : 0;
        NEXT;
    }
    CASE(BUSY) {
        Object* o = mem.object(R64(pc->a), POS);
        if (!o || (o->ended && !o->busy)) throw Trap{cat("this ", u_.texts[pc->b], " has ended"), POS};
        o->busy++;
        calls_.back().busy = R64(pc->a);
        NEXT;
    }
    CASE(IDLE) {
        Object* o = mem.object(R64(pc->a), POS);
        calls_.back().busy = 0;
        if (--o->busy || !o->ended || o->done) NEXT;
        dead = R64(pc->a);
        dead_frame = pc->b;
        goto finish;
    }
    CASE(FBEGIN) {
        Object* o = mem.object(R64(pc->a), POS);
        o->done = true;
        o->count++;                                    // it has to be there until this is done with it
        o->busy++;
        calls_.back().busy = R64(pc->a);
        NEXT;
    }
    CASE(CALLH) dead = 0; dead_frame = pc->b; goto finish;
    finish: {
        const FnCode* f = &u_.helpers[dead ? u_.classes[mem.object(dead, POS)->cls].finish : pc->a];
        uint8_t* nfp = fp + dead_frame;
        if (f->frame > size_t(end_ - nfp)) throw Trap{"stack overflow", f->decl->pos};
        if (dead) put(nfp, dead);
        calls_.back().pc = pc;
        calls_.push_back(Call{f, nullptr, nfp, 0, 0});
        fn = f;
        fp = nfp;
        pc = f->code.data();
        GO;
    }
    CASE(FUNBUSY) mem.object(R64(pc->a), POS)->busy--; calls_.back().busy = 0; NEXT;
    CASE(FFIELDS) in_fields_ = pc->b != 0; NEXT;
    CASE(FEND) {
        Object* o = mem.object(R64(pc->a), POS);
        if (--o->count == 0) gone(R64(pc->a), POS);
        NEXT;
    }
    CASE(DRAIN)
        if (draining_) { pc = fn->code.data() + pc->c; GO; }
        draining_ = true;
        NEXT;
    CASE(NEXTDEAD) {
        if (!waiting_) {
            draining_ = false;
            pc = fn->code.data() + pc->c;
            GO;
        }
        R64(pc->a) = waiting_;
        Object* o = mem.object(waiting_, POS);
        waiting_ = o->next;
        o->next = 0;
        NEXT;
    }
#ifndef CFLAT_GOTO
    }
#endif
}

}  // namespace cb
