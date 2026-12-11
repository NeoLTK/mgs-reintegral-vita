#!/usr/bin/env node
// Builds a language pack (.mgslang) from your own discs: the item and weapon
// descriptions, text and (unless --text-only) the speech and cinematic
// streams of another release, matched to Integral's scripts. Integral stays
// the game (stages, scripts, animation); whatever is not matched stays as
// Integral has it. Port of RE:INTEGRAL's tools/import_language.py (MIT) that
// gives the same packs, and also reads 2048-byte ISO images and the PC
// release of 2000 (see language/pc.mjs).
//
// The packs hold data from your discs: keep them to yourself.
//
//   node vita/tools/import-language.mjs --language en
//       --disc-one "US Disc 1.cue" --disc-two "US Disc 2.cue"
//       --base-one "Integral Disc 1.cue" --base-two "Integral Disc 2.cue"
//       --output english.mgslang [--text-only]
//   node vita/tools/import-language.mjs --language fr
//       --disc-one "PC CD 1.iso" --disc-two "PC CD 2.iso"
//       --base-one ... --base-two ... --output french.mgslang
//       [--descriptions "US Disc 1.cue"] [--text-only]
//   node vita/tools/import-language.mjs --language en --descriptions-only
//       --disc-one "US Disc 1.cue" --output descriptions.mgslang
//   node vita/tools/import-language.mjs --check english.mgslang
//
// --text-only leaves the speech and cinematic streams out: a small pack for
// the descriptions and the matched text and captions, over Integral's voices.
// --descriptions-only needs nothing but a PlayStation release's first disc.
// --descriptions takes the descriptions of a PC pack from such a disc: the
// PC releases have none that can be read.
import fs from "node:fs";
import path from "node:path";
import { Disc, FormatError, fail, fileHash, sha256 } from "./language/disc.mjs";
import { LANGUAGES, PROFILES, uiRecords, unknownGlyphs } from "./language/assets.mjs";
import { compileDisc, compileText, donorFromDisc } from "./language/mapping.mjs";
import { pcLayout } from "./language/layout.mjs";
import { DEMO, FONT, Records, VOX, checkPack, writePack } from "./language/pack.mjs";
import { readPcRelease } from "./language/pc.mjs";
import { readFont } from "./language/stage.mjs";

const INTEGRAL = ["SLPM_862.47", "SLPM_862.48"];
const INTEGRAL_SHA256 = "4b8252b65953a02021486406cfcdca1c7670d1d1a8f3cf6e750ef6e360dc3a2f";
const MiB = 1024 * 1024;
const log = (line) => console.log(line);

/** Opens a disc, checks the executable it boots and reads it. */
function openDisc(file, serial, executable, hash, what) {
  const disc = new Disc(file);
  try {
    const files = disc.catalogue();
    const boot = disc.bootName(files);
    if (boot !== serial) fail(`${what} expected (${serial}); ${path.basename(file)} boots ${boot}`);
    const program = disc.readFile(files, executable, MiB);
    if (sha256(program) !== hash) fail(`Unsupported revision of ${what}: ${executable} differs from the known one`);
    return { disc, files, program };
  } catch (error) {
    disc.close();
    throw error;
  }
}

function resources(disc, files) {
  return {
    "STAGE.DIR": disc.readFile(files, "MGS/STAGE.DIR", 128 * MiB),
    ...Object.fromEntries(["RADIO.DAT", "VOX.DAT", "DEMO.DAT"].map((name) => [name, disc.readFile(files, `MGS/${name}`, 512 * MiB)])),
  };
}

function readBase(file, number) {
  const serial = INTEGRAL[number];
  const { disc, files } = openDisc(file, serial, `MGS/${serial}`, INTEGRAL_SHA256, `Integral disc ${number + 1}`);
  try {
    return { base: resources(disc, files), hash: fileHash(disc.image) };
  } finally {
    disc.close();
  }
}

