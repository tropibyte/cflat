# C♭ in the browser: an extension for Chrome

It does two things:

- **Pages with C♭ in them** work, also if they don't bring `cflat.js`: `<script type="text/cflat">` is enough.
- **Your own scripts** run on the pages that you choose. They are written in C♭, with `import page;` for what is on the page. Click the extension's button to write one.

## Installing it

1. Open `chrome://extensions`, and turn on **Developer mode** (top right).
2. **Load unpacked**, and choose this folder.
3. For files on your own disk, turn on **Allow access to file URLs** in the extension's details.

## An example

```
import page;
fn main() {                                             // runs when the page is there
    while page.count(".ad") > 0 { page.remove(".ad"); } // takes away everything of the class `ad`
    page.add("body", "p", format("{} links on this page", page.count("a")));
}
```

Saving checks the script. What goes wrong when it runs is in the browser's console (F12), and next to the script.

## Good to know

- **It asks for access to every site**, because it has to look whether there is C♭ on a page, and your scripts can be for any. It sends nothing anywhere: everything is in this folder, and your scripts are in your browser.
- **Your scripts run next to the page**, in a world of their own. They see and change what is on it, and the page's JavaScript can't see them.
- **Some sites don't allow it.** A site can forbid WebAssembly with its security policy (Content-Security-Policy), and Chrome then forbids it to extensions there too. The script says so. The extension doesn't touch a site's policy.
- **Tested** in Chrome only. Other browsers that are made of Chromium should take it; Firefox needs changes.

`cflat.js` here is a copy of `web/cflat.js`, which `lib/web/build.py` makes.
