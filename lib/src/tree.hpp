// C♭'s types and the typed tree. cflat/types.py and cflat/tree.py are the models, and tree.py explains the rules.
#pragma once
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "syntax.hpp"

namespace cb {

// ---- types ----

enum class T { I8, I16, I32, I64, Isize, U8, U16, U32, U64, Usize, F32, F64, Bool, Void, Str,
               IntLiteral, FloatLiteral, NullLiteral,
                                                            // literals that have not met a type yet; never in a finished tree
               Ptr, Slice, Array, Result, Named, Fn, Opt };

// Two equal types are the same object, so types compare by address.
struct Type {
    T t;
    const Type* elem = nullptr;                    // Ptr, Slice, Array; the Ptr or Fn that an Opt may hold; the success type of a Result; what a Fn returns
    const Type* err = nullptr;                     // Result
    uint64_t n = 0;                                // Array; of a class, Slice or Ptr: 1 if it is `const`, so that what it refers to can't be changed through it
    const Type* bare = nullptr;                    // the same without any `const`: what it is when the program runs
    Decl* decl = nullptr;                          // Named: a Struct, an Enum or a Class
    std::vector<const Type*> params;               // Fn

    bool is(T k) const { return t == k; }
    bool is_int() const { return t <= T::Usize; }
    bool is_signed() const { return t <= T::Isize; }
    bool is_float() const { return t == T::F32 || t == T::F64; }
    bool is_num() const { return t <= T::F64 || t == T::IntLiteral || t == T::FloatLiteral; }
    bool is_raw() const { return t == T::Ptr && elem->t == T::Void; }                   // `rawptr`
    bool is_pointer() const { return t == T::Ptr || (t == T::Opt && elem->t == T::Ptr); }
    bool is_enum() const { return t == T::Named && decl->kind == Decl::Enum; }
    bool is_struct() const { return t == T::Named && decl->kind == Decl::Struct; }
    bool is_view() const { return t == T::Slice || t == T::Str; }                       // a pointer, a length, and whose memory that is
    bool is_class() const { return t == T::Named && decl->kind == Decl::Class; }        // a counted reference to an object
    bool is_ref() const { return is_class() || (t == T::Opt && elem->is_class()); }
    bool read_only() const { return is_ref() && object()->n == 1; }                     // a `const Name`, or a `?const Name`
    bool counted() const;                          // does a value hold such references, or slices, itself or in a part?
    bool is_unit_enum() const { return is_enum() && decl->unit_only; }
    int bits() const                               // of an integer
    {
        static const int b[] = {8, 16, 32, 64, 64, 8, 16, 32, 64, 64};
        return b[int(t)];
    }
    BigInt min() const { return is_signed() ? -BigInt::pow2(bits() - 1) : BigInt(0); }
    BigInt max() const { return BigInt::pow2(is_signed() ? bits() - 1 : bits()) - BigInt(1); }
    bool constant() const { return (t == T::Ptr || t == T::Slice || is_class()) && n == 1; }
    bool adds_const(const Type* to) const;         // is `to` the same, but for promises to change less?
    bool fits(const Type* to) const { return adds_const(to) || (to->t == T::Opt && adds_const(to->elem)); }
    bool goes_up(const Type* to) const;            // can a reference be used as `to`, because a child is also what its parents are, or to may be nullptr or only reads?
    const Type* object() const { return t == T::Opt ? elem : this; }
    std::string str() const;
};

class Types {
public:
    Types();
    const Type* prim(T t) const { return &prims_[size_t(t)]; }
    const Type* prim(const std::string& name) const;              // null if there is no such type
    const Type* ptr(const Type* e, bool constant = false) { return make(T::Ptr, e, nullptr, constant, nullptr); }
    const Type* opt(const Type* e) { return make(T::Opt, e, nullptr, 0, nullptr); }
    const Type* slice(const Type* e, bool constant = false) { return make(T::Slice, e, nullptr, constant, nullptr); }
    const Type* plain(const Type* t) { return make(t->t, t->elem, nullptr, 0, t->decl); }
    const Type* constant(const Type* t) { return make(t->t, t->elem, nullptr, 1, t->decl); }     // of a class, slice or pointer
    const Type* array(uint64_t n, const Type* e) { return make(T::Array, e, nullptr, n, nullptr); }
    const Type* result(const Type* v, const Type* e) { return make(T::Result, v, e, 0, nullptr); }
    const Type* fn(std::vector<const Type*> params, const Type* ret);
    const Type* fn(const Decl* f);                 // of a declared function
    bool any_slice() const { for (auto& x : made_) if (x.second->is(T::Slice)) return true; return false; }
    void makes_texts() { prims_[size_t(T::Str)].n = 1; }
    const Type* raw() { return ptr(prim(T::Void)); }              // `rawptr`
    const Type* named(Decl* d, bool read_only = false) { return make(T::Named, nullptr, nullptr, read_only, d); }

private:
    const Type* make(T t, const Type* elem, const Type* err, uint64_t n, Decl* d);
    std::vector<Type> prims_;
    std::map<std::tuple<T, const Type*, const Type*, uint64_t, Decl*>, std::unique_ptr<Type>> made_;
    std::map<std::pair<std::vector<const Type*>, const Type*>, std::unique_ptr<Type>> fns_;
};

bool widens(const Type* from, const Type* to);                    // between integer types, losing nothing
BigInt wrap_int(const BigInt& v, const Type* t);
double float_const(double v, const Type* t);                      // rounded to t

// ---- the typed tree ----

struct Local {
    std::string name;
    const Type* ty;
    bool mut;
};

// What the checker knows about a value. Every literal has one; in a global's initial value nearly everything does.
struct Const {
    enum Kind { Int, Float, Bool, Str, Variant, Struct } kind;
    BigInt i;                                      // Int; Variant: its position
    double f = 0;
    bool b = false;
    std::string s;
    std::vector<std::pair<std::string, Expr*>> fields;
};

enum class X {
    // values
    IntLit,       // cst->i
    FloatLit,     // cst->f, rounded to ty; text: as the source wrote it
    BoolLit,      // cst->b
    StrLit,       // text: the bytes
    TextPtr,      // text: the UTF-8 bytes; flag: stored as UTF-16
    Zero,
    Null,         // of a ?*T or ?fn type
    StructLit,    // decl; args with names, in the order written
    New,          // decl; args with names: every field once, those given in the order written and then the defaults
    EnumLit,      // decl, text: the variant; args: one per field
    ArrayLit,     // args
    FnRef,        // decl: a function as a value
    SizeOf,       // of
    // places
    LocalRef,     // local
    GlobalRef,    // decl
    Field,        // a.text
    ObjField,     // a.text, of the object that a refers to
    Answer,       // a: the object; text: what; table: which field answers in each class, or "-" where that is denied. Of the type of a
                  // it is only that test, and the names are ""
    Deref,        // *a
    Index,        // a[b]
    Old,          // inside a compound Assign: what the place held before
    // operations
    AddrOf,       // &a
    Len,          // a.len
    SlicePtr,     // a.ptr
    SliceOf,      // a[b..c]; b and c may be null
    Widen,        // a, converted without loss
    Known,        // a, a ?*T or ?fn that has been checked, as what it holds
    Cast,         // a as ty
    AsObject,     // a as ?Name: the object if it is one of class decl, or nullptr. a: a reference, or a rawptr that may be a ticket
    Ticket,       // a as rawptr: a number that stands for the object, and for how it was known, `const` or not; flag: pin(a)
    Unary,        // text a
    Binary,       // a text b
    Logic,        // a text b: && or ||
    Try,          // a
    Catch,        // a catch b
    Call,         // decl(args), the receiver first
    CallVirtual,  // the same, for a virtual function that children replace: the first argument's object decides
    CallValue,    // a(args): the function in a variable, a field...
    // built-in functions
    Print,        // parts
    Panic,        // parts
    Format,       // parts: the text that Print would write
    PanicStr,     // a
    Assert,       // a; text: the source line
    Alloc,        // of, a: the count; flag: `unmanaged`, so the memory is not counted
    Malloc,       // a: the number of bytes; a rawptr
    Free,         // a: a slice, or a rawptr: a ticket, the start of counted memory, or from malloc
    End,          // a: free(object)
    Unpin,        // a: the ticket
};

struct Part {                                      // of what print and panic write
    std::string text;                              // bytes to write as they are, or
    Expr* value = nullptr;                         // a value, and
    std::string spec;                              // how to write it: "", "x", "c" or ".N"
};

struct Expr {
    X kind;
    const Type* ty;
    Pos pos;
    bool lv = false, mut = false, flag = false;
    std::shared_ptr<Const> cst;
    Expr *a = nullptr, *b = nullptr, *c = nullptr;
    std::vector<Expr*> args;
    std::vector<std::string> names;
    std::vector<Part> parts;
    std::string text;
    std::vector<std::pair<Decl*, std::string>> table;
    Local* local = nullptr;
    Decl* decl = nullptr;
    const Type* of = nullptr;
};

enum class S {
    Block,        // list; flag: control can reach its end
    Let,          // local or null = a
    Assign,       // a = b; flag: compound, so b is Binary(op, Old, right)
    ExprStmt,     // a
    Return,       // how, a or null
    If,           // a, then s1, else s2 (a Block, an If or null)
    While,        // a, s1
    Loop,         // a or null, local or null, s1
    DoWhile,      // s1, a; flag: until
    ForRange,     // local or null in a..b, s1
    ForEach,      // local2, local in a, s1
    Break, Continue,
    Defer,        // s1
    Match,        // on, a, arms. An object that has ended is `nullptr` if a may be that, and traps if it is of a plain class
};

struct Stmt;

struct Arm {
    Pos pos;
    bool wild = false;
    std::vector<std::string> names;                // variants, or "ok" / "err"
    std::vector<BigInt> ints;
    std::vector<Decl*> classes;                    // null for `nullptr`
    std::vector<std::pair<Local*, std::string>> binds;   // and which field each takes (empty: an error union's content, or the object)
    Stmt* body = nullptr;
};

struct Stmt {
    S kind;
    Pos pos;
    bool flag = false;
    Expr *a = nullptr, *b = nullptr;
    Stmt *s1 = nullptr, *s2 = nullptr;
    Local *local = nullptr, *local2 = nullptr;
    std::vector<Stmt*> list;
    enum How { Value, Ok, Err, None } how = None;
    enum On { Enum, Result, Int, Class } on = Int;
    std::vector<Arm> arms;
};

struct Function {
    Decl* decl;
    std::vector<Local*> params;                    // null for `_`
    Stmt* body;
};

struct Program {
    Sources sources;
    Types types;
    std::vector<std::unique_ptr<Module>> modules;  // in the order they were loaded
    std::vector<Decl*> setup;                      // globals and extern functions, each global after the ones it uses
    std::vector<Function> functions;
    std::vector<Decl*> roots;                      // the virtual functions by number, each as its first version
    Module* entry = nullptr;

    std::deque<Expr> exprs;                        // these own the tree
    std::deque<Stmt> stmts;
    std::deque<Local> locals;
    std::deque<Node> nodes;
};

// Where the text of a module comes from.
class Loader {
public:
    virtual ~Loader() = default;
    // Find `name` for an import in the module at `from`. Sets the path messages show, and what identifies the file.
    virtual bool read(const std::string& name, const std::string& from, std::string& path, std::string& id, std::string& text) = 0;
};

// Checks the module at `path` (whose text is `text`) and everything it imports. Throws CompileError.
// need_main: the program has to have a `fn main` that can start it.
void check(Program& p, const std::string& path, const std::string& id, const std::string& text, Loader& loader,
           const StackGuard& guard, bool need_main);

// The tree as text: what `cbc.py tree` writes too, so that the two checkers can be compared.
std::string dump(const Program& p);

}  // namespace cb
