#!/usr/bin/env node
/* Minimal ECMAScript Test262 runner for the yac JS runtime.
 *
 * Test262: https://github.com/tc39/test262
 * Fetch a sparse checkout into build/test262 (see tests/js262/README.md).
 *
 * Usage:
 *   node tests/js262/run.mjs --root build/test262 --limit 100
 *   node tests/js262/run.mjs --root build/test262 --dirs test/language/expressions/addition
 *   node tests/js262/run.mjs --root build/test262 --filter 'String/prototype/slice'
 *
 * A test passes when app/js/js.exe --run exits 0 and prints none of the
 * runtime's error/throw markers. Tests needing unsupported features (eval,
 * modules, async, extra harness includes, negative parse cases) are skipped
 * and counted separately, so the pass rate is not silently inflated.
 */
import { readFile, readdir, writeFile, mkdir, rm } from "node:fs/promises";
import { existsSync } from "node:fs";
import { spawn } from "node:child_process";
import path from "node:path";

const args = process.argv.slice(2);
const opt = (name, def) => {
  const i = args.indexOf(name);
  return i >= 0 && i + 1 < args.length ? args[i + 1] : def;
};
const root = path.resolve(opt("--root", "build/test262"));
const jsExe = path.resolve(opt("--js", "app/js/js.exe"));
const limit = Number(opt("--limit", "0")) || 0;
const perDir = Number(opt("--per-dir", "0")) || 0;
const filter = opt("--filter", "");
const timeout = Number(opt("--timeout", "30")) * 1000;
const jobs = Number(opt("--jobs", "4")) || 4;
const verbose = args.includes("--verbose");
const dirsArg = opt("--dirs", "");
const tmpRoot = path.resolve(opt("--tmp", "build/test_tmp/t262"));

const DEFAULTS = [
  "test/language/expressions/addition",
  "test/language/expressions/subtraction",
  "test/language/expressions/multiplication",
  "test/language/expressions/division",
  "test/language/expressions/relational",
  "test/language/expressions/equality",
  "test/language/expressions/logical-and",
  "test/language/expressions/logical-or",
  "test/language/expressions/conditional",
  "test/language/expressions/comma",
  "test/language/expressions/typeof",
  "test/language/expressions/void",
  "test/language/statements/if",
  "test/language/statements/for",
  "test/language/statements/while",
  "test/language/statements/do-while",
  "test/language/statements/switch",
  "test/language/statements/try",
  "test/built-ins/String/prototype/slice",
  "test/built-ins/String/prototype/substring",
  "test/built-ins/String/prototype/substr",
  "test/built-ins/String/prototype/trim",
  "test/built-ins/String/prototype/startsWith",
  "test/built-ins/String/prototype/endsWith",
  "test/built-ins/String/prototype/indexOf",
  "test/built-ins/String/prototype/split",
  "test/built-ins/String/prototype/charAt",
  "test/built-ins/String/prototype/charCodeAt",
  "test/built-ins/Array/prototype/slice",
  "test/built-ins/Array/prototype/indexOf",
  "test/built-ins/Array/prototype/map",
  "test/built-ins/Array/prototype/filter",
  "test/built-ins/Array/prototype/forEach",
  "test/built-ins/Array/prototype/reduce",
];

const dirs = dirsArg ? dirsArg.split(",") : DEFAULTS;

