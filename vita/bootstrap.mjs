#!/usr/bin/env node
// Fetches the pinned sources of the PS Vita build into vita/vendor:
//   mgs, psyz      FoxdieTeam/mgs_reversing and Xeeynamo/psyz at the commits
//                  of RE:INTEGRAL's sources.lock.json, with RE:INTEGRAL's
//                  patch stack applied, then the Vita one
//                  (vita/patches/<name>/*.patch, in name order)
//   SceShaccCgExt  bythos14/SceShaccCgExt at a pinned commit
//   sdl3           SDL3 for the Vita: the VitaSDK package (vitasdk/packages)
//
// It can be run again at any time: a checkout already in the expected state
// is left alone. One with other changes (work in progress) is reported and
// left alone too: node vita/tools/save-patches.mjs turns those changes into
// the Vita patches; --reset throws them away.
//
//   node vita/bootstrap.mjs [--reset]
//
// Needs git and tar (with xz) on the PATH, and Node.js 20 or later.
import { execFileSync } from "node:child_process";
import crypto from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const VITA = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.dirname(VITA);
const VENDOR = path.join(VITA, "vendor");
const RESET = process.argv.includes("--reset");

const SHACCCG = {
  name: "SceShaccCgExt",
  url: "https://github.com/bythos14/SceShaccCgExt.git",
  commit: "d3c83efceedeca3be863d0c1f19bb145daf1685f",
};
const SDL3 = {
  url: "https://github.com/vitasdk/packages/releases/download/master/sdl3.tar.xz",
  sha256: "0e2e18a8286f613016ddc2ae91d4d2747f5a960fb0a33ce384d7d96699199e41",
  version: "3.4.12",
};

const log = (...a) => console.log("[bootstrap]", ...a);
const fail = (message) => {
  console.error("[bootstrap] " + message);
  process.exit(1);
};

function git(cwd, args, env) {
  return execFileSync("git", ["-C", cwd, ...args], {
    env: env ? { ...process.env, ...env } : process.env,
    maxBuffer: 1 << 30,
    stdio: ["ignore", "pipe", "pipe"],
  }).toString();
}

function gitOk(cwd, args, env) {
  try {
    git(cwd, args, env);
    return true;
  } catch {
    return false;
  }
}

/* a checkout of url at commit in dir, with LF line endings (the patches
   are LF; Git for Windows checks out CRLF by default); true if just cloned */
function checkout(dir, url, commit) {
  let fresh = false;
  if (!fs.existsSync(path.join(dir, ".git"))) {
    log(`cloning ${url}`);
    fs.mkdirSync(path.dirname(dir), { recursive: true });
    execFileSync("git", ["clone", "-c", "core.autocrlf=false", "--filter=blob:none", "--no-checkout",
      "--no-tags", url, dir], { stdio: "inherit" });
    fresh = true;
  }
  if (!gitOk(dir, ["cat-file", "-e", `${commit}^{commit}`])) {
    git(dir, ["fetch", "--depth=1", "origin", commit]);
  }
  return fresh;
}

/* the tree the checkout should hold: the commit with the patches applied,
   computed in a temporary index (the checkout is not touched) */
function expectedTree(dir, commit, patches, index) {
  const env = { GIT_INDEX_FILE: index };
  git(dir, ["read-tree", commit], env);
  for (const patch of patches) {
    try {
      git(dir, ["apply", "--cached", "--whitespace=nowarn", patch], env);
    } catch (e) {
      fail(`${path.relative(ROOT, patch)} does not apply to ${path.basename(dir)}:\n${e.stderr}`);
    }
  }
  return git(dir, ["write-tree"], env).trim();
}

/* whether the working tree holds exactly that tree */
function holds(dir, tree, index) {
  const env = { GIT_INDEX_FILE: index };
  git(dir, ["read-tree", tree], env);
  return gitOk(dir, ["diff", "--quiet"], env) &&
    git(dir, ["ls-files", "--others", "--exclude-standard"], env).trim() === "";
}

