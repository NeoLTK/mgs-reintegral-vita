// PC releases (Windows, 2000) as donors. They derive from Integral: their
// scripts name the same resources and mostly have the same shape, so they
// map onto Integral's better than the PlayStation releases do.
//
// Disc 1 holds an installer cabinet (INSTALL.CAB) with the stages
// (stage.mgz, a ZIP of named resources per stage: stage/s00a/scenerio.gcx),
// the Codec (radio.dat, addressed by byte offset as on the US disc) and part
// of the speech and cinematics; the rest are files on the two CDs. Scripts
// refer to them by name: speech 0xFC000000 + six hex digits (VC014201.VOX),
// cinematics 0xFD000000 + six hex digits (S0104A0.DMO). Their streams have
// the PlayStation's packets (SPU ADPCM sound, captions on channel 3).
import zlib from "node:zlib";
import { Disc, fail, fileHash, sha256 } from "./disc.mjs";
import { extractCabinet } from "./cab.mjs";
import { procedures } from "./script.mjs";
import { streams } from "./stream.mjs";

const MiB = 1024 * 1024;
const VOX_NAME = /^(?:install\/)?vox\/vc([0-9a-f]{6})\.vox$/i;
const DEMO_NAME = /^(?:install\/)?demo\/s([0-9a-f]{6})\.dmo$/i;

/** The game's 16-bit name hash (libgv/strcode.c): the identity of a resource in STAGE.DIR. */
export function strCode(name) {
  let id = 0;
  for (const c of Buffer.from(name, "latin1")) id = ((((id << 5) | (id >>> 11)) & 0xffff) + c) & 0xffff;
  return id;
}

/** The files of a ZIP archive (stored or deflated): name -> Buffer, checked against their CRC-32. */
export function readZip(data) {
  let end = data.length - 22;
  const stop = Math.max(0, data.length - 22 - 65535);
  while (end >= stop && data.readUInt32LE(end) !== 0x06054b50) --end;
  if (end < stop) fail("Not a ZIP archive");
  const count = data.readUInt16LE(end + 10);
  const files = new Map();
  for (let i = 0, p = data.readUInt32LE(end + 16); i < count; ++i) {
    if (data.readUInt32LE(p) !== 0x02014b50) fail("Damaged ZIP directory");
    const [method, crc, compressed, size] = [data.readUInt16LE(p + 10), data.readUInt32LE(p + 16), data.readUInt32LE(p + 20), data.readUInt32LE(p + 24)];
    const [nameLength, extra, comment, local] = [data.readUInt16LE(p + 28), data.readUInt16LE(p + 30), data.readUInt16LE(p + 32), data.readUInt32LE(p + 42)];
    const name = data.toString("latin1", p + 46, p + 46 + nameLength);
    p += 46 + nameLength + extra + comment;
    if (name.endsWith("/")) continue;
    if (data.readUInt32LE(local) !== 0x04034b50) fail(`Damaged ZIP entry ${name}`);
    const at = local + 30 + data.readUInt16LE(local + 26) + data.readUInt16LE(local + 28);
    const raw = data.subarray(at, at + compressed);
    const content = method === 0 ? raw : method === 8 ? zlib.inflateRawSync(raw) : fail(`Unsupported ZIP method ${method}: ${name}`);
    if (content.length !== size || (zlib.crc32(content) >>> 0) !== crc) fail(`ZIP entry ${name} fails its checksum`);
    files.set(name, content);
  }
  return files;
}

function volumeId(disc) {
  return disc.read(16, 2048).toString("latin1", 40, 72).trim();
}

/** Speech or cinematic files: reference -> packets of their single stream (a later copy wins). */
function addStream(bank, seen, conflicts, base, digits, data, name) {
  const found = streams(data);
  if (found.size !== 1 || !found.has(0)) fail(`${name} is not a single stream`);
  const key = base + parseInt(digits, 16);
  if (seen.has(key) && !seen.get(key).equals(data)) conflicts.push(name);
  seen.set(key, data);
  bank.set(key, found.get(0));
}

/**
 * Reads a PC release: its scripts and Codec, and for each disc the speech
 * and cinematics it can play (the installed files, then that CD's).
 */
export function readPcRelease(images, profile, log) {
  const sources = [];
  const discs = [];
  let installed;
  images.forEach((image, number) => {
    log(`PC disc ${number + 1}/2: reading and checking ${profile.name}…`);
    const disc = new Disc(image);
    try {
      const files = disc.catalogue();
      const volume = volumeId(disc);
      if (volume !== profile.volumes[number]) {
        fail(`${profile.name} disc ${number + 1} expected (volume ${profile.volumes[number]}); ${image} is ${volume || "unnamed"}`);
      }
      const source = { volume, image: disc.image, imageSha256: fileHash(disc.image) };
      if (number === 0) {
        const cabinet = disc.readFile(files, profile.installer, 512 * MiB);
        source.installerSha256 = sha256(cabinet);
        if (source.installerSha256 !== profile.installerSha256) fail(`Unsupported revision of ${profile.name}: ${profile.installer} differs from the known one`);
        log(`PC disc 1/2: unpacking ${profile.installer}…`);
        installed = extractCabinet(cabinet, (name) => /^install\/(stage\.mgz|radio\.dat|vox\/.*\.vox|demo\/.*\.dmo)$/i.test(name));
      }
      const own = new Map();
      for (const [name, entry] of files) {
        if (/^(VOX|DEMO)\//.test(name)) own.set(name, disc.read(entry.lba, entry.size));
      }
      discs.push(own);
      sources.push(source);
    } finally {
      disc.close();
    }
  });

  const get = (name) => {
    const key = [...installed.keys()].find((k) => k.toLowerCase() === `install/${name}`);
    if (!key) fail(`${profile.installer} has no ${name}`);
    return installed.get(key);
  };
  const stage = readZip(get("stage.mgz"));
  const scripts = new Map();
  for (const [name, data] of stage) {
    const match = /^stage\/([a-z0-9_]{1,8})\/([a-z0-9_]+)\.gcx$/i.exec(name);
    if (!match) continue;
    const key = `${match[1].toLowerCase()}\0${strCode(match[2].toLowerCase()).toString(16).padStart(4, "0")}.g`;
    if (scripts.has(key)) fail(`Two scripts of ${match[1]} share the identity of ${name}`);
    scripts.set(key, { stage: match[1].toLowerCase(), procedures: procedures(data) });
  }
  const font = stage.get("stage/init/font.res");
  if (!font) fail("stage.mgz has no stage/init/font.res");

  // per Integral disc: the installed streams, then that CD's own
  const conflicts = [];
  const banks = discs.map((own) => {
    const [vox, demo, seen] = [new Map(), new Map(), new Map()];
    for (const [name, data] of [...installed, ...own]) {
      let match;
      if ((match = VOX_NAME.exec(name))) addStream(vox, seen, conflicts, 0xfc000000, match[1], data, name);
      else if ((match = DEMO_NAME.exec(name))) addStream(demo, seen, conflicts, 0xfd000000, match[1], data, name);
    }
    return { vox, demo };
  });
  return { sources, scripts, radio: get("radio.dat"), font, banks, conflicts };
}
