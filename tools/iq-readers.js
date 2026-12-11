/*
 * IQ capture readers for LR2021 captures.
 * Pure functions, no DOM: usable from the viewer page and from node tests.
 * Returns { fmt: 'iq16'|'iq8', iq: Int16Array|Int8Array, fs, centerHz, datetime,
 *           meta (SigMF object|null), drops: [{sample,count}], segments: [{sample,datetime}],
 *           source: 'wav'|'sigmf'|'raw' }.
 * fmt describes the interleaved I/Q samples: iq16 = signed 16-bit pairs,
 * iq8 = signed 8-bit pairs. 8-bit unsigned sources (WAV PCM8, cu8) are undone
 * to signed (-128) because the WAV writer stored int8 as value+128.
 */
(function (root) {
  'use strict';
  const td = new TextDecoder('utf-8');

  function str(dv, off, n) {
    let s = '';
    for (let i = 0; i < n; i++) s += String.fromCharCode(dv.getUint8(off + i));
    return s;
  }
  function systime(dv, off) {
    const w = [];
    for (let i = 0; i < 8; i++) w.push(dv.getUint16(off + 2 * i, true));
    const [year, month, , day, hour, min, sec, ms] = w;
    const p = (x) => String(x).padStart(2, '0');
    return { year, month, day, hour, min, sec, ms,
             iso: `${year}-${p(month)}-${p(day)}T${p(hour)}:${p(min)}:${p(sec)}.${String(ms).padStart(3, '0')}Z` };
  }
  function f32toi16arr(fa) {
    const out = new Int16Array(fa.length);
    for (let i = 0; i < fa.length; i++) {
      const v = fa[i] < -1 ? -1 : fa[i] > 1 ? 1 : fa[i];
      out[i] = Math.max(-32768, Math.min(32767, Math.round(v * 32768)));
    }
    return out;
  }
  function f32toi16(buf, off, len) {
    const n = Math.floor(len / 4) * 4;
    return f32toi16arr(new Float32Array(buf, off, n / 4));
  }
  function dropsOf(meta) {
    return ((meta && meta.annotations) || [])
      .filter(a => a['core:label'] === 'drop')
      .map(a => ({ sample: a['core:sample_start'] || 0, count: a['core:sample_count'] || 0 }));
  }
  function segsOf(meta) {
    return ((meta && meta.captures) || []).map(c => ({ sample: c['core:sample_start'] || 0, datetime: c['core:datetime'] || null }));
  }
  function hints(name) {
    const m = /_fs([0-9.]+)_bw([0-9.]+)_f([0-9.]+)([MG]?)/i.exec(name || '');
    if (!m) return {};
    const fs = parseFloat(m[1]);
    let f = parseFloat(m[3]);
    if (m[4] === 'M') f *= 1e6; else if (m[4] === 'G') f *= 1e9;
    return { fs: isFinite(fs) ? fs : undefined, centerHz: isFinite(f) ? f : undefined, bw: parseFloat(m[2]) || undefined };
  }

  function parseWav(buf) {
    const dv = new DataView(buf);
    const tag = str(dv, 0, 4);
    if (tag !== 'RIFF' && tag !== 'RF64') throw new Error('not a WAV file');
    if (str(dv, 8, 4) !== 'WAVE') throw new Error('not a WAVE file');
    let off = 12, fmt = null, dataOff = -1, dataSize = 0, ds64 = null, auxi = null, sigm = null;
    while (off + 8 <= buf.byteLength) {
      const id = str(dv, off, 4);
      const sz = dv.getUint32(off + 4, true);
      const body = off + 8;
      if (id === 'ds64') {
        ds64 = { data: Number(dv.getBigUint64(body + 8, true)) };
      } else if (id === 'fmt ') {
        fmt = { format: dv.getUint16(body, true), ch: dv.getUint16(body + 2, true),
                rate: dv.getUint32(body + 4, true), bits: dv.getUint16(body + 14, true) };
      } else if (id === 'data') {
        dataOff = body;
        dataSize = (sz === 0xFFFFFFFF && ds64) ? ds64.data : sz;
      } else if (id === 'auxi') {
        auxi = { start: systime(dv, body), stop: systime(dv, body + 16), freq: dv.getInt32(body + 32, true),
                 ad: dv.getInt32(body + 36, true), bw: dv.getInt32(body + 44, true) };
      } else if (id === 'sigm') {
        sigm = JSON.parse(td.decode(new Uint8Array(buf, body, sz)));
      }
      const adv = (id === 'data' && sz === 0xFFFFFFFF && ds64) ? dataSize : sz;
      off = body + adv + (adv & 1);
    }
    if (!fmt || dataOff < 0) throw new Error('WAV missing fmt/data');
    if (dataSize > buf.byteLength - dataOff) dataSize = buf.byteLength - dataOff;
    let fmtOut, iq;
    if (fmt.format === 3 && fmt.bits === 32) { iq = f32toi16(buf, dataOff, dataSize); fmtOut = 'iq16'; }
    else if (fmt.format === 1 && fmt.bits === 16) { iq = new Int16Array(buf.slice(dataOff, dataOff + (dataSize & ~1))); fmtOut = 'iq16'; }
    else if (fmt.format === 1 && fmt.bits === 8) {
      const u = new Uint8Array(buf, dataOff, dataSize);
      iq = new Int8Array(dataSize);
      for (let i = 0; i < dataSize; i++) iq[i] = u[i] - 128;
      fmtOut = 'iq8';
    } else throw new Error('unsupported WAV format ' + fmt.format + '/' + fmt.bits);
    const g = (sigm && sigm.global) || {};
    return {
      fmt: fmtOut, iq,
      fs: g['core:sample_rate'] || fmt.rate,
      centerHz: g['core:frequency'] || (auxi ? auxi.freq : null),
      datetime: g['core:datetime'] || (auxi ? auxi.start.iso : null),
      meta: sigm, drops: dropsOf(sigm), segments: segsOf(sigm), source: 'wav'
    };
  }

  function iqFor(dt, buf) {
    if (dt === 'ci16_le') return { fmt: 'iq16', iq: new Int16Array(buf) };
    if (dt === 'ci8') return { fmt: 'iq8', iq: new Int8Array(buf) };
    if (dt === 'cu8') {
      const u = new Uint8Array(buf), a = new Int8Array(u.length);
      for (let i = 0; i < u.length; i++) a[i] = u[i] - 128;
      return { fmt: 'iq8', iq: a };
    }
    if (dt === 'cf32_le') return { fmt: 'iq16', iq: f32toi16arr(new Float32Array(buf)) };
    throw new Error('unsupported SigMF datatype ' + dt);
  }
  function parseSigmf(meta, data) {
    const g = (meta && meta.global) || {};
    const q = iqFor(g['core:datatype'], data);
    return {
      fmt: q.fmt, iq: q.iq, fs: g['core:sample_rate'] || null,
      centerHz: g['core:frequency'] || null, datetime: g['core:datetime'] || null,
      meta, drops: dropsOf(meta), segments: segsOf(meta), source: 'sigmf'
    };
  }
  function parseSigmfTar(buf) {
    const u = new Uint8Array(buf);
    let off = 0, meta = null, data = null;
    while (off + 512 <= u.length) {
      const name = td.decode(u.subarray(off, off + 100)).replace(/\0.*$/, '');
      if (!name) break;
      const size = parseInt(td.decode(u.subarray(off + 124, off + 136)).replace(/\0.*$/, '').trim() || '0', 8) || 0;
      const body = off + 512;
      if (/\.sigmf-meta$/.test(name)) meta = JSON.parse(td.decode(u.subarray(body, body + size)));
      if (/\.sigmf-data$/.test(name)) data = buf.slice(body, body + size);
      off += 512 + Math.ceil(size / 512) * 512;
    }
    if (!meta || !data) throw new Error('sigmf tar missing meta/data');
    return parseSigmf(meta, data);
  }
  function parseRaw(name, buf) {
    const n = (name || '').toLowerCase();
    let fmt, iq;
    if (/\.(cs16|iq16)$/.test(n)) { iq = new Int16Array(buf.slice(0, buf.byteLength & ~1)); fmt = 'iq16'; }
    else if (/\.(cs8|iq8)$/.test(n)) { iq = new Int8Array(buf.slice(0)); fmt = 'iq8'; }
    else if (/\.cu8$/.test(n)) {
      const u = new Uint8Array(buf), a = new Int8Array(u.length);
      for (let i = 0; i < u.length; i++) a[i] = u[i] - 128;
      iq = a; fmt = 'iq8';
    } else if (/\.(cf32|cfile|fc32)$/.test(n)) { iq = f32toi16arr(new Float32Array(buf)); fmt = 'iq16'; }
    else throw new Error('unrecognised raw capture extension');
    const h = hints(name);
    return { fmt, iq, fs: h.fs || null, centerHz: h.centerHz || null, datetime: null,
             meta: null, drops: [], segments: [], source: 'raw' };
  }
  function parse(name, buf) {
    const head = new Uint8Array(buf, 0, Math.min(12, buf.byteLength));
    const magic = String.fromCharCode(head[0] || 0, head[1] || 0, head[2] || 0, head[3] || 0);
    if (magic === 'RIFF' || magic === 'RF64') return parseWav(buf);
    if (/\.sigmf$/i.test(name || '')) return parseSigmfTar(buf);
    if (buf.byteLength > 262 && td.decode(new Uint8Array(buf, 257, 5)) === 'ustar') return parseSigmfTar(buf);
    return parseRaw(name, buf);
  }

  root.IQReaders = { parse, parseWav, parseSigmf, parseSigmfTar, parseRaw, hints };
  if (typeof module !== 'undefined' && module.exports) module.exports = root.IQReaders;
})(typeof globalThis !== 'undefined' ? globalThis : this);
