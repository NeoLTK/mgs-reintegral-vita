// Disc images for the language importer: the ISO 9660 file system of a raw
// MODE2/2352 BIN (or its single-track CUE) or of a 2048-byte ISO, opened
// read-only. Port of RE:INTEGRAL's tools/import_content.py (MIT), whose raw
// sector layout follows David Montero's extractor (davidmonterocrespo24/
// mgs_reversing port/extract_disc.py at 5a2c7ee2).
//
// A 2048-byte ISO keeps only the user data of each sector, without the XA
// subheaders: the files the importer reads are all Form 1 on the BIN images,
// so they are whole in an ISO too (Form 2 sectors, the movies' audio, are not).
import crypto from "node:crypto";
import fs from "node:fs";
import path from "node:path";

export const SECTOR_BYTES = 2352;
export const BLOCK_BYTES = 2048;
const SYNC = Buffer.from("00ffffffffffffffffffff00", "hex");
const METADATA_LIMIT = 4 * 1024 * 1024;
const CHUNK_SECTORS = 1024;

/** A disc or data error: what the original importer raises as ValueError. */
export class FormatError extends Error {}
export const fail = (message) => {
  throw new FormatError(message);
};

/** The image named by a single-track CUE, next to it: { image, raw } (MODE2/2352 or MODE1/2048). */
export function cueImage(cue) {
  let text = fs.readFileSync(cue, "utf8");
  if (text.charCodeAt(0) === 0xfeff) text = text.slice(1); // a byte order mark
  const lines = text
    .split(/\r\n|\n|\r/)
    .map((line) => line.trim())
    .filter((line) => line && !line.startsWith("REM "));
  const modes = { "TRACK 01 MODE2/2352": true, "TRACK 01 MODE1/2048": false };
  if (lines.length !== 3 || !(lines[1] in modes) || lines[2] !== "INDEX 01 00:00:00") {
    fail(`Unsupported CUE layout: ${path.basename(cue)} (one MODE2/2352 or MODE1/2048 track expected)`);
  }
  const match = /^FILE "([^"/\\]+)" BINARY$/.exec(lines[0]);
  if (!match) fail(`CUE must name one local BIN file: ${path.basename(cue)}`);
  const image = path.join(path.dirname(cue), match[1]);
  if (!fs.existsSync(image) || !fs.lstatSync(image).isFile()) fail(`CUE image is not a regular file: ${image}`);
  if (path.dirname(fs.realpathSync(image)) !== fs.realpathSync(path.dirname(cue))) {
    fail("CUE image escapes its source directory");
  }
  return { image, raw: modes[lines[1]] };
}

function bothEndian(data, offset, width) {
  const little = width === 2 ? data.readUInt16LE(offset) : data.readUInt32LE(offset);
  const big = width === 2 ? data.readUInt16BE(offset + 2) : data.readUInt32BE(offset + 4);
  if (little !== big) fail("ISO9660 endian copies disagree");
  return little;
}

function directoryRecord(record, parent) {
  if (record.length < 34 || record[0] !== record.length || 33 + record[32] > record.length) {
    fail("Invalid ISO directory record length");
  }
  if (record[1] || record[25] & ~3 || record[26] || record[27]) {
    fail("Extended, multi-extent or interleaved ISO entries are unsupported");
  }
  if (bothEndian(record, 28, 2) !== 1) fail("Multi-volume ISO entries are unsupported");
  const name = record.subarray(33, 33 + record[32]);
  let entryPath = "";
  if (!(name.length === 1 && name[0] <= 1)) {
    if (name.some((byte) => byte >= 0x80)) fail("Non-ASCII ISO filename");
    let text = name.toString("latin1");
    if (text.endsWith(";1")) text = text.slice(0, -2);
    if (!/^[A-Z0-9_][A-Z0-9_.-]*$/.test(text) || text.endsWith(".")) {
      fail(`Unsafe or unsupported ISO filename: ${JSON.stringify(text)}`);
    }
    if (["CON", "PRN", "AUX", "NUL"].includes(text.split(".", 1)[0]) || /^(?:COM|LPT)[1-9](?:\.|$)/.test(text)) {
      fail(`Reserved Windows filename: ${text}`);
    }
    entryPath = parent ? `${parent}/${text}` : text;
  }
  return {
    path: entryPath,
    lba: bothEndian(record, 2, 4),
    size: bothEndian(record, 10, 4),
    directory: Boolean(record[25] & 2),
  };
}

