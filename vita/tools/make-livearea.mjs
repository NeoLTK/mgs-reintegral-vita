// Generates the LiveArea of the Vita port from the RE:INTEGRAL logo
// (assets/branding/re-integral-logo.png, by the RE:INTEGRAL project): nothing
// taken from the game. The background shows the logo under the gate, the gate
// and the bubble its [∫] emblem; all are the 8-bit indexed PNGs the LiveArea
// expects. Also writes template.xml, with the Continue item (psla:-continue)
// beside the gate and the Options item (psla:-options) at the bottom left, see
// vita_menu.c, and the version installed on the other side of the gate
// (@VITA_RELEASE@, which the build replaces with the release's number).
//   node vita/tools/make-livearea.mjs [out-dir] [preview.png]
// out-dir defaults to vita/sce_sys; the preview shows the images where
// the LiveArea's "a1" style puts them (geometry from Vita3K's renderer).
import { deflateSync, inflateSync } from 'node:zlib';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const outDir = resolve(process.argv[2] ?? join(here, '..', 'sce_sys'));
const previewPath = process.argv[3];
const logoPath = join(here, '..', '..', 'assets', 'branding', 're-integral-logo.png');

/* ---------- colours and canvas (0..1 floats) ---------- */

const hex = (v) => [((v >> 16) & 255) / 255, ((v >> 8) & 255) / 255, (v & 255) / 255];
const WHITE = hex(0xffffff);
const RED = 0xba0109; // the logo's red and dark grey
const DARK = 0x1b2325;
const GREY = 0x6e7578; // the version: a label, not an item
const EDGE = hex(0xd9dcdd);

