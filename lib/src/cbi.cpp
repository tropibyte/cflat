// cbi - run a C♭ program without compiling it. A small program on top of the library.
//
//     cbi prog.cb [args...]
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "cflat.h"

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <shellapi.h>
#else
#include <pthread.h>
#endif

static const size_t STACK = size_t(64) << 20;

static void to_stdout(void*, const char* bytes, size_t len) { std::fwrite(bytes, 1, len, stdout); }

static int run(const std::vector<std::string>& args)
{
    bool tree = args.size() > 1 && args[1] == "--tree";
    size_t first = tree ? 2 : 1;
    if (args.size() <= first || args[first] == "-h" || args[first] == "--help") {
        std::fprintf(args.size() <= first ? stderr : stdout,
                     "usage: cbi prog.cb [args...]\n\nRuns a C♭ program without compiling it. `cbc prog.cb` compiles it.\n");
        return args.size() <= first ? 2 : 0;
    }
    cflat* cf = cflat_new();
    if (!cf) return 2;
    cflat_set_output(cf, to_stdout, nullptr);
    cflat_provide_c_library(cf);
    cflat_set_stack(cf, size_t(8) << 20);                  // what a compiled program usually gets
    cflat_set_compiler_stack(cf, STACK - (STACK >> 2));
    std::vector<const char*> argv;
    for (size_t i = first; i < args.size(); i++) argv.push_back(args[i].c_str());
    int code = 0;
    const char* text = tree ? cflat_check_file(cf, argv[0]) : nullptr;
    cflat_status s = tree ? text ? CFLAT_OK : CFLAT_COMPILE_ERROR : cflat_load_file(cf, argv[0]);
    if (text) {
        std::fputs(text, stdout);
    } else if (s == CFLAT_OK && !cflat_has(cf, "main")) {
        std::fprintf(stderr, "error: `%s` has no `fn main`\n", argv[0]);
        code = 1;
    } else {
        if (s == CFLAT_OK) s = cflat_main(cf, int(argv.size()), argv.data(), &code);
        std::fflush(stdout);
        if (s == CFLAT_ERROR) std::fputs("error: ", stderr);
        if (s != CFLAT_OK) {
            std::fwrite(cflat_message(cf), 1, std::strlen(cflat_message(cf)), stderr);
            std::fputc('\n', stderr);
            code = s == CFLAT_PANIC ? 101 : 1;
        }
    }
    cflat_free(cf);
    std::fflush(stdout);
    return code;
}

// The compiler recurses as deep as the source is nested, so it gets a thread with a big stack.
struct Job {
    const std::vector<std::string>& args;
    int code;
};

#ifdef _WIN32
static unsigned __stdcall work(void* p) { Job* j = static_cast<Job*>(p); j->code = run(j->args); return 0; }

int main()
{
    int n = 0;
    std::vector<std::string> args;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 0; i < n; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, &s[0], len, nullptr, nullptr);
        s.resize(size_t(len) - 1);
        args.push_back(s);
    }
    LocalFree(wide);
    SetConsoleOutputCP(CP_UTF8);
    Job j{args, 2};
    HANDLE t = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, unsigned(STACK), work, &j, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    if (!t) return 2;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    return j.code;
}
#else
static void* work(void* p) { Job* j = static_cast<Job*>(p); j->code = run(j->args); return nullptr; }

int main(int argc, char** argv)
{
    std::vector<std::string> args(argv, argv + argc);
    Job j{args, 2};
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, STACK);
    if (pthread_create(&t, &attr, work, &j) != 0) return 2;
    pthread_join(t, nullptr);
    return j.code;
}
#endif
