// Matching a donor release's text and speech to Integral's through the
// stable contexts of their scripts. Port of RE:INTEGRAL's
// tools/language_mapping.py (MIT).
//
// Commands are matched in the same stage, resource and procedure: equal
// procedures keep command positions, otherwise only commands of a unique
// shape pair up. Codec calls must also share their frequency and control
// structure, voices their speakers; donor scripts are never executed.
import { FormatError, fail } from "./disc.mjs";
import { regionalText } from "./assets.mjs";
import { DEMO, VOX, addTranslation } from "./pack.mjs";
import { alignedCommands, dialogue, integralRadioOffset, matchedCommands, procedures } from "./script.mjs";
import { captionLines, captionStrings, localizeVoice, mergeDemo, streams } from "./stream.mjs";
import { listAssets, stageTable } from "./stage.mjs";

const COMMAND_BRIEFING = Buffer.from([0x99, 0x06]);
const BRIEFING_ACTOR = Buffer.from([0x93, 0xb6]);
const COMMAND_RADIO = Buffer.from([0x24, 0xe1]);
const COMMAND_DEMO = Buffer.from([0xa2, 0x42]);
const COMMAND_VOX = Buffer.from([0x69, 0x8d]);
const OPTION_VOICE = Buffer.from("v", "latin1");
const order = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
const zip = (a, b) => a.slice(0, Math.min(a.length, b.length)).map((x, i) => [x, b[i]]);
const u32 = (node) => node.value.readUInt32BE(0);

/** Every script of STAGE.DIR: "stage\0identity" -> procedures. */
export function stageScripts(data) {
  const table = stageTable(data);
  const result = new Map();
  for (const stage of table.keys()) {
    for (const asset of listAssets(data, stage, table)) {
      if (asset.identity.endsWith(".g")) {
        result.set(`${stage}\0${asset.identity}`, { stage, procedures: procedures(data.subarray(asset.offset, asset.offset + asset.size)) });
      }
    }
  }
  return result;
}

function radioShape(node) {
  if (node.code === 0x102) return `(${node.code})`;
  return `(${node.code}:${node.shapeValue().toString("hex")}:${node.children.map(radioShape).join(",")})`;
}

function speakers(node) {
  const result = [];
  for (const talk of node.walk(0x101)) {
    const speaker = talk.children[0].value.subarray(0, 2).toString("hex");
    if (!result.length || result[result.length - 1] !== speaker) result.push(speaker);
  }
  return result.join(",");
}

/** The speaker of each line of a voice block, in order. */
const lineSpeakers = (block) => block.walk(0x101).map((talk) => talk.children[0].value.subarray(0, 2).toString("hex"));

/** Runs of lines by the same speaker: [speaker, first line, count]. */
function speakerRuns(list) {
  const runs = [];
  list.forEach((speaker, i) => {
    if (runs.length && runs[runs.length - 1][0] === speaker) runs[runs.length - 1][2]++;
    else runs.push([speaker, i, 1]);
  });
  return runs;
}

/**
 * Where k lines of one speaker end among the k2 captions the donor gives
 * them: each line ends at the caption whose share of the run's time is
 * closest, captions ending several lines only when there are fewer of them.
 * Returns, per caption, the number of lines it ends.
 */
function splitRun(durations, donorDurations) {
  const shares = (list) => {
    const total = list.reduce((a, b) => a + b, 0);
    let sum = 0;
    return list.map((d) => (sum += total ? d : 1) / (total || list.length));
  };
  const [p, q] = [shares(durations), shares(donorDurations)];
  const [k, k2] = [p.length, q.length];
  const REPEAT = 10; // a caption ending two lines costs more than any timing error
  const cost = Array.from({ length: k }, () => new Float64Array(k2).fill(Infinity));
  const from = Array.from({ length: k }, () => new Int32Array(k2).fill(-1));
  for (let j = 0; j < k2; ++j) cost[0][j] = Math.abs(q[j] - p[0]);
  for (let i = 1; i < k; ++i) {
    for (let j = 0; j < k2; ++j) {
      for (let prev = 0; prev <= j; ++prev) {
        const c = cost[i - 1][prev] + (prev === j ? REPEAT : 0) + Math.abs(q[j] - p[i]);
        if (c < cost[i][j]) [cost[i][j], from[i][j]] = [c, prev];
      }
    }
  }
  const counts = new Array(k2).fill(0);
  for (let i = k - 1, j = k2 - 1; i >= 0; j = from[i--][j]) counts[j]++; // the run's last line ends at its last caption
  return counts;
}

