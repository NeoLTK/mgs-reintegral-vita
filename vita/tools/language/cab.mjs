// Microsoft cabinet files (MSCF), for the installers of PC releases: stored
// and LZX folders of a single-cabinet set. The LZX decoder follows the
// format as libmspack's lzxd.c implements it (LGPL; reimplemented here, no
// code copied): 32 KiB frames, verbatim, aligned and uncompressed blocks,
// three repeated offsets, Intel E8 call translation of the output.
import { fail } from "./disc.mjs";

const FRAME = 32768;
const NUM_CHARS = 256;
const MIN_MATCH = 2;
const PRIMARY_LENGTHS = 7;
const SECONDARY_LENGTHS = 249;
const [VERBATIM, ALIGNED, UNCOMPRESSED] = [1, 2, 3];

const EXTRA_BITS = new Uint8Array(52);
const POSITION_BASE = new Uint32Array(51);
for (let i = 0, j = 0; i < 51; i += 2) {
  EXTRA_BITS[i] = EXTRA_BITS[i + 1] = j;
  if (i !== 0 && j < 17) ++j;
}
for (let i = 0, j = 0; i < 51; ++i) {
  POSITION_BASE[i] = j;
  j += 2 ** EXTRA_BITS[i];
}

/** 16-bit little-endian words read most significant bit first; raw bytes for uncompressed blocks. */
class Bits {
  constructor(data) {
    this.data = data;
    this.pos = 0;
    this.buffer = 0;
    this.left = 0;
  }
  // past the end of the data, zero words, as a decoder that reads ahead must see
  ensure(n) {
    while (this.left < n) {
      const { data, pos } = this;
      if (pos >= data.length + 4) fail("LZX data ends early");
      const word = (pos < data.length ? data[pos] : 0) | (pos + 1 < data.length ? data[pos + 1] << 8 : 0);
      this.pos += 2;
      this.buffer = (this.buffer << 16) | word; // at most 31 bits: never more than 15 are left before
      this.left += 16;
    }
  }
  peek(n) {
    return (this.buffer >>> (this.left - n)) & ((1 << n) - 1);
  }
  remove(n) {
    this.left -= n;
    this.buffer &= (1 << this.left) - 1;
  }
  read(n) {
    if (n > 16) return this.read(n - 16) * 65536 + this.read(16);
    if (!n) return 0;
    this.ensure(n);
    const value = this.peek(n);
    this.remove(n);
    return value;
  }
  byte() {
    if (this.pos >= this.data.length) fail("LZX data ends early");
    return this.data[this.pos++];
  }
}

const TABLE_BITS = 10;

/** A canonical Huffman code: a table for codes of up to 10 bits, a walk for longer ones. */
class Huffman {
  constructor(lengths, count) {
    const counts = new Uint16Array(17);
    for (let s = 0; s < count; ++s) counts[lengths[s]]++;
    counts[0] = 0;
    this.empty = counts.every((n) => n === 0);
    this.counts = counts;
    const offsets = new Uint16Array(18);
    for (let len = 1; len <= 16; ++len) offsets[len + 1] = offsets[len] + counts[len];
    this.symbols = new Uint16Array(count);
    const next = offsets.slice();
    for (let s = 0; s < count; ++s) if (lengths[s]) this.symbols[next[lengths[s]]++] = s;
    this.table = new Int32Array(1 << TABLE_BITS).fill(-1);
    let code = 0;
    let left = 1;
    for (let len = 1, index = 0; len <= 16; ++len) {
      left = left * 2 - counts[len];
      if (left < 0) fail("Over-subscribed LZX Huffman code");
      for (let k = 0; k < counts[len]; ++k, ++code, ++index) {
        if (len > TABLE_BITS) continue;
        const start = code << (TABLE_BITS - len);
        this.table.fill((this.symbols[index] << 5) | len, start, start + (1 << (TABLE_BITS - len)));
      }
      code <<= 1;
    }
    if (left > 0 && !this.empty) fail("Incomplete LZX Huffman code");
  }
  decode(bits) {
    if (this.empty) fail("LZX symbol from an empty Huffman code");
    bits.ensure(16);
    const entry = this.table[bits.peek(TABLE_BITS)];
    if (entry >= 0) {
      bits.remove(entry & 31);
      return entry >>> 5;
    }
    const code = bits.peek(16);
    for (let len = 1, first = 0, index = 0; len <= 16; ++len) {
      const c = code >>> (16 - len);
      const n = this.counts[len];
      if (c - first < n) {
        bits.remove(len);
        return this.symbols[index + c - first];
      }
      index += n;
      first = (first + n) << 1;
    }
    fail("Invalid LZX Huffman code");
  }
}