class Canvas {
  constructor(w, h, c = WHITE) {
    this.w = w;
    this.h = h;
    this.px = new Float32Array(w * h * 3);
    for (let i = 0; i < w * h; i++) this.px.set(c, i * 3);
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
}

function rect(cv, x, y, w, h, c, a) {
  for (let j = y; j < y + h; j++) for (let i = x; i < x + w; i++) cv.blend(i, j, c, a);
}

/* ---------- the logo ---------- */

/* an 8-bit RGB or RGBA PNG, not interlaced, as { w, h, data } in RGBA */
function readPng(path) {
  const buf = readFileSync(path);
  let w = 0, h = 0, type = 0;
  const idat = [];
  for (let o = 8; o < buf.length;) {
    const len = buf.readUInt32BE(o), tag = buf.toString('latin1', o + 4, o + 8), d = buf.subarray(o + 8, o + 8 + len);
    if (tag === 'IHDR') {
      [w, h, type] = [d.readUInt32BE(0), d.readUInt32BE(4), d[9]];
      if (d[8] !== 8 || (type !== 2 && type !== 6) || d[12]) throw new Error(`${path}: not an 8-bit RGB(A) PNG`);
    }
    if (tag === 'IDAT') idat.push(d);
    o += 12 + len;
  }
  const bpp = type === 6 ? 4 : 3, stride = w * bpp, raw = inflateSync(Buffer.concat(idat));
  const px = Buffer.alloc(h * stride), data = new Uint8Array(w * h * 4);
  for (let y = 0; y < h; y++) {
    const filter = raw[y * (stride + 1)], line = raw.subarray(y * (stride + 1) + 1, (y + 1) * (stride + 1));
    for (let x = 0; x < stride; x++) {
      const a = x >= bpp ? px[y * stride + x - bpp] : 0, b = y ? px[(y - 1) * stride + x] : 0;
      const c = x >= bpp && y ? px[(y - 1) * stride + x - bpp] : 0;
      const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
      const pred = [0, a, b, (a + b) >> 1, pa <= pb && pa <= pc ? a : pb <= pc ? b : c][filter];
      px[y * stride + x] = (line[x] + pred) & 255;
    }
  }
  for (let i = 0; i < w * h; i++) {
    for (let k = 0; k < 3; k++) data[i * 4 + k] = px[i * bpp + k];
    data[i * 4 + 3] = bpp === 4 ? px[i * bpp + 3] : 255;
  }
  return { w, h, data };
}

/* the box around the pixels where keep(i) holds (i: the pixel's RGBA offset) */
function box(img, keep) {
  let x0 = img.w, y0 = img.h, x1 = -1, y1 = -1;
  for (let y = 0; y < img.h; y++) for (let x = 0; x < img.w; x++) {
    if (!keep((y * img.w + x) * 4)) continue;
    [x0, y0, x1, y1] = [Math.min(x0, x), Math.min(y0, y), Math.max(x1, x), Math.max(y1, y)];
  }
  return { x: x0, y: y0, w: x1 - x0 + 1, h: y1 - y0 + 1 };
}

/* The [∫] of the logo, alone on a transparent image: the dark brackets above
 * the dark band of the subtitle, and the red integral sign between them,
 * taken by its outline so that the R, which nearly touches the closing
 * bracket, stays out. */
function emblem(logo) {
  const { w, h, data } = logo;
  const dark = (i) => data[i + 3] > 8 && Math.max(data[i], data[i + 1], data[i + 2]) < 120;
  const red = (i) => data[i + 3] > 8 && data[i] > 90 && data[i] > 1.6 * data[i + 1] && data[i] > 1.6 * data[i + 2];
  // faint dark pixels fringe the whole logo: the shapes are found by their
  // solid pixels, then taken with their fringe
  const solidDark = (i) => data[i + 3] > 128 && dark(i);
  // the band: the first row dark over most of the width
  let band = h;
  for (let y = 0; y < h && band === h; y++) {
    let n = 0;
    for (let x = 0; x < w; x++) if (solidDark((y * w + x) * 4)) n++;
    if (n > w * 0.5) band = y;
  }
  // (a few rows of margin: the band's softened top edge spans the whole width)
  const brackets = box(logo, (i) => (i / 4 / w | 0) < band - 6 && solidDark(i));
  if (brackets.w > w / 4) throw new Error(`the brackets found are ${brackets.w} pixels wide`);
  // the integral sign: the red outline grown from its pixel nearest the
  // brackets' centre
  const cx = brackets.x + brackets.w / 2, cy = brackets.y + brackets.h / 2;
  let seed = -1, best = Infinity;
  for (let y = brackets.y; y < brackets.y + brackets.h; y++) for (let x = brackets.x; x < brackets.x + brackets.w; x++) {
    const i = (y * w + x) * 4, d = Math.hypot(x - cx, y - cy);
    if (red(i) && d < best) [seed, best] = [y * w + x, d];
  }
  if (seed < 0) throw new Error('no integral sign between the brackets');
  const sign = new Uint8Array(w * h), stack = [seed];
  sign[seed] = 1;
  while (stack.length) {
    const p = stack.pop(), x = p % w, y = (p - x) / w;
    for (let dy = -1; dy <= 1; dy++) for (let dx = -1; dx <= 1; dx++) {
      const q = (y + dy) * w + x + dx;
      if (x + dx < 0 || x + dx >= w || y + dy < 0 || y + dy >= h || sign[q] || !red(q * 4)) continue;
      sign[q] = 1;
      stack.push(q);
    }
  }
  const out = new Uint8Array(brackets.w * brackets.h * 4);
  for (let y = 0; y < brackets.h; y++) for (let x = 0; x < brackets.w; x++) {
    const p = (brackets.y + y) * w + brackets.x + x;
    if (sign[p] || dark(p * 4)) out.set(data.subarray(p * 4, p * 4 + 4), (y * brackets.w + x) * 4);
  }
  return { w: brackets.w, h: brackets.h, data: out };
}

/* the source rectangle (sx, sy, sw, sh) of img drawn into (dx, dy, dw, dh)
 * of the canvas, each pixel the average of the source area it covers */
function drawImage(cv, img, sx, sy, sw, sh, dx, dy, dw, dh) {
  const spans = (s0, sLen, dLen) => Array.from({ length: dLen }, (_, d) => {
    const k = sLen / dLen, a = s0 + d * k, b = a + k, list = [];
    for (let s = Math.floor(a); s < Math.ceil(b); s++) {
      const part = Math.min(b, s + 1) - Math.max(a, s);
      if (part > 0) list.push([s, part / k]);
    }
    return list;
  });
  const xs = spans(sx, sw, dw), ys = spans(sy, sh, dh);
  for (let y = 0; y < dh; y++) for (let x = 0; x < dw; x++) {
    let r = 0, g = 0, b = 0, a = 0;
    for (const [v, fy] of ys[y]) for (const [u, fx] of xs[x]) {
      if (u < 0 || v < 0 || u >= img.w || v >= img.h) continue;
      const i = (v * img.w + u) * 4, part = (img.data[i + 3] / 255) * fx * fy;
      r += (img.data[i] / 255) * part;
      g += (img.data[i + 1] / 255) * part;
      b += (img.data[i + 2] / 255) * part;
      a += part;
    }
    if (a > 0) cv.blend(dx + x, dy + y, [r / a, g / a, b / a], a);
  }
}

/* ---------- a 5x7 dot-matrix font (capitals only) ---------- */

const FONT = {
  A: [' ### ', '#   #', '#   #', '#####', '#   #', '#   #', '#   #'],
  I: ['#####', '  #  ', '  #  ', '  #  ', '  #  ', '  #  ', '#####'],
  P: ['#### ', '#   #', '#   #', '#### ', '#    ', '#    ', '#    '],
  S: [' ####', '#    ', '#    ', ' ### ', '    #', '    #', '#### '],
  T: ['#####', '  #  ', '  #  ', '  #  ', '  #  ', '  #  ', '  #  '],
  V: ['#   #', '#   #', '#   #', '#   #', '#   #', ' # # ', '  #  '],
  ' ': ['     ', '     ', '     ', '     ', '     ', '     ', '     '],
};

const textWidth = (str, scale) => str.length * 6 * scale - scale;

function drawText(cv, str, x0, y0, scale, color) {
  [...str].forEach((ch, i) => {
    const glyph = FONT[ch];
    if (!glyph) throw new Error(`no glyph for ${ch}`);
    glyph.forEach((row, r) => [...row].forEach((on, c) => {
      if (on === '#') rect(cv, x0 + (i * 6 + c) * scale, y0 + r * scale, scale, scale, color, 1);
    }));
  });
}

/* ---------- the three images ---------- */

const LOGO = readPng(logoPath);
const LOGO_BOX = box(LOGO, (i) => LOGO.data[i + 3] > 8);
const EMBLEM = emblem(LOGO);

/* bg.png, 840x500: the gate sits at (280, 139) 280x158, frames 1 and 2
 * are the columns beside it (the Continue item on the right), frame 3 (the
 * Options item, bottom left) the bottom band from y 346. The logo goes
 * under the gate, clear of the Options item; the system's three LiveArea
 * buttons sit at the top. */
function background() {
  const cv = new Canvas(840, 500);
  const w = 740, h = Math.round((w * LOGO_BOX.h) / LOGO_BOX.w);
  drawImage(cv, LOGO, LOGO_BOX.x, LOGO_BOX.y, LOGO_BOX.w, LOGO_BOX.h, (cv.w - w) >> 1, 306, w, h);
  return cv;
}

/* startup.png, 280x158: the gate the player touches to start; the system's
 * start button covers its bottom from y 118 */
function startup() {
  const cv = new Canvas(280, 158);
  const h = 78, w = Math.round((h * EMBLEM.w) / EMBLEM.h);
  drawImage(cv, EMBLEM, 0, 0, EMBLEM.w, EMBLEM.h, (cv.w - w) >> 1, 12, w, h);
  const title = 'PS VITA', ts = 2;
  drawText(cv, title, (cv.w - textWidth(title, ts)) >> 1, 98, ts, hex(DARK));
  rect(cv, 0, 0, cv.w, 1, EDGE, 1);
  rect(cv, 0, cv.h - 1, cv.w, 1, EDGE, 1);
  rect(cv, 0, 0, 1, cv.h, EDGE, 1);
  rect(cv, cv.w - 1, 0, 1, cv.h, EDGE, 1);
  return cv;
}

/* icon0.png, 128x128: the bubble (the system shows it in a circle) */
function icon() {
  const cv = new Canvas(128, 128);
  const w = 100, h = Math.round((w * EMBLEM.h) / EMBLEM.w);
  drawImage(cv, EMBLEM, 0, 0, EMBLEM.w, EMBLEM.h, (cv.w - w) >> 1, (cv.h - h) >> 1, w, h);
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
function png(w, h, colourType) {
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

const colour = (v) => `#${v.toString(16).padStart(6, '0')}`;
const TEMPLATE = `<?xml version="1.0" encoding="utf-8"?>

<livearea style="a1" format-ver="01.00" content-rev="2">
	<livearea-background>
		<image>bg.png</image>
	</livearea-background>

	<gate>
		<startup-image>startup.png</startup-image>
	</gate>

	<frame id="frame1">
		<liveitem>
			<text valign="center" align="right" text-align="right" word-wrap="off" ellipsis="on">
				<str size="20" color="${colour(GREY)}">v@VITA_RELEASE@</str>
			</text>
		</liveitem>
	</frame>

	<frame id="frame2">
		<liveitem>
			<target>psla:-continue</target>
			<text valign="middle" align="left" text-align="left" word-wrap="off" ellipsis="on">
				<str size="26" color="${colour(RED)}" bold="on">Continue</str>
			</text>
		</liveitem>
	</frame>

	<frame id="frame3">
		<liveitem>
			<target>psla:-options</target>
			<text valign="bottom" align="left" text-align="left" word-wrap="off" ellipsis="on">
				<str size="20" color="${colour(DARK)}">  Options</str>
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
  // icon, as the bubble's circle, in the free right margin; the items' and
  // the version's text roughly where the system writes it
  const pv = new Canvas(1100, 544, [0.1, 0.1, 0.11]);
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
  rect(pv, 640, 250, 110, 22, hex(RED), 0.25); // where "Continue" is written
  rect(pv, 258, 250, 62, 20, hex(GREY), 0.25); // the version, right-aligned before the gate
  rect(pv, 68, 516, 70, 18, hex(DARK), 0.2); // where "Options" is written
  rect(pv, 372, 301, 216, 28, [0.25, 0.45, 0.9], 0.35); // the system's start button
  writeFileSync(previewPath, truecolourPng(pv));
  console.log(`${previewPath}  preview`);
}