export class Disc {
  /** @param {string} file a .cue, a raw .bin or a 2048-byte .iso */
  constructor(file) {
    const cue = path.extname(file).toLowerCase() === ".cue" ? cueImage(file) : null;
    this.image = cue ? cue.image : file;
    if (!fs.existsSync(this.image) || !fs.lstatSync(this.image).isFile()) {
      fail(`Select a regular disc image (BIN or ISO) or its single-track CUE: ${file}`);
    }
    this.size = fs.statSync(this.image).size;
    this.fd = fs.openSync(this.image, "r");
    const head = Buffer.alloc(12);
    fs.readSync(this.fd, head, 0, 12, 0);
    if (this.size % SECTOR_BYTES === 0 && head.equals(SYNC) && cue?.raw !== false) {
      this.raw = true;
    } else if (this.size % BLOCK_BYTES === 0 && !head.equals(SYNC) && cue?.raw !== true) {
      this.raw = false;
    } else {
      this.close();
      fail(`Not a complete disc image: ${path.basename(this.image)} (raw 2352-byte sectors or a 2048-byte ISO expected)`);
    }
    this.unit = this.raw ? SECTOR_BYTES : BLOCK_BYTES;
    this.sectors = this.size / this.unit;
    if (this.sectors < 17) fail("Disc image is too short");
  }

  close() {
    if (this.fd !== undefined) fs.closeSync(this.fd);
    this.fd = undefined;
  }

  extent(lba, size) {
    const count = Math.ceil(size / BLOCK_BYTES);
    if (lba < 0 || size < 0 || lba + count > this.sectors) {
      fail(`Disc extent is outside the image: LBA ${lba}, bytes ${size}`);
    }
    return count;
  }

  /** The 2048-byte user data of `size` bytes from `lba`, one Form 1 block after another. */
  read(lba, size) {
    const count = this.extent(lba, size);
    const output = Buffer.allocUnsafe(count * BLOCK_BYTES);
    if (!this.raw) {
      readFully(this.fd, output, lba * BLOCK_BYTES);
      return output.subarray(0, size);
    }
    const chunk = Buffer.allocUnsafe(Math.min(count, CHUNK_SECTORS) * SECTOR_BYTES);
    for (let done = 0; done < count; ) {
      const n = Math.min(count - done, CHUNK_SECTORS);
      const raw = chunk.subarray(0, n * SECTOR_BYTES);
      readFully(this.fd, raw, (lba + done) * SECTOR_BYTES);
      for (let i = 0; i < n; ++i) {
        const sector = raw.subarray(i * SECTOR_BYTES, (i + 1) * SECTOR_BYTES);
        const at = lba + done + i;
        if (!sector.subarray(0, 12).equals(SYNC) || sector[15] !== 2) fail(`Invalid MODE2 sector at LBA ${at}`);
        if (sector.readUInt32LE(16) !== sector.readUInt32LE(20)) fail(`XA subheader copies disagree at LBA ${at}`);
        if (sector[18] & 0x20) fail(`ISO metadata cannot use a Form2 sector: LBA ${at}`);
        sector.copy(output, (done + i) * BLOCK_BYTES, 24, 24 + BLOCK_BYTES);
      }
      done += n;
    }
    return output.subarray(0, size);
  }

  readMetadata(lba, size) {
    this.extent(lba, size);
    if (size > METADATA_LIMIT) fail("ISO directory/identity metadata exceeds the size limit");
    return this.read(lba, size);
  }

