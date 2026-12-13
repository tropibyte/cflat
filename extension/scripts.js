const $ = id => document.getElementById(id);
let scripts = [], at = -1;

const START = `import page;

fn main() {
    page.add("body", "p", format("{} links on this page", page.count("a")));
}
`;

async function show(k) {
    at = k;
    $('list').replaceChildren(...scripts.map((s, i) => {
        const li = document.createElement('li'), b = document.createElement('button');
        b.textContent = s.name;
        b.className = s.on ? '' : 'off';
        b.setAttribute('aria-current', i === at);
        b.onclick = () => show(i);
        li.append(b);
        return li;
    }));
    $('form').hidden = at < 0;
    if (at < 0) return;
    const s = scripts[at];
    $('name').value = s.name, $('where').value = s.where, $('on').checked = s.on, $('text').value = s.text;
    const { problems } = await chrome.storage.local.get({ problems: {} });
    $('message').textContent = problems[s.name] ? 'The last time it ran:\n' + problems[s.name] : '';
}

function add(url) {
    const here = /^(https?:\/\/[^/]+|file:\/\/)/.exec(url || '');
    let n = 1;
    while (scripts.some(s => s.name === 'script' + n)) n++;
    scripts.push({ name: 'script' + n, where: here ? here[1] + '/*' : 'https://example.com/*', on: true, text: START });
    show(scripts.length - 1);
}

$('new').onclick = () => add(new URLSearchParams(location.search).get('for'));
$('remove').onclick = async () => {
    if (!confirm(`Delete ${scripts[at].name}?`)) return;
    scripts.splice(at, 1);
    await chrome.storage.local.set({ scripts });
    show(scripts.length ? 0 : -1);
};
$('form').onsubmit = async e => {
    e.preventDefault();
    const s = { name: $('name').value.trim(), where: $('where').value, on: $('on').checked, text: $('text').value };
    const say = t => { $('message').textContent = t; };
    if (!/^[A-Za-z_]\w*$/.test(s.name)) return say('The name can have letters, digits and _.');
    if (s.name === 'page' || s.name === 'canvas' || scripts.some((o, i) => i !== at && o.name === s.name)) return say('There is a script with that name already.');
    if (!s.where.trim()) return say('Say where it runs.');
    const wrong = await cflat.check(s.name, s.text);
    const { problems } = await chrome.storage.local.get({ problems: {} });
    delete problems[scripts[at].name];
    scripts[at] = s;
    await chrome.storage.local.set({ scripts, problems });
    await show(at);
    say(wrong ? 'Saved, but it has a mistake:\n' + wrong : 'Saved. Load the page again to see it run.');
};

chrome.storage.local.get({ scripts: [] }).then(got => {
    scripts = got.scripts;
    const url = new URLSearchParams(location.search).get('for');
    const fits = scripts.findIndex(s => url && matches(s.where, url));
    show(fits >= 0 ? fits : scripts.length ? 0 : -1);
});
