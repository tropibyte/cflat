// From C♭ source text to a syntax tree: the lexer and the parser. The model is cflat/syntax.py.
#pragma once
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base.hpp"

namespace cb {

struct Type;
struct Expr;
struct Module;
struct Node;
struct Decl;

// The text of every module, for positions and for showing the line an error is on.
struct Source {
    std::string path;                              // as error messages show it
    std::vector<std::string> lines;
};
using Sources = std::vector<Source>;
std::string base_name(const std::string& path);
std::string format_error(const CompileError& e, const Sources& sources);

struct Token {
    enum Kind { Id, Keyword, Op, Int, Float, Char, Str, CStr, WStr, End } kind;
    std::string text;                              // the name, operator or float; for strings, the bytes
    uint64_t val = 0;
    Pos pos;
};

// Decodes UTF-8, and turns every kind of line end into \n. Throws CompileError at the first invalid byte.
std::u32string decode_source(const std::string& bytes, int file);
std::vector<std::string> split_lines(const std::u32string& text);
std::vector<Token> lex(int file, const std::u32string& text);

struct Param {                                     // a parameter, a field, or a field given in a struct literal
    std::string name;
    Node* node;                                    // its type (null for a bare `self`), or the value given
    Pos pos;
};

struct Variant {
    std::string name;
    std::vector<Param> fields;
    Pos pos;
};

struct SynArm {
    Pos pos;
    std::vector<Node*> pats;
    Node* body;
};

// One type for every kind of syntax node; the comments say what each kind uses.
enum class K {
    // expressions
    Int,          // val
    Float,        // name: the text
    Str, CStr, WStr,                               // name: the bytes
    Bool,         // flag
    Zero, Null,
    Name,         // name
    Field,        // a.name
    Call,         // a(list)
    Index,        // a[b]
    SliceOf,      // a[b..c]; b and c may be null
    StructLit,    // a: the path; params
    New,          // the same, for a class
    ArrayLit,     // list
    Bin,          // a name b
    Un,           // name a
    Cast,         // a as b
    Try,          // a
    Catch,        // a catch b
    // types
    TPtr, TSlice, TOpt,                            // a
    TArray,       // [val]a
    TResult,      // a ! b
    TFn,          // fn(list) -> a; a may be null
    TName,        // names
    // statements
    Block,        // list; end
    Let,          // name: b = a; flag: var
    Return,       // a or null; flag: `return err`
    If,           // a, then b, else c
    While,        // while a b
    For,          // for [name2,] name in a[..c] b
    Loop,         // loop a as name b; a may be null, name empty
    DoWhile,      // do b while a; flag: until
    Match,        // a, arms
    Defer,        // a
    Break, Continue,
    Assign,       // a name b; end: where the operator is
    ExprStmt,     // a
    // patterns
    PWild,
    PInt,         // val, negative if flag
    POk, PErr,    // name, or empty
    PNull,
    PVariant,     // name (a class can have a `module.` before it), names; flag: it has parentheses
};

struct Node {
    K kind;
    Pos pos;
    std::string name, name2;
    uint64_t val = 0;
    bool flag = false;
    Node *a = nullptr, *b = nullptr, *c = nullptr;
    std::vector<Node*> list;
    std::vector<Param> params;
    std::vector<std::string> names;
    std::vector<SynArm> arms;
    Pos end;
};

struct TypedField {
    std::string name;
    const Type* ty;
};

struct TypedVariant {
    std::string name;
    std::vector<TypedField> fields;
};

struct Named {                                     // a class or function that a class trusts
    std::vector<std::string> path;
    Pos pos;
};

// What a class says of a field, besides its type.
struct FieldInfo {
    enum How { Plain, Const, Immutable } how = Plain;
    std::string access;                            // "public", "protected" or "private"
    Decl* owner = nullptr;                         // the class that declares it
    std::vector<Named> may;                        // who else can change it: `mutable(...)`
    std::vector<Decl*> trusted;                    // the same, found by the checker
    Node* init = nullptr;                          // the default, or null
    Expr* value = nullptr;                         // which the checker has turned into this
};

// A top-level item. The checker fills in the second half.
struct Decl {
    enum Kind { Import, Extern, Fn, Struct, Enum, Class, Global } kind;
    Pos pos;
    std::string name;
    bool pub = false;
    bool has_recv = false, has_header = false, is_const = false;
    std::string recv, header;
    std::vector<Param> params;                     // parameters, or the fields of a struct or class
    std::vector<FieldInfo> info;                   // of a class, in the order of rfields
    Named parent_name;                             // of a class; no path if it has none
    enum { NotVirtual, Virtual, Override } virt = NotVirtual;
    bool said = false;                             // the access is written at the function itself
    std::string access;                            // of a function written in a class; empty for any other
    Decl* end = nullptr;                           // a class's destructor, a function named `~`
    std::vector<Named> friends;                    // of a class
    std::vector<Decl*> trusted;                    // the same, found by the checker
    std::vector<Variant> variants;
    Node *ret = nullptr, *body = nullptr, *ty = nullptr, *init = nullptr;

    Module* mod = nullptr;
    std::vector<TypedField> rfields;               // a struct's or class's fields, or a function's parameters
    std::vector<TypedVariant> rvariants;
    bool unit_only = false;                        // an enum where no variant carries anything
    mutable int counted = -1;                      // Type::counted() of a struct or enum, once it is known
    std::map<std::string, Decl*> methods;
    std::vector<Decl*> own;                        // a class's functions in the order written, without the destructor
    Decl* parent = nullptr;
    std::vector<Decl*> line, heirs;                // the class, its parent and so on; every class with this one in its line
    std::vector<Decl*> slots;                      // its virtual functions, each as the version that its objects have
    size_t slot = 0;                               // of a virtual function: where that is,
    Decl* root = nullptr;                          // and the `virtual` one that it goes back to
    enum { NoSelf, SelfValue, SelfPointer } self_kind = NoSelf;
    const Type* rret = nullptr;
    enum { New, Busy, Done } state = New;
    const Type* rty = nullptr;                     // a global's type
    Expr *untyped = nullptr, *value = nullptr;     // a global's value; `untyped` for a constant that stays a literal

    const TypedVariant* variant(const std::string& n) const
    {
        for (auto& v : rvariants) if (v.name == n) return &v;
        return nullptr;
    }
    const TypedField* field(const std::string& n) const
    {
        for (auto& f : rfields) if (f.name == n) return &f;
        return nullptr;
    }
};

struct Module {
    std::string name, path;
    std::vector<std::unique_ptr<Decl>> items;
    std::vector<std::unique_ptr<Node>> nodes;      // owns the syntax tree
    std::map<std::string, Decl*> scope;
    std::map<std::string, Module*> imports;
};

void parse(Module& m, std::vector<Token> toks, const StackGuard& guard);
std::set<std::string> const& comparison_ops();

}  // namespace cb
