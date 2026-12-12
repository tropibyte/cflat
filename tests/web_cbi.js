#!/usr/bin/env node
// cbi on web/cflat.js, in Node: for running the test suite through the WebAssembly version.
//     python3 tests/run_tests.py --cbi tests/web_cbi.js
'use strict';
const fs = require('fs'), path = require('path');
const { Program, CflatError } = require(path.join(__dirname, '..', 'web', 'cflat.js'));

(async () => {
    const tree = process.argv[2] === '--tree', args = process.argv.slice(tree ? 3 : 2);
    const p = await Program.create({
        output: t => fs.writeSync(1, t),
        read: f => { try { return fs.readFileSync(f); } catch { return null; } },
    });
    p.setLimit(0);
    try {
        if (tree) { fs.writeSync(1, p.tree(args[0])); return; }
        p.loadFile(args[0]);
        if (!p.has('main')) { fs.writeSync(2, `error: \`${args[0]}\` has no \`fn main\`\n`); process.exitCode = 1; return; }
        process.exitCode = p.main(args);
    } catch (e) {
        if (!(e instanceof CflatError)) throw e;
        fs.writeSync(2, (e.status === 'error' ? 'error: ' : '') + e.message + '\n');
        process.exitCode = e.status === 'panic' ? 101 : 1;
    }
})();
