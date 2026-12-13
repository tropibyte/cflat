// Values between C♭ and JavaScript. A part of cflat.js, and of what `cbc web` makes.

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

// The WebAssembly in a text, ready to be started.
async function compileText(text) {
    const raw = atob(text), bytes = new Uint8Array(raw.length);
    for (let i = 0; i < raw.length; i++) bytes[i] = raw.charCodeAt(i);
    try {
        return await WebAssembly.compile(bytes);
    } catch (e) {
        throw new CflatError("this page's security policy doesn't allow WebAssembly, which C♭ needs here (a Content-Security-Policy has to have 'wasm-unsafe-eval')", 'misuse');
    }
}

// What moves between C♭ and JavaScript, for a program in WebAssembly. `x` is what it exports: malloc, free and memory. The classes that come
// from this say how C♭ functions are called: callFunction(v, at, n, result), outside(f) and check(status).
class Bridge {
    constructor(options) {
        this.options = options;
        this.functions = [];                   // the JavaScript functions that C♭ can call, by number: {run, types, result}
        this.depth = 0;
        this.problem = 0;
        this.made = new Map();                 // C♭ function -> the JavaScript function that calls it
        this.kept = [];
        this.ended = null;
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
        if (type) type = type.replace(/^const (?=\[)/, '');
        if (type === 'str' && v !== undefined) v = String(v);
        if (type === 'bool') v = !!v;
        const number = type === 'f32' || type === 'f64' || INTS.has(type);
        if (number && typeof v === 'string' && v.trim() !== '') v = Number(v);      // such as an <input>'s value
        if (type && type.startsWith('[]') && Array.isArray(v) && ARRAYS[type.slice(2)]) v = ARRAYS[type.slice(2)].from(v);
        if (typeof v === 'number' && Number.isInteger(v) && Math.abs(v) < 2 ** 63 && !Object.is(v, -0) && type !== 'f64' && type !== 'f32') v = BigInt(v);
        let d = null;                          // the number, written last: alloc can move the memory
        if ((type === 'rawptr' || type === '?rawptr') && (typeof v === 'bigint' || v == null)) { kind = KIND.POINTER; data = Number(v || 0); }      // one that C♭ gave
        else if (typeof v === 'boolean') { kind = KIND.BOOL; d = BigInt(v); }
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
            const size = m.getUint32(at + 24, true), A = ARRAYS[(type || '').replace(/^(const )?\[\]/, '')] || Uint8Array;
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
                    return this.callFunction(v, at, n, result);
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
            this.put(result, f.run(...list), f.result, used);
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

    // What functions a module offers: {run, types, result} by name. declarations: its `pub extern fn` lines.
    static offered(declarations, functions) {
        const types = new Map();               // of the parameters: arrays have to know what they hold
        const tickets = new Map();             // the result type of the functions that give a rawptr back
        const plain = declarations.replace(/\/\/.*/g, '');
        for (const m of plain.matchAll(/\bfn\s+(\w+)\s*(?=\()/g)) {
            const sig = splitSignature(plain.slice(m.index + m[0].length)), raw = /^\??rawptr\b/.exec(sig.result);
            types.set(m[1], sig.params.map(q => q.slice(q.indexOf(':') + 1).trim()));
            if (raw) tickets.set(m[1], raw[0]);
        }
        return Object.keys(functions).map(name => [name, { run: functions[name], types: types.get(name) || [], result: tickets.get(name) }]);
    }
}
