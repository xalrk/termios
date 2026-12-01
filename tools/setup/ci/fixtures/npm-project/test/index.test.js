'use strict';
const test = require('node:test');
const assert = require('node:assert');
const { describeRelease, newest } = require('..');

test('describes a release', () => {
  assert.strictEqual(describeRelease('3.24.2', '2d'), '3.24 (2 days old)');
});

test('picks the newest valid version', () => {
  assert.strictEqual(newest(['1.2.3', 'x', '1.10.0', '1.9.9']), '1.10.0');
});

test('rejects an invalid version', () => {
  assert.throws(() => describeRelease('nope', '1h'), /invalid version/);
});
