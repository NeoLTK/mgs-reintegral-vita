// The resources of STAGE.DIR, per stage. Port of RE:INTEGRAL's
// tools/list_assets.py (MIT); layouts follow FoxdieTeam mgs_reversing
// source/libfs/datacnf.h and cdstage.c.
import { fail } from "./disc.mjs";

const BLOCK = 2048;
const [CACHE, NORMAL, RESIDENT, STREAM] = [0x63, 0x6e, 0x72, 0x73]; // 'c', 'n', 'r', 's'

function readAt(data, offset, size, limit = data.length) {
  if (Math.min(offset, size) < 0 || offset + size > limit) fail("Stage resource extent is outside STAGE.DIR");
  return data.subarray(offset, offset + size);
}

/** Stage name -> byte offset of its data in STAGE.DIR, in the table's order. */
export function stageTable(data) {
  const header = readAt(data, 0, BLOCK);
  const tableSize = header.readUInt32LE(0);
  if (tableSize > BLOCK - 4 || tableSize % 12) fail("Invalid STAGE.DIR table size");
  const stages = new Map();
  for (let offset = 4; offset < 4 + tableSize; offset += 12) {
    let end = offset + 8;
    while (end > offset && header[end - 1] === 0) --end;
    const name = header.toString("latin1", offset, end);
    if (!/^[a-z0-9_]{1,8}$/.test(name) || stages.has(name)) fail("Invalid or duplicate stage name");
    const sector = header.readUInt32LE(offset + 8);
    if (sector === 0 || sector * BLOCK >= data.length) fail(`Stage ${name} is outside STAGE.DIR`);
    stages.set(name, sector * BLOCK);
  }
  return stages;
}

function stageTags(data, start) {
  const first = readAt(data, start, 4);
  const headerSectors = first[0];
  const totalSectors = first.readUInt16LE(2);
  if (!(headerSectors > 0 && headerSectors <= totalSectors)) fail("Invalid stage header/total sector count");
  const end = start + totalSectors * BLOCK;
  const header = readAt(data, start, headerSectors * BLOCK);
  if (end > data.length) fail("Declared stage size exceeds STAGE.DIR");
  const tags = [];
  for (let offset = 4; offset < header.length - 7; offset += 8) {
    const tag = [header.readUInt16LE(offset), header[offset + 2], header[offset + 3], header.readUInt32LE(offset + 4)];
    if (tag[1] === 0) return { tags, cursor: start + header.length, end };
    tags.push(tag);
  }
  fail("Stage configuration has no terminator");
}

function asset(stage, identifier, extension, region, offset, size) {
  if (!(extension >= 0x61 && extension <= 0x7a)) fail("Unsupported resource extension in stage data");
  return {
    stage,
    identity: `${identifier.toString(16).padStart(4, "0")}.${String.fromCharCode(extension)}`,
    region: String.fromCharCode(region),
    offset,
    size,
  };
}

function cachedAssets(stage, tags, index, cursor) {
  const resources = [];
  while (index < tags.length) {
    const [identifier, region, extension, offset] = tags[index];
    if (region !== CACHE) fail("Cache section has no size terminator");
    if (extension === 0xff) return { resources, index: index + 1, size: offset };
    if (index + 1 === tags.length || tags[index + 1][3] <= offset) fail("Cache resource offsets are not increasing");
    resources.push(asset(stage, identifier, extension, region, cursor + offset, tags[index + 1][3] - offset));
    ++index;
  }
  fail("Cache section has no terminator");
}

function archiveAssets(data, stage, cursor, size, region, end) {
  const resources = [];
  const stop = cursor + size;
  if (stop > end) fail("DAR section exceeds its stage");
  while (cursor < stop) {
    const head = readAt(data, cursor, 8, stop);
    const [identifier, extension, length] = [head.readUInt16LE(0), head.readUInt16LE(2), head.readUInt32LE(4)];
    cursor += 8;
    if (length === 0 || cursor + length > stop) fail("Invalid DAR resource size");
    resources.push(asset(stage, identifier, extension, region, cursor, length));
    cursor += length;
  }
  return resources;
}

/** The resources of one stage: identity ("ca68.r"), region, offset and size in STAGE.DIR. */
export function listAssets(data, stage, table = stageTable(data)) {
  if (!table.has(stage)) fail(`Unknown stage: ${stage}`);
  let { tags, cursor, end } = stageTags(data, table.get(stage));
  const resources = [];
  for (let index = 0; index < tags.length; ) {
    let [identifier, region, extension, size] = tags[index];
    if (region === CACHE) {
      const group = cachedAssets(stage, tags, index, cursor);
      resources.push(...group.resources);
      ({ index, size } = group);
    } else {
      ++index;
      if (region === NORMAL || region === RESIDENT) {
        resources.push(...archiveAssets(data, stage, cursor, size, region, end));
      } else if (region === STREAM) {
        resources.push(asset(stage, identifier, extension, region, cursor, size));
      } else {
        fail(`Unsupported stage storage region: ${region}`);
      }
    }
    cursor += Math.ceil(size / BLOCK) * BLOCK;
    if (cursor > end) fail("Resource section exceeds its declared stage");
  }
  if (cursor !== end) fail("Stage resources do not consume the declared stage");
  return resources;
}

/** The game font of a disc: the ca68.r resource of its "init" stage. */
export function readFont(data) {
  const matches = listAssets(data, "init").filter((entry) => entry.identity === "ca68.r");
  if (matches.length !== 1) fail("Donor init stage has no unique font resource");
  return data.subarray(matches[0].offset, matches[0].offset + matches[0].size);
}
