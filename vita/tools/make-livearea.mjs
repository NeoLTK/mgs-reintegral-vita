// Generates the LiveArea of the Vita port: original images (nothing taken
// from the game) as the 8-bit indexed PNGs the LiveArea expects, and its
// template.xml with the Continue item (psla:-continue) beside the gate and the
// Options item (psla:-options) at the bottom left, see vita_menu.c.
//   node vita/tools/make-livearea.mjs [out-dir] [preview.png]
// out-dir defaults to vita/sce_sys; the preview shows the images where
// the LiveArea's "a1" style puts them (geometry from Vita3K's renderer).
import { deflateSync } from 'node:zlib';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const outDir = resolve(process.argv[2] ?? join(here, '..', 'sce_sys'));
const previewPath = process.argv[3];

/* ---------- colours and canvas (linear 0..1 floats) ---------- */

const hex = (v) => [((v >> 16) & 255) / 255, ((v >> 8) & 255) / 255, (v & 255) / 255];
const BG_TOP = hex(0x0c1719);
const BG_BOTTOM = hex(0x04090a);
const ACCENT = hex(0x4fd1a5);
const ACCENT_DIM = hex(0x2e7d65);
const TEXT = hex(0xe6f2ee);
const mix = (a, b, t) => a.map((v, i) => v + (b[i] - v) * t);
const cover = (d) => Math.max(0, Math.min(1, 0.5 - d)); // coverage from a signed distance

class Canvas {
  constructor(w, h) {
    this.w = w;
    this.h = h;
    this.px = new Float32Array(w * h * 3);
  }
  set(x, y, c) {
    const i = (y * this.w + x) * 3;
    this.px[i] = c[0];
    this.px[i + 1] = c[1];
    this.px[i + 2] = c[2];
  }
  blend(x, y, c, a) {
    if (!(a > 0) || x < 0 || y < 0 || x >= this.w || y >= this.h) return;
    if (a > 1) a = 1;
    const i = (y * this.w + x) * 3;
    for (let k = 0; k < 3; k++) this.px[i + k] += (c[k] - this.px[i + k]) * a;
  }
  /* f(x, y) gives the alpha at each pixel centre of a box */
  shade(x0, y0, x1, y1, c, f) {
    const ya = Math.max(0, Math.floor(y0)), yb = Math.min(this.h, Math.ceil(y1));
    const xa = Math.max(0, Math.floor(x0)), xb = Math.min(this.w, Math.ceil(x1));
    for (let y = ya; y < yb; y++) for (let x = xa; x < xb; x++) this.blend(x, y, c, f(x + 0.5, y + 0.5));
  }
  scale(x, y, k) {
    const i = (y * this.w + x) * 3;
    this.px[i] *= k;
    this.px[i + 1] *= k;
    this.px[i + 2] *= k;
  }
}

function verticalGradient(cv, top, bottom) {
  for (let y = 0; y < cv.h; y++) {
    const c = mix(top, bottom, y / (cv.h - 1));
    for (let x = 0; x < cv.w; x++) cv.set(x, y, c);
  }
}

function glow(cv, cx, cy, rx, ry, c, strength) {
  cv.shade(0, 0, cv.w, cv.h, c, (x, y) => {
    const dx = (x - cx) / rx, dy = (y - cy) / ry, t = 1 - (dx * dx + dy * dy);
    return t > 0 ? t * t * strength : 0;
  });
}

function ring(cv, cx, cy, r, half, c, a) {
  const e = r + half + 1;
  cv.shade(cx - e, cy - e, cx + e, cy + e, c, (x, y) => cover(Math.abs(Math.hypot(x - cx, y - cy) - r) - half) * a);
}

function disc(cv, cx, cy, r, c, a) {
  cv.shade(cx - r - 1, cy - r - 1, cx + r + 1, cy + r + 1, c, (x, y) => cover(Math.hypot(x - cx, y - cy) - r) * a);
}

