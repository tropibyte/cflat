#include "syntax.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cb {

std::string base_name(const std::string& path)
{
    size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

std::string format_error(const CompileError& e, const Sources& sources)
{
    std::string out;
    if (e.pos.file >= 0) {
        const Source& src = sources[size_t(e.pos.file)];
        out = cat(src.path, ":", e.pos.line, ":", e.pos.col, ": error: ", e.msg);
        if (e.pos.line > 0 && size_t(e.pos.line) <= src.lines.size()) {
            std::string text = src.lines[size_t(e.pos.line) - 1];
            text.erase(text.find_last_not_of(" \t\r\f\v") + 1);
            std::string n = std::to_string(e.pos.line);
            out += cat("\n ", std::string(n.size() < 4 ? 4 - n.size() : 0, ' '), n, " | ", text);
            out += cat("\n      | ", std::string(size_t(e.pos.col) - 1, ' '), "^");
        }
    } else {
        out = "error: " + e.msg;
    }
    if (!e.note.empty()) out += "\n  note: " + e.note;
    return out;
}

// ============================================================================
// Lexer
// ============================================================================

namespace {

const std::set<std::string> KEYWORDS = {
    "fn", "let", "var", "const", "struct", "enum", "match", "if", "else", "while", "for", "in", "return", "break",
    "continue", "defer", "try", "catch", "err", "import", "pub", "extern", "as", "true", "false", "zero", "loop", "do",
    "foreach", "until", "nullptr"};
const char* const OPS[] = {"<<=", ">>=", "+%=", "-%=", "*%=", "+%", "-%", "*%", "..", "->", "=>", "==", "!=", "<=",
                           ">=", "&&", "||", "<<", ">>", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "+", "-", "*",
                           "/", "%", "&", "|", "^", "~", "!", "<", ">", "=", ".", ",", ":", ";", "(", ")", "{", "}",
                           "[", "]", "?"};

bool digit(char32_t c) { return c >= '0' && c <= '9'; }
bool letter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
int hex(char32_t c)
{
    return digit(c) ? int(c - '0') : c >= 'a' && c <= 'f' ? int(c - 'a' + 10) : c >= 'A' && c <= 'F' ? int(c - 'A' + 10) : -1;
}

struct Lexer {
    int file;
    const std::u32string& s;
    std::vector<Token> toks;
    size_t i = 0;
    int line = 1, col = 1;

    Lexer(int f, const std::u32string& text) : file(f), s(text) {}

    char32_t at(size_t j) const { return j < s.size() ? s[j] : U'\0'; }
    bool starts(size_t j, const char* t) const
    {
        for (; *t; t++, j++) if (j >= s.size() || s[j] != char32_t(*t)) return false;
        return true;
    }
    Pos pos() const { return Pos{file, line, col}; }
    void advance_to(size_t j)
    {
        for (; i < j; i++) {
            if (s[i] == '\n') { line++; col = 1; }
            else col++;
        }
    }
    void add(Token::Kind kind, std::string text, uint64_t val, Pos p, size_t end)
    {
        toks.push_back(Token{kind, std::move(text), val, p});
        advance_to(end);
    }

    uint32_t escape(size_t& j, Pos p)
    {
        if (j + 1 >= s.size()) throw CompileError{"unfinished escape sequence", p, ""};
        char32_t c = s[j + 1];
        if (c == 'x') {
            int a = hex(at(j + 2)), b = hex(at(j + 3));
            if (a < 0 || b < 0) throw CompileError{"\\x needs two hex digits", p, ""};
            j += 4;
            return uint32_t(a * 16 + b);
        }
        j += 2;
        switch (c) {
        case 'n': return 10;
        case 't': return 9;
        case 'r': return 13;
        case '0': return 0;
        case '\\': case '\'': case '"': return uint32_t(c);
        }
        std::string shown;
        put_utf8(shown, c);
        throw CompileError{"unknown escape sequence \\" + shown, p, ""};
    }

    std::string string_body(size_t& j, Pos p)
    {
        std::string data;
        for (;;) {
            if (j >= s.size() || s[j] == '\n') throw CompileError{"unterminated string literal", p, ""};
            if (s[j] == '"') { j++; return data; }
            if (s[j] == '\\') data += char(escape(j, p));
            else put_utf8(data, s[j++]);
        }
    }

    void number(Pos p)
    {
        size_t j = i;
        bool too_big = false, is_float = false;
        uint64_t v = 0;
        auto add_digit = [&](unsigned base, unsigned d) {
            if (v > (UINT64_MAX - d) / base) too_big = true;
            v = v * base + d;
        };
        if (starts(i, "0x") || starts(i, "0X") || starts(i, "0b") || starts(i, "0B")) {
            unsigned base = (s[i + 1] | 32) == 'x' ? 16 : 2;
            bool any = false;
            for (j = i + 2; j < s.size(); j++) {
                int d = hex(s[j]);
                if (s[j] == '_') continue;
                if (d < 0 || unsigned(d) >= base) break;
                any = true;
                add_digit(base, unsigned(d));
            }
            if (!any) throw CompileError{"number literal has no digits", p, ""};
        } else {
            auto digits = [&] { while (digit(at(j)) || at(j) == '_') j++; };
            digits();
            size_t int_end = j;
            if (at(j) == '.' && digit(at(j + 1))) {
                is_float = true;
                j++;
                digits();
            }
            if (at(j) == 'e' || at(j) == 'E') {
                size_t k = j + 1;
                if (at(k) == '+' || at(k) == '-') k++;
                if (digit(at(k))) {
                    is_float = true;
                    for (j = k; digit(at(j));) j++;
                }
            }
            if (!is_float)
                for (size_t k = i; k < int_end; k++) if (s[k] != '_') add_digit(10, unsigned(s[k] - '0'));
        }
        if (letter(at(j)))
            throw CompileError{"number literals take no suffix; use `as` for a type, e.g. `5 as u8`", p, ""};
        if (too_big && !is_float) throw CompileError{"integer literal is larger than any C♭ integer type", p, ""};
        std::string text;
        if (is_float) for (size_t k = i; k < j; k++) if (s[k] != '_') text += char(s[k]);
        add(is_float ? Token::Float : Token::Int, text, v, p, j);
    }

    std::vector<Token> run()
    {
        while (i < s.size()) {
            char32_t c = s[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { advance_to(i + 1); continue; }
            if (starts(i, "//")) {
                size_t j = s.find(U'\n', i);
                advance_to(j == std::u32string::npos ? s.size() : j);
                continue;
            }
            Pos p = pos();
            if (starts(i, "/*")) {
                size_t j = s.find(U"*/", i + 2);
                if (j == std::u32string::npos) throw CompileError{"unterminated /* comment", p, ""};
                advance_to(j + 2);
                continue;
            }
            if ((c == 'c' || c == 'w') && at(i + 1) == '"') {
                size_t j = i + 2;
                std::string data = string_body(j, p);
                add(c == 'c' ? Token::CStr : Token::WStr, data, 0, p, j);
                continue;
            }
            if (letter(c)) {
                size_t j = i;
                std::string w;
                while (letter(at(j)) || digit(at(j))) w += char(s[j++]);
                bool kw = KEYWORDS.count(w) != 0;
                add(kw ? Token::Keyword : Token::Id, w, 0, p, j);
                continue;
            }
            if (digit(c)) { number(p); continue; }
            if (c == '\'') {
                size_t j = i + 1;
                uint32_t v;
                if (j < s.size() && s[j] == '\\') v = escape(j, p);
                else if (j < s.size() && s[j] != '\'' && s[j] != '\n') v = uint32_t(s[j++]);
                else throw CompileError{"empty character literal", p, ""};
                if (at(j) != '\'') throw CompileError{"unterminated character literal", p, ""};
                add(Token::Char, "", v, p, j + 1);
                continue;
            }
            if (c == '"') {
                size_t j = i + 1;
                std::string data = string_body(j, p);
                add(Token::Str, data, 0, p, j);
                continue;
            }
            const char* found = nullptr;
            for (const char* op : OPS) if (starts(i, op)) { found = op; break; }
            if (!found) {
                std::string shown;
                if ((c > 0x20 && c < 0x7F) || (c > 0xA0 && c != 0xFEFF)) {
                    put_utf8(shown, c);
                } else {
                    char b[16];
                    std::snprintf(b, sizeof b, "U+%04X", unsigned(c));
                    shown = b;
                }
                throw CompileError{cat("unexpected character `", shown, "`"), p,
                                   c > 0x7F ? "names use the letters A-Z and a-z, digits and `_`" : ""};
            }
            add(Token::Op, found, 0, p, i + std::strlen(found));
        }
        toks.push_back(Token{Token::End, "", 0, pos()});
        return std::move(toks);
    }
};

}  // namespace

std::u32string decode_source(const std::string& bytes, int file)
{
    std::u32string out;
    size_t i = bytes.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    int line = 1;
    while (i < bytes.size()) {
        auto b = [&](size_t k) { return k < bytes.size() ? uint32_t(uint8_t(bytes[k])) : 0u; };
        uint32_t c = b(i), n = 1;
        bool bad = false;
        if (c >= 0x80) {
            uint32_t lo = 0x80, hi = 0xBF;                     // limits for the second byte
            if (c >= 0xC2 && c <= 0xDF) { n = 2; c &= 0x1F; }
            else if (c >= 0xE0 && c <= 0xEF) { n = 3; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; c &= 0x0F; }
            else if (c >= 0xF0 && c <= 0xF4) { n = 4; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; c &= 0x07; }
            else bad = true;
            for (uint32_t k = 1; k < n && !bad; k++) {
                uint32_t x = b(i + k);
                if (x < lo || x > hi) bad = true;
                c = c << 6 | (x & 0x3F);
                lo = 0x80, hi = 0xBF;
            }
        }
        if (bad) {
            char h[8];
            std::snprintf(h, sizeof h, "%02x", unsigned(uint8_t(bytes[i])));
            throw CompileError{cat("this file isn't valid UTF-8 (byte 0x", h, ")"), Pos{file, line, 1},
                               "save it as UTF-8 and try again"};
        }
        i += n;
        if (c == '\r') {
            if (b(i) == '\n') i++;
            c = '\n';
        }
        if (c == '\n') line++;
        out += char32_t(c);
    }
    return out;
}

std::vector<std::string> split_lines(const std::u32string& text)
{
    std::vector<std::string> lines(1);
    for (char32_t c : text) {
        if (c == '\n') lines.emplace_back();
        else put_utf8(lines.back(), c);
    }
    return lines;
}

std::vector<Token> lex(int file, const std::u32string& text) { return Lexer(file, text).run(); }

// ============================================================================
// Parser
// ============================================================================

std::set<std::string> const& comparison_ops()
{
    static const std::set<std::string> ops = {"==", "!=", "<", "<=", ">", ">="};
    return ops;
}

namespace {

const std::set<std::string> ASSIGN_OPS = {"=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};

int level(const Token& t)          // how tightly an operator binds; -1 if it isn't binary
{
    if (t.kind != Token::Op) return -1;
    static const std::map<std::string, int> levels = {
        {"||", 0}, {"&&", 1}, {"==", 2}, {"!=", 2}, {"<", 2}, {"<=", 2}, {">", 2}, {">=", 2}, {"|", 3}, {"^", 4},
        {"&", 5}, {"<<", 6}, {">>", 6}, {"+", 7}, {"-", 7}, {"+%", 7}, {"-%", 7}, {"*", 8}, {"/", 8}, {"%", 8}, {"*%", 8}};
    auto it = levels.find(t.text);
    return it == levels.end() ? -1 : it->second;
}

std::string describe(const Token& t)
{
    switch (t.kind) {
    case Token::End: return "end of file";
    case Token::Str: case Token::CStr: case Token::WStr: return "a string literal";
    case Token::Char: return "a character literal";
    case Token::Int: return cat("`", t.val, "`");
    default: return cat("`", t.text, "`");
    }
}

bool is_path(const Node* e) { return e->kind == K::Name || (e->kind == K::Field && is_path(e->a)); }

struct Parser {
    Module& m;
    std::vector<Token> toks;
    const StackGuard& guard;
    size_t i = 0;
    bool no_struct = false, no_as = false;

    Parser(Module& mod, std::vector<Token> t, const StackGuard& g) : m(mod), toks(std::move(t)), guard(g) {}

    [[noreturn]] void fail(std::string msg, Pos p, std::string note = "")
    {
        throw CompileError{std::move(msg), p, std::move(note)};
    }
    Node* node(K kind, Pos p)
    {
        m.nodes.push_back(std::make_unique<Node>());
        Node* n = m.nodes.back().get();
        n->kind = kind;
        n->pos = p;
        return n;
    }
    Node* node(K kind, Pos p, Node* a, Node* b = nullptr, Node* c = nullptr)
    {
        Node* n = node(kind, p);
        n->a = a;
        n->b = b;
        n->c = c;
        return n;
    }

    const Token& peek(size_t k = 0) const { return toks[std::min(i + k, toks.size() - 1)]; }
    Token next() { Token t = toks[i]; if (t.kind != Token::End) i++; return t; }
    bool at(const char* v) const
    {
        return (toks[i].kind == Token::Op || toks[i].kind == Token::Keyword) && toks[i].text == v;
    }
    bool accept(const char* v) { if (!at(v)) return false; i++; return true; }
    void expect(const char* v, const char* note = "")
    {
        if (!accept(v)) fail(cat("expected `", v, "`, found ", describe(peek())), peek().pos, note);
    }
    std::string ident(const char* what = "a name")
    {
        if (peek().kind != Token::Id) fail(cat("expected ", what, ", found ", describe(peek())), peek().pos);
        return next().text;
    }
    Pos pos() const { return peek().pos; }
    template <class F> void comma_list(const char* close, F item)
    {
        while (!accept(close)) {
            item();
            if (!accept(",")) { expect(close); break; }
        }
    }
    bool adjacent_twice(const char* op) const
    {
        const Token &a = peek(), &b = peek(1);
        return a.kind == Token::Op && a.text == op && b.kind == Token::Op && b.text == op && a.pos.line == b.pos.line
            && b.pos.col == a.pos.col + 1;
    }
    void no_increments()
    {
        if (adjacent_twice("+") || adjacent_twice("-")) fail("C♭ has no ++ or --; write `x += 1`", pos());
    }

    // ---- items ----
    void module()
    {
        while (peek().kind != Token::End) {
            if (word("class", at("pub") ? 1 : 0)) class_decl();
            else item();
        }
    }

    // Is this `w` with a name after it? `class`, `new` and others are words only there, and names elsewhere.
    bool word(const char* w, size_t k = 0) const
    {
        return peek(k).kind == Token::Id && peek(k).text == w && peek(k + 1).kind == Token::Id;
    }

    bool colon_next() const { return peek(1).kind == Token::Op && peek(1).text == ":"; }

    // What comes after `friend`, or in `mutable(...)`: classes and functions.
    void names(const char* what, const char* close, std::vector<Named>& out)
    {
        for (;;) {
            const Token& t = peek();
            if ((t.kind == Token::Id || t.kind == Token::Keyword) && (t.text == "class" || t.text == "struct" || t.text == "fn")
                && peek(1).kind == Token::Id)
                fail(cat("`", what, "` takes just a name, without `", t.text, "`"), t.pos);
            Named n{{}, t.pos};
            n.path.push_back(ident("the name of a class or function"));
            while (accept(".")) n.path.push_back(ident());
            out.push_back(std::move(n));
            if (accept(",")) continue;
            expect(close);
            return;
        }
    }

    // A class, and its functions as items of their own, like the methods of a struct.
    void class_decl()
    {
        Pos p = pos();
        bool pub = accept("pub");
        next();
        std::string name = ident("a class name");
        Named parent;
        if (accept(":")) {
            parent.pos = pos();
            if (peek().kind == Token::Id && (peek().text == "public" || peek().text == "protected" || peek().text == "private")
                && peek(1).kind == Token::Id)
                fail("C♭ has one kind of parent, so it takes just a name", pos());
            parent.path.push_back(ident("the name of a class"));
            while (accept(".")) parent.path.push_back(ident());
            if (at(",")) fail("a class has one parent", pos(), "more can follow `like`, which isn't built yet (DESIGN.md section 21)");
        }
        if (peek().kind == Token::Id && peek().text == "like") fail("`like` isn't built yet", pos(), "DESIGN.md section 21 has the plan");
        expect("{");
        Decl* d = decl(Decl::Class, p, pub);
        d->name = name;
        d->parent_name = std::move(parent);
        auto function = [&](const std::string& fname, Pos mpos, const std::string& access) {
            Decl* f = decl(Decl::Fn, mpos, true);
            f->has_recv = true;
            f->recv = name;
            f->name = fname;
            f->access = access;
            return f;
        };
        std::string access = "private";
        while (!accept("}")) {
            Pos mpos = pos();
            std::string mine;
            FieldInfo::How how = FieldInfo::Plain;
            std::vector<Named> may;
            std::string virt;
            if (peek().kind == Token::End) fail("this class is never closed", p);
            if (peek().kind == Token::Id && peek().text == "friend" && !colon_next()) {
                next();
                names("friend", ";", d->friends);
                continue;
            }
            while (peek().kind == Token::Id || peek().kind == Token::Keyword) {      // `public`, and `const` or the like, in any order
                const std::string& w = peek().text;
                if ((w == "public" || w == "protected" || w == "private") && mine.empty()) {
                    mine = next().text;
                    if (how == FieldInfo::Plain && at(":")) break;
                } else if ((w == "virtual" || w == "override") && virt.empty() && !colon_next()) {
                    virt = next().text;
                } else if (how != FieldInfo::Plain) {
                    break;
                } else if (accept("const")) {
                    how = FieldInfo::Const;
                } else if (w == "immutable" && peek(1).kind == Token::Id) {
                    next();
                    how = FieldInfo::Immutable;
                } else if (w == "mutable" && !colon_next()) {
                    next();
                    expect("(", "a plain field can always change; `mutable(Name) x: T` says who else may change one that others can only read");
                    how = FieldInfo::Immutable;
                    names("mutable", ")", may);
                } else {
                    break;
                }
            }
            if (!mine.empty() && how == FieldInfo::Plain && virt.empty() && accept(":")) { access = mine; continue; }
            bool said = !mine.empty();
            if (!said) mine = access;
            if (!virt.empty() && at("~")) fail("a destructor is always virtual, so it needs no word for it", mpos);
            if (!virt.empty() && (how != FieldInfo::Plain || !at("fn"))) fail(cat("`", virt, "` is for functions"), mpos);
            if (peek().kind == Token::Id && peek().text == "property" && !colon_next())
                fail("`property` isn't built yet", pos(), "DESIGN.md section 21 has the plan");
            if (how == FieldInfo::Plain && accept("fn")) {
                Decl* f = function(ident("a function name"), mpos, mine);
                params(f);
                f->said = said;
                f->virt = virt.empty() ? Decl::NotVirtual : virt == "virtual" ? Decl::Virtual : Decl::Override;
                if (accept("->")) f->ret = type();
                if (at("=") || (at(";") && f->virt != Decl::Virtual))
                    fail("only a `virtual` function can be without a body, and it ends with `;`", pos());
                if (!accept(";")) f->body = block();
                continue;
            }
            if (how == FieldInfo::Plain && accept("~")) {
                if (ident("the name of the class") != name) fail(cat("a destructor has the name of its class: `~", name, "()`"), mpos);
                if (d->end) fail(cat("class `", name, "` has two destructors"), mpos);
                expect("(");
                expect(")");
                d->end = function("~", mpos, "private");
                d->end->params.push_back(Param{"self", nullptr, mpos});
                d->end->body = block();
                continue;
            }
            Pos fpos = pos();
            std::string fname = ident("a field, a function or `}`");
            expect(":");
            Node* t = type();
            d->params.push_back(Param{fname, t, fpos});
            FieldInfo info;
            info.how = how;
            info.access = mine;
            info.may = std::move(may);
            if (accept("=")) info.init = expr();
            d->info.push_back(std::move(info));
            if (!accept(",") && !accept(";") && !at("}")) expect(",");
        }
    }

    Decl* decl(Decl::Kind kind, Pos p, bool pub)
    {
        m.items.push_back(std::make_unique<Decl>());
        Decl* d = m.items.back().get();
        d->kind = kind;
        d->pos = p;
        d->pub = pub;
        return d;
    }

    void item()
    {
        Pos p = pos();
        if (accept("import")) {
            Decl* d = decl(Decl::Import, p, false);
            d->name = ident("a module name");
            expect(";");
            return;
        }
        bool pub = accept("pub");
        if (accept("extern")) {
            Decl* d = decl(Decl::Extern, p, pub);
            if (peek().kind == Token::Str) { d->has_header = true; d->header = next().text; }
            expect("fn");
            d->name = ident("a function name");
            params(d);
            if (accept("->")) d->ret = type();
            expect(";");
            return;
        }
        if (accept("fn")) {
            Decl* d = decl(Decl::Fn, p, pub);
            d->name = ident("a function name");
            if (accept(".")) {
                d->has_recv = true;
                d->recv = d->name;
                d->name = ident("a method name");
            }
            params(d);
            if (accept("->")) d->ret = type();
            d->body = block();
            return;
        }
        if (accept("struct")) {
            Decl* d = decl(Decl::Struct, p, pub);
            d->name = ident("a struct name");
            expect("{");
            comma_list("}", [&] { d->params.push_back(field()); });
            return;
        }
        if (accept("enum")) {
            Decl* d = decl(Decl::Enum, p, pub);
            d->name = ident("an enum name");
            expect("{");
            comma_list("}", [&] {
                Variant v;
                v.pos = pos();
                v.name = ident("a variant name");
                if (accept("(")) comma_list(")", [&] { v.fields.push_back(field()); });
                d->variants.push_back(std::move(v));
            });
            if (d->variants.empty()) fail(cat("enum `", d->name, "` needs at least one variant"), p);
            return;
        }
        if (at("const") || at("var")) {
            Decl* d = decl(Decl::Global, p, pub);
            d->is_const = next().text == "const";
            d->name = ident();
            if (accept(":")) d->ty = type();
            expect("=", "globals always have an initial value");
            d->init = expr();
            expect(";");
            return;
        }
        fail(cat("expected a top-level item (fn, struct, enum, const, var, import, extern), found ", describe(peek())), pos());
    }

    Param field()
    {
        Pos p = pos();
        std::string name = ident("a field name");
        expect(":");
        return Param{name, type(), p};
    }

    void params(Decl* d)
    {
        expect("(");
        comma_list(")", [&] {
            Pos p = pos();
            std::string name = ident("a parameter name");
            if (name == "self" && !at(":")) {
                d->params.push_back(Param{name, nullptr, p});
                return;
            }
            expect(":");
            Node* t = type();
            d->params.push_back(Param{name, t, p});
        });
    }

    // ---- types ----
    Node* type()
    {
        Pos p = pos();
        if (accept("!")) {
            Node* v = node(K::TName, p);
            v->names = {"void"};
            Node* e = base_type();
            return node(K::TResult, p, v, e);
        }
        Node* t = base_type();
        if (!accept("!")) return t;
        Node* e = base_type();
        return node(K::TResult, p, t, e);
    }

    Node* base_type()
    {
        Pos p = pos();
        guard.check(p);
        if (accept("*")) return node(K::TPtr, p, base_type());
        if (accept("?")) return node(K::TOpt, p, base_type());
        if (accept("[")) {
            if (accept("]")) return node(K::TSlice, p, base_type());
            Token t = next();
            if (t.kind != Token::Int) fail("array length must be an integer literal", t.pos);
            expect("]");
            Node* n = node(K::TArray, p, base_type());
            n->val = t.val;
            return n;
        }
        if (accept("fn")) {
            expect("(");
            Node* f = node(K::TFn, p);
            comma_list(")", [&] { Node* t = type(); f->list.push_back(t); });
            if (accept("->")) f->a = type();
            return f;
        }
        Node* n = node(K::TName, p);
        n->names.push_back(ident("a type"));
        while (at(".") && peek(1).kind == Token::Id) {
            next();
            n->names.push_back(ident());
        }
        return n;
    }

    // ---- statements ----
    Node* block()
    {
        Pos p = pos();
        expect("{");
        Node* b = node(K::Block, p);
        while (!at("}")) {
            if (peek().kind == Token::End) fail("this `{` is never closed", p);
            b->list.push_back(stmt());
        }
        b->end = next().pos;
        return b;
    }

    void c_habits()                // constructs from C that deserve a better answer than "unexpected token"
    {
        const Token &t = peek(), &n = peek(1);
        if (t.kind != Token::Id) return;
        static const std::map<std::string, const char*> hints = {
            {"switch", "C♭ has no `switch`; use `match` (no fallthrough, and missing cases are compile errors)"},
            {"goto", "C♭ has no `goto`; use `defer` for cleanup and `break`/`return` to leave early"},
            {"typedef", "C♭ has no typedef; name a `struct` or `enum` and use that name directly"}};
        auto h = hints.find(t.text);
        if (h != hints.end() && (n.kind == Token::Id || n.kind == Token::Keyword
                                 || (n.kind == Token::Op && (n.text == "(" || n.text == "{"))))
            fail(cat("`", t.text, "` isn't part of C♭"), t.pos, h->second);
        static const std::set<std::string> c_types = {"int", "char", "void", "long", "double", "float"};
        if ((n.kind == Token::Id && t.text != "new") || (n.kind == Token::Op && n.text == "*" && peek(2).kind == Token::Id && c_types.count(t.text)))
            fail("this looks like a C declaration", t.pos,
                 "C♭ declares variables as `let name: type = value;` (or `var` to allow changes)");
    }

    Node* stmt()
    {
        Pos p = pos();
        guard.check(p);
        c_habits();
        if (accept("let") || accept("const")) return let(p, false);
        if (accept("var")) return let(p, true);
        if (accept("return")) {
            Node* r = node(K::Return, p);
            r->flag = accept("err");
            if (!at(";")) r->a = expr();
            else if (r->flag) fail("`return err` needs an error value", pos());
            expect(";");
            return r;
        }
        if (at("if")) return if_stmt();
        if (accept("while")) {
            Node* c = expr(true);
            return node(K::While, p, c, block());
        }
        if (accept("for")) return for_stmt(p);
        if (accept("loop")) {
            Node* l = node(K::Loop, p);
            if (!at("{")) {
                l->a = expr(true, true);           // `as` names the counter here, so a cast in the count needs parentheses
                if (accept("as")) l->name = ident("a counter name");
            }
            l->b = block();
            return l;
        }
        if (accept("do")) {
            Node* d = node(K::DoWhile, p);
            d->b = block();
            d->flag = accept("until");
            if (!d->flag) expect("while", "a `do` block ends with `while condition;` or `until condition;`");
            d->a = expr();
            expect(";");
            return d;
        }
        if (at("foreach"))
            fail("`foreach` is reserved, but its form isn't decided yet", p, "for now write `for x in xs { ... }`");
        if (accept("match")) return match_stmt(p);
        if (accept("defer")) {
            Node* body = stmt();
            if (body->kind != K::Block && body->kind != K::ExprStmt && body->kind != K::Assign) {
                Node* b = node(K::Block, body->pos);
                b->list = {body};
                b->end = body->pos;
                body = b;
            }
            return node(K::Defer, p, body);
        }
        if (at("break") || at("continue")) {
            K k = next().text == "break" ? K::Break : K::Continue;
            expect(";");
            return node(k, p);
        }
        if (at("{")) return block();
        Node* e = expr();
        if (peek().kind == Token::Op && ASSIGN_OPS.count(peek().text)) {
            Token t = next();
            Node* rhs = expr();
            expect(";");
            Node* a = node(K::Assign, p, e, rhs);
            a->name = t.text;
            a->end = t.pos;
            return a;
        }
        expect(";");
        return node(K::ExprStmt, p, e);
    }

    Node* let(Pos p, bool mut)
    {
        Node* l = node(K::Let, p);
        l->flag = mut;
        l->name = ident("a variable name");
        if (accept(":")) l->b = type();
        if (!at("="))
            fail(cat("`", l->name, "` needs an initial value"), pos(),
                 "C♭ has no uninitialized variables: write `= zero` for all-zero bits, or give a value");
        next();
        l->a = expr();
        expect(";");
        return l;
    }

    Node* if_stmt()
    {
        Node *first = nullptr, *last = nullptr;            // a loop, so that a long else-if chain needs no C++ stack here
        for (;;) {
            Pos p = pos();
            expect("if");
            Node* c = expr(true);
            Node* s = node(K::If, p, c, block());
            if (last) last->c = s;
            else first = s;
            last = s;
            if (!accept("else")) return first;
            if (!at("if")) {
                s->c = block();
                return first;
            }
        }
    }

    Node* for_stmt(Pos p)
    {
        Node* f = node(K::For, p);
        f->name = ident("a loop variable");
        if (accept(",")) {
            f->name2 = f->name;
            f->name = ident("a loop variable");
        }
        expect("in");
        f->a = expr(true);
        if (accept("..")) f->c = expr(true);
        f->b = block();
        if (f->c && !f->name2.empty()) fail("a range loop has one variable: `for i in lo..hi`", p);
        return f;
    }

    Node* match_stmt(Pos p)
    {
        Node* s = node(K::Match, p);
        s->a = expr(true);
        expect("{");
        while (!accept("}")) {
            SynArm arm;
            arm.pos = pos();
            arm.pats.push_back(pattern());
            while (accept("|")) arm.pats.push_back(pattern());
            expect("=>");
            arm.body = at("{") ? block() : stmt();
            accept(",");
            s->arms.push_back(std::move(arm));
        }
        return s;
    }

    Node* pattern()
    {
        Pos p = pos();
        if (peek().kind == Token::Id && peek().text == "_") {
            next();
            return node(K::PWild, p);
        }
        if (peek().kind == Token::Int || peek().kind == Token::Char || at("-")) {
            Node* n = node(K::PInt, p);
            n->flag = accept("-");
            Token t = next();
            if (t.kind != Token::Int && t.kind != Token::Char) fail("expected an integer pattern", t.pos);
            n->val = t.val;
            return n;
        }
        if (accept("err")) return one_bind(node(K::PErr, p));
        if (accept("nullptr")) return node(K::PNull, p);
        std::string name = ident("a pattern");
        if (name == "ok") return one_bind(node(K::POk, p));
        while (accept(".")) name += "." + ident();
        Node* n = node(K::PVariant, p);
        n->name = name;
        n->flag = accept("(");
        if (n->flag) comma_list(")", [&] { n->names.push_back(ident("a binding name")); });
        return n;
    }

    Node* one_bind(Node* n)
    {
        if (accept("(")) {
            n->name = ident("a binding name");
            expect(")");
        }
        return n;
    }

    // ---- expressions ----
    Node* expr(bool ns = false, bool na = false)
    {
        guard.check(pos());
        bool s0 = no_struct, a0 = no_as;
        no_struct = ns;
        no_as = na;
        Node* e = binary(0);
        while (at("catch")) {
            Pos p = next().pos;
            Node* fb = binary(0);
            e = node(K::Catch, p, e, fb);
        }
        no_struct = s0;
        no_as = a0;
        return e;
    }

    Node* binary(int min)
    {
        Node* left = cast_expr();
        bool compared = false;
        for (;;) {
            int l = level(peek());
            if (l < min) return left;
            Token t = next();
            if (l == 2 && compared) fail("comparisons don't chain in C♭; write `a < b && b < c`", t.pos);
            compared = l == 2;
            Node* right = binary(l + 1);
            left = node(K::Bin, t.pos, left, right);
            left->name = t.text;
        }
    }

    Node* cast_expr()
    {
        Node* e = unary();
        while (at("as") && !no_as) {
            Pos p = next().pos;
            Node* t = base_type();
            e = node(K::Cast, p, e, t);
        }
        return e;
    }

    Node* unary()
    {
        guard.check(pos());
        no_increments();
        Pos p = pos();
        if (at("-") || at("!") || at("~") || at("&") || at("*")) {
            std::string op = next().text;
            Node* n = node(K::Un, p, unary());
            n->name = op;
            return n;
        }
        if (accept("try")) return node(K::Try, p, unary());
        return postfix();
    }

    Node* postfix()
    {
        Node* e = primary();
        for (;;) {
            if (peek().kind != Token::Op) return e;
            Pos p = pos();
            if (accept("(")) {
                bool typed = e->kind == K::Name && (e->name == "alloc" || e->name == "sizeof");
                Node* c = node(K::Call, p, e);
                comma_list(")", [&] {
                    Node* a = typed && c->list.empty() ? type() : expr();
                    c->list.push_back(a);
                });
                e = c;
            } else if (accept("[")) {
                Node* lo = at("..") ? nullptr : expr();
                if (accept("..")) {
                    Node* hi = at("]") ? nullptr : expr();
                    expect("]");
                    e = node(K::SliceOf, p, e, lo, hi);
                } else {
                    expect("]");
                    e = node(K::Index, p, e, lo);
                }
            } else if (accept(".")) {
                Node* f = node(K::Field, pos(), e);
                f->name = ident("a field or method name");
                e = f;
            } else if (at("?")) {
                fail("C♭ has no `?:` operator; use if/else, or `catch` to unwrap an error union", p);
            } else if (at("->")) {
                fail("C♭ has no `->`; `.` reaches through pointers by itself", p);
            } else if (at("{") && !no_struct && is_path(e)) {
                e = literal(K::StructLit, e->pos, e);
            } else {
                no_increments();
                return e;
            }
        }
    }

    Node* literal(K kind, Pos p, Node* path)
    {
        Node* s = node(kind, p, path);
        expect("{");
        comma_list("}", [&] {
            Pos fp = pos();
            std::string name = ident("a field name");
            expect(":");
            Node* v = expr();
            s->params.push_back(Param{name, v, fp});
        });
        return s;
    }

    Node* primary()
    {
        Token t = next();
        Pos p = t.pos;
        Node* n;
        if (t.kind == Token::Id && t.text == "new" && peek().kind == Token::Id) {
            Node* path = node(K::Name, pos());
            path->name = ident();
            while (accept(".")) {
                path = node(K::Field, pos(), path);
                path->name = ident();
            }
            return literal(K::New, p, path);
        }
        switch (t.kind) {
        case Token::Int: case Token::Char:
            n = node(K::Int, p);
            n->val = t.val;
            return n;
        case Token::Float: case Token::Str: case Token::CStr: case Token::WStr: case Token::Id:
            n = node(t.kind == Token::Float ? K::Float : t.kind == Token::Str ? K::Str : t.kind == Token::CStr ? K::CStr
                     : t.kind == Token::WStr ? K::WStr : K::Name, p);
            n->name = t.text;
            return n;
        case Token::Keyword:
            if (t.text == "true" || t.text == "false") {
                n = node(K::Bool, p);
                n->flag = t.text == "true";
                return n;
            }
            if (t.text == "zero") return node(K::Zero, p);
            if (t.text == "nullptr") return node(K::Null, p);
            break;
        case Token::Op:
            if (t.text == "(") {
                Node* e = expr();
                expect(")");
                return e;
            }
            if (t.text == "[") {
                n = node(K::ArrayLit, p);
                comma_list("]", [&] { Node* e = expr(); n->list.push_back(e); });
                return n;
            }
            break;
        case Token::End: break;
        }
        fail(cat("expected an expression, found ", describe(t)), p);
    }
};

}  // namespace

void parse(Module& m, std::vector<Token> toks, const StackGuard& guard) { Parser(m, std::move(toks), guard).module(); }

}  // namespace cb
