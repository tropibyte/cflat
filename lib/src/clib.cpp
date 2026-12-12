// The functions of the C library that scripts may call without the host writing anything. None of them can touch memory
// beyond what the script gives it.
#define CFLAT_BUILDING
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cflat.h"

namespace {

using V = cflat_value;
const char* const BAD = "this C function was declared with the wrong parameters";

template <double (*F)(double)> const char* f1(void*, const V* a, int n, V* r)
{
    if (n != 1 || a[0].kind != CFLAT_FLOAT) return BAD;
    *r = cflat_float(F(a[0].n.f));
    return nullptr;
}
template <double (*F)(double, double)> const char* f2(void*, const V* a, int n, V* r)
{
    if (n != 2 || a[0].kind != CFLAT_FLOAT || a[1].kind != CFLAT_FLOAT) return BAD;
    *r = cflat_float(F(a[0].n.f, a[1].n.f));
    return nullptr;
}
// The float versions: calculated as floats, like C's sqrtf and the others.
template <float (*F)(float)> const char* s1(void*, const V* a, int n, V* r)
{
    if (n != 1 || a[0].kind != CFLAT_FLOAT) return BAD;
    *r = cflat_float(double(F(float(a[0].n.f))));
    return nullptr;
}
template <float (*F)(float, float)> const char* s2(void*, const V* a, int n, V* r)
{
    if (n != 2 || a[0].kind != CFLAT_FLOAT || a[1].kind != CFLAT_FLOAT) return BAD;
    *r = cflat_float(double(F(float(a[0].n.f), float(a[1].n.f))));
    return nullptr;
}

const char* abs_(void*, const V* a, int n, V* r)                // abs, labs and llabs; the lowest integer doesn't fit back
{
    if (n != 1 || a[0].kind != CFLAT_INT) return BAD;
    *r = a[0].n.i < 0 ? cflat_uint(0 - uint64_t(a[0].n.i)) : cflat_int(a[0].n.i);
    return nullptr;
}

// The length of a zero-terminated string, or false if it has no end inside the script's memory.
bool length(const V& v, size_t& len)
{
    if (v.kind != CFLAT_POINTER || !v.len) return false;
    const void* end = std::memchr(v.data, 0, v.len);
    if (!end) return false;
    len = size_t(static_cast<const char*>(end) - static_cast<const char*>(v.data));
    return true;
}
const char* const NO_TEXT = "this needs a pointer to text that ends with a zero byte";

const char* strlen_(void*, const V* a, int n, V* r)
{
    size_t len;
    if (n != 1) return BAD;
    if (!length(a[0], len)) return NO_TEXT;
    *r = cflat_uint(len);
    return nullptr;
}
const char* strcmp_(void*, const V* a, int n, V* r)
{
    size_t x, y;
    if (n != 2) return BAD;
    if (!length(a[0], x) || !length(a[1], y)) return NO_TEXT;
    int c = std::strcmp(static_cast<const char*>(a[0].data), static_cast<const char*>(a[1].data));
    *r = cflat_int(c < 0 ? -1 : c > 0);
    return nullptr;
}
const char* atoi_(void*, const V* a, int n, V* r)
{
    size_t len;
    if (n != 1) return BAD;
    if (!length(a[0], len)) return NO_TEXT;
    *r = cflat_int(std::strtoll(static_cast<const char*>(a[0].data), nullptr, 10));
    return nullptr;
}

}  // namespace

// puts and putchar write where println does, so api.cpp's output has to be reachable: they are given the cflat itself.
const char* cflat_puts(void* user, const V* a, int n, V* r);
const char* cflat_putchar(void* user, const V* a, int n, V* r);

extern "C" void cflat_provide_c_library(cflat* cf)
{
#define F1(name) cflat_provide(cf, #name, f1<std::name>, nullptr); cflat_provide(cf, #name "f", s1<std::name>, nullptr);
#define F2(name) cflat_provide(cf, #name, f2<std::name>, nullptr); cflat_provide(cf, #name "f", s2<std::name>, nullptr);
    F1(sqrt) F1(cbrt) F1(exp) F1(exp2) F1(log) F1(log2) F1(log10) F1(sin) F1(cos) F1(tan) F1(asin) F1(acos) F1(atan)
    F1(sinh) F1(cosh) F1(tanh) F1(floor) F1(ceil) F1(round) F1(trunc) F1(fabs)
    F2(pow) F2(fmod) F2(atan2) F2(hypot) F2(fmin) F2(fmax) F2(copysign)
#undef F1
#undef F2
    cflat_provide(cf, "abs", abs_, nullptr);
    cflat_provide(cf, "labs", abs_, nullptr);
    cflat_provide(cf, "llabs", abs_, nullptr);
    cflat_provide(cf, "strlen", strlen_, nullptr);
    cflat_provide(cf, "strcmp", strcmp_, nullptr);
    cflat_provide(cf, "atoi", atoi_, nullptr);
    cflat_provide(cf, "puts", cflat_puts, cf);
    cflat_provide(cf, "putchar", cflat_putchar, cf);
}

bool cflat_text_length(const V& v, size_t& len) { return length(v, len); }
