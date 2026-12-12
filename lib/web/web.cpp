// The library's door to JavaScript: cflat.js sees the functions of cflat.h, and these.
#include <cstdlib>

#include "../src/files.hpp"
#include "cflat.h"

#define IMPORT(name) __attribute__((import_module("cflat"), import_name(name)))
#define EXPORT(name) extern "C" __attribute__((export_name(name)))

extern "C" {
IMPORT("write") void js_write(const char* bytes, size_t len);
// Call JavaScript function number id. Returns 0, or a message (which JavaScript owns).
IMPORT("call") const char* js_call(int id, const cflat_value* args, int nargs, cflat_value* result);
// Read a file. Returns its bytes in memory from malloc, or 0.
IMPORT("read") char* js_read(const char* path, size_t path_len, size_t* len);
}

EXPORT("web_new") cflat* web_new()
{
    cflat* cf = cflat_new();
    cflat_set_output(cf, [](void*, const char* bytes, size_t len) { js_write(bytes, len); }, nullptr);
    cflat_provide_c_library(cf);
    return cf;
}

EXPORT("web_provide") void web_provide(cflat* cf, const char* name, int id)
{
    cflat_provide(cf, name, [](void* user, const cflat_value* args, int n, cflat_value* result) {
        return js_call(int(reinterpret_cast<intptr_t>(user)), args, n, result);
    }, reinterpret_cast<void*>(intptr_t(id)));
}

EXPORT("web_set_limit") void web_set_limit(cflat* cf, double passes) { cflat_set_limit(cf, uint64_t(passes)); }

// ---- in place of files.cpp ----
namespace cb {

bool read_file(const std::string& path, std::string& bytes)
{
    size_t len = 0;
    char* p = js_read(path.data(), path.size(), &len);
    if (!p) return false;
    bytes.assign(p, len);
    std::free(p);
    return true;
}

std::string full_path(const std::string& path) { return path; }

std::string sibling_path(const std::string& from, const std::string& name)
{
    size_t cut = from.find_last_of("/\\");
    return (cut == std::string::npos ? "" : from.substr(0, cut + 1)) + name + ".cb";
}

}  // namespace cb
