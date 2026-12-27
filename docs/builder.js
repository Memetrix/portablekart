// Coordinates the build: this page's workers turn the player's own dump into the finished game folder.
// Nothing is uploaded. Steps: check the dump, translate its program to C (Python), compile (GCC), link, pack.
/* global PK */
class Builder {
  constructor(onProgress) {
    this.onProgress = onProgress;
    this.workers = new Set();
    this.stopped = false;
  }

  stop() {
    this.stopped = true;
    for (const w of this.workers) w.terminate();
    this.workers.clear();
    if (this.abort) this.abort(new DOMException('Cancelled', 'AbortError'));
  }

  // One job in a worker of its own. The compiler keeps its memory until its worker ends, so each file gets a new one.
  job(script, message, transfer, onNote) {
    return new Promise((resolve, reject) => {
      if (this.stopped) return reject(new DOMException('Cancelled', 'AbortError'));
      const w = new Worker(script, { type: script === 'translate-worker.js' ? 'module' : 'classic' });
      this.workers.add(w);
      const done = (f, v) => { w.terminate(); this.workers.delete(w); f(v); };
      w.onmessage = ({ data }) => {
        if (data.note) { if (onNote) onNote(data.note); return; }
        if (data.error) done(reject, new Error(data.error));
        else done(resolve, data.result);
      };
      w.onerror = e => { e.preventDefault(); done(reject, new Error(e.message || 'A build step stopped.')); };
      w.postMessage(message, transfer || []);
    });
  }