  root() {
    const pvd = this.read(16, BLOCK_BYTES);
    if (!pvd.subarray(0, 7).equals(Buffer.from("\x01CD001\x01", "latin1"))) {
      fail("Expected ISO9660 primary volume descriptor at LBA 16");
    }
    if (bothEndian(pvd, 128, 2) !== BLOCK_BYTES) fail("Unsupported ISO logical block size");
    if (bothEndian(pvd, 80, 4) > this.sectors) fail("ISO volume exceeds the image");
    const root = directoryRecord(pvd.subarray(156, 190), "");
    if (!root.directory) fail("ISO root is not a directory");
    return root;
  }

  children(entry) {
    const data = this.readMetadata(entry.lba, entry.size);
    const children = [];
    for (let offset = 0; offset < data.length; ) {
      const length = data[offset];
      if (length === 0) {
        offset = (Math.floor(offset / BLOCK_BYTES) + 1) * BLOCK_BYTES;
        continue;
      }
      if (offset + length > data.length || (offset % BLOCK_BYTES) + length > BLOCK_BYTES) {
        fail("Truncated or cross-sector ISO directory record");
      }
      const child = directoryRecord(data.subarray(offset, offset + length), entry.path);
      offset += length;
      if (child.path) {
        this.extent(child.lba, child.size);
        children.push(child);
      }
    }
    return children;
  }

  /** Every file of the disc, by path ("MGS/STAGE.DIR"). */
  catalogue() {
    const pending = [this.root()];
    const directories = new Set();
    const paths = new Set();
    const files = [];
    while (pending.length) {
      const directory = pending.pop();
      if (directories.has(directory.lba) || directories.size >= 1024) {
        fail("Cyclic, aliased or excessive ISO directory tree");
      }
      directories.add(directory.lba);
      for (const entry of this.children(directory)) {
        const folded = entry.path.toLowerCase();
        if (paths.has(folded)) fail(`Duplicate ISO path: ${entry.path}`);
        paths.add(folded);
        (entry.directory ? pending : files).push(entry);
      }
    }
    files.sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));
    return new Map(files.map((entry) => [entry.path, entry]));
  }

  /** The executable SYSTEM.CNF boots, as "SLUS_005.94" (its last path part). */
  bootName(files) {
    const system = files.get("SYSTEM.CNF");
    if (!system) fail("Disc has no SYSTEM.CNF: not a PlayStation disc (the PC release is not supported)");
    const config = this.readMetadata(system.lba, system.size).toString("latin1");
    const boot = [...config.matchAll(/^BOOT\s*=\s*cdrom:\\([^;\r\n]+);1\s*$/gim)].map((m) => m[1]);
    if (boot.length !== 1) fail("SYSTEM.CNF has no single BOOT line");
    return boot[0].split("\\").pop().toUpperCase();
  }

  readFile(files, name, limit) {
    const entry = files.get(name);
    if (!entry || !(entry.size > 0 && entry.size <= limit)) fail(`Missing or oversized disc resource: ${name}`);
    return this.read(entry.lba, entry.size);
  }
}

function readFully(fd, buffer, position) {
  for (let done = 0; done < buffer.length; ) {
    const n = fs.readSync(fd, buffer, done, buffer.length - done, position + done);
    if (n <= 0) fail("Unexpected end of the disc image");
    done += n;
  }
}

export const sha256 = (data) => crypto.createHash("sha256").update(data).digest("hex");

export function fileHash(file) {
  const hash = crypto.createHash("sha256");
  const fd = fs.openSync(file, "r");
  try {
    const buffer = Buffer.allocUnsafe(8 << 20);
    for (let position = 0; ; ) {
      const n = fs.readSync(fd, buffer, 0, buffer.length, position);
      if (n <= 0) break;
      hash.update(buffer.subarray(0, n));
      position += n;
    }
  } finally {
    fs.closeSync(fd);
  }
  return hash.digest("hex");
}
