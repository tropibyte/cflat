// The instructions the interpreter runs, and how values are laid out in memory.
//
// A function works on a frame: a piece of the interpreter's stack. Operands are offsets into it, in bytes. A number, bool
// or pointer sits in an 8-byte slot, widened to 64 bits by its type (an f32 is its 4 bytes, zero-extended); everything else
// has the layout a C compiler would give it. A local whose address is taken is kept in its C layout too.
//
// A pointer is never a real address. It names a block of memory and an offset in it (see Memory in vm.hpp).
#pragma once
#include <deque>
#include <unordered_map>

#include "tree.hpp"

namespace cb {

// The eight kinds of integer arithmetic. isize and usize work as i64 and u64.
#define CFLAT_INTS(_) _(I8, int8_t) _(I16, int16_t) _(I32, int32_t) _(I64, int64_t) \
                      _(U8, uint8_t) _(U16, uint16_t) _(U32, uint32_t) _(U64, uint64_t)
#define CFLAT_INT_OPS(_, T) _(ADD_##T) _(SUB_##T) _(MUL_##T) _(DIV_##T) _(REM_##T) _(SHL_##T) _(SHR_##T) _(D2I_##T) _(NORM_##T)

#define CFLAT_OPS(_) \
    /* a = the 64-bit number in b (low half) and c */ \
    _(CONST) _(MOV) /* a = b */ _(COPYF) /* c bytes from b to a */ _(ZEROF) /* b bytes at a */ \
    /* load a from the frame or the globals at b, or from the pointer in b, c bytes on */ \
    _(LDF_I8) _(LDF_I16) _(LDF_I32) _(LDF_U8) _(LDF_U16) _(LDF_U32) _(LDF_W) \
    _(LDG_I8) _(LDG_I16) _(LDG_I32) _(LDG_U8) _(LDG_U16) _(LDG_U32) _(LDG_W) \
    _(LDP_I8) _(LDP_I16) _(LDP_I32) _(LDP_U8) _(LDP_U16) _(LDP_U32) _(LDP_W) \
    /* store b into the frame or the globals at a; store c through the pointer in a, b bytes on */ \
    _(STF_1) _(STF_2) _(STF_4) _(STF_8) _(STG_1) _(STG_2) _(STG_4) _(STG_8) _(STP_1) _(STP_2) _(STP_4) _(STP_8) \
    /* copy between the frame and the globals (c bytes) or a pointer (d bytes); the target comes first */ \
    _(COPYFG) _(COPYGF) _(COPYFP) _(COPYPF) \
    _(ADDRF) /* a = a pointer to the frame at b */ _(NULLCHK) /* trap if a is null; b: it is a function */ _(ADDI) /* a = b + the number c */ \
    _(CHKIDX) /* is a below the number b? */ _(MADD) /* a = b + c * the number d */ \
    _(SLICEIDX) /* a = a pointer to element c of the pointer and length at b, d bytes each */ \
    _(MEMIDX) /* the same, for a slice, if it isn't read at once: its memory must not have been freed */ _(CHKRANGE) /* a <= b <= c? */ _(SUB) \
    CFLAT_INT_OPS(_, I8) CFLAT_INT_OPS(_, I16) CFLAT_INT_OPS(_, I32) CFLAT_INT_OPS(_, I64) \
    CFLAT_INT_OPS(_, U8) CFLAT_INT_OPS(_, U16) CFLAT_INT_OPS(_, U32) CFLAT_INT_OPS(_, U64) \
    _(WADD) _(WSUB) _(WMUL) _(AND) _(OR) _(XOR) _(NOT) _(BNOT) \
    _(EQ) _(NE) _(LTS) _(LES) _(LTU) _(LEU) \
    _(ADDD) _(SUBD) _(MULD) _(DIVD) _(NEGD) _(EQD) _(NED) _(LTD) _(LED) \
    _(ADDS) _(SUBS) _(MULS) _(DIVS) _(NEGS) _(EQS) _(NES) _(LTS_F) _(LES_F) \
    _(S2D) _(U2D) _(S2F) _(U2F) _(F2D) _(D2F) _(STREQ) \
    /* jump to c, always, if a is false / true, or comparing a and b */ \
    _(JMP) _(JZ) _(JNZ) _(JEQ) _(JNE) _(JLTS) _(JLES) _(JLTU) _(JLEU) \
    _(TICK) /* once per pass of a loop: may the program go on? */ \
    _(CALL) /* function a, whose frame starts at b */ _(VCALL) /* number a of the virtual functions that begin in class c, of the object at b, whose frame starts there */ _(CALLV) /* the function in a, which has to have type c */ _(HOST) /* extern function a, with its arguments at b */ \
    _(RET) _(RET8) /* the slot a */ _(RETN) /* b bytes at a */ \
    _(FREERAW) /* free what the rawptr a stands for: a ticket or counted memory, as ENDOBJ, or else memory from malloc */ _(ALLOC) /* a = a slice of b elements, c bytes each; d: the class of that memory plus one, or 0 if nobody counts it */ _(FREE) \
    _(CHKMEM) /* trap unless the slice at a begins where its memory does */ _(MEMLEN) /* a = how many elements of c bytes the memory b has */ \
    _(MEMTAKE) /* move element c of the memory b, of d bytes, to the frame at a, and leave zeros */ \
    _(PBEGIN) _(PLIT) /* text a */ _(PVAL) /* the value at a, of type b, as spec c says */ _(PEND) _(PANICEND) \
    _(PTEXT) /* a = the text that was written, as a str, in counted memory of class b */ \
    _(PANICSTR) _(ASSERT) /* a, or panic with text b */ _(UNREACHABLE) \
    /* Objects. A slot that refers to one holds its block, and the object's own header counts (see Object in vm.hpp). */ \
    _(NEWOBJ) /* a = a new object of class b */ _(KEEPR) /* count the reference a */ _(KEEP) /* those in the value at a, of type b */ \
    _(DROPR) /* let go of a; if that ends the object, call what finishes it, with a frame at b */ \
    _(ENDOBJ) /* free(a), the same way */ _(FINISH) /* finish a, the same way */ \
    _(IS) /* a = is b an object of class c, or one that comes from it? */ \
    _(ASOBJ) /* a = the object b, counted, if it is one of class c, or else 0 */ \
    _(TICKET) /* a = a ticket for the object b, made from a `const` reference if c is 1; d: pinned */ \
    _(REDEEM) /* a = the object that the ticket b stands for, counted, if it is one of class c, or else 0; d: a `const` one will do */ \
    _(UNPIN) /* a = the object of the ticket b, whose pin is gone, but not yet its reference */ \
    _(ANSWER) /* a = a pointer to the field that answers in the object b, by table c; trap if it has none: text d can't be changed */ \
    _(ALIVE) /* trap if a has ended; b: the text that names its class */ _(LIVE) /* a = b, or 0 if that has ended */ \
    _(BUSY) /* one more function of a is running; b: as for ALIVE */ _(IDLE) /* one less, and then as DROPR */ \
    _(CALLH) /* helper a, with a frame at b */ \
    /* only in helpers */ _(FBEGIN) _(FFIELDS) /* start (b: 1) or stop letting go of fields */ _(FUNBUSY) _(FEND) \
    _(DRAIN) /* go on with the objects that are waiting, or to c if that is already being done */ \
    _(NEXTDEAD) /* a = the next of them, or go to c */

enum class Op : uint16_t {
#define OP(name) name,
    CFLAT_OPS(OP)
#undef OP
};

struct Ins {
    Op op;
    uint16_t x;                    // the T of the operation, for messages
    uint32_t a, b, c, d;
};

struct FnCode {
    Decl* decl = nullptr;
    const Type* type = nullptr;    // null for what isn't a function of the program
    std::vector<Ins> code;
    std::vector<Pos> pos;          // where each instruction comes from
    uint32_t frame = 0;            // bytes
    bool ready = false;
};

// Sizes and offsets, the same as a C compiler's on a 64-bit machine, so that both ways of running a program agree.
class Layouts {
public:
    uint64_t size(const Type* t) { return of(t).size; }
    uint64_t align(const Type* t) { return of(t).align; }
    uint64_t field(const Decl* s, const std::string& name);                                  // in a struct
    uint64_t payload(const Decl* e, const std::string& variant, const std::string& field);   // in an enum
    uint64_t content(const Type* result);                                                    // in an error union
    uint64_t object(const Decl* c) { return fields(c->rfields, 0).size; }                    // what a class's fields take
    static bool scalar(const Type* t) { return t->t <= T::Bool || t->is(T::Ptr) || t->is(T::Fn) || t->is(T::Opt) || t->is_class(); }

private:
    struct L { uint64_t size, align; };
    L of(const Type* t);
    L fields(const std::vector<TypedField>& fs, uint64_t start);
    std::unordered_map<const Type*, L> known_;
};

// A function value is the number of a function in Unit::fns, plus one. 0 is no function.

struct Param8 { uint32_t off; const Type* ty; };                       // where a call puts an argument
std::vector<Param8> param_layout(const std::vector<const Type*>& params, Layouts& lay, uint64_t& total);
std::vector<Param8> param_layout(const Decl* f, Layouts& lay, uint64_t& total);

struct Unit {                      // a program, ready to run
    std::vector<FnCode> fns;       // the functions of the program; one that sets up the globals; and one for each extern
                                   // function that is used as a value
    uint32_t setup = 0;
    // Functions that codegen makes up: one that ends an object, for each class; one that lets go of what a value holds, for
    // each type that needs it; and one that does so for the globals.
    std::deque<FnCode> helpers;
    struct Class {
        const Decl* decl;
        uint64_t size;
        uint32_t finish;
        std::vector<uint32_t> kinds;                       // what it answers as: indexes in `classes`
        struct Slot { uint32_t root, fn; };                // the class that the virtual function begins in, and the version to call plus one
        std::vector<Slot> slots;
        const Type* elem = nullptr;                        // when decl is null, this is memory from `alloc`, and these are its
                                                           // elements; null if they hold nothing that is counted
    };
    std::vector<Class> classes;
    std::unordered_map<const Type*, uint32_t> droppers;
    int64_t teardown = -1;         // the one for the globals, if there is one
    std::unordered_map<const Decl*, uint32_t> fn_index;
    std::vector<Decl*> externs;    // the extern functions that are called
    std::vector<Pos> extern_calls; // and where each is called first
    std::unordered_map<const Decl*, uint32_t> extern_index;
    std::vector<std::string> texts;
    std::vector<const Type*> types;
    std::vector<std::vector<uint32_t>> answers;            // tables by class: where the field is, plus one, or 0
    std::string data;              // the bytes of string literals
    uint64_t globals = 0;          // bytes
    Layouts layouts;
};

// data and globals: pointers to the start of the literals and the globals.
void generate(Program& p, Unit& u, uint64_t data, uint64_t globals, const StackGuard& guard);

}  // namespace cb