export class Mapping {
  /**
   * `blocks`: also pair the voice blocks of Codec calls whose control
   * structure differs (conditions, variables) when their voice blocks agree in
   * number and speakers, as they do in the PC releases' calls that list a
   * frequency's every answer; RE:INTEGRAL's mapping (version 1) skips them.
   * `regroup`: keep the Codec streams whose captions split Integral's lines
   * differently, marking each caption with the lines it ends (the Vita
   * build's Codec honours the marks, see src/mgs_language.c), when the
   * speakers of their lines follow each other alike.
   * `align`: where a procedure differs, pair its Codec commands in order by
   * the frequencies and speakers of their calls (script.mjs alignedCommands).
   * `layout`: lay out the donor's text (latin1 -> latin1, layout.mjs).
   */
  constructor(language, { blocks = false, regroup = false, align = false, layout = null } = {}) {
    this.language = language;
    this.blocks = blocks;
    this.regroup = regroup;
    this.align = align;
    this.layout = layout;
    this.callKeys = new Map();
    this.references = new Map([[VOX, new Map()], [DEMO, new Map()]]);
    this.translations = new Map(); // original string (latin1) -> its translations (latin1)
    this.radioCalls = new Set();
    this.blockCalls = new Set();
    this.codecStreams = new Set();
    this.codecLines = new Map(); // Codec stream -> [Integral's line speakers, the donor's], null if they disagree
  }

  /** Per donor caption, the lines of Integral's script it ends; null when they cannot be told. */
  lineCounts(original, first, second) {
    const lines = this.codecLines.get(original);
    if (!lines) return null;
    const [ours, theirs] = [captionLines(first, 6), captionLines(second, 3)];
    if (lines[0].length !== ours.length || lines[1].length !== theirs.length) return null;
    const [runs, donorRuns] = [speakerRuns(lines[0]), speakerRuns(lines[1])];
    if (runs.length !== donorRuns.length || runs.some((run, i) => run[0] !== donorRuns[i][0])) return null;
    return runs.flatMap(([, start, count], i) => {
      const [, donorStart, donorCount] = donorRuns[i];
      return splitRun(ours.slice(start, start + count).map((line) => line.duration),
        theirs.slice(donorStart, donorStart + donorCount).map((line) => line.duration));
    });
  }

  reference(kind, original, translated) {
    const references = this.references.get(kind);
    if (!references.has(original)) references.set(original, new Set());
    references.get(original).add(translated);
  }

  text(left, right) {
    if (!left.length || !right.length) return;
    const key = left.toString("latin1");
    if (!this.translations.has(key)) this.translations.set(key, new Set());
    const text = regionalText(right, this.language).toString("latin1");
    this.translations.get(key).add(this.layout ? this.layout(text) : text);
  }

  /** What aligns a Codec command: its shape, and the frequency and speakers of each call it names. */
  callKey(command, side, baseRadio, donorRadio) {
    const parts = [command.shape()];
    for (const reference of command.walk(10)) {
      const code = u32(reference);
      const id = `${side}:${code}`;
      if (!this.callKeys.has(id)) {
        try {
          const [frequency, call] = side ? dialogue(donorRadio, code & 0xffffff) : dialogue(baseRadio, integralRadioOffset(code));
          this.callKeys.set(id, `${frequency.toString("hex")}:${call.walk(0x102).map(speakers).join("/")}`);
        } catch (error) {
          if (!(error instanceof FormatError || error instanceof RangeError)) throw error;
          this.callKeys.set(id, `unreadable ${id}`); // pairs with nothing
        }
      }
      parts.push(this.callKeys.get(id));
    }
    return parts.join("|");
  }