  async load(name, onBytes) {
    const [size, sha] = PK.files[name];
    const r = await fetch(name + '?h=' + sha.slice(0, 12));
    if (!r.ok) throw new Error('Could not download ' + name + ' (' + r.status + '). Check your connection and try again.');
    const out = new Uint8Array(size);
    const reader = r.body.getReader();
    let n = 0;
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (n + value.length > size) throw new Error(name + ' is not the expected file. Reload the page.');
      out.set(value, n);
      n += value.length;
      onBytes(value.length);
    }
    if (n !== size || await hex('SHA-256', out) !== sha) throw new Error(name + ' did not download correctly. Reload the page.');
    return out;
  }

  // game: which of PK.games the dump is
  async run(rom, game) {
    const cancelled = new Promise((_, reject) => { this.abort = reject; });
    cancelled.catch(() => {});
    return Promise.race([this.build(rom, game), cancelled]);
  }

  async build(rom, game) {
    const say = this.onProgress;
    // 1. the tools
    const names = Object.keys(PK.files).filter(n => !n.startsWith('kit/') || n === game.kit);
    const total = names.reduce((s, n) => s + PK.files[n][0], 0);
    let got = 0;
    say(0, 'Getting the tools…');
    const parts = await Promise.all(names.map(n => this.load(n, k => { got += k; say(8 * got / total, 'Getting the tools…'); })));
    const file = Object.fromEntries(names.map((n, i) => [n, parts[i]]));
    const kit = untar(await gunzip(file[game.kit]));
    const wasm = {};
    for (const t of ['cc1', 'as', 'ld', 'fixup', 'strip']) wasm[t] = await WebAssembly.compile(file['tools/' + t + '.wasm']);

    // 2. the dump's program, translated to C
    say(8, 'Reading your dump…');
    const py = Object.fromEntries(Object.entries(kit).filter(([k]) => k.startsWith('recomp/')));
    let step = 0;
    const gen = await this.job('translate-worker.js', { rom, py }, [], () => {
      step++;
      say(8 + 27 * (1 - Math.exp(-step / 8)), 'Translating…');
    });

    // 3. compile
    const units = Object.keys(gen).filter(n => n.endsWith('.c'));
    const weight = n => gen[n].length;
    const queue = units.slice().sort((a, b) => weight(b) - weight(a));
    const all = units.reduce((s, n) => s + weight(n), 0);
    const cores = navigator.hardwareConcurrency || 4;
    const memory = navigator.deviceMemory || 8; // (GB; Firefox and Safari do not say)
    // (a phone or tablet closes a page that takes too much memory, and one file can take 800 MB: one at a time there.
    // A computer that runs out of memory swaps and hardly moves, so six files at once only where there is plenty.)
    const hand = /iPhone|iPad|Android/.test(navigator.userAgent) || /Macintosh/.test(navigator.userAgent) && navigator.maxTouchPoints > 1;
    const lanes = Math.max(1, Math.min(hand || memory <= 4 ? 1 : memory <= 8 ? 3 : 6, cores - 1, queue.length));
    const headers = Object.fromEntries(Object.entries(kit).filter(([k]) => /^(gi|si|gen_h)\//.test(k)));
    headers['gen/funcs.h'] = gen['funcs.h'];
    const objects = {};
    const part = {}, failed = []; // (part: how far each file is, 0 to 1)
    let heard = performance.now();
    const label = () => performance.now() - heard > 180e3
      ? 'No sign of progress for ' + Math.floor((performance.now() - heard) / 60e3) + ' minutes. This device may be short of memory: close other tabs and programs, or try another computer.'
      : 'Compiling, ' + Object.keys(objects).length + ' of ' + units.length + '…';
    const info = () => ({ done: Object.keys(objects).length, lanes: Math.min(lanes, units.length - Object.keys(objects).length) });
    const tell = () => say(35 + 57 * units.reduce((s, n) => s + weight(n) * (part[n] || 0), 0) / all, label(), info());
    const compile = async n => {
      const input = { name: n, source: gen[n], headers, cc1: wasm.cc1, as: wasm.as };
      objects[n] = await this.job('compile-worker.js', input, [], f => { heard = performance.now(); part[n] = Math.max(part[n] || 0, f); tell(); });
      heard = performance.now(); part[n] = 1; tell();
    };
    tell();
    const lane = async () => {
      while (queue.length) {
        const n = queue.shift();
        try { await compile(n); } catch (e) { if (this.stopped) throw e; failed.push(n); }
      }
    };
    const watch = setInterval(() => { if (this.stopped) clearInterval(watch); else tell(); }, 10e3);
    try {
      await Promise.all(Array.from({ length: lanes }, lane));
      for (const n of failed) await compile(n); // (a worker short of memory: once more, alone)
    } finally { clearInterval(watch); }

    // 4. link and pack
    say(93, 'Linking…');
    const elf = await this.job('link-worker.js', {
      objects, ld: wasm.ld, fixup: wasm.fixup, strip: wasm.strip,
      files: Object.fromEntries(Object.entries(kit).filter(([k]) => /^(rt|lib|crt)\//.test(k)))
    });
    say(97, 'Packing…');
    const eboot = packPbp([kit['pack/PARAM.SFO'], kit['pack/ICON0.PNG'], null, null, kit['pack/PIC1.PNG'], null, elf, null]);
    const sha = await hex('SHA-256', eboot);
    if (sha !== game.eboot) throw new Error('The finished program does not match the release (' + sha.slice(0, 12) + '). Reload the page and try again.');
    return [['EBOOT.PBP', eboot], ['net.prx', kit['pack/net.prx']], ['pk_nodes.txt', kit['pack/pk_nodes.txt']], ['mkds.nds', rom]];
  }
}

async function hex(algorithm, bytes) {
  const d = new Uint8Array(await crypto.subtle.digest(algorithm, bytes));
  return Array.from(d, b => b.toString(16).padStart(2, '0')).join('');
}

async function gunzip(bytes) {
  // (a server may already have undone the .gz)
  if (bytes[0] !== 0x1F || bytes[1] !== 0x8B) return bytes;
  const s = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
  return new Uint8Array(await new Response(s).arrayBuffer());
}

function untar(b) {
  const out = {}, text = (o, n) => new TextDecoder().decode(b.subarray(o, o + n)).replace(/\0.*$/s, '');
  for (let p = 0; p + 512 <= b.length && b[p];) {
    const size = parseInt(text(p + 124, 12), 8) || 0;
    if (b[p + 156] === 0x30 || b[p + 156] === 0) out[text(p, 100)] = b.slice(p + 512, p + 512 + size);
    p += 512 + Math.ceil(size / 512) * 512;
  }
  return out;
}

function packPbp(parts) {
  const size = 40 + parts.reduce((s, p) => s + (p ? p.length : 0), 0);
  const out = new Uint8Array(size), v = new DataView(out.buffer);
  out.set([0, 0x50, 0x42, 0x50]);
  v.setUint32(4, 0x10000, true);
  let o = 40;
  parts.forEach((p, i) => { v.setUint32(8 + 4 * i, o, true); if (p) { out.set(p, o); o += p.length; } });
  return out;
}

const CRC = (() => { const t = new Uint32Array(256); for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ c >>> 1 : c >>> 1; t[i] = c; } return t; })();
function crc32(b) { let c = ~0; for (let i = 0; i < b.length; i++) c = CRC[(c ^ b[i]) & 255] ^ c >>> 8; return ~c >>> 0; }

const home = game => ['PSP', 'GAME', game.folder];

// The finished game put straight on the PSP or its memory card: the root, or the PSP or GAME folder in it, was chosen.
// Only the game's own files are written, each swapped in whole; saves, settings and an edited server list stay.
async function putOnPsp(root, game, files, say) {
  const HOME = home(game);
  let dir = root, at = 1;
  try {
    dir = await root.getDirectoryHandle('PSP'); // (first: a card can be called PSP too)
  } catch (e) {
    if (e.name !== 'NotFoundError' && e.name !== 'TypeMismatchError') throw e;
    at = HOME.indexOf(root.name.toUpperCase()) + 1;
    if (!at) throw Object.assign(new Error('There is no PSP folder in “' + root.name + '”. Choose the memory card or the PSP itself.'), { name: 'NotPsp' });
  }
  for (const name of HOME.slice(at)) dir = await dir.getDirectoryHandle(name, { create: true });
  const all = files.reduce((s, [, data]) => s + data.length, 0);
  let done = 0;
  for (const [name, data] of files) {
    say(Math.floor(100 * done / all), name);
    let old = null;
    try { old = await (await dir.getFileHandle(name)).getFile(); } catch (e) { if (e.name !== 'NotFoundError') throw e; }
    const keep = old && (name === 'pk_nodes.txt' || old.size === data.length && await hex('SHA-1', new Uint8Array(await old.arrayBuffer())) === await hex('SHA-1', data));
    if (!keep) {
      const handle = await dir.getFileHandle(name, { create: true }), out = await handle.createWritable();
      try {
        for (let p = 0; p < data.length; p += 1 << 20) {
          await out.write(data.subarray(p, p + (1 << 20)));
          say(Math.floor(100 * (done + Math.min(p + (1 << 20), data.length)) / all), name);
        }
        await out.close();
      } catch (e) { await out.abort().catch(() => {}); throw e; }
      if ((await handle.getFile()).size !== data.length) throw new Error(name + ' was not written whole.');
    }
    done += data.length;
  }
}

// An uncompressed ZIP.
function zip(entries) {
  const out = [], central = [];
  let at = 0;
  for (const [name, data] of entries) {
    const n = new TextEncoder().encode(name), h = new DataView(new ArrayBuffer(30)), c = new DataView(new ArrayBuffer(46)), crc = crc32(data);
    h.setUint32(0, 0x04034B50, true); h.setUint16(4, 20, true); h.setUint16(12, 0x5C21, true);
    h.setUint32(14, crc, true); h.setUint32(18, data.length, true); h.setUint32(22, data.length, true); h.setUint16(26, n.length, true);
    c.setUint32(0, 0x02014B50, true); c.setUint16(4, 20, true); c.setUint16(6, 20, true); c.setUint16(14, 0x5C21, true);
    c.setUint32(16, crc, true); c.setUint32(20, data.length, true); c.setUint32(24, data.length, true); c.setUint16(28, n.length, true); c.setUint32(42, at, true);
    out.push(h.buffer, n, data); central.push(c.buffer, n);
    at += 30 + n.length + data.length;
  }
  const size = central.reduce((s, x) => s + x.byteLength, 0), e = new DataView(new ArrayBuffer(22));
  e.setUint32(0, 0x06054B50, true); e.setUint16(8, entries.length, true); e.setUint16(10, entries.length, true); e.setUint32(12, size, true); e.setUint32(16, at, true);
  return new Blob([...out, ...central, e.buffer], { type: 'application/zip' });
}