function segment(cv, ax, ay, bx, by, half, c, a) {
  const vx = bx - ax, vy = by - ay, len2 = vx * vx + vy * vy;
  cv.shade(Math.min(ax, bx) - half - 1, Math.min(ay, by) - half - 1, Math.max(ax, bx) + half + 1,
    Math.max(ay, by) + half + 1, c, (x, y) => {
      const t = Math.max(0, Math.min(1, ((x - ax) * vx + (y - ay) * vy) / len2));
      return cover(Math.hypot(x - ax - vx * t, y - ay - vy * t) - half) * a;
    });
}

function rect(cv, x, y, w, h, c, a) {
  for (let j = y; j < y + h; j++) for (let i = x; i < x + w; i++) cv.blend(i, j, c, a);
}

function scanlines(cv, every, amount) {
  for (let y = every - 1; y < cv.h; y += every) for (let x = 0; x < cv.w; x++) cv.scale(x, y, 1 - amount);
}

function vignette(cv, amount) {
  for (let y = 0; y < cv.h; y++) {
    for (let x = 0; x < cv.w; x++) {
      const dx = (x + 0.5) / cv.w * 2 - 1, dy = (y + 0.5) / cv.h * 2 - 1;
      const d = Math.hypot(dx, dy) / Math.SQRT2, t = Math.max(0, Math.min(1, (d - 0.45) / 0.55));
      cv.scale(x, y, 1 - amount * t * t);
    }
  }
}

/* a radar sweep: the area behind the beam at angle `angle`, fading over `span` */
function sweep(cv, cx, cy, r, angle, span, c, a) {
  cv.shade(cx - r, cy - r, cx + r, cy + r, c, (x, y) => {
    const d = Math.hypot(x - cx, y - cy);
    if (d > r) return 0;
    let behind = angle - Math.atan2(y - cy, x - cx);
    behind = ((behind % (2 * Math.PI)) + 2 * Math.PI) % (2 * Math.PI);
    if (behind > span) return 0;
    return (1 - behind / span) ** 2 * a * Math.min(1, (r - d) / 30);
  });
}

/* ---------- a 5x7 dot-matrix font (capitals only) ---------- */

const FONT = {
  A: [' ### ', '#   #', '#   #', '#####', '#   #', '#   #', '#   #'],
  E: ['#####', '#    ', '#    ', '#### ', '#    ', '#    ', '#####'],
  F: ['#####', '#    ', '#    ', '#### ', '#    ', '#    ', '#    '],
  G: [' ####', '#    ', '#    ', '#  ##', '#   #', '#   #', ' ####'],
  I: ['#####', '  #  ', '  #  ', '  #  ', '  #  ', '  #  ', '#####'],
  L: ['#    ', '#    ', '#    ', '#    ', '#    ', '#    ', '#####'],
  M: ['#   #', '## ##', '# # #', '# # #', '#   #', '#   #', '#   #'],
  N: ['#   #', '##  #', '##  #', '# # #', '#  ##', '#  ##', '#   #'],
  O: [' ### ', '#   #', '#   #', '#   #', '#   #', '#   #', ' ### '],
  P: ['#### ', '#   #', '#   #', '#### ', '#    ', '#    ', '#    '],
  R: ['#### ', '#   #', '#   #', '#### ', '# #  ', '#  # ', '#   #'],
  S: [' ####', '#    ', '#    ', ' ### ', '    #', '    #', '#### '],
  T: ['#####', '  #  ', '  #  ', '  #  ', '  #  ', '  #  ', '  #  '],
  V: ['#   #', '#   #', '#   #', '#   #', '#   #', ' # # ', '  #  '],
  ' ': ['     ', '     ', '     ', '     ', '     ', '     ', '     '],
};

const textWidth = (str, scale) => str.length * 6 * scale - scale;

