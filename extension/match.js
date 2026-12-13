// Does an address match what a script says where it runs? `*` is anything, and several go on lines of their own.
function matches(where, url) {
    return where.split('\n').map(w => w.trim()).filter(Boolean).some(w =>
        new RegExp('^' + w.split('*').map(p => p.replace(/[.+?^${}()|[\]\\]/g, '\\$&')).join('.*') + '$').test(url));
}
