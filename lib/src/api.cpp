// The C interface of cflat.h, on top of the checker and the machine.
#define CFLAT_BUILDING
#include "cflat.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

#include "files.hpp"
#include "vm.hpp"

namespace cb {
namespace {

struct Provided {
    cflat_function fn;
    void* user;
};

struct Misuse { std::string msg; };

template <class V> void put(uint8_t* p, V v) { std::memcpy(p, &v, sizeof v); }
template <class V> V get(const uint8_t* p)
{
    V v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

}  // namespace

// One loaded script.
struct Script {
    Program program;
    Unit unit;
    std::unique_ptr<Machine> machine;
};

}  // namespace cb

using namespace cb;

struct cflat : Host, Loader {
    std::map<std::string, std::string> modules;
    std::map<std::string, Provided> provided;
    cflat_output output = nullptr;
    void* output_user = nullptr;
    size_t stack = 1 << 20, compiler_stack = 256 << 10;
    uint64_t limit = 0;
    std::unique_ptr<Script> script;
    std::string message, shown, tree;
    std::vector<uint64_t> lent;                        // the host's own memory: gone after the call
    struct Text { uint64_t block; std::unique_ptr<std::string> bytes; };
    struct Result { const Type* ty; std::vector<uint8_t> bytes; };
    std::vector<Result> results;                       // slices that calls returned: the host may look at them until the next call
    std::vector<Text> texts;                           // copies of the host's texts: kept while the script points to them
    size_t sweep_at = 256;                             // look for texts that nobody wants when there are this many
    int depth = 0;                                     // of calls into the script
    size_t serial = 0;                                 // which script this is: functions of an earlier one are no good

    Memory& mem() { return script->machine->mem; }

    // ---- Loader ----
    bool read(const std::string& name, const std::string& from, std::string& path, std::string& id, std::string& text) override
    {
        auto it = modules.find(name);
        if (it != modules.end()) {
            path = name + ".cb";
            id = "module " + name;
            text = it->second;
            return true;
        }
        path = sibling_path(from, name);
        id = full_path(path);
        return read_file(path, text);
    }

    void load(const std::string& path, const std::string& id, const std::string& text)
    {
        if (depth) throw Misuse{"a script can't be replaced while it is running"};
        auto fresh = std::make_unique<Script>();
        StackGuard guard(compiler_stack);
        try {
            check(fresh->program, path, id, text, *this, guard, false);
            generate(fresh->program, fresh->unit, Machine::first_pointer(Machine::DATA), Machine::first_pointer(Machine::GLOBALS), guard);
            for (size_t i = 0; i < fresh->unit.externs.size(); i++) {
                const Decl* d = fresh->unit.externs[i];
                if (!find(d))
                    throw CompileError{cat("nothing here provides the function `", d->name, "`"), fresh->unit.extern_calls[i],
                                       "cbc can compile a call to any C function; an interpreted script has the ones its host offers"};
            }
        } catch (const CompileError& e) {
            message = format_error(e, fresh->program.sources);
            throw;
        }
        forget_all();
        script = std::move(fresh);
        serial++;
        script->machine = std::make_unique<Machine>(script->program, script->unit, *this, stack);
        script->machine->start();
    }

    const Provided* find(const Decl* d) const
    {
        auto it = provided.find(d->mod->name + "." + d->name);
        if (it == provided.end()) it = provided.find(d->name);
        return it == provided.end() ? nullptr : &it->second;
    }

