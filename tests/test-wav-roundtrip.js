// Round-trip test: read the WAVs written by the real C writer (test_wav_roundtrip.c)
// back through iq-readers.js. Run after the C test: node test-wav-roundtrip.js
'use strict';
const assert = require('assert');
const fs = require('fs');
const IQ = require('../tools/iq-readers.js');

const DIR = (process.env.WAV_DIR || process.argv[2] || '.').replace(/[\\/]?$/, '/');
function ab(p) { const b = fs.readFileSync(p); return b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength); }

// 16-bit source2
{
  const r = IQ.parseWav(ab(DIR + 'synth16.wav'));
  assert.strictEqual(r.fmt, 'iq16');
  assert.deepStrictEqual(Array.from(r.iq), [0, 1, -1, 1000, -1000, 32767, -32768, 42]);
  assert.strictEqual(r.fs, 1000000);
  assert.strictEqual(r.centerHz, 869525000);
  assert.strictEqual(r.drops.length, 1); assert.deepStrictEqual(r.drops[0], { sample: 100, count: 7 });
  assert.strictEqual(r.segments.length, 2); assert.strictEqual(r.segments[1].sample, 5000);
  assert.ok(r.segments[1].datetime);
  assert.strictEqual(r.meta.global['core:datatype'], 'ci16_le');
  assert.strictEqual(r.meta.global['lr2021:route'], 'source2');
  assert.strictEqual(r.meta.global['core:frequency'], 869525000);
  console.log('ok C-writer int16 -> iq-readers');
}
// 8-bit source2 (stored +128 as cu8)
{
  const r = IQ.parseWav(ab(DIR + 'synth8.wav'));
  assert.strictEqual(r.fmt, 'iq8');
  assert.deepStrictEqual(Array.from(r.iq), [-128, -127, -1, 0, 1, 127]);
  assert.strictEqual(r.meta.global['core:datatype'], 'cu8');
  assert.strictEqual(r.centerHz, 869525000);
  assert.strictEqual(r.drops[0].count, 7);
  console.log('ok C-writer int8/cu8 -> iq-readers');
}
console.log('\n2 writer->reader round-trips passed');
