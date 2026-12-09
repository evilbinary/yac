#!/usr/bin/env node
/* Fetch the sparse Test262 checkout used by run.mjs.
 *
 * `make test-js262` calls this automatically when build/test262 is missing.
 * Only the harness and the requested test directories are downloaded; the
 * clone is blob-filtered, and re-running only widens an existing checkout.
 *
 * Usage:
 *   node tests/js262/fetch.mjs [--root build/test262] [--dirs dir1,dir2]
 */
import { existsSync, readdirSync } from "node:fs";
import { spawnSync } from "node:child_process";
import path from "node:path";
import { DEFAULTS } from "./dirs.mjs";

const args = process.argv.slice(2);
const opt = (name, def) => {
  const i = args.indexOf(name);
  return i >= 0 && i + 1 < args.length ? args[i + 1] : def;
};
const root = path.resolve(opt("--root", "build/test262"));
const repo = opt("--repo", "https://github.com/tc39/test262.git");
const extra = opt("--dirs", "")
  .split(",")
  .map((s) => s.trim())
  .filter(Boolean);
const wanted = [...new Set([...DEFAULTS, ...extra])];

function git(args, opts = {}) {
  return spawnSync("git", args, { encoding: "utf8", ...opts });
}

function must(args) {
  const r = spawnSync("git", args, { stdio: "inherit" });
  if (r.error) {
    console.error(`test262: ${r.error.message}`);
    process.exit(2);
  }
  if (r.status !== 0) process.exit(r.status || 1);
}

function capture(args) {
  const r = git(args);
  return r.status === 0 ? r.stdout : "";
}

if (!existsSync(path.join(root, ".git"))) {
  if (existsSync(root) && readdirSync(root).length > 0) {
    console.error(`test262: ${root} exists but is not a git checkout; remove it first`);
    process.exit(2);
  }
  console.log(`test262: fetching into ${root} ...`);
  must(["clone", "--depth", "1", "--filter=blob:none", "--sparse", repo, root]);
}

if (git(["-C", root, "rev-parse", "--verify", "-q", "HEAD"]).status !== 0) {
  console.error(`test262: ${root} is an incomplete checkout; remove it and retry`);
  process.exit(2);
}

// Drop directories renamed/removed upstream instead of failing the checkout.
const treeDirs = new Set(
  capture(["-C", root, "ls-tree", "-r", "-d", "--name-only", "HEAD"])
    .split(/\r?\n/)
    .filter(Boolean),
);
const existing = wanted.filter((d) => treeDirs.has(d));
for (const d of wanted) {
  if (!treeDirs.has(d)) console.warn(`test262: directory not found upstream, skipping: ${d}`);
}

const current = capture(["-C", root, "sparse-checkout", "list"])
  .split(/\r?\n/)
  .map((s) => s.trim().replace(/^\/+|\/+$/g, ""))
  .filter(Boolean);
const patterns = [...new Set([...current, "harness", ...existing])];
const missing = patterns.filter((p) => !current.includes(p));
if (missing.length || !existsSync(path.join(root, "harness", "assert.js"))) {
  must(["-C", root, "sparse-checkout", "set", ...patterns]);
}
console.log(`test262: ready at ${root}`);
