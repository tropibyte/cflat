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
const KIND = { VOID: 0, BOOL: 1, INT: 2, UINT: 3, FLOAT: 4, TEXT: 5, SLICE: 6, POINTER: 7, OTHER: 8, FUNCTION: 9 };
const STATUS = ['ok', 'compile error', 'panic', 'error', 'misuse'];
const VALUE = 32;                              // bytes in a cflat_value: kind 0, n 8, data 16, len 20, size 24
const ARRAYS = {
    i8: Int8Array, u8: Uint8Array, i16: Int16Array, u16: Uint16Array, i32: Int32Array, u32: Uint32Array, f32: Float32Array,
    f64: Float64Array, i64: BigInt64Array, u64: BigUint64Array, isize: BigInt64Array, usize: BigUint64Array, bool: Uint8Array,
};
const INTS = new Set(['i8', 'u8', 'i16', 'u16', 'i32', 'u32', 'i64', 'u64', 'isize', 'usize']);
const encoder = new TextEncoder(), decoder = new TextDecoder();

// What a call into C♭ throws. status: 'compile error', 'panic', 'error' (the function returned one) or 'misuse'.
// Splits "a: i32, f: fn(i32, str) -> i32" at its own commas.
function splitTypes(list) {
    const out = [];
    let depth = 0, from = 0;
    for (let i = 0; i <= list.length; i++) {
        if (list[i] === '(') depth++;
        else if (list[i] === ')') depth--;
        else if ((list[i] === ',' && !depth) || i === list.length) {
            if (list.slice(from, i).trim()) out.push(list.slice(from, i).trim());
            from = i + 1;
        }
    }
    return out;
}
// The parts of "...(parameters) -> result", from the first parenthesis on.
function splitSignature(text) {
    let depth = 0, i = text.indexOf('(');
    const from = i + 1;
    do { depth += text[i] === '(' ? 1 : text[i] === ')' ? -1 : 0; i++; } while (depth && i < text.length);
    const rest = text.slice(i).replace(/^\s*->\s*/, '');
    return { params: splitTypes(text.slice(from, i - 1)), result: /^\??fn\(/.test(rest) ? rest : rest.split(/\s*!\s*/)[0].trim() };
}

class CflatError extends Error {
    constructor(message, status) {
        super(message);
        this.name = 'C♭ ' + status;
        this.status = status;
    }
}

let compiled = null;
function compile() {
    if (!compiled) {
        const text = atob(WASM), bytes = new Uint8Array(text.length);
        for (let i = 0; i < text.length; i++) bytes[i] = text.charCodeAt(i);
        compiled = WebAssembly.compile(bytes);
    }
    return compiled;
}

// ============================================================================
// One C♭ program, with memory of its own
// ============================================================================

class Program {
    // options: output(text), read(path) -> string or bytes or null, done() after each outermost call
    static async create(options = {}) {
        const p = new Program();
        p.options = options;
        p.functions = [];
        p.signatures = new Map();
        p.depth = 0;
        p.problem = 0;
        p.made = new Map();                    // C♭ function -> the JavaScript function that calls it
        p.kept = [];
        p.ended = null;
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

    // ---- memory ----
    view() { return new DataView(this.x.memory.buffer); }
    bytes(ptr, len) { return new Uint8Array(this.x.memory.buffer, ptr, len); }
    text(ptr, len) { return decoder.decode(this.bytes(ptr, len)); }
    ctext(ptr) { const m = this.bytes(0, this.x.memory.buffer.byteLength); return this.text(ptr, m.indexOf(0, ptr) - ptr); }
    alloc(n) {
        const p = this.x.malloc(n || 1);
        if (!p) throw new CflatError('out of memory', 'panic');
        return p;
    }
    // Puts each string in memory, with a zero byte after it, while f runs.
    withText(strings, f) {
        const ptrs = [];
        try {
            for (const s of strings) {
                const b = encoder.encode(s), p = this.alloc(b.length + 1);
                ptrs.push(p);
                const m = this.bytes(p, b.length + 1);
                m.set(b);
                m[b.length] = 0;
            }
            return f(...ptrs);
        } finally {
            if (!this.ended) ptrs.forEach(p => this.x.free(p));
        }
    }

    // ---- values ----
    // Writes JavaScript value v to the cflat_value at `at`. type: what C♭ wants, if that is known. Memory that has to be
    // freed afterwards goes on `used`, and arrays that C♭ may change on `arrays`.
    put(at, v, type, used, arrays) {
        let kind = KIND.VOID, len = 0, size = 0, data = 0;
        if (type === 'str' && v !== undefined) v = String(v);
        if (type === 'bool') v = !!v;
        const number = type === 'f32' || type === 'f64' || INTS.has(type);
        if (number && typeof v === 'string' && v.trim() !== '') v = Number(v);      // such as an <input>'s value
        if (type && type.startsWith('[]') && Array.isArray(v) && ARRAYS[type.slice(2)]) v = ARRAYS[type.slice(2)].from(v);
        if (typeof v === 'number' && Number.isInteger(v) && Math.abs(v) < 2 ** 63 && !Object.is(v, -0) && type !== 'f64' && type !== 'f32') v = BigInt(v);
        let d = null;                          // the number, written last: alloc can move the memory
        if (typeof v === 'boolean') { kind = KIND.BOOL; d = BigInt(v); }
        else if (typeof v === 'bigint') { kind = v > 0x7fffffffffffffffn ? KIND.UINT : KIND.INT; d = BigInt.asIntN(64, v); }
        else if (typeof v === 'number') kind = KIND.FLOAT;
        else if (typeof v === 'function' && v.cflat) { kind = KIND.FUNCTION; d = v.cflat.id; size = v.cflat.script; }
        else if (typeof v === 'string') {
            const b = encoder.encode(v);
            kind = KIND.TEXT, data = this.alloc(b.length), len = b.length, size = 1;
            used.push(data);
            this.bytes(data, len).set(b);
        } else if (ArrayBuffer.isView(v) && v.BYTES_PER_ELEMENT) {
            kind = KIND.SLICE, data = this.alloc(v.byteLength), len = v.length, size = v.BYTES_PER_ELEMENT;
            used.push(data);
            this.bytes(data, v.byteLength).set(new Uint8Array(v.buffer, v.byteOffset, v.byteLength));
            if (arrays) arrays.push([v, data]);
        }
        const m = this.view();
        m.setInt32(at, kind, true);
        if (kind === KIND.FLOAT) m.setFloat64(at + 8, v, true);
        else m.setBigInt64(at + 8, d === null ? 0n : d, true);
        m.setUint32(at + 16, data, true);
        m.setUint32(at + 20, len, true);
        m.setUint32(at + 24, size, true);
    }
    get(at, type) {
        const m = this.view(), data = m.getUint32(at + 16, true), len = m.getUint32(at + 20, true);
        const small = n => Number.isSafeInteger(Number(n)) ? Number(n) : n;
        switch (m.getInt32(at, true)) {
        case KIND.BOOL: return m.getBigInt64(at + 8, true) !== 0n;
        case KIND.INT: return small(m.getBigInt64(at + 8, true));
        case KIND.UINT: return small(m.getBigUint64(at + 8, true));
        case KIND.FLOAT: return m.getFloat64(at + 8, true);
        case KIND.TEXT: case KIND.OTHER: return this.text(data, len);
        case KIND.SLICE: {
            const size = m.getUint32(at + 24, true), A = ARRAYS[(type || '').replace(/^\[\]/, '')] || Uint8Array;
            return new A(this.bytes(data, len * size).slice().buffer);
        }
        case KIND.POINTER: return data;
        case KIND.FUNCTION: return this.functionFor(m.getBigUint64(at + 8, true), m.getUint32(at + 24, true), type);
        default: return undefined;
        }
    }

    // A JavaScript function that calls a C♭ one. The same C♭ function always gives the same JavaScript function.
    functionFor(id, script, type) {
        if (!id) return null;
        const key = script + ':' + id;
        if (!this.made.has(key)) {
            const sig = type ? splitSignature(type) : null;
            const f = (...args) => this.invoke(sig, args, (at, n, result) => {
                const v = this.alloc(VALUE);
                try {
                    const m = this.view();
                    m.setInt32(v, KIND.FUNCTION, true);
                    m.setBigUint64(v + 8, id, true);
                    m.setUint32(v + 16, 0, true);
                    m.setUint32(v + 20, 0, true);
                    m.setUint32(v + 24, script, true);
                    return this.x.cflat_call_function(this.cf, v, at, n, result);
                } finally {
                    if (!this.ended) this.x.free(v);
                }
            });
            f.cflat = { id, script };
            this.made.set(key, f);
        }
        return this.made.get(key);
    }

    // ---- C♭ calls JavaScript ----
    callJs(id, args, n, result) {
        if (this.problem) this.x.free(this.problem);
        this.problem = 0;
        this.kept.forEach(p => this.x.free(p));            // from the call before: the library copied it
        this.kept = [];
        const used = [];
        try {
            const list = [], f = this.functions[id];
            for (let i = 0; i < n; i++) list.push(this.get(args + i * VALUE, f.types[i]));
            this.put(result, f.run(...list), undefined, used);
            this.kept = used;
            return 0;
        } catch (e) {
            used.forEach(p => this.x.free(p));
            const b = encoder.encode(e && e.message ? e.message : String(e));
            this.problem = this.alloc(b.length + 1);
            const m = this.bytes(this.problem, b.length + 1);
            m.set(b);
            m[b.length] = 0;
            return this.problem;
        }
    }
    readFile(path, out) {
        const got = this.options.read ? this.options.read(path) : null;
        if (got === null || got === undefined) return 0;
        const b = typeof got === 'string' ? encoder.encode(got) : got, p = this.alloc(b.length);
        this.bytes(p, b.length).set(b);
        this.view().setUint32(out, b.length, true);
        return p;
    }

    // ---- the interface ----
    message() { return this.ctext(this.x.cflat_message(this.cf)); }
    check(status) { if (status !== 0) throw new CflatError(this.message(), STATUS[status]); }
    setLimit(passes) { this.x.web_set_limit(this.cf, passes); }
    addModule(name, source) { this.withText([name, source], (n, s) => this.x.cflat_add_module(this.cf, n, s)); }
    // declarations: `pub extern fn` lines.  functions: {name: function}
    provide(module, declarations, functions) {
        this.addModule(module, declarations);
        const types = new Map();               // of the parameters: arrays have to know what they hold
        const plain = declarations.replace(/\/\/.*/g, '');
        for (const m of plain.matchAll(/\bfn\s+(\w+)\s*(?=\()/g)) {
            types.set(m[1], splitSignature(plain.slice(m.index + m[0].length)).params.map(q => q.slice(q.indexOf(':') + 1).trim()));
        }
        for (const name of Object.keys(functions)) {
            this.functions.push({ run: functions[name], types: types.get(name) || [] });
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
    invoke(sig, args, run) {
        const n = args.length, used = [], arrays = [];
        const at = this.alloc((n + 1) * VALUE), result = at + n * VALUE;
        used.push(at);
        try {
            args.forEach((v, i) => this.put(at + i * VALUE, v, sig && sig.params[i], used, arrays));
            this.check(this.outside(() => run(at, n, result)));
            for (const [a, data] of arrays) new Uint8Array(a.buffer, a.byteOffset, a.byteLength).set(this.bytes(data, a.byteLength));
            return this.get(result, sig && sig.result);
        } finally {
            if (!this.ended) used.forEach(p => this.x.free(p));
        }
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

const cflat = { Program, CflatError };
global.cflat = cflat;
if (typeof module === 'object' && module.exports) module.exports = cflat;
if (typeof document === 'undefined') return;

// ============================================================================
// The page: <script type="text/cflat">
// ============================================================================

const provided = [];                           // [module, declarations, functions], from cflat.provide
let program = null, pageModules = [], currentEvent = null;

cflat.scripts = {};                            // script name -> its functions
cflat.provide = (module, declarations, functions) => { provided.push([module, declarations, functions]); };
cflat.onerror = e => console.error(e.name + ': ' + e.message);

// ---- where print goes: the console, or an element ----
let pending = '', sink = null;
function flush(all) {
    if (sink) {
        if (pending) sink.textContent += pending;
        pending = '';
        return;
    }
    const lines = pending.split('\n');
    pending = all ? '' : lines.pop();
    if (all && lines[lines.length - 1] === '') lines.pop();
    for (const l of lines) console.log(l);
}

function find(selector) {
    const e = document.querySelector(selector);
    if (!e) throw new Error(`nothing on this page matches "${selector}"`);
    return e;
}

// Run C♭ because of something on the page. A panic is reported, and does not stop the page.
function run(f) {
    try {
        f();
        return true;
    } catch (e) {
        cflat.onerror(e);
        return false;
    }
}

const timers = new Map();
let nextTimer = 1;
function timer(start, stop, repeat, f) {
    const id = nextTimer++;
    const tick = () => {
        if (!timers.has(id)) return;
        if (!run(f) || !repeat) cancel(id);            // a timer whose function panics would only do it again
        else if (repeat === 'frame') timers.set(id, [start(tick), stop]);
    };
    timers.set(id, [start(tick), stop]);
    return id;
}
function cancel(id) {
    if (!timers.has(id)) return;
    const [handle, stop] = timers.get(id);
    stop(handle);
    timers.delete(id);
}

const PAGE = `
// What is on the page. A selector is what CSS uses: "#total", ".item", "form input".
pub extern fn text(selector: str) -> str;
pub extern fn set_text(selector: str, text: str);
pub extern fn set_html(selector: str, html: str);
pub extern fn value(selector: str) -> str;                              // of an <input>, <select> or <textarea>
pub extern fn set_value(selector: str, text: str);
pub extern fn number(selector: str) -> f64;                             // the value as a number; nan if it isn't one
pub extern fn set_number(selector: str, value: f64);                    // as the text, or the value of an <input>
pub extern fn checked(selector: str) -> bool;
pub extern fn set_checked(selector: str, on: bool);
pub extern fn attribute(selector: str, name: str) -> str;               // "" if it isn't there
pub extern fn set_attribute(selector: str, name: str, value: str);
pub extern fn set_style(selector: str, property: str, value: str);
pub extern fn add_class(selector: str, name: str);
pub extern fn remove_class(selector: str, name: str);
pub extern fn has_class(selector: str, name: str) -> bool;
pub extern fn show(selector: str);
pub extern fn hide(selector: str);
pub extern fn focus(selector: str);
pub extern fn count(selector: str) -> usize;                            // how many elements match
pub extern fn add(parent: str, tag: str, text: str);                    // a new element, last inside parent
pub extern fn remove(selector: str);
pub extern fn clear(selector: str);                                     // remove everything inside

// Until the function the page called ends, print and println write here, instead of to the console.
pub extern fn print_into(selector: str);

// Call a function when something happens: page.on("#go", "click", start);
pub extern fn on(selector: str, event: str, action: fn());
pub extern fn after(milliseconds: f64, action: fn()) -> i32;            // once
pub extern fn every(milliseconds: f64, action: fn()) -> i32;            // again and again
pub extern fn every_frame(action: fn()) -> i32;                         // before each time the screen is drawn
pub extern fn cancel(timer: i32);

// About the event that is being handled.
pub extern fn key() -> str;                                             // "a", "Enter", "ArrowLeft"
pub extern fn mouse_x() -> f64;                                         // in the element that was listening
pub extern fn mouse_y() -> f64;
pub extern fn target() -> str;                                          // the id of the element it happened to
pub extern fn prevent_default();

pub extern fn alert(text: str);
pub extern fn confirm(question: str) -> bool;
pub extern fn log(text: str);                                           // to the console, always
pub extern fn now() -> f64;                                             // milliseconds since the page was opened
pub extern fn random() -> f64;                                          // from 0 up to 1
pub extern fn save(name: str, text: str);                               // in this browser, for the next visit
pub extern fn load(name: str) -> str;                                   // "" if nothing was saved
`;
const event = () => {
    if (!currentEvent) throw new Error('no event is being handled now');
    return currentEvent;
};
const mouse = (side, at) => {
    const e = event();
    return e[at] - (e.currentTarget && e.currentTarget.getBoundingClientRect ? e.currentTarget.getBoundingClientRect()[side] : 0);
};
const pageFunctions = {
    text: s => find(s).textContent,
    set_text: (s, t) => { find(s).textContent = t; },
    set_html: (s, t) => { find(s).innerHTML = t; },
    value: s => String(find(s).value === undefined ? '' : find(s).value),
    set_value: (s, t) => { find(s).value = t; },
    number: s => { const v = String(find(s).value === undefined ? find(s).textContent : find(s).value).trim(); return v === '' ? NaN : Number(v); },
    set_number: (s, n) => { const e = find(s); if ('value' in e && e.tagName !== 'BUTTON' && e.tagName !== 'LI') e.value = n; else e.textContent = n; },
    checked: s => !!find(s).checked,
    set_checked: (s, on) => { find(s).checked = on; },
    attribute: (s, n) => find(s).getAttribute(n) || '',
    set_attribute: (s, n, v) => { find(s).setAttribute(n, v); },
    set_style: (s, p, v) => { find(s).style.setProperty(p, v); },
    add_class: (s, n) => { find(s).classList.add(n); },
    remove_class: (s, n) => { find(s).classList.remove(n); },
    has_class: (s, n) => find(s).classList.contains(n),
    show: s => { find(s).hidden = false; },
    hide: s => { find(s).hidden = true; },
    focus: s => { find(s).focus(); },
    count: s => document.querySelectorAll(s).length,
    add: (s, tag, t) => { const e = document.createElement(tag); e.textContent = t; find(s).appendChild(e); },
    remove: s => { find(s).remove(); },
    clear: s => { find(s).textContent = ''; },
    print_into: s => { const e = find(s); flush(true); sink = e; e.textContent = ''; },
    on: (s, type, f) => {
        const found = s === 'document' ? [document] : document.querySelectorAll(s);
        if (!found.length) find(s);
        for (const e of found) {
            e.addEventListener(type, ev => {
                const before = currentEvent;
                currentEvent = ev;
                try { run(f); } finally { currentEvent = before; }
            });
        }
    },
    after: (ms, f) => timer(t => setTimeout(t, ms), clearTimeout, false, f),
    every: (ms, f) => timer(t => setInterval(t, ms), clearInterval, 'interval', f),
    every_frame: f => timer(t => requestAnimationFrame(t), cancelAnimationFrame, 'frame', f),
    cancel,
    key: () => event().key || '',
    mouse_x: () => mouse('left', 'clientX') || 0,
    mouse_y: () => mouse('top', 'clientY') || 0,
    target: () => (event().target && event().target.id) || '',
    prevent_default: () => { event().preventDefault(); },
    alert: t => { global.alert(t); },
    confirm: t => global.confirm(t),
    log: t => { console.log(t); },
    now: () => performance.now(),
    random: () => Math.random(),
    save: (n, t) => { localStorage.setItem('cflat.' + n, t); },
    load: n => localStorage.getItem('cflat.' + n) || '',
};

const CANVAS = `
// Drawing on a <canvas>. Positions are in its pixels, from the top left. Colors are what CSS uses: "red", "#ff8800".
pub extern fn use(selector: str);                                       // which one; do this first
pub extern fn width() -> f64;
pub extern fn height() -> f64;
pub extern fn clear();
pub extern fn color(color: str);                                        // for everything drawn after it
pub extern fn line_width(width: f64);
pub extern fn rect(x: f64, y: f64, w: f64, h: f64);                     // filled
pub extern fn frame(x: f64, y: f64, w: f64, h: f64);                    // only its edge
pub extern fn circle(x: f64, y: f64, r: f64);                           // filled
pub extern fn ring(x: f64, y: f64, r: f64);                             // only its edge
pub extern fn line(x1: f64, y1: f64, x2: f64, y2: f64);
pub extern fn font(font: str);                                          // "20px sans-serif"
pub extern fn text(x: f64, y: f64, text: str);
pub extern fn mouse_x() -> f64;                                         // of the event being handled, in the canvas's pixels,
pub extern fn mouse_y() -> f64;                                         // also when the page shows it bigger or smaller
`;
let context = null;
const draw = () => {
    if (!context) throw new Error('say which canvas first: canvas.use("#id")');
    return context;
};
const inCanvas = (side, at, size) => {
    const c = draw().canvas, box = c.getBoundingClientRect();
    return (event()[at] - box[side]) * c[size] / box[size] || 0;
};
const arc = (x, y, r) => { const c = draw(); c.beginPath(); c.arc(x, y, Math.max(0, r), 0, Math.PI * 2); return c; };
const canvasFunctions = {
    use: s => {
        const e = find(s);
        if (!e.getContext) throw new Error(`"${s}" is not a <canvas>`);
        context = e.getContext('2d');
    },
    width: () => draw().canvas.width,
    height: () => draw().canvas.height,
    clear: () => { const c = draw(); c.clearRect(0, 0, c.canvas.width, c.canvas.height); },
    color: v => { const c = draw(); c.fillStyle = v; c.strokeStyle = v; },
    line_width: w => { draw().lineWidth = w; },
    rect: (x, y, w, h) => { draw().fillRect(x, y, w, h); },
    frame: (x, y, w, h) => { draw().strokeRect(x, y, w, h); },
    circle: (x, y, r) => { arc(x, y, r).fill(); },
    ring: (x, y, r) => { arc(x, y, r).stroke(); },
    line: (x1, y1, x2, y2) => { const c = draw(); c.beginPath(); c.moveTo(x1, y1); c.lineTo(x2, y2); c.stroke(); },
    font: f => { draw().font = f; },
    text: (x, y, t) => { draw().fillText(t, x, y); },
    mouse_x: () => inCanvas('left', 'clientX', 'width'),
    mouse_y: () => inCanvas('top', 'clientY', 'height'),
};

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

async function start() {
    const tags = [...document.querySelectorAll('script[type="text/cflat"]')];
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
cflat.ready = loaded.then(start).catch(e => cflat.onerror(e));
})(typeof globalThis !== 'undefined' ? globalThis : this);