function parseList(fm, key) {
  const m = fm.match(new RegExp(`^${key}:\\s*\\[([^\\]]*)\\]`, "m"));
  if (!m) return [];
  return m[1]
    .split(",")
    .map((s) => s.trim().replace(/^['"]|['"]$/g, ""))
    .filter(Boolean);
}

async function walk(dir, out) {
  let entries;
  try {
    entries = await readdir(dir, { withFileTypes: true });
  } catch {
    return;
  }
  for (const e of entries) {
    const p = path.join(dir, e.name);
    if (e.isDirectory()) await walk(p, out);
    else if (e.name.endsWith(".js") && !e.name.includes("_FIXTURE")) out.push(p);
  }
}

function nodeish(testPath) {
  return path.relative(root, testPath).split(path.sep).join("/");
}

function skipReason(src, fm) {
  const flags = parseList(fm, "flags");
  const features = parseList(fm, "features");
  const includes = parseList(fm, "includes");
  if (/^negative:/m.test(fm)) return "negative-test";
  if (flags.includes("module")) return "module";
  if (flags.includes("async")) return "async";
  if (features.length) return "feature:" + features.join(",");
  const extra = includes.filter((x) => x !== "assert.js" && x !== "sta.js");
  if (extra.length) return "include:" + extra.join(",");
  if (/\beval\s*\(/.test(src)) return "eval";
  if (/\bnew\s+Function\s*\(/.test(src)) return "new-Function";
  if (/\$DONOTEVALUATE\s*\(/.test(src) && !/negative:/m.test(fm)) {
    // Used by parse-failure tests; without parse-time negative support these
    // would report a false pass or a confusing runtime error.
    return "DONOTEVALUATE";
  }
  return "";
}

// THROW is printed for every throw, including caught ones. UNCAUGHT is
// emitted only when the exception is still pending at program exit.
const ERROR_RE = /(^|\n)(UNCAUGHT |error: |FAIL:|Test262Error|AssertionError|ReferenceError|TypeError)/;

function runOne(file, code, idx) {
  return new Promise(async (resolve) => {
    const out = path.join(tmpRoot, `t${idx}.js`);
    await writeFile(out, code);
    const child = spawn(jsExe, ["--run", out], {
      env: { ...process.env, YUI_HEADLESS: "1", YUI_AUTO_FRAMES: "1" },
      cwd: path.resolve("."),
      windowsHide: true,
    });
    let text = "";
    const timer = setTimeout(() => child.kill(), timeout);
    child.stdout.on("data", (d) => (text += d));
    child.stderr.on("data", (d) => (text += d));
    child.on("close", (status) => {
      clearTimeout(timer);
      const bad = status !== 0 || ERROR_RE.test(text);
      resolve({ ok: !bad, status, text });
    });
    child.on("error", (e) => {
      clearTimeout(timer);
      resolve({ ok: false, status: -1, text: String(e) });
    });
  });
}

async function main() {
  if (!existsSync(path.join(root, "harness", "assert.js"))) {
    console.error(`test262 not found at ${root}`);
    console.error("Run: git clone --depth 1 --filter=blob:none --sparse \\");
    console.error("  https://github.com/tc39/test262.git build/test262");
    process.exit(2);
  }
  if (!existsSync(jsExe)) {
    console.error(`js compiler not found: ${jsExe} (run make js)`);
    process.exit(2);
  }
  const assertSrc = await readFile(path.join(root, "harness", "assert.js"), "utf8");
  const staSrc = await readFile(path.join(root, "harness", "sta.js"), "utf8");

  let files = [];
  for (const d of dirs) await walk(path.join(root, d), files);
  if (filter) files = files.filter((f) => nodeish(f).includes(filter));
  files.sort();
  if (perDir) {
    const groups = new Map();
    for (const f of files) {
      const d = path.dirname(nodeish(f));
      if (!groups.has(d)) groups.set(d, []);
      groups.get(d).push(f);
    }
    files = [...groups.values()].flatMap((xs) => xs.slice(0, perDir));
  }
  if (limit) files = files.slice(0, limit);

  await rm(tmpRoot, { recursive: true, force: true });
  await mkdir(tmpRoot, { recursive: true });

  const results = [];
  let next = 0;
  let skipped = 0;
  const skipCounts = new Map();

  async function worker() {
    while (true) {
      const i = next++;
      if (i >= files.length) return;
      const file = files[i];
      const src = await readFile(file, "utf8");
      const m = src.match(/\/\*---([\s\S]*?)---\*\//);
      const fm = m ? m[1] : "";
      const reason = skipReason(src, fm);
      if (reason) {
        skipped++;
        skipCounts.set(reason, (skipCounts.get(reason) || 0) + 1);
        results.push({ file, skip: reason });
        continue;
      }
      const code = `${assertSrc}\n${staSrc}\n${src}\n`;
      const t0 = Date.now();
      const r = await runOne(file, code, i);
      const ms = Date.now() - t0;
      results.push({ file, ...r, ms });
      if (verbose || !r.ok) {
        const rel = nodeish(file);
        if (r.ok) console.log(`PASS ${rel} (${ms}ms)`);
        else console.log(`FAIL ${rel} status=${r.status}\n${r.text.trim().split("\n").slice(-6).join("\n")}\n`);
      }
    }
  }

  const started = Date.now();
  await Promise.all(Array.from({ length: Math.min(jobs, files.length || 1) }, worker));
  const ran = results.filter((r) => !r.skip);
  const passed = ran.filter((r) => r.ok).length;
  const failed = ran.filter((r) => r.ok === false);

  const byDir = new Map();
  for (const r of ran) {
    const rel = nodeish(r.file);
    const d = rel.split("/").slice(0, 4).join("/");
    const b = byDir.get(d) || { pass: 0, fail: 0 };
    if (r.ok) b.pass++;
    else b.fail++;
    byDir.set(d, b);
  }

  console.log("\n=== Test262 subset ===");
  console.log(`ran ${ran.length}, passed ${passed}, failed ${failed.length}, skipped ${skipped} (${Math.round((Date.now() - started) / 1000)}s)`);
  if (skipCounts.size) {
    const bits = [...skipCounts.entries()].sort((a, b) => b[1] - a[1]).slice(0, 8);
    console.log("skips: " + bits.map(([k, v]) => `${k}=${v}`).join(", "));
  }
  console.log("\nper directory:");
  for (const [d, b] of [...byDir.entries()].sort()) {
    console.log(`  ${b.pass}/${b.pass + b.fail}  ${d}`);
  }
  if (failed.length) {
    console.log("\nfailures:");
    for (const r of failed.slice(0, 40)) console.log("  " + nodeish(r.file));
    if (failed.length > 40) console.log(`  ... ${failed.length - 40} more`);
    const detail = path.resolve("build/test_tmp/t262_failures.log");
    await writeFile(detail, failed.map((r) => `### ${nodeish(r.file)}\n${r.text}\n`).join("\n"));
    console.log(`\ndetails: ${detail}`);
  }
  process.exit(failed.length ? 1 : 0);
}

main();
