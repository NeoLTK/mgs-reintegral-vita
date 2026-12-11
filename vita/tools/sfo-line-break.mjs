#!/usr/bin/env node
// Turns each '~' of a param.sfo's TITLE and STITLE into a line break, in
// place: the bubble shows the title on two lines. vita-mksfoex takes the
// title on its command line, where Windows cannot pass a line break.
//
//   node vita/tools/sfo-line-break.mjs param.sfo
import fs from "node:fs";

const file = process.argv[2];
const sfo = fs.readFileSync(file);
if (sfo.readUInt32BE(0) !== 0x00505346) { // "\0PSF"
  console.error(`[sfo] ${file}: not a param.sfo`);
  process.exit(1);
}
const keys = sfo.readUInt32LE(8), data = sfo.readUInt32LE(12), count = sfo.readUInt32LE(16);
let changed = 0;
for (let i = 0; i < count; ++i) {
  const entry = 20 + i * 16;
  const keyAt = keys + sfo.readUInt16LE(entry);
  const key = sfo.toString("latin1", keyAt, sfo.indexOf(0, keyAt));
  const format = sfo.readUInt16LE(entry + 2), length = sfo.readUInt32LE(entry + 4);
  const valueAt = data + sfo.readUInt32LE(entry + 12);
  if ((key === "TITLE" || key === "STITLE") && format === 0x0204) {
    for (let j = valueAt; j < valueAt + length; ++j) {
      if (sfo[j] === 0x7e) {
        sfo[j] = 0x0a;
        ++changed;
      }
    }
  }
}
fs.writeFileSync(file, sfo);
console.log(`[sfo] ${file}: ${changed} line break(s)`);
