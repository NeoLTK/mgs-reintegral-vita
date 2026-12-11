// Framed speech and cinematic streams (VOX.DAT, DEMO.DAT): a donor's sound
// and timed captions, keeping Integral's animation and command packets.
// Port of RE:INTEGRAL's tools/language_stream.py (MIT).
//
// Packet: u32 (size << 8 | kind), then size - 4 bytes. Kind 1 is sound;
// 3 and 4 carry captions and their companion data (Integral's Japanese, the
// only language of other releases), 6 and 7 Integral's English ones; 5 is
// animation; 2 and 16 other presentation and commands (a command's first
// byte names its caption channel, 3 or 6). 0xF0 ends a stream, padded to
// 2048 bytes.
import { fail } from "./disc.mjs";
import { regionalText } from "./assets.mjs";

const KINDS = new Set([1, 2, 3, 4, 5, 6, 7, 16]);

export class Packet {
  constructor(kind, data) {
    this.kind = kind;
    this.data = data;
  }

  encode() {
    const size = (this.data.length + 7) & ~3;
    if (size >= 1 << 24) throw new RangeError("Stream packet too large");
    const output = Buffer.alloc(size);
    output.writeUInt32LE((size * 256 + this.kind) >>> 0, 0);
    this.data.copy(output, 4);
    return output;
  }
}

/** The streams of a file: sector of its first packet -> packets. */
export function streams(data) {
  const result = new Map();
  for (let offset = 0; offset < data.length; ) {
    const start = offset;
    const packets = [];
    let terminated = false;
    while (offset + 4 <= data.length) {
      const header = data.readUInt32LE(offset);
      const kind = header & 255;
      const size = header >>> 8;
      if (kind === 0xf0) {
        offset = Math.ceil((offset + 4) / 2048) * 2048;
        terminated = true;
        break;
      }
      if (!KINDS.has(kind) || size < 4 || size % 4 || offset + size > data.length) {
        fail(`Invalid stream packet at 0x${offset.toString(16)}`);
      }
      packets.push(new Packet(kind, data.subarray(offset + 4, offset + size)));
      offset += size;
    }
    if (!terminated) fail("Unterminated stream");
    result.set(start / 2048, packets);
  }
  return result;
}

/** The timed lines of a caption packet. */
export function captions(payload) {
  if (payload.length < 16) fail("Truncated caption header");
  const mouth = payload.readUInt16LE(8);
  const text = payload.readUInt16LE(10);
  const font = payload.readUInt32LE(12);
  if (!(16 <= mouth && mouth <= text && text <= font && font <= payload.length)) fail("Invalid caption offsets");
  const lines = [];
  for (let offset = text; offset + 16 <= font; ) {
    const [size, start, duration, flags] = [0, 4, 8, 12].map((at) => payload.readUInt32LE(offset + at));
    if (size === 0 && start === 0 && duration === 0) break;
    const end = size === 0 ? font : offset + size;
    if (end <= offset + 16 || end > font || size % 4) fail("Invalid caption entry");
    const zero = payload.indexOf(0, offset + 16);
    if (zero < 0 || zero >= end) fail("Unterminated caption");
    lines.push({ start, duration, flags, string: payload.subarray(offset + 16, zero) });
    if (!size) break;
    offset += size;
  }
  return { mouth, text, font, lines };
}

/** Flags of a caption that ends `n` lines of Integral's Codec script (src/mgs_language.c). */
export const CAPTION_LINES = 0x4c410000;

/** A donor string in Integral's encoding; `layout` (latin1 -> latin1) lays out a PC release's text (layout.mjs). */
export function donorText(data, language, layout = null) {
  const text = regionalText(data, language);
  return layout ? Buffer.from(layout(text.toString("latin1")), "latin1") : text;
}

