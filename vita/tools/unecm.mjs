#!/usr/bin/env node
// Decode an ECM image (Neill Corlett's Error Code Modeler, format 1) back to
// the original file, regenerating the CD-ROM EDC/ECC fields the encoder
// dropped from every recognised sector.
//
//   node vita/tools/unecm.mjs <image.bin.ecm> [<image.bin>]
//
// ECM stream: "ECM\0", then records. Each record starts with a type and a
// count packed in 7-bit groups (first byte: continuation bit 7, count bits
// 6..2, type bits 1..0); a count of 0xFFFFFFFF ends the records.
//   type 0  raw bytes, copied as they are
//   type 1  Mode 1 sectors: 3 address bytes + 2048 data bytes each
//   type 2  Mode 2 Form 1 bodies: 4 subheader bytes + 2048 data bytes,
//           written back as 2336 bytes (the 16-byte sync/header is raw data)
//   type 3  Mode 2 Form 2 bodies: 4 subheader bytes + 2324 data bytes
// The file ends with the EDC (CD-ROM CRC) of the whole original file: the
// decode is only declared good when it matches.

import fs from "node:fs";

const [inPath, outArg] = process.argv.slice(2);
if (!inPath) {
    console.error("usage: node vita/tools/unecm.mjs <image.bin.ecm> [<image.bin>]");
    process.exit(1);
}
const outPath = outArg || inPath.replace(/\.ecm$/i, "");
if (outPath === inPath) {
    console.error("error: give an output name (the input does not end with .ecm)");
    process.exit(1);
}

// ---- tables: GF(2^8) for the Reed-Solomon parity, CRC for the EDC ----------
const eccF = new Uint8Array(256);
const eccB = new Uint8Array(256);
const edcLut = new Uint32Array(256);
for (let i = 0; i < 256; i++) {
    const j = ((i << 1) ^ (i & 0x80 ? 0x11d : 0)) & 0xff;
    eccF[i] = j;
    eccB[i ^ j] = i;
    let edc = i;
    for (let k = 0; k < 8; k++) edc = (edc >>> 1) ^ (edc & 1 ? 0xd8018001 : 0);
    edcLut[i] = edc >>> 0;
}

function edcBlock(edc, buf, start, length) {
    for (let i = start, end = start + length; i < end; i++) {
        edc = (edc >>> 8) ^ edcLut[(edc ^ buf[i]) & 0xff];
    }
    return edc >>> 0;
}

function eccBlock(sec, src, majorCount, minorCount, majorMult, minorInc, dest) {
    const size = majorCount * minorCount;
    for (let major = 0; major < majorCount; major++) {
        let index = (major >> 1) * majorMult + (major & 1);
        let a = 0;
        let b = 0;
        for (let minor = 0; minor < minorCount; minor++) {
            const t = sec[src + index];
            index += minorInc;
            if (index >= size) index -= size;
            a ^= t;
            b ^= t;
            a = eccF[a];
        }
        a = eccB[eccF[a] ^ b];
        sec[dest + major] = a;
        sec[dest + major + majorCount] = a ^ b;
    }
}

// P parity first: Q covers the P bytes. Mode 2 computes both over a zeroed
// header (address and mode).
function eccGenerate(sec, zeroAddress) {
    const saved = sec.slice(12, 16);
    if (zeroAddress) sec.fill(0, 12, 16);
    eccBlock(sec, 0x0c, 86, 24, 2, 86, 0x81c);
    eccBlock(sec, 0x0c, 52, 43, 86, 88, 0x8c8);
    if (zeroAddress) sec.set(saved, 12);
}

function putLE32(sec, at, value) {
    sec[at] = value & 0xff;
    sec[at + 1] = (value >>> 8) & 0xff;
    sec[at + 2] = (value >>> 16) & 0xff;
    sec[at + 3] = (value >>> 24) & 0xff;
}

