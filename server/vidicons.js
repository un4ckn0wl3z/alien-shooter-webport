// Shop pictures for the web inventory, made at server start from the player's own game install (nothing from
// the game is stored in this repository): the game's sprite files (Vid/*.vid) are decoded and cropped, and kept
// in memory as PNGs.
//
// .vid layout (little endian), worked out from the files and the engine's software blitter (0x416860):
//   "RES " u32 size, then chunks:
//     "VID " "HEAD" u32 26: u32 flags, u32, u32, u32 directions, u16, u16, u16 frames, u16 width, u16 height
//     "PAL " u32 size: u32 flags, u32, u32, u32 1024, then 256 x (b, g, r, a)       (palette sprites only)
//     "DATA" u32 size: u32 flags, u32, u32 frames, then per frame: u32 size+4, u32 size, <size bytes>
//   A frame: u16 n, n x 3 u16, u16 first row, u16 rows, then per row: runs of (u8 skip, u8 count, pixels) until
//   a zero u16. Pixels: RGB565 (2 bytes) in truecolor sprites; palette menu pictures 1 index per pixel; palette
//   world sprites count u16 depths, then count indices (3 bytes per pixel). Which palette kind a file is shows in
//   whether its frames parse exactly to their end.
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const zlib = require('node:zlib');

function readVid(file) {
  const b = fs.readFileSync(file);
  if (b.toString('latin1', 0, 4) !== 'RES ') throw new Error('not a vid file');
  const v = { palette: null, frames: [], width: 0, height: 0 };
  let off = 8;
  const end = 8 + b.readUInt32LE(4);
  while (off + 8 <= end) {
    const tag = b.toString('latin1', off, off + 4);
    if (tag === 'VID ') {
      const sub = b.toString('latin1', off + 4, off + 8), size = b.readUInt32LE(off + 8), body = off + 12;
      if (sub === 'HEAD') { v.width = b.readUInt16LE(body + 22); v.height = b.readUInt16LE(body + 24); }
      off = body + size;
      continue;
    }
    const size = b.readUInt32LE(off + 4), body = off + 8;
    if (tag === 'PAL ') {
      v.palette = [];
      for (let i = 0; i < 256; i++) { const p = body + 16 + 4 * i; v.palette.push([b[p + 2], b[p + 1], b[p], 255]); }
    } else if (tag === 'DATA') {
      let p = body + 12;
      for (let n = b.readUInt32LE(body + 8); n > 0; n--) {
        const a = b.readUInt32LE(p), s = b.readUInt32LE(p + 4);
        v.frames.push(b.subarray(p + 8, p + 8 + s));
        p += 4 + a;
      }
    }
    off = body + size;
  }
  const parses = (f, depth) => {
    if (f.length < 6) return true;
    let p = 2 + 6 * f.readUInt16LE(0);
    if (p + 4 > f.length) return false;
    const rows = f.readUInt16LE(p + 2);
    p += 4;
    for (let r = 0; r < rows; r++) {
      for (;;) {
        if (p + 2 > f.length) return false;
        if (f[p] === 0 && f[p + 1] === 0) { p += 2; break; }
        p += 2 + (depth ? 3 : 1) * f[p + 1];
      }
    }
    return p === f.length;
  };
  v.depth = !!v.palette && v.frames.every(f => parses(f, true)) && !v.frames.every(f => parses(f, false));
  return v;
}

