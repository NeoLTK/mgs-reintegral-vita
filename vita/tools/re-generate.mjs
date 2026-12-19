#!/usr/bin/env node
// Resolve RE:INTEGRAL's native game translation units for the PS Vita build.
//
// Node port of RE:INTEGRAL's tools/generate_sources.py, native_encoding.py and
// native_overlay.py (github.com/Drommedhar/mgs-reintegral), with one deliberate
// difference: the per-overlay data regions are made with a GNU ld script (ELF)
// instead of MSVC section pragmas (COFF).
//
//   node vita/tools/re-generate.mjs --source <mgs checkout> --project <reintegral>
//                              --out <generated dir>
//
// Outputs in <out>:
//   mgs_sources.cmake        set(MGS_SOURCES ...) + per-stage table renames
//   mgs_stage_registry.inc   stage name -> actor table (+ overlay regions)
//   mgs_overlay_regions.inc  overlay translation unit -> [begin, end) region
//   mgs_overlays.ld          linker script placing each overlay unit's .data,
//                            .bss and COMMON between its begin/end symbols
//   native-source/...        sources with Japanese literals as EUC-JP octal
//                            escapes and #line back to the original file

import crypto from "node:crypto";
import fs from "node:fs";
import path from "node:path";

const SOURCE_ALIASES = { "overlays/s08br/overlay2": "overlays/s08b/overlay2" };

function fail(msg) {
    console.error(`re-generate : ${msg}`);
    process.exit(1);
}

function parseArgs() {
    const out = {};
    const a = process.argv.slice(2);
    for (let i = 0; i < a.length; i += 2) {
        if (!a[i].startsWith("--") || a[i + 1] === undefined) fail(`invalid argument: ${a[i]}`);
        out[a[i].slice(2)] = a[i + 1];
    }
    for (const k of ["source", "project", "out"]) if (!out[k]) fail(`--${k} missing`);
    return out;
}

const posix = (p) => p.split(path.sep).join("/");

// ---------------------------------------------------------------------------
// A Jinja subset, enough for FoxdieTeam's build/linker_command_file.txt:
// {{VAR}}, {% if %} / {% elif %} / {% else %} / {% endif %} with ==, in [...],
// not, and, or, parentheses, string literals and (undefined = falsy) names.
// ---------------------------------------------------------------------------

