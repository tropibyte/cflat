#!/usr/bin/env node
// cbi by way of `cbc web`, in Node: for running the test suite through programs that are compiled for a web page.
//     python3 tests/run_tests.py --cbi tests/web_compiled.js
// It needs zig (pip install ziglang). PYTHON says which Python has it.
'use strict';
const fs = require('fs'), os = require('os'), path = require('path'), { spawnSync } = require('child_process');
const cbc = (...args) => spawnSync(process.env.PYTHON || 'python3', [path.join(__dirname, '..', 'cbc.py'), ...args], { encoding: 'utf8', maxBuffer: 1 << 28 });

(async () => {
    if (process.argv[2] === '--tree') {                    // there is only one checker here
        const p = cbc('tree', process.argv[3]);
        fs.writeSync(1, p.stdout); fs.writeSync(2, p.stderr);
        process.exitCode = p.status;
        return;
    }
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cflat-')), js = path.join(dir, 'out.js');
    try {
        const p = cbc('web', process.argv[2], '-o', js);
        if (p.status) { fs.writeSync(2, p.stderr); process.exitCode = p.status; return; }
        const { create, CflatError } = require(js), program = await create({ output: t => fs.writeSync(1, t) });
        if (!program.has('main')) { fs.writeSync(2, `error: \`${process.argv[2]}\` has no \`fn main\`\n`); process.exitCode = 1; return; }
        try {
            process.exitCode = program.main();
        } catch (e) {
            if (!(e instanceof CflatError)) throw e;
            fs.writeSync(2, (e.status === 'error' ? 'error: ' : '') + e.message + '\n');
            process.exitCode = e.status === 'panic' ? 101 : 1;
        }
    } finally {
        fs.rmSync(dir, { recursive: true, force: true });
    }
})();
