#include "base.hpp"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cb {

int BigInt::compare(const BigInt& o) const
{
    if (neg() != o.neg()) return neg() ? -1 : 1;
    for (int i = LIMBS - 1; i >= 0; i--)
        if (w[i] != o.w[i]) return w[i] < o.w[i] ? -1 : 1;
    return 0;
}

BigInt BigInt::operator+(const BigInt& o) const
{
    BigInt r;
    uint64_t carry = 0;
    for (int i = 0; i < LIMBS; i++) {
        carry += uint64_t(w[i]) + o.w[i];
        r.w[i] = uint32_t(carry);
        carry >>= 32;
    }
    return r;
}

BigInt BigInt::operator*(const BigInt& o) const
{
    BigInt r;
    for (int i = 0; i < LIMBS; i++) {
        if (!w[i]) continue;
        uint64_t carry = 0;
        for (int j = 0; i + j < LIMBS; j++) {
            carry += uint64_t(w[i]) * o.w[j] + r.w[i + j];
            r.w[i + j] = uint32_t(carry);
            carry >>= 32;
        }
    }
    return r;
}

BigInt BigInt::operator<<(int n) const
{
    BigInt r;
    int limbs = n / 32, b = n % 32;
    for (int i = LIMBS - 1; i >= limbs; i--) {
        r.w[i] = w[i - limbs] << b;
        if (b && i > limbs) r.w[i] |= w[i - limbs - 1] >> (32 - b);
    }
    return r;
}

BigInt BigInt::operator>>(int n) const
{
    BigInt r;
    int limbs = n / 32, b = n % 32;
    uint32_t fill = neg() ? 0xffffffffu : 0;
    auto at = [&](int i) { return i < LIMBS ? w[i] : fill; };
    for (int i = 0; i < LIMBS; i++)
        r.w[i] = b ? at(i + limbs) >> b | at(i + limbs + 1) << (32 - b) : at(i + limbs);
    return r;
}

int BigInt::bits() const
{
    for (int i = LIMBS - 1; i >= 0; i--)
        for (int b = 31; w[i] && b >= 0; b--)
            if (w[i] >> b & 1) return i * 32 + b + 1;
    return 0;
}

BigInt BigInt::divide(const BigInt& o, BigInt& rem) const
{
    BigInt n = abs(), d = o.abs(), q, r;
    for (int i = n.bits() - 1; i >= 0; i--) {
        r = r << 1;
        r.w[0] |= n.w[i / 32] >> (i % 32) & 1;
        if (r >= d) {
            r = r - d;
            q.w[i / 32] |= 1u << (i % 32);
        }
    }
    rem = neg() ? -r : r;
    return neg() == o.neg() ? q : -q;
}

std::string BigInt::str() const
{
    BigInt n = abs();
    std::string out;
    do {
        uint64_t r = 0;
        for (int i = LIMBS - 1; i >= 0; i--) {
            r = r << 32 | n.w[i];
            n.w[i] = uint32_t(r / 10);
            r %= 10;
        }
        out += char('0' + r);
    } while (!n.zero());
    if (neg()) out += '-';
    std::reverse(out.begin(), out.end());
    return out;
}

double BigInt::to_double() const
{
    BigInt n = abs();
    int len = n.bits();
    double d;
    if (len <= 64) {
        d = double(n.low());
    } else {
        BigInt top = n >> (len - 64);
        uint64_t m = top.low();
        if ((top << (len - 64)) != n) m |= 1;        // something was cut off: keep it from looking like a tie
        d = std::ldexp(double(m), len - 64);
    }
    return neg() ? -d : d;
}

void put_utf8(std::string& out, uint32_t c)
{
    if (c < 0x80) {
        out += char(c);
    } else if (c < 0x800) {
        out += char(0xC0 | c >> 6);
        out += char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += char(0xE0 | c >> 12);
        out += char(0x80 | (c >> 6 & 0x3F));
        out += char(0x80 | (c & 0x3F));
    } else {
        out += char(0xF0 | c >> 18);
        out += char(0x80 | (c >> 12 & 0x3F));
        out += char(0x80 | (c >> 6 & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
}

double parse_double(const std::string& text)
{
    std::string s = text;
    const char* point = std::localeconv()->decimal_point;      // strtod wants the one of the host's locale
    size_t at = s.find('.');
    if (at != std::string::npos && std::strcmp(point, ".") != 0) s.replace(at, 1, point);
    return std::strtod(s.c_str(), nullptr);
}

std::string format_double(const char* fmt, int digits, double v)
{
    if (v != v) return "nan";
    if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
    int n = std::snprintf(nullptr, 0, fmt, digits, v);
    std::string s(size_t(n) + 1, '\0');
    std::snprintf(&s[0], s.size(), fmt, digits, v);
    s.resize(size_t(n));
    const char* point = std::localeconv()->decimal_point;      // the host may have changed the locale
    if (std::strcmp(point, ".") != 0) {
        size_t at = s.find(point);
        if (at != std::string::npos) s.replace(at, std::strlen(point), ".");
    }
    return s;
}

std::string repr_double(double v)
{
    if (v != v || std::isinf(v)) return format_double("%.*g", 17, v);
    std::string s;
    for (int digits = 0; digits < 17; digits++) {
        s = format_double("%.*e", digits, v);
        if (parse_double(s) == v) break;
    }
    // s is d.ddde+XX; Python writes the exponent only outside 1e-4 .. 1e16
    bool minus = s[0] == '-';
    if (minus) s.erase(0, 1);
    size_t e = s.find('e');
    int exp = std::atoi(s.c_str() + e + 1);
    std::string d = s.substr(0, 1) + (e > 2 ? s.substr(2, e - 2) : "");
    std::string out;
    if (exp < -4 || exp >= 16) {
        out = d.substr(0, 1) + (d.size() > 1 ? "." + d.substr(1) : "") + "e" + (exp < 0 ? "-" : "+");
        std::string x = std::to_string(std::abs(exp));
        out += (x.size() < 2 ? "0" : "") + x;
    } else if (exp < 0) {
        out = "0." + std::string(size_t(-exp - 1), '0') + d;
    } else {
        if (int(d.size()) < exp + 1) d.append(size_t(exp + 1) - d.size(), '0');
        out = d.substr(0, size_t(exp) + 1) + "." + (int(d.size()) > exp + 1 ? d.substr(size_t(exp) + 1) : "0");
    }
    return minus ? "-" + out : out;
}

void StackGuard::too_deep(Pos pos) { throw CompileError{"this code is nested too deeply", pos, ""}; }

}  // namespace cb
