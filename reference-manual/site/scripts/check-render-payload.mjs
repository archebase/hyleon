#!/usr/bin/env node
// Post-build guard for the three rendering compactions in reference-manual/site.
//
// The published Pages artifact is capped at 100 MiB and the built HTML is dominated by
// repeated per-block/per-heading markup. Three compactions keep it small:
//
//   1. syntax-highlighting token colours are classes (`src/styles/code-tokens.css`)
//      instead of inline `<span style="--0:…;--1:…">`;
//   2. heading anchor icons are drawn by one shared CSS mask instead of an inline SVG
//      per heading (`scripts/lib/compact-anchor-icons.mjs`);
//   3. copy buttons no longer carry a `data-code` copy of the whole block
//      (`ec.config.mjs`; Footer.astro fills it on click).
//
// A generator bump, a Starlight upgrade or a config edit can silently undo one of these
// and put the site within a few hundred KB of the limit again. This script scans the
// built HTML and fails when any of the three payloads comes back.
//
// Usage: node scripts/check-render-payload.mjs [--dir dist]
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(scriptDir, "..");

const CHECKS = [
  {
    id: "inline token styles",
    hint: "token colours are inline; check ec.config.mjs and regenerate src/styles/code-tokens.css",
    pattern: /<span style="--0:/g,
  },
  {
    id: "inline heading anchor SVG",
    hint: "heading anchors inline an SVG again; check the markdownCompaction integration in astro.config.mjs",
    pattern: /class="sl-anchor-icon"[^>]*>\s*<svg/g,
  },
  {
    id: "copy button data-code",
    hint: "copy buttons carry data-code again; check ec.config.mjs stripCopyPayload and the Footer.astro handler",
    pattern: /<div class="copy">[\s\S]{0,400}?data-code="/g,
  },
];

function parseArgs(argv) {
  let dir = "dist";
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === "--dir") dir = argv[++i];
    else if (argv[i] === "-h" || argv[i] === "--help") {
      console.log("node scripts/check-render-payload.mjs [--dir dist]");
      process.exit(0);
    } else throw new Error("unknown argument: " + argv[i]);
  }
  return { dir };
}

function walkHtml(dir, out) {
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) walkHtml(full, out);
    else if (entry.name.endsWith(".html")) out.push(full);
  }
  return out;
}

const options = parseArgs(process.argv.slice(2));
const target = path.resolve(siteRoot, options.dir);
if (!fs.existsSync(target)) {
  console.error("check-render-payload: build output not found: " + target);
  process.exit(1);
}

const files = walkHtml(target, []);
const findings = [];
const hits = Object.fromEntries(CHECKS.map((check) => [check.id, { count: 0, pages: 0 }]));

for (const file of files) {
  const html = fs.readFileSync(file, "utf8");
  for (const check of CHECKS) {
    const matches = html.match(check.pattern);
    if (!matches) continue;
    hits[check.id].count += matches.length;
    hits[check.id].pages += 1;
    if (findings.length < 5) findings.push(path.relative(target, file) + ": " + check.id);
  }
}

const failed = CHECKS.filter((check) => hits[check.id].count > 0);
if (failed.length === 0) {
  console.log(`check-render-payload: ${files.length} pages clean (no inline token styles, anchor SVGs or data-code)`);
  process.exit(0);
}

console.error("check-render-payload: repeated rendering payload came back:");
for (const check of failed) {
  console.error(`  ${check.id}: ${hits[check.id].count} occurrences on ${hits[check.id].pages} pages`);
  console.error(`    ${check.hint}`);
}
console.error("  e.g. " + findings.join("; "));
console.error("See reference-manual/site/README.md, 'Code block and heading anchor compaction'.");
process.exit(1);