function eccEdcGenerate(sec, type) {
    if (type === 1) {
        putLE32(sec, 0x810, edcBlock(0, sec, 0x00, 0x810));
        sec.fill(0, 0x814, 0x81c);
        eccGenerate(sec, false);
    } else if (type === 2) {
        putLE32(sec, 0x818, edcBlock(0, sec, 0x10, 0x808));
        eccGenerate(sec, true);
    } else {
        putLE32(sec, 0x92c, edcBlock(0, sec, 0x10, 0x91c));
    }
}

// ---- decode -----------------------------------------------------------------
const src = fs.readFileSync(inPath);
if (src.length < 4 || src.toString("latin1", 0, 4) !== "ECM\0") {
    console.error("error: not an ECM file (no ECM\\0 signature)");
    process.exit(1);
}
const fd = fs.openSync(outPath, "w");
const chunk = Buffer.alloc(16 << 20);
let fill = 0;
let written = 0;
function emit(buf, start, length) {
    while (length > 0) {
        const n = Math.min(length, chunk.length - fill);
        chunk.set(buf.subarray(start, start + n), fill);
        fill += n;
        start += n;
        length -= n;
        if (fill === chunk.length) {
            fs.writeSync(fd, chunk, 0, fill);
            written += fill;
            fill = 0;
        }
    }
}
function corrupt(what) {
    console.error(`error: corrupt ECM at byte ${pos} (${what})`);
    fs.closeSync(fd);
    process.exit(2);
}

const sec = new Uint8Array(2352);
const counts = [0, 0, 0, 0];
let pos = 4;
let check = 0;
const t0 = Date.now();
for (;;) {
    if (pos >= src.length) corrupt("premature end");
    let c = src[pos++];
    const type = c & 3;
    let num = (c >> 2) & 0x1f;
    let bits = 5;
    while (c & 0x80) {
        if (pos >= src.length || bits > 26) corrupt("compteur");
        c = src[pos++];
        num = (num | ((c & 0x7f) << bits)) >>> 0;
        bits += 7;
    }
    if (num === 0xffffffff) break;
    num += 1;
    if (type === 0) {
        if (pos + num > src.length) corrupt("truncated raw data");
        check = edcBlock(check, src, pos, num);
        emit(src, pos, num);
        pos += num;
        counts[0] += num;
        continue;
    }
    const body = type === 1 ? 0x803 : type === 2 ? 0x804 : 0x918;
    if (pos + body * num > src.length) corrupt("truncated sectors");
    for (let n = 0; n < num; n++) {
        sec.fill(0);
        sec.fill(0xff, 1, 11);
        if (type === 1) {
            sec[0x0f] = 1;
            sec.set(src.subarray(pos, pos + 3), 0x0c);
            sec.set(src.subarray(pos + 3, pos + 0x803), 0x10);
            pos += 0x803;
            eccEdcGenerate(sec, 1);
            check = edcBlock(check, sec, 0, 2352);
            emit(sec, 0, 2352);
        } else {
            sec[0x0f] = 2;
            sec.set(src.subarray(pos, pos + body), 0x14);
            pos += body;
            sec.copyWithin(0x10, 0x14, 0x18); // the subheader is stored twice
            eccEdcGenerate(sec, type);
            check = edcBlock(check, sec, 0x10, 2336);
            emit(sec, 0x10, 2336);
        }
    }
    counts[type] += num;
}
if (pos + 4 > src.length) corrupt("EDC finale absente");
const stored = src.readUInt32LE(pos);
pos += 4;
fs.writeSync(fd, chunk, 0, fill);
written += fill;
fs.closeSync(fd);

const ok = stored === check;
console.log(`output: ${outPath} (${written} bytes, ${(written / 2352).toFixed(2)} sectors of 2352)`);
console.log(`records: ${counts[0]} raw bytes, ${counts[1]} Mode 1, ` +
    `${counts[2]} Mode 2 Form 1, ${counts[3]} Mode 2 Form 2 (${Date.now() - t0} ms)`);
console.log(`overall EDC: expected ${stored.toString(16).padStart(8, "0")}, ` +
    `computed ${check.toString(16).padStart(8, "0")} -> ${ok ? "OK" : "FAILED"}`);
if (pos !== src.length) console.log(`warning: ${src.length - pos} bytes after the end of the records`);
process.exit(ok ? 0 : 3);
