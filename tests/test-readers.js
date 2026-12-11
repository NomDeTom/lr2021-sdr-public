// Node tests for iq-readers.js: generate known captures, parse, assert round-trip.
// Run: node test-readers.js   (exit 0 = pass)
'use strict';
const assert = require('assert');
const IQ = require('../tools/iq-readers.js');

function bytesOf(ta) { return new Uint8Array(ta.buffer, ta.byteOffset, ta.byteLength); }
function systimeBytes(year, month, day, hour, min, sec, ms) {
  const w = [year, month, 0, day, hour, min, sec, ms];
  const out = new Uint8Array(16);
  w.forEach((v, i) => { out[2 * i] = v & 0xff; out[2 * i + 1] = (v >> 8) & 0xff; });
  return out;
}

// Build a WAV in the writer's layout: 4096 header (RIFF/RF64 + JUNK + fmt + data id),
// payload at 4096, then auxi and sigm chunks.
function mkWav(o) {
  const bits = o.bits, format = o.format || 1, rate = o.rate;
  const samples = o.samples;              // interleaved I/Q components
  const bps = bits / 8;
  const blockAlign = 2 * bps;
  const byteRate = rate * blockAlign;
  const datatype = o.datatype || (bits === 16 ? 'ci16_le' : bits === 8 ? 'ci8' : 'cf32_le');
  const meta = { global: {
      'core:datatype': datatype, 'core:sample_rate': o.fsExact || rate,
      'core:frequency': o.center, 'core:datetime': '2026-12-08T19:00:00Z', 'core:hw': 'test' },
    captures: o.segs || [{ 'core:sample_start': 0 }],
    annotations: o.drops || [] };
  const sigmBytes = new TextEncoder().encode(JSON.stringify(meta));
  const dataBytes = samples.length * bps;
  const hasSigm = !o.nosigm;
  const sigmLen = hasSigm ? sigmBytes.length + (sigmBytes.length & 1) : 0;
  const trailing = (8 + 52) + (hasSigm ? 8 + sigmLen : 0);
  const total = 4096 + dataBytes + trailing;
  const ab = new ArrayBuffer(total), dv = new DataView(ab), u8 = new Uint8Array(ab);
  const wstr = (off, s) => { for (let i = 0; i < s.length; i++) u8[off + i] = s.charCodeAt(i); };
  if (o.rf64) {
    wstr(0, 'RF64'); dv.setUint32(4, 0xFFFFFFFF, true); wstr(8, 'WAVE');
    wstr(12, 'ds64'); dv.setUint32(16, 28, true);
    dv.setBigUint64(20, BigInt(total - 8), true); dv.setBigUint64(28, BigInt(dataBytes), true);
    dv.setBigUint64(36, BigInt(Math.floor(dataBytes / blockAlign)), true); dv.setUint32(44, 0, true);
    wstr(48, 'JUNK'); dv.setUint32(52, 4008, true);
  } else {
    wstr(0, 'RIFF'); dv.setUint32(4, total - 8, true); wstr(8, 'WAVE');
    wstr(12, 'JUNK'); dv.setUint32(16, 4044, true);
  }
  wstr(4064, 'fmt '); dv.setUint32(4068, 16, true);
  dv.setUint16(4072, format, true); dv.setUint16(4074, 2, true);
  dv.setUint32(4076, rate, true); dv.setUint32(4080, byteRate, true);
  dv.setUint16(4084, blockAlign, true); dv.setUint16(4086, bits, true);
  wstr(4088, 'data'); dv.setUint32(4092, o.rf64 ? 0xFFFFFFFF : dataBytes, true);
  if (bits === 8) { const b = new Uint8Array(samples.length); for (let i=0;i<samples.length;i++) b[i]=(samples[i]+128)&0xff; u8.set(b,4096); }
  else u8.set(bytesOf(samples), 4096);
  let off = 4096 + dataBytes;
  // Hand-written SDR#/HDSDR auxi: start SYSTEMTIME(16), stop SYSTEMTIME(16),
  // int32 CenterFreq at 32, then ADFrequency, IFFrequency, Bandwidth, IQOffset.
  wstr(off, 'auxi'); dv.setUint32(off + 4, 52, true);
  u8.set(systimeBytes(2026, 12, 8, 19, 0, 0, 0), off + 8);
  u8.set(systimeBytes(2026, 12, 8, 19, 0, 6, 0), off + 24);
  dv.setInt32(off + 40, o.center, true);
  dv.setInt32(off + 44, Math.round(o.rate), true);
  dv.setInt32(off + 48, 0, true);
  dv.setInt32(off + 52, 250000, true);
  dv.setInt32(off + 56, 0, true);
  off += 8 + 52;
  if (hasSigm) {
    wstr(off, 'sigm'); dv.setUint32(off + 4, sigmBytes.length, true);
    u8.set(sigmBytes, off + 8); if (sigmBytes.length & 1) u8[off + 8 + sigmBytes.length] = 0;
  }
  return ab;
}

