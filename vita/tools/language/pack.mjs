// Language packs (.mgslang): versioned, indexed records taken from your own
// discs, read by src/mgs_language.c. Port of RE:INTEGRAL's
// tools/language_pack.py (MIT).
//
//   header  "MGSLOC01", then u32 version 1, language, record count, file size,
//           CRC-32 of the index, 0
//   index   per record, sorted by (kind, disc, id): u32 kind, disc, id,
//           offset, size, CRC-32
import fs from "node:fs";
import zlib from "node:zlib";
import { fail } from "./disc.mjs";

export const MAGIC = Buffer.from("MGSLOC01", "latin1");
export const HEADER_BYTES = 32;
export const ENTRY_BYTES = 24;
export const [DESCRIPTION, FONT, TEXT, VOX, DEMO] = [1, 2, 3, 4, 5];
export const KIND_NAMES = { 1: "description", 2: "font", 3: "text", 4: "vox", 5: "demo" };
export const MAX_RECORDS = 65536;
export const MAX_PAYLOAD = 32 * 1024 * 1024;
export const MAX_PACK = 1024 * 1024 * 1024;

export const crc32 = (data) => zlib.crc32(data) >>> 0;

/** The records of a pack, keyed by (kind, disc, id). */
export class Records {
  constructor() {
    this.map = new Map();
  }
  get size() {
    return this.map.size;
  }
  get(kind, disc, id) {
    return this.map.get(`${kind}/${disc}/${id}`)?.payload;
  }
  set(kind, disc, id, payload) {
    this.map.set(`${kind}/${disc}/${id}`, { kind, disc, id, payload });
  }
  /** Leaves out every record of these kinds. */
  dropKinds(...kinds) {
    for (const [key, record] of this.map) if (kinds.includes(record.kind)) this.map.delete(key);
  }
  sorted() {
    return [...this.map.values()].sort((a, b) => a.kind - b.kind || a.disc - b.disc || a.id - b.id);
  }
}

/** FNV-1a of the original string: the id of its TEXT record. */
export function textHash(data) {
  let value = 2166136261;
  for (const byte of data) value = Math.imul(value ^ byte, 16777619) >>> 0;
  return value;
}

export function writePack(file, language, records, languages) {
  const ordered = records.sorted();
  if (!languages.includes(language) || !(ordered.length > 0 && ordered.length <= MAX_RECORDS)) {
    fail("Invalid language or record count");
  }
  const index = Buffer.alloc(ENTRY_BYTES * ordered.length);
  let offset = HEADER_BYTES + index.length;
  ordered.forEach(({ kind, disc, id, payload }, i) => {
    if (!(payload.length > 0 && payload.length <= MAX_PAYLOAD)) {
      fail(`Invalid localization payload size: ${kind}/${disc}/${id}`);
    }
    [kind, disc, id, offset, payload.length, crc32(payload)].forEach((value, j) =>
      index.writeUInt32LE(value, i * ENTRY_BYTES + j * 4));
    offset += payload.length;
  });
  if (offset > MAX_PACK) fail("Localization pack exceeds 1 GiB");
  const header = Buffer.alloc(HEADER_BYTES);
  MAGIC.copy(header);
  [1, language, ordered.length, offset, crc32(index), 0].forEach((value, j) => header.writeUInt32LE(value, 8 + j * 4));
  const fd = fs.openSync(file, "wx");
  try {
    for (const part of [header, index, ...ordered.map((record) => record.payload)]) {
      for (let done = 0; done < part.length; ) done += fs.writeSync(fd, part, done);
    }
  } finally {
    fs.closeSync(fd);
  }
}

/* The checks of src/mgs_language.c (ReadPack, ReadIndex, ValidRecord, and
 * ValidStream as --check-language does for every stream). */
const big32 = (data, at) => data.readUInt32BE(at);

function validFont(data) {
  if (data.length < 12) return false;
  const tableEnd = big32(data, 0);
  if (tableEnd < 392 || tableEnd > data.length || (tableEnd - 8) % 4) return false;
  for (let pos = 8; pos < tableEnd; pos += 4) {
    const glyph = big32(data, pos);
    const offset = glyph & 0xffffff;
    const width = (glyph >>> 24) & 15;
    if (offset >= data.length - tableEnd || width * 3 + 1 > data.length - tableEnd - offset) return false;
  }
  return true;
}

function validText(data, id) {
  if (data.length < 7 || data.length > 8192) return false;
  const source = data.readUInt32LE(0);
  if (!source || source >= data.length - 6 || data[4 + source] || data.subarray(4, 4 + source).includes(0) ||
      !data[5 + source] || data[data.length - 1] || data.subarray(5 + source, data.length - 1).includes(0)) {
    return false;
  }
  return textHash(data.subarray(4, 4 + source)) === id;
}

