// cflat.js - C♭ in web pages.
//
//     <script src="cflat.js"></script>
//     <script type="text/cflat">
//     import page;
//     var clicks = 0;
//     pub fn add() { clicks += 1; page.print_into("#out"); println("{} clicks", clicks); }
//     </script>
//     <button onclick="add()">+1</button> <p id="out"></p>
//
// Built by lib/web/build.py from lib/web/cflat.src.js. See web/README.md.
(function (global) {
'use strict';

const WASM = '@WASM@';
@values.js@
let compiled = null;
function compile() {
    if (!compiled) compiled = compileText(WASM);
    return compiled;
}

// ============================================================================
// One C♭ program, with memory of its own
// ============================================================================

class Program extends Bridge {
    // options: output(text), read(path) -> string or bytes or null, done() after each outermost call
    static async create(options = {}) {
        const p = new Program(options);
        p.signatures = new Map();
        const imports = {
            cflat: {
                write: (ptr, len) => { if (options.output) options.output(p.text(ptr, len)); },
                call: (id, args, n, result) => p.callJs(id, args, n, result),
                read: (path, len, out) => p.readFile(p.text(path, len), out),
            },
            // The C library wants these for files and for giving up. There are no files here.
            wasi_snapshot_preview1: new Proxy({}, {
                get: (_, name) => name === 'proc_exit' ? () => { throw new Error('the C♭ library gave up'); } : () => 8,
            }),
        };
        const module = await compile();
        for (const i of WebAssembly.Module.imports(module)) {
            if (i.module === 'wasi_snapshot_preview1') imports[i.module][i.name] = imports[i.module][i.name];
        }
        p.x = (await WebAssembly.instantiate(module, imports)).exports;
        if (p.x._initialize) p.x._initialize();
        p.cf = p.x.web_new();
        p.x.cflat_set_compiler_stack(p.cf, 400 * 1024);
        p.setLimit(1e9);
        return p;
    }

    readFile(path, out) {
        const got = this.options.read ? this.options.read(path) : null;
        if (got === null || got === undefined) return 0;
        const b = typeof got === 'string' ? encoder.encode(got) : got, p = this.alloc(b.length);
        this.bytes(p, b.length).set(b);
        this.view().setUint32(out, b.length, true);
        return p;
    }

    callFunction(v, at, n, result) { return this.x.cflat_call_function(this.cf, v, at, n, result); }

    // ---- the interface ----
    message() { return this.ctext(this.x.cflat_message(this.cf)); }
    check(status) { if (status !== 0) throw new CflatError(this.message(), STATUS[status]); }
    setLimit(passes) { this.x.web_set_limit(this.cf, passes); }
    addModule(name, source) { this.withText([name, source], (n, s) => this.x.cflat_add_module(this.cf, n, s)); }
    // declarations: `pub extern fn` lines.  functions: {name: function}
    provide(module, declarations, functions) {
        this.addModule(module, declarations);
        for (const [name, f] of Bridge.offered(declarations, functions)) {
            this.functions.push(f);
            this.withText([module + '.' + name], n => this.x.web_provide(this.cf, n, this.functions.length - 1));
        }
    }
    load(name, source) {
        this.signatures.clear();
        this.made.clear();
        this.check(this.outside(() => this.withText([name, source], (n, s) => this.x.cflat_load(this.cf, n, s))));
        this.learn(null, '');
    }
    loadFile(path) {
        this.signatures.clear();
        this.made.clear();
        this.check(this.outside(() => this.withText([path], p => this.x.cflat_load_file(this.cf, p))));
        this.learn(null, '');
    }
    has(name) { return this.withText([name], n => this.x.cflat_has(this.cf, n)) !== 0; }
    // The `pub` functions of a module: {name: [parameter types]}
    learn(module, prefix) {
        const list = module === null ? this.ctext(this.x.cflat_functions(this.cf, 0))
            : this.withText([module], m => this.ctext(this.x.cflat_functions(this.cf, m)));
        const names = [];
        for (const line of list.split('\n')) {
            const m = /^fn (\w+)/.exec(line);
            if (!m) continue;
            names.push(m[1]);
            const sig = splitSignature(line);
            this.signatures.set(prefix + m[1], { params: sig.params.map(q => q.slice(q.indexOf(': ') + 2)), result: sig.result });
        }
        return names;
    }
    call(name, ...args) {
        return this.invoke(this.signatures.get(name), args,
            (at, n, result) => this.withText([name], f => this.x.cflat_call(this.cf, f, at, n, result)));
    }
    // Run `fn main`. Gives the exit code.
    main(args = []) {
        return this.withText(args, (...ptrs) => {
            const at = this.alloc(ptrs.length * 4 + 4);
            try {
                ptrs.forEach((p, i) => this.view().setUint32(at + 4 + i * 4, p, true));
                this.check(this.outside(() => this.x.cflat_main(this.cf, ptrs.length, at + 4, at)));
                return this.view().getInt32(at, true);
            } finally {
                if (!this.ended) this.x.free(at);
            }
        });
    }
    tree(path) {
        const t = this.withText([path], p => this.x.cflat_check_file(this.cf, p));
        if (!t) throw new CflatError(this.message(), 'compile error');
        return this.ctext(t);
    }
    outside(f) {
        if (this.ended) throw new CflatError(this.ended, 'panic');
        this.depth++;
        try {
            return f();
        } catch (e) {
            // Not a C♭ panic, but the WebAssembly itself stopping: most likely the browser's own stack was full.
            this.ended = 'the C♭ library stopped: ' + e.message;
            throw new CflatError(this.ended, 'panic');
        } finally {
            this.depth--;
            if (this.depth === 0 && this.options.done) this.options.done();
        }
    }
}

const cflat = Object.assign(global.cflat || {}, { Program, CflatError });
global.cflat = cflat;
if (typeof module === 'object' && module.exports) module.exports = cflat;
if (typeof document === 'undefined') return;

// ============================================================================
// The page: <script type="text/cflat">
// ============================================================================

@page.js@
let program = null, pageModules = [];
const BUILT_IN = new Set(['page', 'canvas']);
const options = { output: t => { pending += t; if (!sink) flush(false); }, done: () => { flush(true); sink = null; } };

async function setUp(sources) {                        // a program that knows every module of the page
    const p = await Program.create(options);
    p.provide('page', PAGE, pageFunctions);
    p.provide('canvas', CANVAS, canvasFunctions);
    for (const q of provided) p.provide(...q);
    for (const [name, text] of sources) p.addModule(name, text);
    return p;
}

// What is wrong with a script, or ''. It may import `page` and `canvas`.
cflat.check = async (name, text) => {
    try { (await setUp(new Map())).load(name, text); return ''; } catch (e) { return e.message; }
};

async function start() {
    // The browser extension gives its scripts here, as [{name, text}]. A page has them in its tags.
    const tags = cflat.given ? cflat.given.map(g => ({ getAttribute: k => k === 'name' ? g.name : null, textContent: g.text }))
        : [...document.querySelectorAll('script[type="text/cflat"]')];
    if (!tags.length) return;
    const sources = new Map(), known = new Set([...BUILT_IN, ...provided.map(q => q[0])]);
    const bases = new Map();
    let n = 0;
    for (const tag of tags) {
        const src = tag.getAttribute('src');
        let name = tag.getAttribute('name') || (src && src.split('/').pop().replace(/[?#].*$/, '').replace(/\.cb$/, '')) || '';
        n++;
        if (!name) name = 'script' + n;
        try {
            if (!/^[A-Za-z_]\w*$/.test(name)) throw new CflatError(`"${name}" can't be the name of a C♭ script: use letters, digits and _`, 'misuse');
            if (known.has(name) || sources.has(name)) throw new CflatError(`there are two C♭ modules named "${name}" on this page`, 'misuse');
            let text = tag.textContent;
            if (src) {
                const r = await fetch(src);
                if (!r.ok) throw new CflatError(`cannot load ${src} (${r.status})`, 'misuse');
                text = await r.text();
            }
            sources.set(name, text);
            bases.set(name, new URL(src || '.', document.baseURI));
            pageModules.push(name);
        } catch (e) {
            cflat.onerror(e);
        }
    }
    // `import geom;` is a script with that name, or else the file geom.cb next to the one that imports it
    const queue = [...sources.keys()];
    while (queue.length) {
        const from = queue.shift();
        for (const m of sources.get(from).matchAll(/^[ \t]*import[ \t]+(\w+)[ \t]*;/gm)) {
            if (known.has(m[1]) || sources.has(m[1])) continue;
            known.add(m[1]);
            const url = new URL(m[1] + '.cb', bases.get(from));
            const r = await fetch(url).catch(() => null);
            if (!r || !r.ok) continue;                 // the checker will say that it can't be found
            sources.set(m[1], await r.text());
            bases.set(m[1], url);
            queue.push(m[1]);
        }
    }
    const all = names => names.map(m => `import ${m};`).join('\n');
    const together = 'scripts_of_this_page';
    program = await setUp(sources);
    try {
        program.load(together, all(pageModules));
    } catch {
        // Something doesn't compile. As with JavaScript, that script doesn't run, and the others do.
        const good = [];
        for (const m of pageModules) {
            const one = await setUp(sources);
            try {
                one.load(together, all([m]));
                good.push(m);
            } catch (e) {
                cflat.onerror(e);
            }
        }
        pageModules = good;
        program = await setUp(sources);
        program.load(together, all(good));
    }
    cflat.program = program;
    const owner = {};
    for (const m of pageModules) {
        cflat.scripts[m] = {};
        for (const f of program.learn(m, m + '.')) {
            const call = (...args) => program.call(m + '.' + f, ...args);
            cflat.scripts[m][f] = call;
            if (owner[f]) console.warn(`C♭: ${owner[f]} and ${m} both have a function ${f}; the page gets the one in ${owner[f]}`);
            else { owner[f] = m; global[f] = call; }
        }
    }
    for (const m of pageModules) if (program.has(m + '.main')) run(() => program.call(m + '.main'));
}

const loaded = document.readyState === 'loading' ? new Promise(r => document.addEventListener('DOMContentLoaded', r)) : Promise.resolve();
cflat.ready = Promise.all([cflat.ready, loaded.then(start).catch(e => cflat.onerror(e))]);
})(typeof globalThis !== 'undefined' ? globalThis : this);