  radio(base, donor, left, right) {
    const [frequency, first] = dialogue(base, integralRadioOffset(left));
    const [otherFrequency, second] = dialogue(donor, right & 0xffffff);
    if (!frequency.equals(otherFrequency)) return;
    if (first.shape() === second.shape()) {
      for (const [a, b] of zip(first.walk(0x101), second.walk(0x101))) this.text(a.value, b.value);
      for (const [a, b] of zip(first.walk(7), second.walk(7))) this.text(a.value, b.value);
    }
    const [voices, others] = [first.walk(0x102), second.walk(0x102)];
    if (radioShape(first) !== radioShape(second)) {
      if (!this.blocks || !voices.length || voices.length !== others.length) return;
      if (voices.some((a, i) => speakers(a) !== speakers(others[i]))) return;
      this.blockCalls.add(`${left}/${right}`);
      for (const [a, b] of zip(voices, others)) {
        if (a.shape() !== b.shape()) continue;
        for (const [x, y] of zip(a.walk(0x101), b.walk(0x101))) this.text(x.value, y.value);
        for (const [x, y] of zip(a.walk(7), b.walk(7))) this.text(x.value, y.value);
      }
    }
    this.radioCalls.add(`${left}/${right}`);
    for (const [a, b] of zip(voices, others)) {
      if (speakers(a) === speakers(b)) {
        this.codecStreams.add(u32(a));
        this.reference(VOX, u32(a), u32(b));
        const lines = [lineSpeakers(a), lineSpeakers(b)];
        const known = this.codecLines.get(u32(a));
        if (known === undefined) this.codecLines.set(u32(a), lines);
        else if (known && known.some((list, i) => list.join() !== lines[i].join())) this.codecLines.set(u32(a), null);
      }
    }
  }

  stages(first, second, baseRadio, donorRadio, banks) {
    for (const key of [...first.keys()].filter((k) => second.has(k)).sort(order)) {
      const { stage } = first.get(key);
      const [ours, theirs] = [first.get(key).procedures, second.get(key).procedures];
      const commands = this.align
        ? alignedCommands(ours, theirs, (command) => command.value.equals(COMMAND_RADIO),
            (command, side) => this.callKey(command, side, baseRadio, donorRadio))
        : matchedCommands(ours, theirs);
      for (const [, a, b] of commands) {
        if (stage === "brf" && a.code === 0x60 && a.value.equals(COMMAND_BRIEFING)) {
          if (!a.children.length) throw new RangeError("Briefing command without arguments");
          if (a.children[0].value.equals(BRIEFING_ACTOR)) this.briefing(a, b, banks.get(VOX));
        }
        for (const [left, right] of zip(a.walk(7), b.walk(7))) this.text(left.value, right.value);
        for (const [left, right] of zip(a.walk(10), b.walk(10))) {
          const [x, y] = [u32(left), u32(right)];
          if (a.value.equals(COMMAND_RADIO)) this.radio(baseRadio, donorRadio, x, y);
          for (const [kind, [base, donor]] of banks) {
            const command = kind === DEMO ? COMMAND_DEMO : COMMAND_VOX;
            if (base.has(x) && donor.has(y) && a.value.equals(command)) this.reference(kind, x, y);
          }
        }
      }
    }
  }