function patchedSource(name, url, commit, patches) {
  const dir = path.join(VENDOR, name);
  const stamp = path.join(VENDOR, `.${name}.tree`); /* the tree last put there */
  const index = path.join(fs.mkdtempSync(path.join(os.tmpdir(), "vita-bootstrap-")), "index");
  const fresh = checkout(dir, url, commit);
  const tree = expectedTree(dir, commit, patches, index);
  if (!fresh) {
    const head = git(dir, ["rev-parse", "HEAD"]).trim();
    if (head === commit && holds(dir, tree, index)) {
      log(`${name}: up to date (${patches.length} patches)`);
      return;
    }
    /* untouched since the last run (the patches changed since): redo it */
    const previous = fs.existsSync(stamp) ? fs.readFileSync(stamp, "utf8").trim() : "";
    const untouched = head === commit &&
      (previous ? holds(dir, previous, index) : git(dir, ["status", "--porcelain"]).trim() === "");
    if (!untouched) {
      if (!RESET) {
        fail(`vita/vendor/${name} holds other changes (work in progress?). Keep them as ` +
          `patches with node vita/tools/save-patches.mjs ${name}, or throw them away with --reset.`);
      }
      log(`${name}: resetting`);
    }
  }
  git(dir, ["checkout", "--force", "--detach", commit]);
  git(dir, ["clean", "-fdq"]);
  for (const patch of patches) {
    git(dir, ["apply", "--whitespace=nowarn", patch]);
  }
  if (!holds(dir, tree, index)) {
    fail(`${name}: the patched checkout differs from the expected tree`);
  }
  fs.writeFileSync(stamp, tree + "\n");
  log(`${name}: ${commit.slice(0, 7)} + ${patches.length} patches`);
}

function vitaPatches(name) {
  const dir = path.join(VITA, "patches", name);
  return fs.existsSync(dir)
    ? fs.readdirSync(dir).filter((f) => f.endsWith(".patch")).sort().map((f) => path.join(dir, f))
    : [];
}

async function sdl3() {
  const dir = path.join(VENDOR, "sdl3");
  const stamp = path.join(dir, ".sha256");
  if (fs.existsSync(path.join(dir, "lib", "libSDL3.a")) && fs.existsSync(stamp)) {
    log(`sdl3: present (${fs.readFileSync(stamp, "utf8").trim().slice(0, 12)})`);
    return;
  }
  log(`downloading ${SDL3.url}`);
  const response = await fetch(SDL3.url);
  if (!response.ok) {
    fail(`SDL3 download failed: HTTP ${response.status}`);
  }
  const data = Buffer.from(await response.arrayBuffer());
  const sha256 = crypto.createHash("sha256").update(data).digest("hex");
  if (sha256 !== SDL3.sha256) {
    console.warn(`[bootstrap] warning: the VitaSDK SDL3 package changed since SDL ${SDL3.version} ` +
      `(sha256 ${sha256}); the build may behave differently`);
  }
  fs.rmSync(dir, { recursive: true, force: true });
  fs.mkdirSync(dir, { recursive: true });
  const archive = path.join(VENDOR, "sdl3.tar.xz");
  fs.writeFileSync(archive, data);
  execFileSync("tar", ["-xJf", "sdl3.tar.xz", "-C", "sdl3"], { cwd: VENDOR, stdio: "inherit" });
  fs.rmSync(archive);
  fs.writeFileSync(stamp, sha256 + "\n");
  log("sdl3: unpacked");
}

const lock = JSON.parse(fs.readFileSync(path.join(ROOT, "sources.lock.json"), "utf8"));
if (lock.version !== 1) {
  fail(`unsupported sources.lock.json version ${lock.version}`);
}
for (const name of ["mgs", "psyz"]) {
  const entry = lock.repositories.find((r) => r.path === `vendor/${name}`);
  if (!entry) {
    fail(`vendor/${name} is missing from sources.lock.json`);
  }
  const stack = (entry.patches || []).map((p) => path.join(ROOT, typeof p === "string" ? p : p.path));
  patchedSource(name, entry.url, entry.commit, [...stack, ...vitaPatches(name)]);
}
{
  const dir = path.join(VENDOR, SHACCCG.name);
  checkout(dir, SHACCCG.url, SHACCCG.commit);
  if (git(dir, ["rev-parse", "HEAD"]).trim() !== SHACCCG.commit || git(dir, ["status", "--porcelain"]).trim() !== "") {
    git(dir, ["checkout", "--force", "--detach", SHACCCG.commit]);
  }
  log(`${SHACCCG.name}: ${SHACCCG.commit.slice(0, 7)}`);
}
await sdl3();
log("done");
