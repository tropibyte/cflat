// The interpreter: memory, and running a Unit.
#pragma once
#include <atomic>
#include <deque>

#include "code.hpp"

namespace cb {

struct Trap {
    std::string msg;
    Pos pos;
};

// What the machine keeps of an object, right before its fields, where no pointer of the program can reach.
struct Object {
    int64_t count;                                              // references
    int32_t busy;                                               // its functions that are running
    uint32_t bytes;                                             // of memory from alloc: its size, also after it has ended
    uint64_t next;                                              // in the queue of objects to finish
    uint32_t cls;
    bool ended, done;
    uint64_t ticket[2];                                         // the numbers that stand for it as a rawptr: made from a `const` reference or not; 0 if there is none
};

// All the memory a program can reach, as blocks. A pointer is (tag, block number, offset): 8, 24 and 32 bits. Every use
// checks that the block is alive, that the tag is its current one, and that the offset is inside, so no program can touch
// anything else, and using freed memory is an error. The tag of a live block is 128 or more. A value without that bit is
// not one of these pointers: 0 is null, and others came from the host, which alone can use them.
class Memory {
public:
    Memory();
    ~Memory();
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    enum Kind : uint8_t { Borrowed, Owned, Obj };               // Owned: free() the bytes with the block. Obj: that, and an Object comes first
    uint64_t add(uint8_t* base, uint64_t size, Kind kind);      // 0 if there are too many
    Object* object(uint64_t ref, Pos pos) const                 // null for 0; traps if ref is anything but a reference to an object
    {
        if (ref == 0) return nullptr;
        if (Object* o = find_object(ref)) return o;
        bad_object(ref, pos);
    }
    Object* find_object(uint64_t ref) const noexcept            // null if it isn't one
    {
        const Block& b = block(ref);
        return b.tag == ref >> 56 && b.kind == Obj && uint32_t(ref) == 0 ? reinterpret_cast<Object*>(b.base - sizeof(Object)) : nullptr;
    }
    void set(uint64_t ptr, uint8_t* base, uint64_t size);       // give a block its bytes later
    void drop(uint64_t ptr);
    void release(uint64_t ptr, Pos pos, bool raw = false);      // for free(): checks that ptr is what alloc returned, or malloc

    // The real address of n bytes at ptr.
    uint8_t* at(uint64_t ptr, uint64_t n, Pos pos = Pos()) const
    {
        const Block& b = block(ptr);
        uint64_t off = uint32_t(ptr);
        if (b.tag != ptr >> 56 || off > b.size || n > b.size - off) bad(ptr, pos);
        return b.base + off;
    }
    // The same, disp bytes after ptr.
    uint8_t* at(uint64_t ptr, uint64_t disp, uint64_t n, Pos pos) const { return at(ptr, disp + n, pos) + disp; }
    uint64_t room(uint64_t ptr) const;                          // how many bytes there are from ptr on; 0 if it isn't valid

    // For deciding which blocks are still wanted. Pointers are 8 bytes and aligned wherever C♭ puts them, so it is enough
    // to look at every word. mark() notes the blocks that the n bytes at p point into, and mark_owned() does that for all
    // memory from alloc.
    void mark(const uint8_t* p, uint64_t n, std::vector<bool>& seen) const;
    void mark_owned(std::vector<bool>& seen) const;
    static bool marked(uint64_t ptr, const std::vector<bool>& seen) { size_t i = ptr >> 32 & 0xFFFFFF; return i < seen.size() && seen[i]; }

private:
    struct Block { uint8_t* base; uint64_t size; uint8_t tag, next; Kind kind; };    // a dead block has size 0 and tag 0
    static void give_back(const Block& b);
    [[noreturn]] void bad_object(uint64_t ref, Pos pos) const;
    const Block& block(uint64_t ptr) const
    {
        size_t i = ptr >> 32 & 0xFFFFFF;
        return blocks_[i < blocks_.size() ? i : 0];
    }
    [[noreturn]] void bad(uint64_t ptr, Pos pos) const;
    std::vector<Block> blocks_;
    std::deque<uint32_t> free_;                                 // reused late, so that old pointers stay recognizable
};

class Machine;

// What the program needs from outside.
class Host {
public:
    virtual ~Host() = default;
    virtual void write(const std::string& bytes) = 0;
    // Call an extern function: its arguments are at `args`, laid out as param_layout says, and so is its result.
    virtual void call(const Decl* f, uint8_t* args, Pos pos) = 0;
};

class Machine {
public:
    Machine(const Program& p, Unit& u, Host& h, size_t stack_bytes);
    ~Machine();

    static constexpr uint64_t DATA = 1, GLOBALS = 2;            // the first two blocks
    static uint64_t first_pointer(uint64_t block) { return uint64_t(128) << 56 | block << 32; }
    void start();                                               // set up the literals and the globals

    // Run function number f. prepare() gives the place for its arguments, and call() leaves the result there. Throws Trap.
    uint8_t* prepare(uint32_t f);
    void call(uint32_t f);
    void let_go(const Type* t, const uint8_t* v);               // of the references in v, a result that call() left
    void let_go_globals();                                      // the program is over

    void show(std::string& out, const Type* t, const uint8_t* v, const std::string& spec = "", int depth = 0);
    void mark_globals(std::vector<bool>& seen) const { mem.mark(globals_.data(), u_.globals, seen); }
    std::string trap_text(const Trap& t) const;

    Memory mem;
    std::atomic<bool> stop{false};                              // set from any thread: end the program at its next loop
    uint64_t limit = 0;                                         // passes through loops a call may make; 0 for no limit

private:
    struct Call { const FnCode* fn; const Ins* pc; uint8_t* fp; uint64_t block; uint64_t busy; };    // busy: the object whose function this is
    void run(const FnCode* fn, uint8_t* fp);
    void keep(const Type* t, const uint8_t* v, Pos pos);
    void slow_tick(Pos pos);
    const Program& p_;
    Unit& u_;
    Host& host_;
    uint8_t *stack_, *end_, *top_;                              // top_: where the next call from outside can start
    std::vector<uint8_t> globals_;
    std::vector<Call> calls_;
    std::string out_;
    uint64_t ticks_ = 0, spent_ = 0;
    int depth_ = 0;
    // What a script gives the host for an object is a number that no address can be, on any machine. See ticket_number().
    struct Entry { uint64_t ref; int64_t pins; bool ro; };
    std::unordered_map<uint64_t, Entry> tickets_;
    bool is_kind(const Object* o, uint32_t cls) const;
    void gone(uint64_t ref, Pos pos);                           // the last reference to an object is
    uint64_t waiting_ = 0, last_waiting_ = 0;                   // objects that ended because the one that held them did
    bool in_fields_ = false, draining_ = false;
};

}  // namespace cb
