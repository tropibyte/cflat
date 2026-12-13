importScripts('match.js');

const everything = async () => (await chrome.storage.local.get({ scripts: [] })).scripts;

chrome.runtime.onMessage.addListener((m, from) => {
    if (m.page && from.tab) onPage(from.tab.id, from.frameId, from.url, m.needs);
    if (m.problem && from.id === chrome.runtime.id) chrome.storage.local.get({ problems: {} }).then(({ problems }) => {
        problems[m.name] = m.problem;
        chrome.storage.local.set({ problems });
    });
});

async function onPage(tabId, frameId, url, needs) {
    const target = { tabId, frameIds: [frameId] };
    // The page's own scripts run as part of the page, where its buttons can call them.
    if (needs) await chrome.scripting.executeScript({ target, world: 'MAIN', files: ['cflat.js'] });
    if (frameId !== 0) return;
    // Yours run next to the page: they see and change what is on it, and the page doesn't see them.
    const mine = (await everything()).filter(s => s.on && matches(s.where, url));
    chrome.action.setBadgeText({ tabId, text: mine.length ? String(mine.length) : '' });
    if (!mine.length) return;
    await chrome.scripting.executeScript({
        target, args: [mine.map(s => ({ name: s.name, text: s.text }))],
        func: given => {
            globalThis.cflat = {
                given,
                onerror: e => {
                    console.error(e.name + ': ' + e.message);
                    const at = given.find(g => e.message.includes(g.name + '.cb:'));
                    chrome.runtime.sendMessage({ problem: e.message, name: at ? at.name : given[0].name });
                },
            };
        },
    });
    await chrome.scripting.executeScript({ target, files: ['cflat.js'] });
}

chrome.action.onClicked.addListener(tab => chrome.tabs.create({ url: 'scripts.html?for=' + encodeURIComponent(tab.url || '') }));