  /** The briefing actor's explicit list of 19 voice references. */
  briefing(first, second, [base, donor]) {
    const options = [first, second].map((command) =>
      command.walk(0x50).filter((option) => option.value.equals(OPTION_VOICE)).flatMap((option) => option.walk(10)));
    if (options[0].length !== 19 || options[1].length !== 19) fail("Briefing actor no longer has 19 voice references");
    for (const [left, right] of zip(options[0], options[1])) {
      const [x, y] = [u32(left), u32(right)];
      if (!base.has(x) || !donor.has(y)) fail("Briefing voice reference is outside its bank");
      this.reference(VOX, x, y);
    }
  }

  compile(records, number, banks) {
    const coverage = { radioCalls: this.radioCalls.size, streams: {}, rejected: [] };
    if (this.blocks) coverage.radioCallsByVoiceBlocks = this.blockCalls.size;
    if (this.regroup) coverage.regroupedCodecStreams = 0;
    for (const [kind, [base, donor]] of banks) {
      const accepted = [];
      for (const [original, candidates] of [...this.references.get(kind)].sort((a, b) => a[0] - b[0])) {
        if (candidates.size !== 1 || !base.has(original)) continue;
        const [translated] = candidates;
        if (!donor.has(translated)) continue;
        const [first, second] = [base.get(original), donor.get(translated)];
        let left, right, payload;
        let lineCounts = null;
        try {
          [left, right] = [captionStrings(first, 6), captionStrings(second, 3)];
          if (kind === VOX && this.codecStreams.has(original) && left.length !== right.length) {
            lineCounts = this.regroup ? this.lineCounts(original, first, second) : null;
            if (!lineCounts) fail("Subtitle segment count differs; preserve Integral Codec progression");
          }
          payload = kind === DEMO
            ? mergeDemo(first, second, this.language, this.layout)
            : localizeVoice(second, this.language, lineCounts, this.layout);
          if (lineCounts) ++coverage.regroupedCodecStreams;
        } catch (error) {
          if (!(error instanceof FormatError)) throw error;
          coverage.rejected.push({ kind, sector: original, reason: error.message });
          continue;
        }
        records.set(kind, number, original, payload);
        if (left.length === right.length) for (const [a, b] of zip(left, right)) this.text(a, b);
        accepted.push(original);
      }
      const mapped = new Set(accepted);
      coverage.streams[kind === DEMO ? "demo" : "vox"] = {
        mapped: accepted.length,
        total: base.size,
        sectors: accepted,
        fallbackSectors: [...base.keys()].filter((sector) => !mapped.has(sector)).sort((a, b) => a - b),
      };
    }
    return coverage;
  }
}

/** A PlayStation disc as a donor: its scripts, Codec, speech and cinematics. */
export function donorFromDisc(resources) {
  return {
    scripts: stageScripts(resources["STAGE.DIR"]),
    radio: resources["RADIO.DAT"],
    vox: streams(resources["VOX.DAT"]),
    demo: streams(resources["DEMO.DAT"]),
  };
}

/** Matches a donor to one Integral disc; records get its speech. */
export function compileDisc(records, number, language, base, donor, options) {
  const banks = new Map([
    [VOX, [streams(base["VOX.DAT"]), donor.vox]],
    [DEMO, [streams(base["DEMO.DAT"]), donor.demo]],
  ]);
  const mapping = new Mapping(language, options);
  mapping.stages(stageScripts(base["STAGE.DIR"]), donor.scripts, base["RADIO.DAT"], donor.radio, banks);
  const coverage = mapping.compile(records, number, banks);
  return { coverage, translations: mapping.translations };
}

/** TEXT records for the strings with exactly one translation over both discs. */
export function compileText(records, candidates) {
  const ambiguous = [];
  let accepted = 0;
  for (const source of [...candidates.keys()].sort(order)) {
    const translated = candidates.get(source);
    if (translated.size !== 1) {
      ambiguous.push(Buffer.from(source, "latin1").toString("hex"));
      continue;
    }
    addTranslation(records, Buffer.from(source, "latin1"), Buffer.from([...translated][0], "latin1"));
    ++accepted;
  }
  return { matched: accepted, ambiguousSourcesHex: ambiguous };
}