/* 1 inside the dots of the text, as a mask the size of the canvas */
function textMask(cv, str, x0, y0, scale) {
  const mask = new Float32Array(cv.w * cv.h);
  const dot = scale >= 4 ? scale - 1 : scale; // a gap between big dots
  [...str].forEach((ch, i) => {
    const glyph = FONT[ch];
    if (!glyph) throw new Error(`no glyph for ${ch}`);
    glyph.forEach((row, r) => [...row].forEach((on, c) => {
      if (on !== '#') return;
      const x = x0 + (i * 6 + c) * scale, y = y0 + r * scale;
      for (let j = y; j < y + dot; j++)
        for (let k = x; k < x + dot; k++)
          if (k >= 0 && j >= 0 && k < cv.w && j < cv.h) mask[j * cv.w + k] = 1;
    }));
  });
  return mask;
}

function blur(mask, w, h, radius, passes = 3) {
  let src = Float32Array.from(mask), dst = new Float32Array(mask.length); // the mask stays intact
  for (let p = 0; p < passes; p++) {
    for (let y = 0; y < h; y++) { // horizontal
      let acc = 0;
      for (let x = -radius; x < w; x++) {
        if (x + radius < w) acc += src[y * w + x + radius];
        if (x - radius - 1 >= 0) acc -= src[y * w + x - radius - 1];
        if (x >= 0) dst[y * w + x] = acc / (2 * radius + 1);
      }
    }
    [src, dst] = [dst, src];
    for (let x = 0; x < w; x++) { // vertical
      let acc = 0;
      for (let y = -radius; y < h; y++) {
        if (y + radius < h) acc += src[(y + radius) * w + x];
        if (y - radius - 1 >= 0) acc -= src[(y - radius - 1) * w + x];
        if (y >= 0) dst[y * w + x] = acc / (2 * radius + 1);
      }
    }
    [src, dst] = [dst, src];
  }
  return src;
}

function drawText(cv, str, x, y, scale, color, alpha = 1, halo = null) {
  const mask = textMask(cv, str, x, y, scale);
  if (halo) {
    const soft = blur(mask, cv.w, cv.h, halo.radius);
    for (let i = 0; i < soft.length; i++)
      if (soft[i] > 0.002) cv.blend(i % cv.w, Math.floor(i / cv.w), halo.color, soft[i] * halo.alpha);
  }
  for (let i = 0; i < mask.length; i++) if (mask[i]) cv.blend(i % cv.w, Math.floor(i / cv.w), color, alpha);
}

/* ---------- the three images ---------- */

/* bg.png, 840x500: the gate sits at (280, 139) 280x158, frames 1 and 2
 * are the columns beside it, frame 3 (the Options item) the bottom band
 * from y 346 */
function background() {
  const cv = new Canvas(840, 500);
  const cx = 420, cy = 218; // the gate's centre
  verticalGradient(cv, BG_TOP, BG_BOTTOM);
  glow(cv, cx, cy, 520, 330, ACCENT, 0.10);
  for (let x = 20; x < cv.w; x += 40) rect(cv, x, 0, 1, cv.h, ACCENT, 0.035);
  for (let y = 18; y < cv.h; y += 40) rect(cv, 0, y, cv.w, 1, ACCENT, 0.035);
  sweep(cv, cx, cy, 400, -0.55, 1.1, ACCENT, 0.13);
  [175, 235, 300, 370].forEach((r, i) => ring(cv, cx, cy, r, 0.8, ACCENT, 0.16 - i * 0.03));
  segment(cv, 0, cy, cv.w, cy, 0.5, ACCENT, 0.08);
  segment(cv, cx, 86, cx, cv.h, 0.5, ACCENT, 0.08);
  for (let a = 0; a < 360; a += 10) { // ticks on the first ring
    const t = (a * Math.PI) / 180, r0 = a % 30 ? 168 : 162;
    segment(cv, cx + Math.cos(t) * r0, cy + Math.sin(t) * r0, cx + Math.cos(t) * 175, cy + Math.sin(t) * 175,
      0.6, ACCENT, 0.25);
  }
  [[655, 128, 3.2], [168, 300, 2.6], [712, 262, 2.2]].forEach(([x, y, r]) => {
    disc(cv, x, y, r * 3, ACCENT, 0.10);
    disc(cv, x, y, r, ACCENT, 0.85);
  });
  // no title at the top: the system's three LiveArea buttons sit there (the
  // gate shows it); darker under the white text of the Options item
  for (let y = 346; y < cv.h; y++) for (let x = 0; x < cv.w; x++) cv.scale(x, y, 1 - 0.5 * ((y - 346) / 154));
  scanlines(cv, 3, 0.12);
  vignette(cv, 0.45);
  // bottom right, level with the Options item at the bottom left
  const sub = 'NATIVE PORT  PS VITA', ss = 2, sw = textWidth(sub, ss);
  drawText(cv, sub, cv.w - sw - 20, cv.h - 14 - 16, ss, ACCENT, 0.8);
  segment(cv, cv.w - sw - 20, cv.h - 37.5, cv.w - 20, cv.h - 37.5, 0.5, ACCENT_DIM, 0.8);
  return cv;
}