function tokenizeExpr(src) {
    const toks = [];
    const re = /\s*(?:("(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*')|(==|!=)|([()[\],])|([A-Za-z_][A-Za-z0-9_]*))/y;
    let m;
    let pos = 0;
    while (pos < src.length) {
        re.lastIndex = pos;
        if (/^\s*$/.test(src.slice(pos))) break;
        m = re.exec(src);
        if (!m) fail(`Jinja expression not understood: ${src}`);
        pos = re.lastIndex;
        if (m[1] !== undefined) toks.push({ t: "str", v: m[1].slice(1, -1) });
        else if (m[2] !== undefined) toks.push({ t: "op", v: m[2] });
        else if (m[3] !== undefined) toks.push({ t: "punct", v: m[3] });
        else toks.push({ t: "name", v: m[4] });
    }
    return toks;
}

function evalExpr(src, vars) {
    const toks = tokenizeExpr(src);
    let i = 0;
    const peek = () => toks[i];
    const take = () => toks[i++];
    const isName = (v) => peek() && peek().t === "name" && peek().v === v;
    function primary() {
        const tk = take();
        if (!tk) fail(`incomplete expression: ${src}`);
        if (tk.t === "str") return tk.v;
        if (tk.t === "punct" && tk.v === "(") {
            const v = orExpr();
            const close = take();
            if (!close || close.v !== ")") fail(`missing parenthesis: ${src}`);
            return v;
        }
        if (tk.t === "punct" && tk.v === "[") {
            const list = [];
            while (peek() && !(peek().t === "punct" && peek().v === "]")) {
                list.push(orExpr());
                if (peek() && peek().t === "punct" && peek().v === ",") take();
            }
            take();
            return list;
        }
        if (tk.t === "name") {
            if (tk.v === "true" || tk.v === "True") return true;
            if (tk.v === "false" || tk.v === "False") return false;
            return Object.prototype.hasOwnProperty.call(vars, tk.v) ? vars[tk.v] : undefined;
        }
        fail(`unexpected token ${tk.v} in: ${src}`);
    }
    function comparison() {
        const left = primary();
        if (peek() && peek().t === "op") {
            const op = take().v;
            const right = primary();
            return op === "==" ? left === right : left !== right;
        }
        if (isName("in")) {
            take();
            const right = primary();
            return Array.isArray(right) && left !== undefined && right.includes(left);
        }
        if (isName("not") && toks[i + 1] && toks[i + 1].t === "name" && toks[i + 1].v === "in") {
            i += 2;
            const right = primary();
            return !(Array.isArray(right) && right.includes(left));
        }
        return left;
    }
    function notExpr() {
        if (isName("not")) {
            take();
            return !truthy(notExpr());
        }
        return comparison();
    }
    function andExpr() {
        let v = notExpr();
        while (isName("and")) {
            take();
            const r = notExpr();
            v = truthy(v) && truthy(r);
        }
        return v;
    }
    function orExpr() {
        let v = andExpr();
        while (isName("or")) {
            take();
            const r = andExpr();
            v = truthy(v) || truthy(r);
        }
        return v;
    }
    const truthy = (v) => !(v === undefined || v === null || v === false || v === "" ||
        (Array.isArray(v) && v.length === 0));
    const v = orExpr();
    if (i !== toks.length) fail(`trailing tokens in the expression: ${src}`);
    return truthy(v);
}

function renderTemplate(text, vars) {
    const parts = text.split(/(\{%[\s\S]*?%\})/);
    const stack = []; // { active, taken, parentActive }
    let out = "";
    const active = () => stack.every((f) => f.active);
    for (const part of parts) {
        const tag = part.match(/^\{%\s*([\s\S]*?)\s*%\}$/);
        if (!tag) {
            if (active()) {
                out += part.replace(/\{\{\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}\}/g,
                    (_, name) => (vars[name] === undefined ? "" : String(vars[name])));
            }
            continue;
        }
        const body = tag[1];
        let m;
        if ((m = body.match(/^if\s+([\s\S]+)$/))) {
            const parentActive = active();
            const c = parentActive && evalExpr(m[1], vars);
            stack.push({ active: c, taken: c, parentActive });
        } else if ((m = body.match(/^elif\s+([\s\S]+)$/))) {
            const f = stack[stack.length - 1];
            if (!f) fail("elif without if");
            if (f.taken || !f.parentActive) f.active = false;
            else {
                f.active = evalExpr(m[1], vars);
                f.taken = f.active;
            }
        } else if (body === "else") {
            const f = stack[stack.length - 1];
            if (!f) fail("else without if");
            f.active = f.parentActive && !f.taken;
            f.taken = true;
        } else if (body === "endif") {
            if (!stack.pop()) fail("endif without if");
        } else {
            fail(`unsupported Jinja tag: {% ${body} %}`);
        }
    }
    if (stack.length) fail("unclosed if in the template");
    return out;
}

// ---------------------------------------------------------------------------
// Source resolution (generate_sources.py)
// ---------------------------------------------------------------------------

function sourcePaths(source, template, stage) {
    const rendered = renderTemplate(template, { OBJ_DIR: "MGS_OBJECTS", PSYQ_SDK: "PSYQ", OVERLAY: stage });
    const re = /^\s*include "MGS_OBJECTS\\([^"\r\n]+?)\.obj"?/gm;
    const list = [];
    let m;
    while ((m = re.exec(rendered))) {
        const identity = m[1].replace(/\\/g, "/");
        list.push(path.join(source, "source", (SOURCE_ALIASES[identity] || identity) + ".c"));
    }
    return [...new Set(list)];
}

function stageConfiguration(file) {
    const cfg = JSON.parse(fs.readFileSync(file, "utf8"));
    if (cfg.version !== 1) fail("unsupported stage configuration version");
    const stages = cfg.stages;
    if (!Array.isArray(stages) || stages.length === 0) fail("empty stage list");
    if (stages.some((s) => typeof s !== "string" || !/^[a-z][a-z0-9_]*$/.test(s)) ||
        new Set(stages).size !== stages.length) {
        fail("invalid or duplicate stage identities");
    }
    return { stages, overrides: cfg.source_overrides || {} };
}

function resolveStages(source, template, project, stages, overrides) {
    const paths = [];
    const tables = new Map();
    const sourceRoot = path.join(source, "source");
    for (const stage of stages) {
        const selected = sourcePaths(source, template, stage);
        const candidates = selected.filter((p) => path.basename(path.dirname(p)) === "stage");
        if (candidates.length !== 1) fail(`one actor table expected for ${stage}, ${candidates.length} found`);
        const tableText = fs.readFileSync(candidates[0], "utf8");
        if (/\(NEWCHARA\s*\*\)\s*0x[0-9a-fA-F]+/.test(tableText)) {
            fail(`stage ${stage} still has PS1 constructor addresses`);
        }
        tables.set(stage, candidates[0]);
        for (let p of selected) {
            const identity = posix(path.relative(sourceRoot, p)).replace(/\.c$/, "");
            if (overrides[identity]) {
                p = path.resolve(project, overrides[identity]);
                if (!p.startsWith(path.resolve(project) + path.sep)) fail(`source override outside the project: ${identity}`);
            }
            if (!fs.existsSync(p)) fail(`missing translation unit: ${p}`);
            if (!paths.includes(p)) paths.push(p);
        }
    }
    return { paths, tables };
}

