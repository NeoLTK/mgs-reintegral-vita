// What a donor release brings besides its scripts: the item and weapon
// descriptions of its executable and its font. The tables' offsets are only
// trusted for the executable whose hash the profile pins. Port of
// RE:INTEGRAL's tools/language_assets.py (MIT).
import { fail, sha256 } from "./disc.mjs";
import { DESCRIPTION, FONT } from "./pack.mjs";

/**
 * One release per language:
 *   language     the pack's language number (src/mgs_language.c)
 *   serials      the executables SYSTEM.CNF boots on discs 1 and 2
 *   executables  the game's executable on each disc (the same file)
 *   items        26 pointers to the item descriptions, then one string
 *   weapons      10 pointers to the weapon descriptions
 *   card         the character of the card description that shows its level
 *   extended     0x1F n is an extended glyph (n 1..127), stored as 0x80, 127 + n
 *
 * A PC release (pc: true) is two CDs recognised by their volume names and the
 * hash of their installer; it has no descriptions (its executable is
 * protected). Its extended glyphs are written as `plain` letters, the font of
 * the game having none.
 */
export const PROFILES = {
  en: {
    name: "US English v1.0",
    language: 1,
    serials: ["SLUS_005.94", "SLUS_007.76"],
    executables: ["MGS/SLUS_005.94", "MGS/SLUS_007.76"],
    sha256: "3342f75717c5134aec832547691c2354e67a253abfcfa9e0e823e2133bb1fc32",
    items: 0x91330,
    weapons: 0x9151c,
    card: "1",
    extended: false,
  },
  de: {
    name: "German",
    language: 2,
    serials: ["SLES_015.07", "SLES_115.07"],
    executables: ["MGS/MGS1.EXE", "MGS/MGS2.EXE"],
    sha256: "324f05cf342afe21bf861c0d213f30b523ace0da4bee8022d4bf185e20d8044d",
    items: 0x9001c,
    weapons: 0x90210,
    card: "?",
    extended: true,
  },
  fr: {
    name: "French PC release (2000)",
    language: 3,
    pc: true,
    volumes: ["MGSDISK1", "MGSDISK2"],
    installer: "INSTALL.CAB",
    installerSha256: "975fdf48a9a3567bc03d62c41c1e31c7908ae0d0f5b0a0c2ee26501c5295499c",
    // the glyphs its text uses, read from its words: C cedilla, E acute,
    // a umlaut, a grave, a circumflex, a acute, c cedilla, e acute, e grave,
    // e circumflex, i circumflex, i umlaut, o circumflex, u grave, u
    // circumflex, guillemets, an ellipsis, oe
    plain: {
      0x03: "C", 0x04: "E", 0x06: "a", 0x09: "a", 0x0a: "a", 0x0b: "a", 0x0e: "c", 0x0f: "e", 0x10: "e",
      0x11: "e", 0x15: "i", 0x16: "i", 0x1a: "o", 0x1e: "u", 0x1f: "u", 0x48: '"', 0x49: '"', 0x4a: "...", 0x50: "oe",
    },
  },
};

export const LANGUAGES = Object.values(PROFILES).map((profile) => profile.language);

/** Extended glyphs a plain profile does not know, written as "?": code -> count. */
export const unknownGlyphs = new Map();

export function cstring(data, offset, limit = 4096) {
  if (!(offset >= 0 && offset < data.length)) fail("String offset is outside its resource");
  const end = data.indexOf(0, offset);
  if (end < 0 || end >= Math.min(data.length, offset + limit)) fail("Unterminated localized string");
  return data.subarray(offset, end);
}

/** A donor string in the pack's encoding: two-byte characters kept, extended glyphs moved to 0x80 xx. */
export function regionalText(data, language) {
  const { extended, plain } = PROFILES[language];
  const result = [];
  for (let offset = 0; offset < data.length; ) {
    const byte = data[offset];
    if (byte === 0x1f && plain) {
      const code = data[offset + 1];
      if (offset + 1 === data.length || !(code >= 1 && code <= 127)) fail("Invalid extended glyph");
      if (!(code in plain)) unknownGlyphs.set(code, (unknownGlyphs.get(code) || 0) + 1);
      for (const c of plain[code] ?? "?") result.push(c.charCodeAt(0));
      offset += 2;
    } else if (byte === 0x1f && extended) {
      if (offset + 1 === data.length || !(data[offset + 1] >= 1 && data[offset + 1] <= 127)) {
        fail("Invalid extended glyph");
      }
      result.push(0x80, 127 + data[offset + 1]);
      offset += 2;
    } else if (byte >= 0x80) {
      if (offset + 1 === data.length) fail("Truncated two-byte character");
      result.push(byte, data[offset + 1]);
      offset += 2;
    } else {
      result.push(byte);
      offset += 1;
    }
  }
  return Buffer.from(result);
}

function pointerStrings(executable, offset, count) {
  const base = executable.readUInt32LE(0x18);
  return Array.from({ length: count }, (_, i) => cstring(executable, executable.readUInt32LE(offset + 4 * i) - base + 2048));
}

/** The font and the 37 descriptions: items 0..26, weapons 100..109. */
export function uiRecords(records, executable, font, language) {
  const profile = PROFILES[language];
  if (sha256(executable) !== profile.sha256) fail("Unsupported donor executable revision");
  records.set(FONT, 0, 0, font);
  const items = pointerStrings(executable, profile.items, 26);
  const marker = profile.card.charCodeAt(0);
  const card = Buffer.from(items[17]);
  if (card.filter((byte) => byte === marker).length !== 1) {
    fail("Donor card description no longer has a unique level field");
  }
  card[card.indexOf(marker)] = 0x1e;
  items[17] = card;
  items.push(cstring(executable, profile.items + 26 * 4));
  const weapons = pointerStrings(executable, profile.weapons, 10);
  for (const [first, strings] of [[0, items], [100, weapons]]) {
    strings.forEach((text, index) =>
      records.set(DESCRIPTION, 0, first + index, Buffer.concat([regionalText(text, language), Buffer.alloc(1)])));
  }
}