/* startup.png, 280x158: the gate the player touches to start */
function startup() {
  const cv = new Canvas(280, 158);
  verticalGradient(cv, hex(0x10262a), hex(0x061012));
  glow(cv, 140, 70, 190, 110, ACCENT, 0.16);
  ring(cv, 140, 79, 66, 0.6, ACCENT, 0.12);
  ring(cv, 140, 79, 104, 0.6, ACCENT, 0.08);
  const title = 'MGS INTEGRAL', ts = 3, tw = textWidth(title, ts);
  drawText(cv, title, Math.round((cv.w - tw) / 2), 50, ts, TEXT, 1, { radius: 4, color: ACCENT, alpha: 0.7 });
  segment(cv, 70, 82.5, 210, 82.5, 0.5, ACCENT, 0.55);
  const sub = 'PS VITA', ss = 2, sw = textWidth(sub, ss);
  drawText(cv, sub, Math.round((cv.w - sw) / 2), 92, ss, ACCENT, 0.95);
  // corner marks and a thin frame
  rect(cv, 0, 0, cv.w, 1, ACCENT, 0.45);
  rect(cv, 0, cv.h - 1, cv.w, 1, ACCENT, 0.45);
  rect(cv, 0, 0, 1, cv.h, ACCENT, 0.45);
  rect(cv, cv.w - 1, 0, 1, cv.h, ACCENT, 0.45);
  for (const [x, y, dx, dy] of [[6, 6, 1, 1], [273, 6, -1, 1], [6, 151, 1, -1], [273, 151, -1, -1]]) {
    rect(cv, dx > 0 ? x : x - 13, y, 14, 2, ACCENT, 0.9);
    rect(cv, x, dy > 0 ? y : y - 13, 2, 14, ACCENT, 0.9);
  }
  scanlines(cv, 3, 0.12);
  return cv;
}

/* icon0.png, 128x128: the bubble (the system shows it in a circle) */
function icon() {
  const cv = new Canvas(128, 128);
  verticalGradient(cv, hex(0x11292b), hex(0x050c0d));
  glow(cv, 64, 58, 80, 70, ACCENT, 0.22);
  ring(cv, 64, 64, 55, 1.4, ACCENT, 0.75);
  ring(cv, 64, 64, 49, 0.5, ACCENT, 0.25);
  for (let a = 0; a < 360; a += 30) {
    const t = (a * Math.PI) / 180;
    segment(cv, 64 + Math.cos(t) * 44, 64 + Math.sin(t) * 44, 64 + Math.cos(t) * 49, 64 + Math.sin(t) * 49,
      0.6, ACCENT, 0.5);
  }
  const s = 5, w = textWidth('MGS', s);
  drawText(cv, 'MGS', Math.round((128 - w) / 2), 47, s, TEXT, 1, { radius: 3, color: ACCENT, alpha: 0.9 });
  segment(cv, 46, 91.5, 82, 91.5, 0.6, ACCENT, 0.8);
  scanlines(cv, 3, 0.10);
  return cv;
}

/* ---------- to 256 colours: median cut, then Floyd-Steinberg ---------- */

function toBytes(cv) {
  const out = new Uint8Array(cv.w * cv.h * 3);
  for (let i = 0; i < out.length; i++) out[i] = Math.max(0, Math.min(255, Math.round(cv.px[i] * 255)));
  return out;
}