// ---------------------------------------------------------------------------
// EUC-JP literal encoding (native_encoding.py)
// ---------------------------------------------------------------------------

let eucMap = null;
function buildEucMap() {
    const dec = new TextDecoder("euc-jp", { fatal: true });
    const map = new Map();
    const tryAdd = (bytes) => {
        let s;
        try { s = dec.decode(Uint8Array.from(bytes)); } catch { return; }
        if ([...s].length === 1 && s !== "\ufffd" && !map.has(s)) map.set(s, bytes);
    };
    for (let a = 0xa1; a <= 0xfe; a++) for (let b = 0xa1; b <= 0xfe; b++) tryAdd([a, b]);
    for (let b = 0xa1; b <= 0xdf; b++) tryAdd([0x8e, b]);
    for (let a = 0xa1; a <= 0xfe; a++) for (let b = 0xa1; b <= 0xfe; b++) tryAdd([0x8f, a, b]);
    // Python's euc_jp follows JIS X 0208 for these, where the WHATWG decoder
    // returns the full-width forms; accept both spellings for the same bytes
    const alias = { "\u301c": [0xa1, 0xc1], "\uff5e": [0xa1, 0xc1], "\u2016": [0xa1, 0xc2],
        "\u2225": [0xa1, 0xc2], "\u2212": [0xa1, 0xdd], "\uff0d": [0xa1, 0xdd],
        "\u00a2": [0xa1, 0xf1], "\uffe0": [0xa1, 0xf1], "\u00a3": [0xa1, 0xf2],
        "\uffe1": [0xa1, 0xf2], "\u00ac": [0xa2, 0xcc], "\uffe2": [0xa2, 0xcc] };
    for (const [ch, bytes] of Object.entries(alias)) if (!map.has(ch)) map.set(ch, bytes);
    return map;
}

const C_TOKEN = /(\/\/(?:\\\r?\n|[^\n])*|\/\*[\s\S]*?\*\/)|((?:u8|[LuU])?(?:"(?:\\[\s\S]|[^"\\])*"|'(?:\\[\s\S]|[^'\\])*'))/g;

function encodeLiterals(contents, file) {
    return contents.replace(C_TOKEN, (token, comment) => {
        if (comment || /^[\x00-\x7f]*$/.test(token)) return token;
        if (/^[LuU]/.test(token)) fail(`non-ASCII wide literal in ${file}`);
        if (!eucMap) eucMap = buildEucMap();
        let out = "";
        for (const ch of token) {
            if (ch.codePointAt(0) < 128) { out += ch; continue; }
            const bytes = eucMap.get(ch);
            if (!bytes) fail(`character ${ch} (U+${ch.codePointAt(0).toString(16)}) has no EUC-JP equivalent in ${file}`);
            out += bytes.map((b) => "\\" + b.toString(8).padStart(3, "0")).join("");
        }
        return out;
    });
}

function writeIfChanged(file, contents) {
    if (fs.existsSync(file) && fs.readFileSync(file, "utf8") === contents) return false;
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(file, contents);
    return true;
}

function walk(dir, exts, out = []) {
    for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
        const p = path.join(dir, e.name);
        if (e.isDirectory()) walk(p, exts, out);
        else if (exts.some((x) => e.name.endsWith(x))) out.push(p);
    }
    return out;
}