    // ---- memory lent to the script ----
    void forget_all()                                  // when the script goes, its memory does
    {
        lent.clear();
        results.clear();
        texts.clear();
        sweep_at = 256;
    }
    void forget()                                      // between calls from outside, when only globals and the heap count
    {
        for (uint64_t b : lent) mem().drop(b);
        lent.clear();
        if (texts.size() < sweep_at) return;
        std::vector<bool> seen;
        mem().mark_owned(seen);
        script->machine->mark_globals(seen);
        for (auto& t : texts)                          // main's `args` is a text that holds others
            if (Memory::marked(t.block, seen)) mem().mark(reinterpret_cast<const uint8_t*>(t.bytes->data()), t.bytes->size(), seen);
        size_t kept = 0;
        for (auto& t : texts) {
            if (Memory::marked(t.block, seen)) texts[kept++] = std::move(t);
            else mem().drop(t.block);
        }
        texts.resize(kept);
        sweep_at = std::max<size_t>(256, kept * 2);
    }
    uint64_t block(void* data, uint64_t size)
    {
        uint64_t b = size <= 0xFFFFFFF0u ? mem().add(static_cast<uint8_t*>(data), size, Memory::Borrowed) : 0;
        if (!b) throw Trap{"out of memory", Pos()};
        return b;
    }
    uint64_t lend(void* data, uint64_t size)
    {
        lent.push_back(block(data, size));
        return lent.back();
    }
    uint64_t lend_copy(const void* data, size_t len)   // with a zero byte after it, for *u8
    {
        auto bytes = std::make_unique<std::string>(static_cast<const char*>(data ? data : ""), data ? len : 0);
        uint64_t b = block(&(*bytes)[0], bytes->size() + 1);
        texts.push_back(Text{b, std::move(bytes)});
        return b;
    }

    // ---- between C♭ values and cflat_value ----
    // v into p, a place for an argument or result of type t. Returns what is wrong, or "".
    std::string to_script(const cflat_value& v, const Type* t, uint8_t* p)
    {
        static const char* const kinds[] = {"nothing", "a bool", "an integer", "an integer", "a float", "text", "a slice", "a pointer", "a value", "a function"};
        std::string wrong = cat(int(v.kind) >= 0 && int(v.kind) <= CFLAT_FUNCTION ? kinds[v.kind] : "a broken value", ", not a ", t->str());
        bool whole = v.kind == CFLAT_INT || v.kind == CFLAT_UINT;
        if (t->is_int()) {
            if (!whole) return wrong;
            BigInt n = v.kind == CFLAT_INT ? BigInt(v.n.i) : BigInt::of_u64(v.n.u);
            if (n < t->min() || n > t->max()) return cat(n, ", which does not fit in ", t->str());
            put(p, n.low());
            return "";
        }
        if (t->is_float()) {
            if (v.kind != CFLAT_FLOAT && !whole) return wrong;
            double d = v.kind == CFLAT_FLOAT ? v.n.f : v.kind == CFLAT_INT ? double(v.n.i) : double(v.n.u);
            put<uint64_t>(p, 0);
            if (t->is(T::F32)) put(p, float(d));
            else put(p, d);
            return "";
        }
        if (t->is(T::Opt)) {
            bool none = v.kind == CFLAT_VOID || (v.kind == CFLAT_POINTER && !v.data) || (v.kind == CFLAT_FUNCTION && !v.n.u);
            if (!none) return to_script(v, t->elem, p);
            put<uint64_t>(p, 0);
            return "";
        }
        switch (t->t) {
        case T::Bool:
            if (v.kind != CFLAT_BOOL) return wrong;
            put<uint64_t>(p, v.n.i != 0);
            return "";
        case T::Str:
            if (v.kind != CFLAT_TEXT) return wrong;
            put(p, lend_copy(v.data, v.len));
            put<uint64_t>(p + 8, v.len);
            put<uint64_t>(p + 16, 0);
            return "";
        case T::Slice: {
            uint64_t size = script->unit.layouts.size(t->elem);
            if (v.kind != CFLAT_SLICE) return wrong;
            if (v.size != size) return cat("a slice with elements of ", v.size, " bytes, but those of a ", t->str(), " have ", size);
            if (v.len > UINT32_MAX) return "a slice that is too long";
            put(p, v.len ? lend(v.data, v.len * size) : 0);
            put<uint64_t>(p + 8, v.len);
            put<uint64_t>(p + 16, 0);                  // nobody counts the host's memory
            return "";
        }
        case T::Ptr:
            if (v.kind == CFLAT_TEXT && t->elem->is(T::U8)) {
                put(p, lend_copy(v.data, v.len));
                return "";
            }
            if (v.kind != CFLAT_POINTER) return wrong;
            if (!v.data) return cat("a null pointer, which a ", t->str(), " can't be: ?", t->str(), " can");
            if (uint64_t(uintptr_t(v.data)) >> 63) return "a pointer this library can't represent";
            put<uint64_t>(p, uintptr_t(v.data));
            return "";
        case T::Fn:
            if (v.kind != CFLAT_FUNCTION) return wrong;
            if (!v.n.u) return cat("no function, which a ", t->str(), " can't be: ?", t->str(), " can");
            if (v.n.u && (v.size != serial || v.n.u > script->unit.fns.size())) return "a function of another script";
            if (v.n.u && (!script->unit.fns[size_t(v.n.u) - 1].type || script->unit.fns[size_t(v.n.u) - 1].type->bare != t->bare))
                return cat("a ", script->unit.fns[size_t(v.n.u) - 1].type ? script->unit.fns[size_t(v.n.u) - 1].type->str() : "broken value", ", not a ", t->str());
            put(p, v.n.u);
            return "";
        default: return cat(wrong, "; the host can't make one");
        }
    }