function medianCut(rgb, colours) {
  const bins = new Map();
  for (let i = 0; i < rgb.length; i += 3) {
    const key = ((rgb[i] >> 2) << 12) | ((rgb[i + 1] >> 2) << 6) | (rgb[i + 2] >> 2);
    let e = bins.get(key);
    if (!e) bins.set(key, (e = { n: 0, s: [0, 0, 0] }));
    e.n++;
    e.s[0] += rgb[i];
    e.s[1] += rgb[i + 1];
    e.s[2] += rgb[i + 2];
  }
  const entries = [...bins.values()].map((e) => ({ n: e.n, c: e.s.map((v) => v / e.n) }));
  const boxes = [entries];
  while (boxes.length < colours) {
    let best = -1, bestScore = 0, bestAxis = 0;
    boxes.forEach((box, b) => {
      if (box.length < 2) return;
      const lo = [255, 255, 255], hi = [0, 0, 0];
      let n = 0;
      for (const e of box) {
        n += e.n;
        for (let k = 0; k < 3; k++) {
          lo[k] = Math.min(lo[k], e.c[k]);
          hi[k] = Math.max(hi[k], e.c[k]);
        }
      }
      const range = hi.map((v, k) => v - lo[k]), axis = range.indexOf(Math.max(...range));
      const score = range[axis] * Math.sqrt(n);
      if (score > bestScore) [best, bestScore, bestAxis] = [b, score, axis];
    });
    if (best < 0) break;
    const box = boxes[best].sort((p, q) => p.c[bestAxis] - q.c[bestAxis]);
    const total = box.reduce((t, e) => t + e.n, 0);
    let acc = 0, cut = 1;
    for (; cut < box.length - 1; cut++) if ((acc += box[cut - 1].n) >= total / 2) break;
    boxes.splice(best, 1, box.slice(0, cut), box.slice(cut));
  }
  return boxes.map((box) => {
    const n = box.reduce((t, e) => t + e.n, 0);
    return [0, 1, 2].map((k) => Math.round(box.reduce((t, e) => t + e.c[k] * e.n, 0) / n));
  });
}

function dither(rgb, w, h, palette) {
  const err = new Float32Array(rgb.length);
  for (let i = 0; i < rgb.length; i++) err[i] = rgb[i];
  const index = new Uint8Array(w * h);
  for (let y = 0; y < h; y++) {
    const ltr = y % 2 === 0;
    for (let n = 0; n < w; n++) {
      const x = ltr ? n : w - 1 - n, i = (y * w + x) * 3;
      const c = [0, 1, 2].map((k) => Math.max(0, Math.min(255, err[i + k])));
      let best = 0, bestD = Infinity;
      for (let p = 0; p < palette.length; p++) {
        const dr = c[0] - palette[p][0], dg = c[1] - palette[p][1], db = c[2] - palette[p][2];
        const d = dr * dr * 0.3 + dg * dg * 0.59 + db * db * 0.11;
        if (d < bestD) [best, bestD] = [p, d];
      }
      index[y * w + x] = best;
      const dir = ltr ? 1 : -1;
      for (let k = 0; k < 3; k++) {
        const e = c[k] - palette[best][k];
        const spread = (dx, dy, f) => {
          const xx = x + dx * dir, yy = y + dy;
          if (xx >= 0 && xx < w && yy < h) err[(yy * w + xx) * 3 + k] += e * f;
        };
        spread(1, 0, 7 / 16);
        spread(-1, 1, 3 / 16);
        spread(0, 1, 5 / 16);
        spread(1, 1, 1 / 16);
      }
    }
  }
  return index;
}

/* ---------- PNG ---------- */

const CRC = new Uint32Array(256).map((_, n) => {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});
function crc32(buf) {
  let c = 0xffffffff;
  for (const b of buf) c = CRC[(c ^ b) & 255] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}