function convertCaptions(payload, language, lineCounts = null, layout = null) {
  const { text, font, lines } = captions(payload);
  const parts = [Buffer.from(payload.subarray(0, text))];
  lines.forEach((line, index) => {
    const string = Buffer.concat([donorText(line.string, language, layout), Buffer.alloc(1)]);
    const size = (16 + string.length + 3) & ~3;
    const head = Buffer.alloc(16);
    const flags = lineCounts ? (CAPTION_LINES | lineCounts[index]) >>> 0 : line.flags;
    [index + 1 < lines.length ? size : 0, line.start, line.duration, flags].forEach((value, j) =>
      head.writeUInt32LE(value, j * 4));
    parts.push(head, string, Buffer.alloc(size - 16 - string.length));
  });
  if (!lines.length) parts.push(Buffer.alloc(16));
  const output = Buffer.concat(parts);
  output.writeUInt32LE(output.length, 12);
  const result = Buffer.concat([output, payload.subarray(font)]);
  if (result.length > 4084) fail("Localized caption exceeds the game's subtitle buffer");
  return result;
}

export function captionLines(packets, channel) {
  return packets.filter((packet) => packet.kind === channel).flatMap((packet) => captions(packet.data).lines);
}

export function captionStrings(packets, channel) {
  return captionLines(packets, channel).map((line) => line.string);
}

function commandChannel(packet) {
  if (!packet.data.length) throw new RangeError("Empty command packet");
  return packet.data[0];
}

/** A donor packet moved to Integral's English channels (captions 3 -> 6, timing 4 -> 7). */
function localizedPacket(packet, language, layout = null) {
  if (packet.kind === 3) return new Packet(6, convertCaptions(packet.data, language, null, layout));
  if (packet.kind === 4) return new Packet(7, packet.data);
  if (packet.kind === 16 && commandChannel(packet) === 3) {
    return new Packet(16, Buffer.concat([Buffer.from([6]), packet.data.subarray(1)]));
  }
  return packet;
}

function encodeStream(packets) {
  const data = Buffer.concat([...packets.map((packet) => packet.encode()), Buffer.from([0xf0, 0, 0, 0])]);
  return Buffer.concat([data, Buffer.alloc(Math.ceil(data.length / 2048) * 2048 - data.length)]);
}

/**
 * A donor voice on Integral's channels; `lineCounts`: per caption, the Codec
 * lines it ends; `layout`: see donorText.
 */
export function localizeVoice(packets, language, lineCounts = null, layout = null) {
  if (packets.some((packet) => packet.kind === 5 || packet.kind === 6 || packet.kind === 7)) {
    fail("Unexpected animation or bilingual channel in donor voice");
  }
  let line = 0;
  return encodeStream(packets.map((packet) => {
    if (!lineCounts || packet.kind !== 3) return localizedPacket(packet, language, layout);
    const n = captions(packet.data).lines.length;
    const converted = new Packet(6, convertCaptions(packet.data, language, lineCounts.slice(line, line + n), layout));
    line += n;
    return converted;
  }));
}

export function mergeDemo(base, donor, language, layout = null) {
  const baseAudio = base.filter((packet) => packet.kind === 1);
  const donorAudio = donor.filter((packet) => packet.kind === 1);
  if (baseAudio.length !== donorAudio.length || baseAudio.some((packet, i) => packet.data.length !== donorAudio[i].data.length)) {
    fail("Cinematic audio duration differs; keep Integral");
  }
  // Donor presentation is inserted at its authored audio-packet boundaries.
  const groups = [[]];
  for (const packet of donor) {
    if (packet.kind === 1) {
      groups[groups.length - 1].push(packet);
      groups.push([]);
    } else if (packet.kind === 2 || packet.kind === 3 || packet.kind === 4 || (packet.kind === 16 && commandChannel(packet) === 3)) {
      groups[groups.length - 1].push(localizedPacket(packet, language, layout));
    }
  }
  const output = [];
  let audio = 0;
  for (const packet of base) {
    if (packet.kind === 1) {
      output.push(...groups[audio++]);
    } else if (packet.kind === 5 || (packet.kind === 16 && ![3, 6].includes(commandChannel(packet)))) {
      output.push(packet);
    }
  }
  output.push(...groups[groups.length - 1]);
  return encodeStream(output);
}