/** Code lengths sent as differences through a 20-symbol pretree (runs may run past `last`). */
function readLengths(bits, lengths, first, last) {
  const pre = new Uint8Array(20);
  for (let i = 0; i < 20; ++i) pre[i] = bits.read(4);
  const tree = new Huffman(pre, 20);
  for (let x = first; x < last; ) {
    const z = tree.decode(bits);
    if (z === 17) {
      for (let y = bits.read(4) + 4; y > 0; --y) lengths[x++] = 0;
    } else if (z === 18) {
      for (let y = bits.read(5) + 20; y > 0; --y) lengths[x++] = 0;
    } else if (z === 19) {
      let y = bits.read(1) + 4;
      let value = lengths[x] - tree.decode(bits);
      if (value < 0) value += 17;
      for (; y > 0; --y) lengths[x++] = value;
    } else {
      let value = lengths[x] - z;
      if (value < 0) value += 17;
      lengths[x++] = value;
    }
  }
}

/** Decodes one LZX stream (a cabinet folder) of `size` bytes. */
export function lzxDecode(input, size, windowBits) {
  if (windowBits < 15 || windowBits > 21) fail(`Unsupported LZX window: ${windowBits} bits`);
  const windowSize = 2 ** windowBits;
  const slots = windowBits === 20 ? 42 : windowBits === 21 ? 50 : windowBits * 2;
  const mainCount = NUM_CHARS + slots * 8;
  const window = new Uint8Array(windowSize);
  const mainLengths = new Uint8Array(mainCount + 64);
  const lengthLengths = new Uint8Array(SECONDARY_LENGTHS + 64);
  const alignedLengths = new Uint8Array(8);
  const output = Buffer.alloc(size);
  const bits = new Bits(input);
  let main, length, aligned;
  let r0 = 1, r1 = 1, r2 = 1;
  let blockType = 0, blockLength = 0, blockRemaining = 0;
  let intelStarted = false;
  let windowPos = 0, framePos = 0, done = 0, frame = 0, intelCurpos = 0;

  const intelFilesize = bits.read(1) ? bits.read(16) * 65536 + bits.read(16) : 0;

  const startBlock = () => {
    if (blockType === UNCOMPRESSED && blockLength & 1) bits.byte();
    blockType = bits.read(3);
    blockLength = blockRemaining = bits.read(16) * 256 + bits.read(8);
    if (blockType === ALIGNED || blockType === VERBATIM) {
      if (blockType === ALIGNED) {
        for (let i = 0; i < 8; ++i) alignedLengths[i] = bits.read(3);
        aligned = new Huffman(alignedLengths, 8);
      }
      readLengths(bits, mainLengths, 0, 256);
      readLengths(bits, mainLengths, 256, mainCount);
      main = new Huffman(mainLengths, mainCount);
      if (mainLengths[0xe8]) intelStarted = true;
      readLengths(bits, lengthLengths, 0, SECONDARY_LENGTHS);
      length = new Huffman(lengthLengths, SECONDARY_LENGTHS);
    } else if (blockType === UNCOMPRESSED) {
      intelStarted = true;
      if (bits.left === 0) bits.ensure(16); // 1 to 16 bits of padding, never none
      bits.left = 0;
      bits.buffer = 0;
      const r = [0, 0, 0].map(() => bits.byte() | (bits.byte() << 8) | (bits.byte() << 16) | (bits.byte() << 24));
      [r0, r1, r2] = r.map((v) => v >>> 0);
    } else {
      fail(`Invalid LZX block type ${blockType}`);
    }
  };

  while (done < size) {
    const frameSize = Math.min(FRAME, size - done);
    const frameEnd = framePos + frameSize;
    while (windowPos < frameEnd) {
      if (!blockRemaining) startBlock();
      if (blockType === UNCOMPRESSED) {
        const n = Math.min(blockRemaining, frameEnd - windowPos);
        if (bits.pos + n > input.length) fail("LZX data ends early");
        window.set(input.subarray(bits.pos, bits.pos + n), windowPos);
        bits.pos += n;
        windowPos += n;
        blockRemaining -= n;
        continue;
      }
      let element = main.decode(bits);
      if (element < NUM_CHARS) {
        window[windowPos++] = element;
        --blockRemaining;
        continue;
      }
      element -= NUM_CHARS;
      let matchLength = element & PRIMARY_LENGTHS;
      if (matchLength === PRIMARY_LENGTHS) matchLength += length.decode(bits);
      matchLength += MIN_MATCH;
      let offset = element >>> 3;
      if (offset === 0) {
        offset = r0;
      } else if (offset === 1) {
        offset = r1;
        r1 = r0;
        r0 = offset;
      } else if (offset === 2) {
        offset = r2;
        r2 = r0;
        r0 = offset;
      } else {
        const extra = offset >= 36 ? 17 : EXTRA_BITS[offset];
        if (blockType === VERBATIM) {
          offset = POSITION_BASE[offset] - 2 + bits.read(extra);
        } else {
          offset = POSITION_BASE[offset] - 2;
          if (extra > 3) {
            offset += bits.read(extra - 3) * 8 + aligned.decode(bits);
          } else if (extra === 3) {
            offset += aligned.decode(bits);
          } else if (extra > 0) {
            offset += bits.read(extra);
          } else {
            offset = 1;
          }
        }
        r2 = r1;
        r1 = r0;
        r0 = offset;
      }
      if (matchLength > blockRemaining || windowPos + matchLength > frameEnd) fail("LZX match runs past its block or frame");
      if (offset > done + (windowPos - framePos)) fail("LZX match before the start of the stream");
      let from = windowPos - offset;
      if (from < 0) from += windowSize;
      for (let i = 0; i < matchLength; ++i) {
        window[windowPos++] = window[from++];
        if (from === windowSize) from = 0;
      }
      blockRemaining -= matchLength;
    }
    // the frame is complete: realign the bits to the next 16-bit word
    if (bits.left > 0) bits.ensure(16);
    if (bits.left & 15) bits.remove(bits.left & 15);

    const out = output.subarray(done, done + frameSize);
    out.set(window.subarray(framePos, frameEnd));
    if (intelStarted && intelFilesize && frame < 32768 && frameSize > 10) {
      let curpos = intelCurpos;
      for (let i = 0; i < frameSize - 10; ) {
        if (out[i++] !== 0xe8) {
          ++curpos;
          continue;
        }
        const absolute = out.readInt32LE(i);
        if (absolute >= -curpos && absolute < intelFilesize) {
          out.writeInt32LE(absolute >= 0 ? absolute - curpos : absolute + intelFilesize, i);
        }
        i += 4;
        curpos += 5;
      }
      intelCurpos += frameSize;
    } else if (intelFilesize) {
      intelCurpos += frameSize;
    }
    ++frame;
    done += frameSize;
    framePos = frameEnd === windowSize ? 0 : frameEnd;
    if (windowPos === windowSize) windowPos = 0;
  }
  return output;
}

