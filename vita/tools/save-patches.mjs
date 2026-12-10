#!/usr/bin/env node
// Turns the changes made in vita/vendor/<name> into the Vita patch of that
// source (vita/patches/<name>/0001-vita.patch): the difference between the
// working tree and the pinned commit with RE:INTEGRAL's patch stack applied.
// The usual loop: edit vita/vendor/..., build, test, then save and commit.
//
//   node vita/tools/save-patches.mjs [mgs] [psyz]   (both by default)
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const VITA = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const ROOT = path.dirname(VITA);
const names = process.argv.slice(2).length ? process.argv.slice(2) : ["mgs", "psyz"];
const lock = JSON.parse(fs.readFileSync(path.join(ROOT, "sources.lock.json"), "utf8"));

for (const name of names) {
  const entry = lock.repositories.find((r) => r.path === `vendor/${name}`);
  const dir = path.join(VITA, "vendor", name);
  if (!entry || !fs.existsSync(path.join(dir, ".git"))) {
    console.error(`[save-patches] no vita/vendor/${name}: run node vita/bootstrap.mjs first`);
    process.exit(1);
  }
  const patchDir = path.join(VITA, "patches", name);
  const others = fs.existsSync(patchDir)
    ? fs.readdirSync(patchDir).filter((f) => f.endsWith(".patch") && f !== "0001-vita.patch")
    : [];
  if (others.length) {
    console.error(`[save-patches] ${name}: fold ${others.join(", ")} into 0001-vita.patch first`);
    process.exit(1);
  }
  const index = path.join(fs.mkdtempSync(path.join(os.tmpdir(), "vita-patches-")), "index");
  const env = { ...process.env, GIT_INDEX_FILE: index };
  const git = (args) => execFileSync("git", ["-C", dir, ...args], { env, maxBuffer: 1 << 30 }).toString();

  git(["read-tree", entry.commit]);
  for (const p of entry.patches || []) {
    git(["apply", "--cached", "--whitespace=nowarn", path.join(ROOT, typeof p === "string" ? p : p.path)]);
  }
  const base = git(["write-tree"]).trim();
  /* new files: added to the temporary index without their content staged */
  const added = git(["ls-files", "--others", "--exclude-standard"]).split("\n").filter(Boolean);
  if (added.length) {
    git(["add", "--intent-to-add", "--", ...added]);
  }
  /* full blob ids: the same patch whatever the clone's abbreviation length */
  const patch = git(["diff", "--binary", "--full-index", base]);
  fs.mkdirSync(patchDir, { recursive: true });
  const file = path.join(patchDir, "0001-vita.patch");
  if (patch.trim() === "") {
    fs.rmSync(file, { force: true });
    console.log(`[save-patches] ${name}: no changes`);
    continue;
  }
  fs.writeFileSync(file, patch);
  const files = git(["diff", "--name-only", base]).split("\n").filter(Boolean);
  console.log(`[save-patches] ${name}: ${files.length} files -> ${path.relative(ROOT, file)}`);
}
