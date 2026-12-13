# C♭ inside other programs

The C♭ checker and an interpreter as a library: C++17, no dependencies, a plain C interface in
[include/cflat.h](include/cflat.h). `cbi`, which runs a `.cb` file without a C compiler, is a small program on top of it.

```
cmake -S lib -B lib/build
cmake --build lib/build --config Release
lib/build/cbi examples/hello.cb
lib/build/cards                       # the example below, running
```

The suite in `tests/run_tests.py` uses `lib/build/cbi` when it is there.

## Using it

[examples/cards.cpp](examples/cards.cpp) is a complete small host. In short:

1. **Offer functions.** Describe them in C♭, as a module of `pub extern fn` lines, and give a C function for each:
   `cflat_add_module(cf, "card", "pub extern fn go_to(name: str);")` and `cflat_provide(cf, "card.go_to", go_to, app)`.
   Scripts say `import card;` and the checker checks every call.
2. **Load a script** with `cflat_load`. If that fails, `cflat_message` is the error as `cbc` would show it.
3. **Call its functions** with `cflat_call`. Its globals keep their values from one call to the next.

In CMake: `add_subdirectory(cflat/lib)` and `target_link_libraries(yourprogram PRIVATE cflat)`.

## What a host can count on

- **A script can't touch the host's memory.** Its pointers are (block, offset) pairs that are checked at every use. A bad
  one is a panic, also after `free`, after a function has ended, and for pointers made up with `as`.
- **A panic ends the call, not the program.** The script's other functions can still be called.
- **Running out of stack is a panic**, and `cflat_set_limit` and `cflat_stop` end a script that loops forever. There is no
  limit on how much a script may `alloc` yet.
- **`malloc` in a script** gives memory that only the script can free, and its `free` doesn't take the host's.
- **An object can go to the host as a `rawptr`** (SPEC K-43), which the host can only hand back. It is never a real address.
- **A slice that a call returns** stays until the next call, also if the script has let go of its memory.
- **Text that the host gives a script** is copied, and lasts as long as the script keeps it in a global or in memory from
  `alloc`. A slice argument is the host's own memory, and is gone for the script when the call ends.

## How it works

| File | What it does | Its model |
|---|---|---|
| `src/syntax.cpp` | source text -> syntax tree | `cflat/syntax.py` |
| `src/check.cpp` | syntax tree -> typed tree; finds every compile error | `cflat/check.py`, `members.py` |
| `src/tree.cpp` | types, and the typed tree as text | `cflat/types.py`, `tree.py`, `dump.py` |
| `src/codegen.cpp` | typed tree -> instructions for the interpreter | |
| `src/vm.cpp` | memory, and running the instructions | |
| `web/` | the WebAssembly build for web pages: see [../web/README.md](../web/README.md) | |
| `src/api.cpp`, `clib.cpp` | `cflat.h`, and the C library functions scripts may call | |

The two checkers have to give the same tree and the same errors: `cbc.py tree x.cb` and `cbi --tree x.cb` print the same text.

## Known differences from a compiled program

- Using `unmanaged` memory after `free`, a pointer into memory that is gone, or a variable of a function that has ended, panics here. In a compiled program it is
  undetected. A slice of counted memory that was freed panics in both.
- One script runs on one thread at a time, so its counts are plain numbers. Those of a compiled program are safe with threads (SPEC K-27).
  A pointer to a variable of an inner block that has ended is undetected in both (SPEC section 16).
- After a panic the host can go on and call the script again. Objects that the interrupted functions held stay in memory until the
  script is replaced, because a panic lets go of nothing (SPEC K-13). `free` still ends them.
- An object that a function returns to the host, or that is inside what it returns, is given as text and then let go. A host can't make
  objects or pass them yet, except `nullptr` for a `?Name`.
- A value can't be bigger than 4 GB, and a recursion may run out of stack at another depth.
- gcc 13 computes `0.0 - 0.0` as `-0.0` in some expressions with converted bools. The interpreter and clang don't.