    cflat_value from_script(const Type* t, uint8_t* p, std::string& text)
    {
        cflat_value v = {};
        if (t->is(T::Opt)) t = t->elem;                // a null one is a pointer or function that is null
        if (t->is(T::Void)) return v;
        if (t->is_int()) {                             // in a slot, so already widened to 64 bits
            v.kind = t->is_signed() ? CFLAT_INT : CFLAT_UINT;
            v.n.u = get<uint64_t>(p);
        } else if (t->is_float()) {
            v.kind = CFLAT_FLOAT;
            v.n.f = t->is(T::F32) ? double(get<float>(p)) : get<double>(p);
        } else if (t->is(T::Bool)) {
            v.kind = CFLAT_BOOL;
            v.n.i = *p != 0;
        } else if (t->is(T::Str) || t->is(T::Slice)) {
            uint64_t ptr = get<uint64_t>(p), len = get<uint64_t>(p + 8), size = t->is(T::Str) ? 1 : script->unit.layouts.size(t->elem);
            if (len > UINT32_MAX) throw Trap{"this slice has an impossible length", Pos()};
            v.kind = t->is(T::Str) ? CFLAT_TEXT : CFLAT_SLICE;
            v.data = len ? mem().at(ptr, len * size) : nullptr;
            v.len = size_t(len);
            v.size = size_t(size);
        } else if (t->is(T::Fn)) {
            v.kind = CFLAT_FUNCTION;
            v.n.u = get<uint64_t>(p);
            v.size = serial;
        } else if (t->is(T::Ptr)) {
            uint64_t ptr = get<uint64_t>(p);
            v.kind = CFLAT_POINTER;
            v.len = size_t(mem().room(ptr));
            if (v.len) v.data = mem().at(ptr, 1);
            else if (!(ptr >> 63)) v.data = reinterpret_cast<void*>(uintptr_t(ptr));
        } else {
            text.clear();
            script->machine->show(text, t, p);
            v.kind = CFLAT_OTHER;
            v.data = &text[0];
            v.len = text.size();
        }
        return v;
    }

    // ---- Host ----
    void write(const std::string& bytes) override
    {
        if (output) output(output_user, bytes.data(), bytes.size());
    }

    void call(const Decl* f, uint8_t* args, Pos pos) override
    {
        const Provided* host = find(f);
        if (!host) throw Trap{cat("nothing provides `", f->name, "` any more"), pos};
        uint64_t total;
        auto params = param_layout(f, script->unit.layouts, total);
        std::vector<cflat_value> vals;
        std::vector<std::string> shown_args(params.size());
        try {
            for (size_t i = 0; i < params.size(); i++) vals.push_back(from_script(params[i].ty, args + params[i].off, shown_args[i]));
            cflat_value result = {};
            if (const char* problem = host->fn(host->user, vals.data(), int(vals.size()), &result)) throw Trap{problem, pos};
            if (f->rret->is(T::Void)) return;
            std::string wrong = to_script(result, f->rret, args);
            if (!wrong.empty()) throw Trap{cat("the host's `", f->name, "` returned ", wrong), pos};
        } catch (Trap& t) {
            if (t.pos.file < 0) t.pos = pos;
            throw;
        }
    }