function prepareSources(sourceRoot, outRoot, paths) {
    const inside = (p) => !path.relative(sourceRoot, p).startsWith("..");
    const selected = paths.filter(inside);
    const headers = walk(sourceRoot, [".h", ".cnf"]).sort();
    let written = 0;
    for (const p of [...new Set([...selected, ...headers])]) {
        // Python's read_text uses universal newlines: CRLF and CR become LF
        const contents = encodeLiterals(fs.readFileSync(p, "utf8").replace(/\r\n?/g, "\n"), p);
        const name = posix(p).replace(/"/g, '\\"');
        if (writeIfChanged(path.join(outRoot, path.relative(sourceRoot, p)), `#line 1 "${name}"\n${contents}`)) written++;
    }
    return { paths: paths.map((p) => (inside(p) ? path.join(outRoot, path.relative(sourceRoot, p)) : p)), written };
}

// ---------------------------------------------------------------------------
// Overlay regions (native_overlay.py), ELF flavour
// ---------------------------------------------------------------------------

const regionId = (p, sourceRoot) =>
    crypto.createHash("sha256").update(posix(path.relative(sourceRoot, p))).digest("hex").slice(0, 12);

function writeRegions(outDir, overlayStages, sourceRoot) {
    const units = [...new Set(Object.values(overlayStages).flat())];
    const ids = new Map(units.map((p) => [p, regionId(p, sourceRoot)]));
    if (new Set(ids.values()).size !== units.length) fail("overlay region identity collision");
    const decl = units.map((p) => `extern unsigned char MgsOverlay_${ids.get(p)}_begin, MgsOverlay_${ids.get(p)}_end;`).join("\n");
    const regions = units.map((p) =>
        `    {"${posix(path.relative(sourceRoot, p))}", &MgsOverlay_${ids.get(p)}_begin, &MgsOverlay_${ids.get(p)}_end, NULL},`).join("\n");
    const index = new Map(units.map((p, i) => [p, i]));
    const lists = Object.entries(overlayStages).map(([stage, sel]) =>
        `static const size_t stage_regions_${stage}[] = {${sel.map((p) => index.get(p)).join(", ")}};`).join("\n");
    writeIfChanged(path.join(outDir, "mgs_overlay_regions.inc"),
        `${decl}\nstatic MgsOverlayRegion overlay_regions[] = {\n${regions}\n};\n${lists}\n`);

    // One output section per unit keeps its writable data contiguous, with the
    // begin/end symbols the runtime snapshots and restores. The object paths
    // are matched by their tail: CMake builds <...>/native-source/<rel>.c.obj
    // native_overlay.py makes _begin a one-byte variable at the head of the
    // unit's section, so a region is never empty, even for a unit without
    // data (mgs_overlay.c rejects end <= begin): the BYTE(0) stands for it.
    const ld = ["/* generated by vita/tools/re-generate.mjs: overlay data regions */", "SECTIONS", "{"];
    for (const p of units) {
        const rel = posix(path.relative(sourceRoot, p));
        const id = ids.get(p);
        ld.push(`  .mgsov.${id} : ALIGN(8)`);
        ld.push("  {");
        ld.push(`    MgsOverlay_${id}_begin = .;`);
        ld.push("    BYTE(0)");
        ld.push(`    *native-source/${rel}.obj(.data .data.* .bss .bss.* COMMON)`);
        ld.push(`    MgsOverlay_${id}_end = .;`);
        ld.push("  }");
    }
    ld.push("}");
    ld.push("INSERT AFTER .data;");
    writeIfChanged(path.join(outDir, "mgs_overlays.ld"), ld.join("\n") + "\n");
    return units.length;
}

// ---------------------------------------------------------------------------

const args = parseArgs();
const source = path.resolve(args.source);
const project = path.resolve(args.project);
const outDir = path.resolve(args.out);
const sourceRoot = path.join(source, "source");
const genRoot = path.join(outDir, "native-source");
fs.mkdirSync(outDir, { recursive: true });

const template = fs.readFileSync(path.join(source, "build", "linker_command_file.txt"), "utf8");
const { stages, overrides } = stageConfiguration(path.join(project, "config", "stages.json"));
const { paths, tables } = resolveStages(source, template, project, stages, overrides);

const resident = new Set(sourcePaths(source, template, ""));
const overlayStages = {};
for (const stage of stages) {
    overlayStages[stage] = sourcePaths(source, template, stage).filter((p) => !resident.has(p) && paths.includes(p));
}
const regionCount = writeRegions(outDir, overlayStages, sourceRoot);
const { paths: genPaths, written } = prepareSources(sourceRoot, genRoot, paths);

const genTable = (p) => path.join(genRoot, path.relative(sourceRoot, p));
const uniqueTables = [...new Set([...tables.values()].map(genTable))];
const cmake = [
    "set(MGS_SOURCES",
    ...genPaths.map((p) => `    "${posix(p)}"`),
    ")",
    ...uniqueTables.map((p) =>
        `set_source_files_properties("${posix(p)}" PROPERTIES COMPILE_DEFINITIONS "_StageCharacterEntries=MgsStageEntries_${path.basename(p, ".c")}")`),
].join("\n") + "\n";
writeIfChanged(path.join(outDir, "mgs_sources.cmake"), cmake);

const regDecl = uniqueTables.map((p) => `extern CHARA MgsStageEntries_${path.basename(p, ".c")}[];`).join("\n");
const regEntries = [...tables.entries()].map(([stage, p]) =>
    `    {"${stage}", MgsStageEntries_${path.basename(p, ".c")}, stage_regions_${stage}, ${overlayStages[stage].length}},`).join("\n");
writeIfChanged(path.join(outDir, "mgs_stage_registry.inc"),
    `${regDecl}\nstatic const MgsStageDescriptor stage_registry[] = {\n${regEntries}\n};\n`);

console.log(`${genPaths.length} translation units for ${stages.length} stages, ` +
    `${regionCount} overlay regions, ${written} files rewritten in native-source.`);
