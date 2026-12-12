/* cflat.h - C♭ inside another program.
 *
 *     cflat* cf = cflat_new();
 *     cflat_provide(cf, "card.go_to", go_to, app);                     // offer your functions...
 *     cflat_add_module(cf, "card", "pub extern fn go_to(name: str);"); // ...to scripts that `import card;`
 *     if (cflat_load(cf, "button", source) != CFLAT_OK) show(cflat_message(cf));
 *     if (cflat_call(cf, "on_click", NULL, 0, NULL) != CFLAT_OK) show(cflat_message(cf));
 *     cflat_free(cf);
 *
 * All text is UTF-8. A script can't reach memory that isn't its own, and when it panics the call returns CFLAT_PANIC:
 * your program goes on, and so can the script's other functions. Use one `cflat` from one thread at a time
 * (cflat_stop is the exception). Different ones don't share anything. */
#ifndef CFLAT_H
#define CFLAT_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(CFLAT_SHARED)
#ifdef CFLAT_BUILDING
#define CFLAT_API __declspec(dllexport)
#else
#define CFLAT_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define CFLAT_API __attribute__((visibility("default")))
#else
#define CFLAT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cflat cflat;

typedef enum cflat_status {
    CFLAT_OK = 0,
    CFLAT_COMPILE_ERROR,        /* the source has an error */
    CFLAT_PANIC,                /* the script trapped: an overflow, a bad index, a `panic`, ... */
    CFLAT_ERROR,                /* the function returned an error (`return err ...`) */
    CFLAT_MISUSE                /* this library was called in a way that can't work, such as with a wrong argument */
} cflat_status;

/* What went wrong last, ready to show: with the file and line, where there is one. Good until the next call. */
CFLAT_API const char* cflat_message(const cflat*);

CFLAT_API cflat* cflat_new(void);       /* NULL if there is no memory */
CFLAT_API void cflat_free(cflat*);

/* ---- values ---- */

typedef enum cflat_kind {
    CFLAT_VOID = 0,
    CFLAT_BOOL,                 /* n.i: 0 or 1 */
    CFLAT_INT,                  /* n.i */
    CFLAT_UINT,                 /* n.u */
    CFLAT_FLOAT,                /* n.f */
    CFLAT_TEXT,                 /* data and len: a str. There is no zero byte at the end. */
    CFLAT_SLICE,                /* data and len: that many elements of `size` bytes each, which may be changed */
    CFLAT_POINTER,              /* data: a pointer; len: how many bytes of the script's memory are there,
                                   or 0 for a pointer that came from you, which scripts can only keep and hand back */
    CFLAT_OTHER,                /* data and len: any other value, as text, the way println writes it */
    CFLAT_FUNCTION              /* n.u: a function of the script, or 0 for none. You can keep it, hand it back, and call it
                                   with cflat_call_function, until another script is loaded. */
} cflat_kind;

typedef struct cflat_value {
    cflat_kind kind;
    union { int64_t i; uint64_t u; double f; } n;
    void* data;
    size_t len, size;
} cflat_value;

CFLAT_API cflat_value cflat_bool(int v);
CFLAT_API cflat_value cflat_int(int64_t v);
CFLAT_API cflat_value cflat_uint(uint64_t v);
CFLAT_API cflat_value cflat_float(double v);
CFLAT_API cflat_value cflat_text(const char* zero_terminated);
CFLAT_API cflat_value cflat_text_n(const char* bytes, size_t len);
CFLAT_API cflat_value cflat_slice(void* data, size_t len, size_t element_size);
CFLAT_API cflat_value cflat_pointer(void* p);

/* ---- before loading ---- */

/* Where print and println go. Without this, nowhere. */
typedef void (*cflat_output)(void* user, const char* bytes, size_t len);
CFLAT_API void cflat_set_output(cflat*, cflat_output, void* user);

/* A module scripts can import, besides files next to the script. */
CFLAT_API void cflat_add_module(cflat*, const char* name, const char* source);

/* The function behind an `extern fn`: "name" for any module, or "module.name" for that one. Set *result, unless the
 * declaration returns nothing. Return NULL, or a message to make the script panic with. Text and slices in args are the
 * script's own memory, and good until you return. A text result is copied, and the script can keep it as long as it
 * likes. The function may call back into the script. */
typedef const char* (*cflat_function)(void* user, const cflat_value* args, int nargs, cflat_value* result);
CFLAT_API void cflat_provide(cflat*, const char* name, cflat_function, void* user);

/* The functions of the C library that need nothing but their arguments: math.h, strlen, abs, puts and a few more. */
CFLAT_API void cflat_provide_c_library(cflat*);

/* The script's stack (1 MB unless you say otherwise), and how much of yours the compiler may use (256 KB). Going past
 * either one is a panic or a compile error. They take effect at the next load. */
CFLAT_API void cflat_set_stack(cflat*, size_t bytes);
CFLAT_API void cflat_set_compiler_stack(cflat*, size_t bytes);

/* ---- loading ---- */

/* Check and load a script, in place of the one before. `name` is for messages and imports, without ".cb". */
CFLAT_API cflat_status cflat_load(cflat*, const char* name, const char* source);
CFLAT_API cflat_status cflat_load_file(cflat*, const char* path);

/* ---- running ---- */

/* Is there such a function? "name", "Type.method", or "module.name" for a module the script imports. */
CFLAT_API int cflat_has(const cflat*, const char* function);

/* The `pub` functions of the script, or of a module it imports, one a line: "fn add(a: i32, b: u8) -> i32". Good until
 * the next call. */
CFLAT_API const char* cflat_functions(cflat*, const char* module_or_null);

/* Call it. result may be NULL. Text and slices in the result are good until the next call. A slice argument is your
 * memory, and the script may use it until the call returns. */
CFLAT_API cflat_status cflat_call(cflat*, const char* function, const cflat_value* args, int nargs, cflat_value* result);

/* The same for a function the script gave you, such as what to do when a button is clicked. */
CFLAT_API cflat_status cflat_call_function(cflat*, cflat_value function, const cflat_value* args, int nargs, cflat_value* result);

/* Run `fn main`, whatever its form, as a program: argv[0] is its name. */
CFLAT_API cflat_status cflat_main(cflat*, int argc, const char* const* argv, int* exit_code);

/* End a script that takes too long: after so many passes through loops in one call (0: no limit), or right now, from
 * any thread. The call returns CFLAT_PANIC. */
CFLAT_API void cflat_set_limit(cflat*, uint64_t passes);
CFLAT_API void cflat_stop(cflat*);

/* Check a program without loading it. Gives the typed tree as text, for testing this library, or NULL if there is an
 * error: see cflat_message. */
CFLAT_API const char* cflat_check_file(cflat*, const char* path);

#ifdef __cplusplus
}
#endif
#endif