    // ---- calling the script ----
    Decl* function(const std::string& name) const
    {
        if (!script) return nullptr;
        auto in = [&](const Module* m, const std::string& n) -> Decl* {
            auto it = m->scope.find(n);
            if (it != m->scope.end()) return it->second->kind == Decl::Fn && it->second->tparams.empty() ? it->second : nullptr;
            size_t dot = n.find('.');
            if (dot == std::string::npos) return nullptr;
            it = m->scope.find(n.substr(0, dot));
            if (it == m->scope.end()) return nullptr;
            auto q = it->second->methods.find(n.substr(dot + 1));
            return q == it->second->methods.end() || !q->second->body || !q->second->tparams.empty() ? nullptr : q->second;
        };
        if (Decl* d = in(script->program.entry, name)) return d;
        size_t dot = name.find('.');
        if (dot != std::string::npos)
            for (auto& m : script->program.modules) if (m->name == name.substr(0, dot)) return in(m.get(), name.substr(dot + 1));
        return nullptr;
    }

    // Sets up the arguments with `fill`, runs f, and gives where the result is.
    template <class F> uint8_t* run(uint32_t f, F fill)
    {
        struct Depth {
            int& d;
            explicit Depth(int& x) : d(x) { d++; }
            ~Depth() { d--; }
        };
        if (depth == 0) {
            std::vector<Result> old = std::move(results);
            results.clear();
            for (auto& r : old) script->machine->let_go(r.ty, r.bytes.data());
            forget();
        }
        Depth deeper(depth);
        Machine& m = *script->machine;
        m.limit = limit;
        uint8_t* frame = m.prepare(f);
        fill(frame);
        m.call(f);
        return frame;
    }

    cflat_status finish(const Type* t, uint8_t* at, cflat_value* result)
    {
        cflat_status s = show_result(t, at, result);
        if (!t->counted()) return s;
        if (t->is_view() || (t->is(T::Result) && t->elem->is_view() && s == CFLAT_OK))
            results.push_back(Result{t, std::vector<uint8_t>(at, at + script->unit.layouts.size(t))});
        else
            script->machine->let_go(t, at);            // the host has got it as text
        return s;
    }
    cflat_status show_result(const Type* t, uint8_t* at, cflat_value* result)
    {
        cflat_value v = {};
        if (t->is(T::Result)) {
            const Type* c = *at ? t->elem : t->err;
            uint8_t slot[16] = {};
            uint8_t* p = at + script->unit.layouts.content(t);
            if (!*at) {
                message.clear();
                script->machine->show(message, c, p);
                return CFLAT_ERROR;
            }
            if (c->is_int() || c->is(T::Bool) || c->is_float()) {      // in its C layout here: widen it
                std::memcpy(slot, p, size_t(script->unit.layouts.size(c)));
                if (c->is_int() && c->is_signed() && c->bits() < 64) {
                    int shift = 64 - c->bits();
                    put(slot, int64_t(get<uint64_t>(slot) << shift) >> shift);
                }
                p = slot;
            }
            v = from_script(c, p, shown);
        } else {
            v = from_script(t, at, shown);
        }
        if (result) *result = v;
        return CFLAT_OK;
    }

