// Offline check of the issue zip cleanup: node .github/zip-cleanup/test-strip-zips.js
'use strict';
const assert = require('assert');
const { strip, numberList, NOTE } = require('./strip-zips.js');

const url = 'https://github.com/user-attachments/files/36396732/sim-qvfr-report-20261215-181047.zip';

// The issue form's shape: a heading, the zip link, more text after it.
let s = strip(`### Steps to reproduce\n\n[sim-qvfr-report-20261215-181047.zip](${url})\n\nThen it crashed.`);
assert.deepStrictEqual(s.removed, [url]);
assert.strictEqual(s.text, `### Steps to reproduce\n\n${NOTE}\n\nThen it crashed.`);
assert.strictEqual(s.onlyZips, false);

// A comment that is only zips (two links, a bare URL): deletable.
const old = 'https://github.com/Williem3/Sim-QVFR/files/123/sim-qvfr-logs-1.zip';
s = strip(`[a.zip](${url})\n- [b.zip](${old})\n${url}\n`);
assert.strictEqual(s.removed.length, 3);
assert.strictEqual(s.onlyZips, true);

// Pictures, other links and a zip on another site (not an upload) stay.
const keep = 'Screenshot ![x](https://github.com/user-attachments/assets/abc.png) and https://example.org/fix.zip';
s = strip(keep);
assert.strictEqual(s.text, keep);
assert.deepStrictEqual(s.removed, []);
assert.strictEqual(s.onlyZips, false);
assert.deepStrictEqual(strip(null), { text: '', removed: [], onlyZips: false });

assert.deepStrictEqual(numberList('17, 32 37,,x 0'), [17, 32, 37]);
console.log('strip-zips: all checks passed');
