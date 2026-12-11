// Text of the PC releases laid out for Integral's renderer (font/font.c).
//
// Their captions keep remains of the C strings they were written as: tabs and
// a pair of quotes around each line ("\t\t\t\"line#N\"\r\t\t\t\"line\"\r").
// They also break lines with carriage returns, which the PC renderer honours
// and Integral's ignores, so that the words on either side are joined. Lines
// break instead at "|" (a line break for Integral's renderer, as "#N" is),
// and a text with carriage returns whose lines are too wide for the Codec's
// subtitles, or too many, is filled again word by word. Texts without them
// keep their lines: the cinematics' and the wide subtitles' were written for
// their own boxes.

/** Usable width of a line of the Codec's subtitles: 63 VRAM words of 4 pixels (menu/radio.c), less the 12 the font keeps at the end of a line. */
export const LINE_WIDTH = 240;
/** Lines the Codec's subtitles hold: 76 pixels of lines 18 pixels apart. */
export const LINE_COUNT = 4;

/** The advance of each character of Integral's font (font.res): code -> pixels. */
export function glyphWidths(font) {
  const tableEnd = font.readUInt32BE(0);
  return (code) => {
    const at = 8 + (code - 32) * 4;
    return code >= 32 && at + 4 <= tableEnd ? (font.readUInt32BE(at) >>> 24) & 15 : 12;
  };
}

/** The width of one line, as font.c advances: glyphs, and 8 more after "!" or "?" before other text. */
export function lineWidth(line, widthOf) {
  let width = 0;
  for (let i = 0; i < line.length; ++i) {
    const code = line.charCodeAt(i);
    width += widthOf(code);
    if ((code === 0x21 || code === 0x3f) && i + 1 < line.length && !"!?()".includes(line[i + 1])) width += 8;
  }
  return width;
}

/**
 * A function from a PC text (latin1) to its text for Integral's renderer;
 * its `stats` count the texts it changed.
 */
export function pcLayout(font) {
  const widthOf = glyphWidths(font);
  const stats = { cleaned: 0, rebroken: 0, refilled: 0, overfull: 0 };
  const fits = (lines) => lines.length <= LINE_COUNT && lines.every((line) => lineWidth(line, widthOf) <= LINE_WIDTH);
  const layout = (text) => {
    // ASCII the PC writes as two bytes (0x80, then the character: "#N" is
    // often 80 23 80 4E), which font.c reads as the same code
    let result = text.replace(/\x80([\x00-\x7f])/g, "$1");
    if (result.includes("\t")) {
      result = result.replace(/"\r\t*"/g, "").replace(/^\t+"/, ""); // the quotes around each line
      if ((result.match(/"/g) || []).length % 2) result = result.replace(/"(\r?)$/, "$1"); // the last line's, alone
      result = result.replace(/\t/g, "");
      if (result !== text) ++stats.cleaned;
    }
    if (!result.includes("\r")) return result;
    let lines = result.split(/\r|\||#N/).map((line) => line.trim()).filter((line) => line.length);
    if (fits(lines)) {
      ++stats.rebroken;
      return lines.join("|");
    }
    const words = lines.join(" ").split(/ +/);
    lines = [];
    for (const word of words) {
      const last = lines.length ? `${lines[lines.length - 1]} ${word}` : null;
      if (last !== null && lineWidth(last, widthOf) <= LINE_WIDTH) lines[lines.length - 1] = last;
      else lines.push(word);
    }
    ++stats.refilled;
    if (!fits(lines)) ++stats.overfull;
    return lines.join("|");
  };
  layout.stats = stats;
  return layout;
}
