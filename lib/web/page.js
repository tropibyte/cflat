// What C♭ can do with the page: the modules `page` and `canvas`. A part of cflat.js, and of what `cbc web` makes.

const provided = cflat.provided = cflat.provided || [];        // [module, declarations, functions], from cflat.provide
let currentEvent = null;

cflat.scripts = cflat.scripts || {};           // script name -> its functions
// The declarations are `pub extern fn` lines. A program that `cbc web` has compiled knows them already, so they can be left out for it.
cflat.provide = (module, declarations, functions) => { provided.push(functions ? [module, declarations, functions] : [module, '', declarations]); };
cflat.onerror = cflat.onerror || (e => console.error(e.name + ': ' + e.message));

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