/** The font and descriptions of a PlayStation release's first disc, whichever it is. */
function readDescriptions(image, records) {
  const disc = new Disc(image);
  try {
    const files = disc.catalogue();
    const boot = disc.bootName(files);
    const [code, profile] = Object.entries(PROFILES).find(([, p]) => !p.pc && p.serials[0] === boot) || [];
    if (!profile) {
      const known = Object.values(PROFILES).filter((p) => !p.pc).map((p) => `${p.name} ${p.serials[0]}`).join(", ");
      fail(`Descriptions come from the first disc of a PlayStation release (${known}); ${path.basename(image)} boots ${boot}`);
    }
    const program = disc.readFile(files, profile.executables[0], MiB);
    if (sha256(program) !== profile.sha256) fail(`Unsupported revision of ${profile.name} disc 1`);
    uiRecords(records, program, readFont(disc.readFile(files, "MGS/STAGE.DIR", 128 * MiB)), code);
    return { language: code, serial: boot, image: path.resolve(disc.image), imageSha256: fileHash(disc.image), executableSha256: sha256(program) };
  } finally {
    disc.close();
  }
}

function checkDestination(destination) {
  if (path.extname(destination).toLowerCase() !== ".mgslang") fail("Destination must use the .mgslang extension");
  const receipt = receiptPath(destination);
  if (fs.existsSync(destination) || fs.existsSync(receipt)) fail("Language pack or receipt already exists; choose a new destination");
  fs.mkdirSync(path.dirname(path.resolve(destination)), { recursive: true });
}

const receiptPath = (destination) => destination.slice(0, -path.extname(destination).length) + ".json";

function writeReceipt(destination, receipt) {
  fs.writeFileSync(receiptPath(destination), `${JSON.stringify(receipt, null, 2)}\n`, { flag: "wx" });
}

function addTranslations(translations, found) {
  for (const [source, targets] of found) {
    if (!translations.has(source)) translations.set(source, new Set());
    for (const target of targets) translations.get(source).add(target);
  }
}

function finish(language, destination, records, translations, textOnly) {
  const text = compileText(records, translations);
  if (textOnly) records.dropKinds(VOX, DEMO);
  log("Writing language pack…");
  writePack(destination, PROFILES[language].language, records, LANGUAGES);
  log("Verifying pack hash and writing coverage receipt…");
  return { text, packSha256: fileHash(destination) };
}

function importPair(language, images, bases, destination, textOnly) {
  const profile = PROFILES[language];
  checkDestination(destination);
  const records = new Records();
  const translations = new Map();
  const sources = [];
  const discs = [];
  for (let number = 0; number < 2; ++number) {
    log(`Disc ${number + 1}/2: reading and checking regional resources…`);
    let donor;
    {
      const what = `${profile.name} disc ${number + 1}`;
      const { disc, files, program } = openDisc(images[number], profile.serials[number], profile.executables[number], profile.sha256, what);
      try {
        donor = resources(disc, files);
        if (number === 0) uiRecords(records, program, readFont(donor["STAGE.DIR"]), language);
        sources.push({
          serial: profile.serials[number],
          image: path.resolve(disc.image),
          imageSha256: fileHash(disc.image),
          executableSha256: sha256(program),
        });
      } finally {
        disc.close();
      }
    }
    log(`Disc ${number + 1}/2: reading and checking Integral resources…`);
    const { base, hash } = readBase(bases[number], number);
    sources[sources.length - 1].baseImageSha256 = hash;
    log(`Disc ${number + 1}/2: matching text and speech…`);
    const { coverage, translations: found } = compileDisc(records, number + 1, language, base, donorFromDisc(donor));
    discs.push(coverage);
    addTranslations(translations, found);
  }
  const { text, packSha256 } = finish(language, destination, records, translations, textOnly);
  const receipt = {
    format: "mgs-language.v1",
    language,
    sources,
    packSha256,
    records: records.size,
    mappingVersion: 1,
    baseEdition: "Integral SLPM_862.47/48",
    speech: !textOnly,
    coverage: { inventoryDescriptions: 37, text, discs, movies: false },
  };
  writeReceipt(destination, receipt);
  return receipt;
}