function mkSigmfTar(metaObj, dataBytes) {
  const meta = new TextEncoder().encode(JSON.stringify(metaObj));
  const files = [['cap.sigmf-meta', meta], ['cap.sigmf-data', new Uint8Array(dataBytes)]];
  const blocks = files.map(([n, b]) => { const h = new Uint8Array(512);
    h.set(new TextEncoder().encode(n), 0); h.set(new TextEncoder().encode(b.length.toString(8).padStart(11, '0')), 124);
    h.set(new TextEncoder().encode('ustar'), 257); return [h, b, Math.ceil(b.length / 512) * 512]; });
  const total = blocks.reduce((s, [, , pad]) => s + 512 + pad, 0) + 1024;
  const out = new Uint8Array(total); let off = 0;
  for (const [h, b, pad] of blocks) { out.set(h, off); out.set(b, off + 512); off += 512 + pad; }
  return out.buffer;
}

let n = 0;
function ok(name) { n++; console.log('ok', name); }

// 1. source2 int16 WAV
{
  const s = new Int16Array([0, 1, -1, 1000, -1000, 32767, -32768, 42]);
  const w = mkWav({ bits: 16, rate: 1000000, samples: s, center: 869525000,
    drops: [{ 'core:sample_start': 100, 'core:sample_count': 7, 'core:label': 'drop' }] });
  const r = IQ.parseWav(w);
  assert.strictEqual(r.fmt, 'iq16'); assert.deepStrictEqual(Array.from(r.iq), Array.from(s));
  assert.strictEqual(r.fs, 1000000); assert.strictEqual(r.centerHz, 869525000);
  assert.strictEqual(r.drops.length, 1); assert.strictEqual(r.drops[0].count, 7);
  assert.strictEqual(r.datetime, '2026-12-08T19:00:00Z'); ok('wav int16');
}
// 2. int8 stored +128 as WAV 8-bit -> parsed signed
{
  const s = new Int8Array([-128, -127, -1, 0, 1, 127]);
  const w = mkWav({ bits: 8, rate: 500000, samples: s, center: 869525000, datatype: 'cu8' });
  const r = IQ.parseWav(w);
  assert.strictEqual(r.fmt, 'iq8'); assert.deepStrictEqual(Array.from(r.iq), Array.from(s));
  assert.strictEqual(r.meta.global['core:datatype'], 'cu8'); ok('wav cu8 (int8 +128 undo)');
}
// 3. float32 WAV -> int16 scaled
{
  const f = new Float32Array([0, 0.5, -0.5, 1, -1]);
  const w = mkWav({ bits: 32, format: 3, rate: 250000, samples: f, center: 869525000 });
  const r = IQ.parseWav(w);
  assert.deepStrictEqual(Array.from(r.iq), [0, 16384, -16384, 32767, -32768]); ok('wav float32');
}
// 4. RF64 uses ds64 data size
{
  const s = new Int16Array([7, -7, 9, -9]);
  const w = mkWav({ bits: 16, rate: 1000000, samples: s, center: 869525000, rf64: true });
  const r = IQ.parseWav(w);
  assert.deepStrictEqual(Array.from(r.iq), Array.from(s)); assert.strictEqual(r.fs, 1000000);
  assert.strictEqual(r.centerHz, 869525000); ok('rf64 ds64');
}
// 5. SigMF pair, ci16
{
  const s = new Int16Array([3, -3, 5, -5]);
  const meta = { global: { 'core:datatype': 'ci16_le', 'core:sample_rate': 1000000, 'core:frequency': 869525000 }, annotations: [{ 'core:sample_start': 2, 'core:sample_count': 4, 'core:label': 'drop' }] };
  const r = IQ.parseSigmf(meta, s.buffer.slice(0));
  assert.deepStrictEqual(Array.from(r.iq), Array.from(s)); assert.strictEqual(r.drops[0].count, 4); ok('sigmf pair ci16');
}
// 6. SigMF tar
{
  const s = new Int16Array([11, -11, 22, -22]);
  const meta = { global: { 'core:datatype': 'ci16_le', 'core:sample_rate': 500000, 'core:frequency': 869525000 } };
  const r = IQ.parseSigmfTar(mkSigmfTar(meta, bytesOf(s)));
  assert.deepStrictEqual(Array.from(r.iq), Array.from(s)); assert.strictEqual(r.fs, 500000); ok('sigmf tar');
}
// 7. raw raws + hints + dispatch
{
  const s = new Int16Array([1, -1, 2, -2]);
  assert.deepStrictEqual(Array.from(IQ.parseRaw('a.cs16', s.buffer).iq), Array.from(s));
  const u = new Uint8Array([0, 128, 255]);
  assert.deepStrictEqual(Array.from(IQ.parseRaw('a.cu8', u.buffer).iq), [-128, 0, 127]);
  const f = new Float32Array([0, 1, -1]);
  assert.deepStrictEqual(Array.from(IQ.parseRaw('a.cf32', f.buffer).iq), [0, 32767, -32768]);
  const h = IQ.parseRaw('x_fs500000_bw250000_f869.525M.cs16', s.buffer);
  assert.strictEqual(h.fs, 500000); assert.strictEqual(Math.round(h.centerHz), 869525000);
  assert.strictEqual(IQ.parse('cap.wav', mkWav({ bits: 16, rate: 1000000, samples: s, center: 869525000 })).source, 'wav');
  ok('raw + hints + dispatch');
}
// 8. SDR#-layout auxi header (hand-written), no sigm chunk
{
  const s = new Int16Array([5, -5, 6, -6]);
  const w = mkWav({ bits: 16, rate: 1000000, samples: s, center: 869525000, nosigm: true });
  const r = IQ.parseWav(w);
  assert.strictEqual(r.centerHz, 869525000);
  assert.strictEqual(r.datetime, '2026-12-08T19:00:00.000Z');
  assert.strictEqual(r.meta, null); assert.strictEqual(r.source, 'wav'); ok('SDR# auxi layout');
}
// 9. per-segment datetimes come from the SigMF entry
{
  const s = new Int16Array([0, 0, 1, 1]);
  const segs = [{ 'core:sample_start': 0, 'core:datetime': '2026-12-08T19:00:00Z' },
                { 'core:sample_start': 1000000, 'core:datetime': '2026-12-08T19:00:01Z' }];
  const w = mkWav({ bits: 16, rate: 1000000, samples: s, center: 869525000, segs });
  const r = IQ.parseWav(w);
  assert.strictEqual(r.segments.length, 2);
  assert.strictEqual(r.segments[1].datetime, '2026-12-08T19:00:01Z'); ok('segment datetimes');
}
console.log('\n' + n + ' reader tests passed');