    template <class F> cflat_status guarded(F f)
    {
        try {
            message.clear();
            return f();
        } catch (const CompileError& e) {
            if (message.empty()) message = format_error(e, Sources());
            return CFLAT_COMPILE_ERROR;
        } catch (const Trap& t) {
            message = script && script->machine ? script->machine->trap_text(t) : t.msg;
            return CFLAT_PANIC;
        } catch (const Misuse& m) {
            message = m.msg;
            return CFLAT_MISUSE;
        } catch (const std::bad_alloc&) {
            message = "out of memory";
            return CFLAT_PANIC;
        } catch (const std::exception& e) {
            message = cat("internal error: ", e.what());
            return CFLAT_PANIC;
        }
    }
};

extern "C" {

cflat* cflat_new(void) { return new (std::nothrow) cflat; }
void cflat_free(cflat* cf) { delete cf; }
const char* cflat_message(const cflat* cf) { return cf->message.c_str(); }

static cflat_value value(cflat_kind k)
{
    cflat_value v = {};
    v.kind = k;
    return v;
}
cflat_value cflat_bool(int b) { cflat_value v = value(CFLAT_BOOL); v.n.i = b != 0; return v; }
cflat_value cflat_int(int64_t i) { cflat_value v = value(CFLAT_INT); v.n.i = i; return v; }
cflat_value cflat_uint(uint64_t u) { cflat_value v = value(CFLAT_UINT); v.n.u = u; return v; }
cflat_value cflat_float(double f) { cflat_value v = value(CFLAT_FLOAT); v.n.f = f; return v; }
cflat_value cflat_text_n(const char* bytes, size_t len)
{
    cflat_value v = value(CFLAT_TEXT);
    v.data = const_cast<char*>(bytes);
    v.len = bytes ? len : 0;
    v.size = 1;
    return v;
}
cflat_value cflat_text(const char* s) { return cflat_text_n(s, s ? std::strlen(s) : 0); }
cflat_value cflat_slice(void* data, size_t len, size_t size)
{
    cflat_value v = value(CFLAT_SLICE);
    v.data = data;
    v.len = len;
    v.size = size;
    return v;
}
cflat_value cflat_pointer(void* p) { cflat_value v = value(CFLAT_POINTER); v.data = p; return v; }

void cflat_set_output(cflat* cf, cflat_output fn, void* user) { cf->output = fn; cf->output_user = user; }
void cflat_add_module(cflat* cf, const char* name, const char* source) { cf->modules[name] = source; }
void cflat_provide(cflat* cf, const char* name, cflat_function fn, void* user) { cf->provided[name] = Provided{fn, user}; }
void cflat_set_stack(cflat* cf, size_t bytes) { cf->stack = bytes < 4096 ? 4096 : bytes; }
void cflat_set_compiler_stack(cflat* cf, size_t bytes) { cf->compiler_stack = bytes; }
void cflat_set_limit(cflat* cf, uint64_t passes) { cf->limit = passes; }
void cflat_stop(cflat* cf) { if (cf->script && cf->script->machine) cf->script->machine->stop = true; }

cflat_status cflat_load(cflat* cf, const char* name, const char* source)
{
    return cf->guarded([&] {
        cf->load(cat(name, ".cb"), cat("module ", name), source);
        return CFLAT_OK;
    });
}

cflat_status cflat_load_file(cflat* cf, const char* path)
{
    return cf->guarded([&] {
        std::string text;
        if (!read_file(path, text)) throw CompileError{cat("cannot open `", path, "`"), Pos(), ""};
        cf->load(path, full_path(path), text);
        return CFLAT_OK;
    });
}

const char* cflat_functions(cflat* cf, const char* module)
{
    if (!cf->script) return "";
    cf->tree.clear();
    for (auto& m : cf->script->program.modules) {
        if (module ? m->name != module : m.get() != cf->script->program.entry) continue;
        for (auto& d : m->items) {
            if (d->kind != Decl::Fn || !d->pub || d->has_recv || d->origin) continue;
            cf->tree += "fn " + d->name + "(";
            for (size_t i = 0; i < d->rfields.size(); i++) cf->tree += (i ? ", " : "") + d->rfields[i].name + ": " + d->rfields[i].ty->str();
            cf->tree += d->rret->is(T::Void) ? ")\n" : ") -> " + d->rret->str() + "\n";
        }
    }
    return cf->tree.c_str();
}

int cflat_has(const cflat* cf, const char* name) { return cf->function(name) != nullptr; }

// Calls function number n, whose declaration is f.
static cflat_status call_number(cflat* cf, uint32_t n, const Decl* f, const std::string& name, const cflat_value* args, int nargs, cflat_value* result)
{
    uint64_t total;
    auto params = param_layout(f, cf->script->unit.layouts, total);
    if (nargs < 0 || size_t(nargs) != params.size())
        throw Misuse{cat("`", name, "` takes ", params.size(), " argument(s), and was given ", nargs)};
    uint8_t* at = cf->run(n, [&](uint8_t* frame) {
        for (int i = 0; i < nargs; i++) {
            std::string wrong = cf->to_script(args[i], params[size_t(i)].ty, frame + params[size_t(i)].off);
            if (!wrong.empty()) throw Misuse{cat("argument `", f->rfields[size_t(i)].name, "` of `", name, "` is ", wrong)};
        }
    });
    return cf->finish(f->rret, at, result);
}

cflat_status cflat_call(cflat* cf, const char* name, const cflat_value* args, int nargs, cflat_value* result)
{
    if (result) *result = cflat_value();
    return cf->guarded([&] {
        if (!cf->script) throw Misuse{"no script is loaded"};
        Decl* f = cf->function(name);
        if (!f) throw Misuse{cat("the script has no function `", name, "`")};
        return call_number(cf, cf->script->unit.fn_index.at(f), f, name, args, nargs, result);
    });
}

cflat_status cflat_call_function(cflat* cf, cflat_value f, const cflat_value* args, int nargs, cflat_value* result)
{
    if (result) *result = cflat_value();
    return cf->guarded([&] {
        if (!cf->script) throw Misuse{"no script is loaded"};
        auto& fns = cf->script->unit.fns;
        if (f.kind != CFLAT_FUNCTION || f.n.u == 0) throw Misuse{"this value is not a function"};
        if (f.size != cf->serial || f.n.u > fns.size() || !fns[size_t(f.n.u) - 1].type) throw Misuse{"this is a function of another script"};
        const Decl* d = fns[size_t(f.n.u) - 1].decl;
        return call_number(cf, uint32_t(f.n.u - 1), d, d->name, args, nargs, result);
    });
}

cflat_status cflat_main(cflat* cf, int argc, const char* const* argv, int* exit_code)
{
    if (exit_code) *exit_code = 0;
    return cf->guarded([&] {
        if (!cf->script) throw Misuse{"no script is loaded"};
        Decl* f = cf->function("main");
        const Type* r = f ? f->rret : nullptr;
        bool fits = f && (f->rfields.empty() || (f->rfields.size() == 1 && f->rfields[0].ty->is(T::Slice) && f->rfields[0].ty->elem->is(T::Str)));
        if (r && r->is(T::Result)) r = r->elem;
        if (!fits || !(r->is(T::Void) || r->is(T::I32)))
            throw Misuse{"the script has no `fn main` that takes nothing or `args: []str`, and returns nothing, i32, `!E` or `i32 ! E`"};
        cflat_value v = {};
        uint8_t* at = cf->run(cf->script->unit.fn_index.at(f), [&](uint8_t* frame) {
            if (f->rfields.empty()) return;
            std::string list(size_t(argc) * 24, '\0');
            for (int i = 0; i < argc; i++) {
                size_t len = std::strlen(argv[i]);
                put(reinterpret_cast<uint8_t*>(&list[size_t(i) * 24]), cf->lend_copy(argv[i], len));
                put<uint64_t>(reinterpret_cast<uint8_t*>(&list[size_t(i) * 24 + 8]), len);
            }
            put(frame, argc ? cf->lend_copy(list.data(), list.size()) : 0);
            put<uint64_t>(frame + 8, uint64_t(argc));
            put<uint64_t>(frame + 16, 0);
        });
        cflat_status s = cf->finish(f->rret, at, &v);
        cf->script->machine->let_go_globals();
        if (exit_code) *exit_code = s == CFLAT_OK && v.kind == CFLAT_INT ? int(v.n.i) : s == CFLAT_OK ? 0 : 1;
        return s;
    });
}

const char* cflat_check_file(cflat* cf, const char* path)
{
    cflat_status s = cf->guarded([&] {
        std::string text;
        if (!read_file(path, text)) throw CompileError{cat("cannot open `", path, "`"), Pos(), ""};
        Program p;
        try {
            StackGuard guard(cf->compiler_stack);
            check(p, path, full_path(path), text, *cf, guard, true);
            cf->tree = dump(p);
        } catch (const CompileError& e) {
            cf->message = format_error(e, p.sources);
            throw;
        }
        return CFLAT_OK;
    });
    return s == CFLAT_OK ? cf->tree.c_str() : nullptr;
}

}  // extern "C"

// ---- the two functions of clib.cpp that write ----
bool cflat_text_length(const cflat_value& v, size_t& len);

const char* cflat_puts(void* user, const cflat_value* a, int n, cflat_value* r)
{
    size_t len;
    if (n != 1 || !cflat_text_length(a[0], len)) return "puts needs a pointer to text that ends with a zero byte";
    static_cast<cflat*>(user)->write(std::string(static_cast<const char*>(a[0].data), len) + "\n");
    *r = cflat_int(0);
    return nullptr;
}

const char* cflat_putchar(void* user, const cflat_value* a, int n, cflat_value* r)
{
    if (n != 1 || (a[0].kind != CFLAT_INT && a[0].kind != CFLAT_UINT)) return "putchar needs an integer";
    static_cast<cflat*>(user)->write(std::string(1, char(a[0].n.u)));
    *r = cflat_int(int64_t(a[0].n.u & 0xFF));
    return nullptr;
}