// frame i as RGBA, cropped to its pixels: { w, h, rgba }
function frameRGBA(v, i) {
  const { width: w, height: h } = v, f = v.frames[i], px = Buffer.alloc(w * h * 4);
  if (f && f.length >= 6) {
    let p = 2 + 6 * f.readUInt16LE(0);
    const y0 = f.readUInt16LE(p), rows = f.readUInt16LE(p + 2);
    p += 4;
    for (let r = 0; r < rows; r++) {
      let x = 0;
      while (p + 2 <= f.length && f.readUInt16LE(p) !== 0) {
        const skip = f[p], cnt = f[p + 1];
        p += 2; x += skip;
        for (let k = 0; k < cnt; k++) {
          let c;
          if (v.palette) c = v.palette[v.depth ? f[p + 2 * cnt + k] : f[p + k]];
          else {
            const q = f.readUInt16LE(p + 2 * k);
            c = [((q >> 11) & 31) * 255 / 31 | 0, ((q >> 5) & 63) * 255 / 63 | 0, (q & 31) * 255 / 31 | 0, 255];
          }
          const xx = x + k, yy = y0 + r;
          if (xx < w && yy < h) px.set(c, 4 * (yy * w + xx));
        }
        p += v.palette ? (v.depth ? 3 : 1) * cnt : 2 * cnt;
        x += cnt;
      }
      p += 2;
    }
  }
  let x0 = w, y0 = h, x1 = -1, y1 = -1;
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) if (px[4 * (y * w + x) + 3]) {
    if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
  }
  if (x1 < 0) return null;
  const cw = x1 - x0 + 1, ch = y1 - y0 + 1, out = Buffer.alloc(cw * ch * 4);
  for (let y = 0; y < ch; y++) px.copy(out, 4 * y * cw, 4 * ((y0 + y) * w + x0), 4 * ((y0 + y) * w + x1 + 1));
  return { w: cw, h: ch, rgba: out };
}

const CRC = new Int32Array(256).map((_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c; });
function crc32(buf) { let c = -1; for (const x of buf) c = CRC[(c ^ x) & 255] ^ (c >>> 8); return (c ^ -1) >>> 0; }
function chunk(type, data) {
  const len = Buffer.alloc(4), crc = Buffer.alloc(4), td = Buffer.concat([Buffer.from(type, 'latin1'), data]);
  len.writeUInt32BE(data.length); crc.writeUInt32BE(crc32(td));
  return Buffer.concat([len, td, crc]);
}
function png({ w, h, rgba }) {
  const raw = Buffer.alloc((w * 4 + 1) * h);
  for (let y = 0; y < h; y++) rgba.copy(raw, y * (w * 4 + 1) + 1, y * w * 4, (y + 1) * w * 4);
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4); ihdr[8] = 8; ihdr[9] = 6;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ihdr),
                        chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}

// The shop's pictures, by the files the game's sprite types use (vid 709 weapons, 731+i ammo, 720-731 items).
// weapon00.vid holds 4 sets of the 10 weapons: 0-9 silhouettes (not owned), 20-29 the normal picture.
const AMMO = [null, 'pistol_ammo', '302', '303', '304', '305', '306', '307', '308', '309'];
const ITEMS = ['720', '721', '722', '723', '200', '201', '202', '727', '246', '247', '230', '290'];
function loadIcons(dataDir) {
  const icons = new Map();
  const vidDir = fs.readdirSync(dataDir).find(f => f.toLowerCase() === 'vid');
  if (!vidDir) return icons;
  const files = fs.readdirSync(path.join(dataDir, vidDir));
  const open = name => {
    const f = files.find(x => x.toLowerCase() === name.toLowerCase() + '.vid');
    return f ? readVid(path.join(dataDir, vidDir, f)) : null;
  };
  const add = (key, v, frame) => { const img = v && frameRGBA(v, frame); if (img) icons.set(key, png(img)); };
  try {
    const w = open('weapon00');
    for (let i = 0; i < 10; i++) { add('weapon_' + i, w, 20 + i); add('weapon_' + i + '_locked', w, i); }
    AMMO.forEach((n, i) => { if (n) add('ammo_' + i, open(n), 0); });
    // the life counter's frame 1 shows "+1"
    ITEMS.forEach((n, i) => add('item_' + i, open(n), n === '727' ? 1 : 0));
  } catch (e) {
    console.log('warning: could not read the shop pictures:', e.message);
  }
  return icons;
}

module.exports = { loadIcons, readVid, frameRGBA, png };
