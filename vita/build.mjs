#!/usr/bin/env node
// Builds the PS Vita port: vita/build/mgs_vita.vpk
//
//   node vita/build.mjs [--clean] [--no-bootstrap] [-DNAME=VALUE ...]
//
//   --clean         start from an empty build directory
//   --no-bootstrap  do not run vita/bootstrap.mjs first
//   -D...           passed to CMake on configuration (for instance
//                   -DVITA_RENDERER=sw, -DMGS_SHIFT_CHECK=ON)
//
// Needs the VitaSDK (VITASDK set), Node.js 20 or later, CMake 3.16 or later,
// Ninja, git and tar on the PATH.
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const VITA = path.dirname(fileURLToPath(import.meta.url));
const BUILD = path.join(VITA, "build");
const args = process.argv.slice(2);
const defines = args.filter((a) => a.startsWith("-D"));

if (!process.env.VITASDK) {
  console.error("[build] set VITASDK to the VitaSDK directory first");
  process.exit(1);
}
const run = (command, commandArgs) => execFileSync(command, commandArgs, { stdio: "inherit" });

if (!args.includes("--no-bootstrap")) {
  run(process.execPath, [path.join(VITA, "bootstrap.mjs")]);
}
if (args.includes("--clean")) {
  fs.rmSync(BUILD, { recursive: true, force: true });
}
if (!fs.existsSync(path.join(BUILD, "build.ninja")) || defines.length) {
  run("cmake", ["-S", VITA, "-B", BUILD, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", ...defines]);
}
run("cmake", ["--build", BUILD]);
const vpk = path.join(BUILD, "mgs_vita.vpk");
console.log(`[build] ${vpk} (${fs.statSync(vpk).size} bytes)`);
