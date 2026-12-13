 A C♭ program for a web page: put <script src="this file"></script> in it. Its `pub` functions are functions
// of the page, and its `main` runs when the page is ready. See web/README.md of C♭.
(function (global) {
'use strict';

const WASM = '@WASM@';
const ABOUT = @ABOUT@;                          // the program's name, its public functions, and the JavaScript functions it needs

@values.js@

class Panic extends Error { }

class Compiled extends Bridge {
    // options: output(text), done() after each outermost call, functions: {module: {name: function}}
    static async create(options = {}) {
        const p = new Compiled(options), given = options.functions || {};
        p.functions = ABOUT.needs.map(q => ({
            run: (given[q.module] || {})[q.name] || (() => { throw new Error(`nothing provides \`${q.module}.${q.name}\``); }),
            types: q.params, result: /^\??rawptr$/.test(q.result) ? q.result : undefined,
        }));
        const module = await compileText(WASM), imports = {
            cflat: {
                write: (ptr, len) => { if (options.output) options.output(p.text(ptr, len)); },
                call: (id, args, n, result) => p.callJs(id, args, n, result),
                panic: (ptr, len) => { throw new Panic(p.text(ptr, len)); },
            },
            wasi_snapshot_preview1: {},
        };
        for (const i of WebAssembly.Module.imports(module)) {      // what the C library wants for files: there are none here, but C can print
            if (i.module === 'wasi_snapshot_preview1') imports[i.module][i.name] = i.name === 'fd_write' ? (fd, list, n, done) => p.fdWrite(fd, list, n, done)
                : i.name === 'proc_exit' ? code => { throw new Panic(`the program ended itself (${code})`); } : () => 8;
        }
        p.x = (await WebAssembly.instantiate(module, imports)).exports;
        if (p.x._initialize) p.x._initialize();
        p.x.cb_init();
        return p;
    }
    fdWrite(fd, list, n, done) {
        let total = 0;
        for (let i = 0; i < n; i++) {
            const m = this.view(), ptr = m.getUint32(list + i * 8, true), len = m.getUint32(list + i * 8 + 4, true);
            if (this.options.output && len) this.options.output(this.text(ptr, len));
            total += len;
        }
        this.view().setUint32(done, total, true);
        return 0;
    }
    callFunction(v, at, n, result) { return this.x.cb_call_function(v, at, n, result); }
    check(status) { if (status !== 0) throw new CflatError(this.ctext(this.x.cb_message()), STATUS[status]); }
    has(name) { return ABOUT.public.some(f => f.name === name); }
    call(name, ...args) {
        const id = ABOUT.public.findIndex(f => f.name === name);
        if (id < 0) throw new CflatError(`the program has no public function \`${name}\``, 'misuse');
        return this.invoke(ABOUT.public[id], args, (at, n, result) => this.x.cb_call(id, at, n, result));
    }
    // Run `fn main` as the whole program. Gives the exit code. A page calls it like any other function, because it goes on after that.
    main() {
        const code = this.call('main');
        this.outside(() => this.x.cb_globals_end());
        return Number(code || 0);
    }
    outside(f) {
        if (this.ended) throw new CflatError(this.ended, 'panic');
        const stack = this.x.__stack_pointer.value;
        if (!this.depth) this.x.cb_begin();
        this.depth++;
        try {
            return f();
        } catch (e) {
            this.x.__stack_pointer.value = stack;      // nobody has gone back through the functions that were running
            this.x.cb_reset();
            if (e instanceof Panic) throw new CflatError(e.message, 'panic');
            // Not a C♭ panic, but the WebAssembly itself stopping, in the middle of anything
            this.ended = 'the C♭ program stopped, and the page has to load it again: ' + e.message;
            throw new CflatError(this.ended, 'panic');
        } finally {
            this.depth--;
            if (this.depth === 0 && this.options.done) this.options.done();
        }
    }
}

if (typeof module === 'object' && module.exports) module.exports = { create: Compiled.create, about: ABOUT, CflatError };
if (typeof document === 'undefined') return;

const cflat = global.cflat = global.cflat || {};

@page.js@

async function start() {
    const functions = { page: pageFunctions, canvas: canvasFunctions };
    for (const [module, , f] of provided) functions[module] = { ...functions[module], ...f };
    const program = await Compiled.create({ output: t => { pending += t; if (!sink) flush(false); }, done: () => { flush(true); sink = null; }, functions });
    const mine = cflat.scripts[ABOUT.name] = {};
    for (const f of ABOUT.public) {
        if (!f.pub) continue;
        mine[f.name] = (...args) => program.call(f.name, ...args);
        global[f.name] = mine[f.name];
    }
    if (program.has('main')) run(() => program.call('main'));
}

const loaded = document.readyState === 'loading' ? new Promise(r => document.addEventListener('DOMContentLoaded', r)) : Promise.resolve();
cflat.ready = Promise.all([cflat.ready, loaded.then(start).catch(e => cflat.onerror(e))]);
})(typeof globalThis !== 'undefined' ? globalThis : this);