function validCaptions(data) {
  const mouth = data.readUInt16LE(8);
  let text = data.readUInt16LE(10);
  const font = data.readUInt32LE(12);
  if (mouth < 16 || mouth > text || text > font || font > data.length || font - text < 16) return false;
  while (text + 16 <= font) {
    const [next, start, duration] = [0, 4, 8].map((at) => data.readUInt32LE(text + at));
    if (!next && !start && !duration) return true;
    const end = next ? text + next : font;
    if (next % 4 || end <= text + 16 || end > font || !data.subarray(text + 16, end).includes(0)) return false;
    if (!next) return true;
    text = end;
  }
  return false;
}

function validStream(data) {
  if (data.length % 2048) return false;
  for (let offset = 0; offset + 4 <= data.length; ) {
    const header = data.readUInt32LE(offset);
    const kind = header & 255;
    const size = header >>> 8;
    if (kind === 0xf0) return Math.ceil((offset + 4) / 2048) * 2048 === data.length;
    if (![1, 2, 5, 6, 7, 16].includes(kind) || size < 8 || size % 4 || size > 32768 || size > data.length - offset ||
        (kind === 6 && (size > 4088 || size < 36))) {
      return false;
    }
    if (kind === 6 && !validCaptions(data.subarray(offset + 4, offset + size))) return false;
    offset += size;
  }
  return false;
}

/** Checks a pack as the game does; returns what it holds. */
export function checkPack(file, languages) {
  const size = fs.statSync(file).size;
  if (size > MAX_PACK) fail("Pack exceeds 1 GiB");
  const fd = fs.openSync(file, "r");
  const read = (offset, length) => {
    const data = Buffer.alloc(length);
    if (fs.readSync(fd, data, 0, length, offset) !== length) fail("Truncated pack");
    return data;
  };
  try {
    const header = read(0, HEADER_BYTES);
    if (!header.subarray(0, 8).equals(MAGIC) || header.readUInt32LE(8) !== 1) fail("Not a language pack (MGSLOC01, version 1)");
    const [language, count, total] = [12, 16, 20].map((at) => header.readUInt32LE(at));
    if (!languages.includes(language)) fail(`Unsupported pack language ${language}`);
    if (!count || count > MAX_RECORDS) fail("Invalid record count");
    if (total !== size) fail("Pack size differs from its header (truncated?)");
    if (header.readUInt32LE(28)) fail("Reserved header field is not zero");
    const index = read(HEADER_BYTES, count * ENTRY_BYTES);
    if (crc32(index) !== header.readUInt32LE(24)) fail("Index checksum mismatch");
    const summary = { language, records: count, kinds: {}, streams: 0, bytes: size };
    let offset = HEADER_BYTES + index.length;
    let previous = null;
    let font = false;
    for (let i = 0; i < count; ++i) {
      const [kind, disc, id, at, length, crc] = [0, 4, 8, 12, 16, 20].map((j) => index.readUInt32LE(i * ENTRY_BYTES + j));
      const where = `record ${kind}/${disc}/${id}`;
      if (!(kind >= DESCRIPTION && kind <= DEMO) || at !== offset || !length || length > MAX_PAYLOAD || length > total - offset) {
        fail(`Invalid index entry: ${where}`);
      }
      if (previous && (previous[0] - kind || previous[1] - disc || previous[2] - id || 0) >= 0) fail(`Index out of order: ${where}`);
      previous = [kind, disc, id];
      if (kind >= VOX && !(disc >= 1 && disc <= 2 && id < 449850)) fail(`Invalid stream key: ${where}`);
      if (kind < VOX && (disc || length > 65536)) fail(`Invalid record: ${where}`);
      const data = read(at, length);
      if (crc32(data) !== crc) fail(`Checksum mismatch: ${where}`);
      const valid =
        kind >= VOX ? validStream(data)
        : kind === FONT ? id === 0 && validFont(data)
        : kind === TEXT ? validText(data, id)
        : length < 1024 && data[length - 1] === 0 && !data.subarray(0, length - 1).includes(0);
      if (!valid) fail(`Invalid ${KIND_NAMES[kind]} record: ${where}`);
      font ||= kind === FONT;
      summary.kinds[KIND_NAMES[kind]] = (summary.kinds[KIND_NAMES[kind]] || 0) + 1;
      if (kind >= VOX) ++summary.streams;
      offset += length;
    }
    if (offset !== total) fail("Records do not fill the pack");
    if (!font) fail("Pack has no font record");
    return summary;
  } finally {
    fs.closeSync(fd);
  }
}

export function addTranslation(records, source, translated) {
  if (source.equals(translated)) return;
  if (!source.length || !translated.length || source.includes(0) || translated.includes(0)) {
    fail("Translation must contain two nonempty terminated strings");
  }
  const id = textHash(source);
  const length = Buffer.alloc(4);
  length.writeUInt32LE(source.length);
  const payload = Buffer.concat([length, source, Buffer.alloc(1), translated, Buffer.alloc(1)]);
  const existing = records.get(TEXT, 0, id);
  if (existing && !existing.equals(payload)) fail("Ambiguous translation or text hash collision");
  records.set(TEXT, 0, id, payload);
}
