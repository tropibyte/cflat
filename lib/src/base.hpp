// Shared by every part of the library: source positions, compile errors, big integers, and a guard for the C++ stack.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace cb {

struct Pos {
    int file = -1;                 // an index into Sources, or -1 for "nowhere"
    int line = 0, col = 0;         // from 1; columns count characters, not bytes
};

struct CompileError {
    std::string msg;
    Pos pos;
    std::string note;
    bool told = false;                             // the note says in which use of a generic this is
};

// A whole number of up to 1152 bits, in two's complement. Untyped literals need it (SPEC V-3): results are limited to
// 512 bits, so even a product of two of them fits.
class BigInt {
public:
    static constexpr int LIMBS = 36;
    BigInt() { w.fill(0); }
    BigInt(int64_t v) { w.fill(v < 0 ? 0xffffffffu : 0); w[0] = uint32_t(v); w[1] = uint32_t(uint64_t(v) >> 32); }
    static BigInt of_u64(uint64_t v) { BigInt r; r.w[0] = uint32_t(v); r.w[1] = uint32_t(v >> 32); return r; }
    static BigInt pow2(int n) { return BigInt(1) << n; }

    bool neg() const { return w[LIMBS - 1] >> 31; }
    bool zero() const { for (uint32_t x : w) if (x) return false; return true; }
    int compare(const BigInt& o) const;
    bool operator==(const BigInt& o) const { return w == o.w; }
    bool operator!=(const BigInt& o) const { return w != o.w; }
    bool operator<(const BigInt& o) const { return compare(o) < 0; }
    bool operator<=(const BigInt& o) const { return compare(o) <= 0; }
    bool operator>(const BigInt& o) const { return compare(o) > 0; }
    bool operator>=(const BigInt& o) const { return compare(o) >= 0; }

    BigInt operator~() const { BigInt r; for (int i = 0; i < LIMBS; i++) r.w[i] = ~w[i]; return r; }
    BigInt operator-() const { return ~*this + BigInt(1); }
    BigInt operator+(const BigInt& o) const;
    BigInt operator-(const BigInt& o) const { return *this + -o; }
    BigInt operator*(const BigInt& o) const;
    BigInt operator/(const BigInt& o) const { BigInt r; return divide(o, r); }      // rounds toward zero
    BigInt operator%(const BigInt& o) const { BigInt r; divide(o, r); return r; }   // has the sign of the left side
    BigInt operator&(const BigInt& o) const { BigInt r; for (int i = 0; i < LIMBS; i++) r.w[i] = w[i] & o.w[i]; return r; }
    BigInt operator|(const BigInt& o) const { BigInt r; for (int i = 0; i < LIMBS; i++) r.w[i] = w[i] | o.w[i]; return r; }
    BigInt operator^(const BigInt& o) const { BigInt r; for (int i = 0; i < LIMBS; i++) r.w[i] = w[i] ^ o.w[i]; return r; }
    BigInt operator<<(int n) const;
    BigInt operator>>(int n) const;                                                // copies the sign

    BigInt abs() const { return neg() ? -*this : *this; }
    uint64_t low() const { return w[0] | uint64_t(w[1]) << 32; }
    std::string str() const;
    double to_double() const;                                                      // rounds to nearest, ties to even

private:
    std::array<uint32_t, LIMBS> w;                                                 // least significant first
    BigInt divide(const BigInt& o, BigInt& rem) const;
    int bits() const;                                                              // for a value that isn't negative
};

// ---- text ----
inline std::string to_s(const std::string& s) { return s; }
inline std::string to_s(const char* s) { return s; }
inline std::string to_s(const BigInt& v) { return v.str(); }
inline std::string to_s(char c) { return std::string(1, c); }
inline std::string to_s(int v) { return std::to_string(v); }
inline std::string to_s(long v) { return std::to_string(v); }
inline std::string to_s(long long v) { return std::to_string(v); }
inline std::string to_s(unsigned v) { return std::to_string(v); }
inline std::string to_s(unsigned long v) { return std::to_string(v); }
inline std::string to_s(unsigned long long v) { return std::to_string(v); }

template <class... A> std::string cat(const A&... a)
{
    std::string out;
    (out.append(to_s(a)), ...);
    return out;
}

void put_utf8(std::string& out, uint32_t c);
double parse_double(const std::string& text);             // whatever the locale; too big gives infinity
std::string format_double(const char* fmt, int digits, double v);   // snprintf with a `.`, and nan / inf / -inf
std::string repr_double(double v);                        // the shortest text that reads back as v, as Python writes it

// The compiler recurses as deep as the source is nested, on the stack of whoever called the library.
// This turns running out of it into an ordinary compile error.
class StackGuard {
public:
    explicit StackGuard(size_t limit) : base_(here()), limit_(limit) {}
    void check(Pos pos) const
    {
        uintptr_t now = here();
        if ((now < base_ ? base_ - now : now - base_) > limit_) too_deep(pos);
    }

private:
    static uintptr_t here()
    {
#ifdef _MSC_VER
        return uintptr_t(_AddressOfReturnAddress());
#else
        return uintptr_t(__builtin_frame_address(0));
#endif
    }
    [[noreturn]] static void too_deep(Pos pos);
    uintptr_t base_;
    size_t limit_;
};

}  // namespace cb
