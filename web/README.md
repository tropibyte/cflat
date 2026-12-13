# C♭ in web pages

Put `cflat.js` next to your page. It is all you need: the C♭ checker and interpreter are inside it, as WebAssembly.

```html
<script src="cflat.js"></script>

<button onclick="add(1)">Add 1</button> <p id="total"></p>

<script type="text/cflat">
import page;
var total: i32 = 0;

pub fn add(n: i32) {
    total += n;
    page.print_into("#total");
    println("{} so far", total);
}
</script>
```

Open [index.html](index.html) for more examples and a box to try C♭ in. It works straight from the disk.

## How it fits with the page

- **A `pub fn` is a function of the page.** HTML (`onclick="add(1)"`) and JavaScript (`add(1)`) can call it.
- **`fn main()` runs when the page is ready.** Each script may have one; they run in order.
- **Scripts can import each other.** `<script type="text/cflat" name="shapes">` is `import shapes;` for the others, and they
  all see the same variables. A script without a name is called `script1`, `script2`, ... by its place on the page.
- **A generic class** such as `List<T>` can be a script of its own: `<script type="text/cflat" name="list">`, and `import list;` in the others. [index.html](index.html) has one.
- **Files** work with `src="game.cb"`, and `import geom;` loads `geom.cb` from next to the script. Browsers allow that only
  for pages from a web server: `python -m http.server` in the folder is enough.
- **Mistakes don't break the page.** A script that doesn't compile is left out, and a panic ends only the call it happened in.
  Both go to the browser's console (F12) with the file and line. Line 1 is the line of the `<script>` tag.
- **Where `println` goes:** the console, or the element you name with `page.print_into`, until the function is done.
- **An endless loop** is stopped after a billion passes. `cflat.program.setLimit(n)` changes that.

## What C♭ can do with the page

`import page;` gives the elements (`text`, `set_text`, `value`, `number`, `add`, `remove`, `set_style`, ...), events (`on`, `key`,
`mouse_x`, ...), timers (`after`, `every`, `every_frame`, `cancel`), and `alert`, `now`, `random`, `save` and `load`.
`import canvas;` draws. The full lists are the two blocks of `pub extern fn` lines in
[../lib/web/cflat.src.js](../lib/web/cflat.src.js).

Events and timers take a function that has no parameters: `page.on("#go", "click", start);`

## Together with JavaScript

```html
<script>
cflat.provide('app', 'pub extern fn beep(times: i32) -> bool;', { beep: times => playSound(times) });
</script>
<script type="text/cflat">
import app;
pub fn done() { if app.beep(3) { println("beeped"); } }
</script>
<script>
cflat.ready.then(() => done());          // C♭ starts a moment after the page: wait for it before the first call
</script>
```

Numbers, text, `bool` and arrays go both ways, and so do C♭'s functions: a parameter `done: fn(i32)` arrives in JavaScript as a
function to call, now or later; integers too big for a JavaScript number become a `BigInt`. A C♭ function that
panics or returns an error throws a `cflat.CflatError` with a `message` and a `status`. An exception in a JavaScript function
is a panic in C♭. `cflat.Program` runs separate programs, as the box in index.html does.

## Good to know

- `cflat.js` is about 1.6 MB, and most web servers compress it on the way.
- It needs a browser with WebAssembly exceptions. It has been tested in Chrome only; Firefox from version 100 and Safari from 15.2
  should have what it needs.
- A page with a strict Content-Security-Policy has to allow `'wasm-unsafe-eval'`.
- C♭ in `cflat.js` is interpreted. That is fast enough for most pages; see below for when it isn't.

## Compiling a program for a page

`cflat.js` is for writing and trying: change the page, load it again. A finished program can be compiled to WebAssembly instead, and needs no `cflat.js`:

```
pip install ziglang                        # once
python3 cbc.py web app.cb                  # makes app.js
```

```html
<script src="app.js"></script>
<button onclick="add(1)">Add 1</button> <p id="total"></p>
```

It is the same language, with the same `page` and `canvas`, the same panics, and the same values to and from JavaScript. [balls.html](../examples/web/balls.html) is an example. In Chrome, here:

| | `cflat.js` | compiled |
|---|---|---|
| size | 1.7 MB (0.5 MB compressed) | about 70 to 120 KB (27 KB compressed) and more with the program |
| calls (`fib`) | 46 ms | 7 ms |
| memory (a sieve) | 141 ms | 12 ms |
| objects and virtual calls | 203 ms | 12 ms |
| building texts | 20 ms | 6 ms |
| 1000 balls that hit each other | 8 pictures a second | 60 |

What is different:

- **Only the `pub fn`s of `app.cb` itself** are functions of the page, and `cflat.scripts.app` has them too. What it imports is compiled into the same file.
- **JavaScript's functions** are declared in a file: `host.cb` with `pub extern fn beep(times: i32);`, and `import host;`. The page gives them with `cflat.provide('host', { beep: n => ... });`, after the `<script>` of the program.
- **An endless loop isn't stopped**, and freezes the page as one in JavaScript does.
- **Recursion** can be some thousands of calls deep, and is a panic after that.
- **Plain pointers aren't checked**, as in any compiled C♭ (SPEC section 16). They can break the program, but never get out of its WebAssembly.

Both can be on one page.

## Without cflat.js: the browser extension

[../extension](../extension/README.md) runs the C♭ of pages that don't bring `cflat.js`, and your own C♭ scripts on other people's pages. It only helps who has installed it, so a page for everybody still needs one of the two above.

## Building cflat.js

It is built already. After changing the library: `pip install ziglang`, then `python lib/web/build.py`. The tests are
`python3 tests/run_tests.py --cbi tests/web_cbi.js` (the whole suite, in Node) and `tests/web/index.html` (in a browser).
For programs that `cbc web` has compiled: `python3 tests/run_tests.py --cbi tests/web_compiled.js` (needs zig), and `tests/web/compiled.html` in a browser, after
`python3 cbc.py web tests/web/compiled.cb -o tests/web/compiled.js`.