function importPc(language, images, bases, destination, textOnly, descriptions) {
  checkDestination(destination);
  const records = new Records();
  const translations = new Map();
  const donor = readPcRelease(images, PROFILES[language], log);
  let described = null;
  if (descriptions) {
    log("Descriptions: reading the first disc of a PlayStation release…");
    described = readDescriptions(descriptions, records);
  } else {
    records.set(FONT, 0, 0, donor.font);
  }
  const discs = [];
  const bases_ = [];
  let layout = null;
  for (let number = 0; number < 2; ++number) {
    log(`Disc ${number + 1}/2: reading and checking Integral resources…`);
    const { base, hash } = readBase(bases[number], number);
    bases_.push({ serial: INTEGRAL[number], imageSha256: hash });
    layout ??= pcLayout(readFont(base["STAGE.DIR"])); // lines measured with Integral's font, which draws them
    log(`Disc ${number + 1}/2: matching text and speech…`);
    const { vox, demo } = donor.banks[number];
    const options = { blocks: true, regroup: true, align: true, layout };
    const { coverage, translations: found } = compileDisc(records, number + 1, language, base, { scripts: donor.scripts, radio: donor.radio, vox, demo }, options);
    discs.push(coverage);
    addTranslations(translations, found);
  }
  const { text, packSha256 } = finish(language, destination, records, translations, textOnly);
  const receipt = {
    format: "mgs-language.v1",
    language,
    donor: PROFILES[language].name,
    sources: donor.sources.map((source) => ({ ...source, image: path.resolve(source.image) })),
    bases: bases_,
    descriptions: described,
    packSha256,
    records: records.size,
    // RE:INTEGRAL's, with the voice blocks of Codec calls, the regrouped
    // captions, the Codec commands aligned in order and the text laid out for
    // Integral's renderer (Mapping blocks, regroup, align, layout): a pack for
    // this port's Vita build
    mappingVersion: 3,
    baseEdition: "Integral SLPM_862.47/48",
    speech: !textOnly,
    coverage: {
      inventoryDescriptions: described ? 37 : 0,
      text,
      discs,
      movies: false,
      plainGlyphs: true,
      layout: layout.stats,
      unknownGlyphs: Object.fromEntries([...unknownGlyphs].map(([code, n]) => [`0x${code.toString(16)}`, n])),
      differingCopies: donor.conflicts,
    },
  };
  writeReceipt(destination, receipt);
  return receipt;
}

function importDescriptions(language, image, destination) {
  checkDestination(destination);
  const records = new Records();
  log("Disc 1: reading the descriptions and the font…");
  const source = readDescriptions(image, records);
  if (source.language !== language) fail(`${path.basename(image)} is a disc of ${PROFILES[source.language].name}, not of ${PROFILES[language].name}`);
  writePack(destination, PROFILES[language].language, records, LANGUAGES);
  const receipt = {
    format: "mgs-language.v1",
    language,
    sources: [source],
    packSha256: fileHash(destination),
    records: records.size,
    speech: false,
    coverage: { inventoryDescriptions: 37, movies: false },
  };
  writeReceipt(destination, receipt);
  return receipt;
}

function parse(argv) {
  const options = {};
  for (let i = 0; i < argv.length; ++i) {
    const arg = argv[i];
    const flag = { "--text-only": "textOnly", "--descriptions-only": "descriptionsOnly", "--help": "help", "-h": "help" }[arg];
    if (flag) {
      options[flag] = true;
      continue;
    }
    const name = {
      "--language": "language", "--disc-one": "discOne", "--disc-two": "discTwo", "--base-one": "baseOne",
      "--base-two": "baseTwo", "--output": "output", "--check": "check", "--descriptions": "descriptions",
    }[arg];
    if (!name || i + 1 >= argv.length) throw new FormatError(`Unknown or incomplete option: ${arg}`);
    options[name] = argv[++i];
  }
  return options;
}