function chunk(type, data) {
  const head = Buffer.alloc(8);
  head.writeUInt32BE(data.length, 0);
  head.write(type, 4, 'ascii');
  const tail = Buffer.alloc(4);
  tail.writeUInt32BE(crc32(Buffer.concat([head.subarray(4), data])), 0);
  return Buffer.concat([head, data, tail]);
}
function png(w, h, colourType, rows) {
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0);
  ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8;
  ihdr[9] = colourType;
  return [Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]), chunk('IHDR', ihdr)];
}
function indexedPng(cv) {
  const rgb = toBytes(cv), palette = medianCut(rgb, 256), index = dither(rgb, cv.w, cv.h, palette);
  const raw = Buffer.alloc((cv.w + 1) * cv.h);
  for (let y = 0; y < cv.h; y++) raw.set(index.subarray(y * cv.w, (y + 1) * cv.w), y * (cv.w + 1) + 1);
  return Buffer.concat([...png(cv.w, cv.h, 3), chunk('PLTE', Buffer.from(palette.flat())),
    chunk('IDAT', deflateSync(raw, { level: 9 })), chunk('IEND', Buffer.alloc(0))]);
}
function truecolourPng(cv) {
  const rgb = toBytes(cv), raw = Buffer.alloc((cv.w * 3 + 1) * cv.h);
  for (let y = 0; y < cv.h; y++) raw.set(rgb.subarray(y * cv.w * 3, (y + 1) * cv.w * 3), y * (cv.w * 3 + 1) + 1);
  return Buffer.concat([...png(cv.w, cv.h, 2), chunk('IDAT', deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}

/* ---------- template and output ---------- */

const TEMPLATE = `<?xml version="1.0" encoding="utf-8"?>

<livearea style="a1" format-ver="01.00" content-rev="2">
	<livearea-background>
		<image>bg.png</image>
	</livearea-background>

	<gate>
		<startup-image>startup.png</startup-image>
	</gate>

	<frame id="frame2">
		<liveitem>
			<target>psla:-continue</target>
			<text valign="middle" align="left" text-align="left" word-wrap="off" ellipsis="on">
				<str size="26" color="#ffffff" bold="on" shadow="on">Continue</str>
			</text>
		</liveitem>
	</frame>

	<frame id="frame3">
		<liveitem>
			<target>psla:-options</target>
			<text valign="bottom" align="left" text-align="left" word-wrap="off" ellipsis="on">
				<str size="20" color="#ffffff" shadow="on">  Options</str>
			</text>
		</liveitem>
	</frame>
</livearea>
`;

const contents = join(outDir, 'livearea', 'contents');
mkdirSync(contents, { recursive: true });
const images = { bg: background(), startup: startup(), icon: icon() };
const files = [
  [join(outDir, 'icon0.png'), indexedPng(images.icon)],
  [join(contents, 'bg.png'), indexedPng(images.bg)],
  [join(contents, 'startup.png'), indexedPng(images.startup)],
  [join(contents, 'template.xml'), Buffer.from(TEMPLATE, 'utf8')],
];
for (const [path, data] of files) {
  writeFileSync(path, data);
  console.log(`${path}  ${data.length} bytes`);
}

if (previewPath) {
  // the LiveArea screen: background at (60, 44), gate at (340, 183); the
  // icon, as the bubble's circle, in the free right margin
  const pv = new Canvas(1100, 544);
  verticalGradient(pv, [0.02, 0.02, 0.03], [0.02, 0.02, 0.03]);
  const paste = (src, ox, oy, round = false) => {
    for (let y = 0; y < src.h; y++) for (let x = 0; x < src.w; x++) {
      if (round && Math.hypot(x + 0.5 - src.w / 2, y + 0.5 - src.h / 2) > src.w / 2) continue;
      const i = (y * src.w + x) * 3;
      pv.set(ox + x, oy + y, [src.px[i], src.px[i + 1], src.px[i + 2]]);
    }
  };
  paste(images.bg, 60, 44);
  paste(images.startup, 340, 183);
  paste(images.icon, 964, 44, true);
  rect(pv, 60, 390, 840, 150, [1, 1, 1], 0.04); // frame 3: the Options text, bottom left
  writeFileSync(previewPath, truecolourPng(pv));
  console.log(`${previewPath}  preview`);
}
