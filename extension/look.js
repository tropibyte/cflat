// Runs in every page, so it does little: it says that the page is there, and whether it has C♭ in it but no cflat.js.
(() => {
    const scripts = [...document.scripts];
    const has = scripts.some(s => s.type === 'text/cflat');
    const own = scripts.some(s => /(^|\/)cflat\.js([?#]|$)/.test(s.getAttribute('src') || ''));
    chrome.runtime.sendMessage({ page: true, needs: has && !own });
})();