/** The files of a single cabinet (no set spanning several): name -> { folder, offset, size }. */
export function readCabinet(data) {
  if (data.toString("latin1", 0, 4) !== "MSCF") fail("Not a Microsoft cabinet (MSCF)");
  const coffFiles = data.readUInt32LE(16);
  const [folderCount, fileCount, flags] = [26, 28, 30].map((at) => data.readUInt16LE(at));
  if (flags & 3) fail("Cabinet sets spanning several files are not supported");
  let pos = 36;
  let folderReserve = 0;
  let dataReserve = 0;
  if (flags & 4) {
    folderReserve = data[38];
    dataReserve = data[39];
    pos = 40 + data.readUInt16LE(36);
  }
  const folders = [];
  for (let i = 0; i < folderCount; ++i, pos += 8 + folderReserve) {
    folders.push({ start: data.readUInt32LE(pos), blocks: data.readUInt16LE(pos + 4), compression: data.readUInt16LE(pos + 6), dataReserve });
  }
  const files = new Map();
  for (let i = 0, at = coffFiles; i < fileCount; ++i) {
    const size = data.readUInt32LE(at);
    const offset = data.readUInt32LE(at + 4);
    const folder = data.readUInt16LE(at + 8);
    const attributes = data.readUInt16LE(at + 14);
    const end = data.indexOf(0, at + 16);
    if (end < 0) fail("Truncated cabinet file entry");
    const name = data.toString(attributes & 0x80 ? "utf8" : "latin1", at + 16, end).replace(/\\/g, "/");
    if (folder >= folders.length) fail(`Cabinet file ${name} continues in another cabinet`);
    files.set(name, { folder, offset, size });
    at = end + 1;
  }
  return { folders, files };
}

/** Decodes a folder: its CFDATA blocks, stored or LZX. */
export function readFolder(data, folder) {
  const parts = [];
  let size = 0;
  for (let i = 0, pos = folder.start; i < folder.blocks; ++i) {
    const compressed = data.readUInt16LE(pos + 4);
    size += data.readUInt16LE(pos + 6);
    pos += 8 + folder.dataReserve;
    parts.push(data.subarray(pos, pos + compressed));
    pos += compressed;
  }
  const input = Buffer.concat(parts);
  const type = folder.compression & 15;
  if (type === 0) return input;
  if (type === 3) return lzxDecode(input, size, (folder.compression >> 8) & 31);
  fail(`Unsupported cabinet compression ${folder.compression.toString(16)} (stored and LZX only)`);
}

/** The files a predicate keeps, decoded: name -> Buffer. */
export function extractCabinet(data, keep = () => true) {
  const { folders, files } = readCabinet(data);
  const result = new Map();
  folders.forEach((folder, index) => {
    const wanted = [...files].filter(([name, file]) => file.folder === index && keep(name));
    if (!wanted.length) return;
    const content = readFolder(data, folder);
    for (const [name, file] of wanted) {
      if (file.offset + file.size > content.length) fail(`Cabinet file ${name} lies outside its folder`);
      result.set(name, Buffer.from(content.subarray(file.offset, file.offset + file.size)));
    }
  });
  return result;
}