const USAGE = `Builds a language pack (.mgslang) from your own discs.

  node vita/tools/import-language.mjs --language <${Object.keys(PROFILES).join("|")}>
      --disc-one <cue|bin|iso> --disc-two <cue|bin|iso>
      --base-one <Integral disc 1> --base-two <Integral disc 2>
      --output <pack.mgslang> [--text-only] [--descriptions <PlayStation disc 1>]
  node vita/tools/import-language.mjs --language <code> --descriptions-only
      --disc-one <cue|bin|iso> --output <pack.mgslang>
  node vita/tools/import-language.mjs --check <pack.mgslang>

Releases: ${Object.entries(PROFILES).map(([code, p]) => `${code} = ${p.name} (${p.pc ? p.volumes.join(", ") : p.serials.join(", ")})`).join("; ")}.
Integral: SLPM-86247 and SLPM-86248. Packs hold data from your discs: keep them private.`;

function main() {
  let options;
  try {
    options = parse(process.argv.slice(2));
  } catch (error) {
    console.error(`${error.message}\n\n${USAGE}`);
    process.exit(2);
  }
  if (options.help || !Object.keys(options).length) {
    console.log(USAGE);
    return;
  }
  try {
    if (options.check) {
      const summary = checkPack(options.check, LANGUAGES);
      const name = Object.values(PROFILES).find((p) => p.language === summary.language)?.name;
      const size = summary.bytes < MiB ? `${(summary.bytes / 1024).toFixed(1)} KiB` : `${(summary.bytes / MiB).toFixed(1)} MiB`;
      console.log(`${options.check}: valid ${name} pack, ${summary.records} records (${Object.entries(summary.kinds).map(([k, n]) => `${n} ${k}`).join(", ")}), ${size}`);
      return;
    }
    const profile = PROFILES[options.language];
    if (!profile) fail(`--language must be one of: ${Object.keys(PROFILES).join(", ")}`);
    if (!options.output || !options.discOne) fail("--disc-one and --output are required");
    if (options.descriptionsOnly) {
      if (profile.pc) fail(`${profile.name} has no descriptions to read; use --descriptions with a PlayStation disc 1`);
      const receipt = importDescriptions(options.language, options.discOne, options.output);
      log(`Imported ${receipt.records} records (font and descriptions) to ${options.output}`);
      return;
    }
    if (!options.discTwo || !options.baseOne || !options.baseTwo) fail("--disc-two, --base-one and --base-two are required (or use --descriptions-only)");
    if (options.descriptions && !profile.pc) fail("--descriptions is for PC releases; a PlayStation release brings its own");
    const images = [options.discOne, options.discTwo];
    const bases = [options.baseOne, options.baseTwo];
    const textOnly = Boolean(options.textOnly);
    const receipt = profile.pc
      ? importPc(options.language, images, bases, options.output, textOnly, options.descriptions)
      : importPair(options.language, images, bases, options.output, textOnly);
    log(`Imported ${receipt.records} records to ${options.output}`);
    receipt.coverage.discs.forEach((disc, i) => {
      log(`Disc ${i + 1}: ${Object.entries(disc.streams).map(([kind, value]) => `${kind} ${value.mapped}/${value.total}`).join(", ")}, ${disc.radioCalls} Codec calls${textOnly ? " (matched for text; streams left out)" : ""}`);
    });
    log(`Text: ${receipt.coverage.text.matched} strings, ${receipt.coverage.text.ambiguousSourcesHex.length} ambiguous left as they are`);
    if (profile.pc) {
      log(`Descriptions: ${receipt.descriptions ? `from ${receipt.descriptions.serial}` : "none (Integral's stay)"}`);
      const unknown = Object.entries(receipt.coverage.unknownGlyphs);
      if (unknown.length) log(`Unknown glyphs written as "?": ${unknown.map(([code, n]) => `${code} x${n}`).join(", ")}`);
      if (receipt.coverage.differingCopies.length) log(`Differing copies (the CD's own kept): ${receipt.coverage.differingCopies.length}`);
    }
    log(`Coverage and source hashes: ${receiptPath(options.output)}`);
  } catch (error) {
    if (!(error instanceof FormatError) && error.code !== "ENOENT" && error.code !== "EEXIST") throw error;
    console.error(`Language import failed: ${error.message}`);
    process.exit(2);
  }
}

main();
