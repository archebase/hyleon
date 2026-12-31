#!/usr/bin/env node
// Pre-build checks for the reference manual:
//   1. zh/en bilinguality (same page path on both sides)
//   2. internal links and diagram/asset references resolve
//   3. frontmatter sanity (title, reference badges)
//   4. duckdb-gen coverage script, when it exists
// Run before astro build (npm run prebuild); exits non-zero on errors.
import fs from "node:fs";
import path from "node:path";
import { execFileSync } from "node:child_process";
import { parse as parseYaml } from "yaml";
import { contentDir, docsRoot, publicDir, siteDir, basePath, parseFrontmatter, walkFiles } from "./lib/content.mjs";

const base = basePath();
const errors = [];
const warnings = [];
const pageExtensions = [".mdx", ".md"];

function pageFiles(root) {
  return walkFiles(root, (file) => pageExtensions.some((ext) => file.endsWith(ext)));
}

function stripBase(url) {
  if (base === "/") return url;
  const prefix = base.replace(/\/$/, "");
  return url.startsWith(prefix) ? url.slice(prefix.length) || "/" : url;
}

function relPage(file) {
  return path.relative(contentDir, file).replace(/\\/g, "/");
}

function routeExists(url) {
  const clean = stripBase(url).split("#")[0].split("?")[0];
  if (clean === "" || clean === "/") return fs.existsSync(path.join(contentDir, "index.mdx"));
  const withoutSlash = clean.replace(/^\//, "").replace(/\/$/, "");
  for (const ext of pageExtensions) {
    if (fs.existsSync(path.join(contentDir, withoutSlash + ext))) return true;
    if (fs.existsSync(path.join(contentDir, withoutSlash, "index" + ext))) return true;
  }
  return false;
}

const generatedDiagramRoots = [
  path.join(docsRoot, "_generated", "hyleon", "grammar"),
  path.join(docsRoot, "_generated", "duckdb", "grammar"),
  path.join(docsRoot, "_generated", "hyleon", "diagrams"),
  path.join(docsRoot, "_generated", "duckdb", "diagrams"),
];
const hasGeneratedDiagrams = generatedDiagramRoots.some(
  (root) => fs.existsSync(root) && walkFiles(root, (file) => file.endsWith(".ebnf") || file.endsWith(".svg")).length > 0
);

function assetExists(url) {
  const clean = stripBase(url).split("#")[0].split("?")[0];
  const relative = clean.replace(/^\//, "");
  if (fs.existsSync(path.join(publicDir, relative))) return true;
  const sitePublic = path.join(siteDir, "public", relative);
  return fs.existsSync(sitePublic);
}

function checkBilingual() {
  const enDir = contentDir;
  const zhDir = path.join(contentDir, "zh");
  if (!fs.existsSync(enDir) || !fs.existsSync(zhDir)) {
    errors.push("content not prepared: run `npm run content` first (" + contentDir + ")");
    return;
  }
  const SCAFFOLD_PAGES = new Set(["404.mdx"]);
  const zh = new Set(pageFiles(zhDir).map(relPage).map((rel) => rel.replace(/^zh\//, "")).filter((rel) => !SCAFFOLD_PAGES.has(rel)));
  const en = new Set(pageFiles(enDir).map(relPage).filter((rel) => !rel.startsWith("zh/") && !SCAFFOLD_PAGES.has(rel)));
  for (const rel of zh) if (!en.has(rel)) errors.push("missing en page for " + rel);
  for (const rel of en) if (!zh.has(rel)) errors.push("missing zh page for " + rel);
  console.log("check: " + zh.size + " zh pages, " + en.size + " en pages");
}

const LINK_PATTERNS = [
  /\]\(([^)\s]+)\)/g,
  /\bsrc="([^"]+)"/g,
  /\bhref="([^"]+)"/g,
  /\blink="([^"]+)"/g,
];

/** Frontmatter links: hero actions, sidebar links, etc. use plain "link: /path" lines. */
function checkFrontmatterLinks(file, source) {
  const headerEnd = source.startsWith("---\n") ? source.indexOf("\n---", 4) : -1;
  if (headerEnd === -1) return 0;
  let found = 0;
  for (const line of source.slice(4, headerEnd).split("\n")) {
    const match = /^\s+(?:link|url|href):\s*(\/\S*)\s*$/.exec(line);
    if (!match) continue;
    const url = match[1].replace(/['"]/g, "");
    if (isExternal(url)) continue;
    found += 1;
    if (!routeExists(url)) errors.push("broken frontmatter link in " + relPage(file) + ": " + url);
  }
  return found;
}

function isExternal(url) {
  return /^(?:[a-z]+:|#|\/\/)/i.test(url);
}

function checkLinks() {
  let links = 0;
  for (const file of pageFiles(contentDir)) {
    const source = fs.readFileSync(file, "utf8");
    links += checkFrontmatterLinks(file, source);
    let fence = null;
    for (const line of source.split("\n")) {
      const fenceMatch = /^\s*(```+|~~~+)/.exec(line);
      if (fenceMatch) {
        if (fence === null) fence = fenceMatch[1][0];
        else if (fenceMatch[1][0] === fence) fence = null;
        continue;
      }
      if (fence !== null) continue;
      for (const pattern of LINK_PATTERNS) {
        pattern.lastIndex = 0;
        let match = pattern.exec(line);
        while (match) {
          const url = match[1];
          if (!isExternal(url)) {
            links += 1;
            if (/\.(svg|png|jpe?g|webp|gif|pdf|txt|json)$/i.test(url.split("#")[0])) {
              if (!assetExists(url)) {
                const isDiagram = /\/diagrams\//.test(url);
                if (isDiagram && !hasGeneratedDiagrams) {
                  warnings.push("diagram not rendered yet (no _generated grammar): " + url);
                } else {
                  errors.push("broken asset in " + relPage(file) + ": " + url);
                }
              }
            } else if (!routeExists(url)) {
              errors.push("broken link in " + relPage(file) + ": " + url);
            }
          }
          match = pattern.exec(line);
        }
      }
    }
  }
  console.log("check: " + links + " internal links/assets scanned");
}

const VALID_ORIGINS = new Set(["hyleon", "hyleon-override", "duckdb", "postgres-compat", "unsupported"]);
const VALID_SUPPORT = new Set(["full", "partial", "extension", "unsupported"]);

/** Frontmatter must be valid YAML; a stray ":" silently breaks the whole build. */
function checkFrontmatterYaml() {
  for (const file of pageFiles(contentDir)) {
    const source = fs.readFileSync(file, "utf8");
    if (!source.startsWith("---\n")) continue;
    const end = source.indexOf("\n---", 4);
    if (end === -1) continue;
    try {
      const parsed = parseYaml(source.slice(4, end));
      if (parsed !== null && typeof parsed !== "object") errors.push("frontmatter is not a mapping in " + relPage(file));
    } catch (error) {
      const line = error?.linePos?.[0]?.line ?? "?";
      errors.push("invalid YAML frontmatter in " + relPage(file) + " line " + line + ": " + String(error.message).split("\n")[0]);
    }
  }
}

function checkFrontmatter() {
  let withBadges = 0;
  for (const file of pageFiles(contentDir)) {
    const { data } = parseFrontmatter(fs.readFileSync(file, "utf8"));
    const rel = relPage(file);
    if (!data.title) errors.push("missing title in " + rel);
    const reference = data.reference;
    // reference metadata is internal; absent is fine (it is never rendered).
    if (!reference) continue;
    withBadges += 1;
    if (reference.origin && !VALID_ORIGINS.has(reference.origin)) errors.push("invalid origin in " + rel + ": " + reference.origin);
    if (reference.support && !VALID_SUPPORT.has(reference.support)) errors.push("invalid support in " + rel + ": " + reference.support);
  }
  console.log("check: " + withBadges + " pages carry internal reference metadata");
}

/** Deterministic generator checks owned by duckdb-gen: inventory/pages drift + coverage. */
/** Public docs must not expose the underlying engine or source badges. */
function checkBranding() {
  // Product requirement: public pages must never expose the underlying engine or
  // source badges. Strict by default; set REFERENCE_ALLOW_ENGINE_WORDING=1 only for
  // local experiments.
  const strict = process.env.REFERENCE_ALLOW_ENGINE_WORDING !== "1";
  const findings = [];
  for (const file of pageFiles(contentDir)) {
    const source = fs.readFileSync(file, "utf8");
    const rel = relPage(file);
    // Frontmatter is internal maintenance metadata (origin/support/tier) and is never
    // rendered, so only the page body is checked for user-visible engine wording.
    const body = source.startsWith("---\n") ? source.slice(source.indexOf("\n---", 4) + 4) : source;
    if (/duckdb/i.test(body)) findings.push("engine name in " + rel);
    if (/origin-(hyleon|duckdb|postgres)|reference-badges|reference-badge\b/.test(body)) {
      findings.push("badge markup/styles in " + rel);
    }
  }
  if (findings.length > 0) {
    const message = "public docs still expose internal engine/source metadata (" + findings.length + " pages, e.g. " + findings.slice(0, 5).join("; ") + ")";
    if (strict) errors.push(message);
    else warnings.push(message + " [allowed by REFERENCE_ALLOW_ENGINE_WORDING=1]");
  }
}

/** Product lint: customer-visible pages must not expose engine/registry/pipeline wording. */
function checkProductDocs() {
  const script = path.join(siteDir, 'scripts', 'check-product-docs.mjs');
  if (!fs.existsSync(script)) {
    warnings.push('scripts/check-product-docs.mjs not present yet; product wording not checked');
    return;
  }
  try {
    execFileSync(process.execPath, [script], { stdio: 'inherit' });
    console.log('check: product docs ok');
  } catch {
    errors.push('scripts/check-product-docs.mjs failed (product wording)');
  }
}

function checkGeneratedScripts() {
  const steps = [
    ["build-inventory.mjs", ["--check"], "inventory drift"],
    ["generate-duckdb-pages.mjs", ["--check"], "generated page drift"],
    ["check-coverage.mjs", [], "coverage"],
    ["check-functions.mjs", [], "function reference"],
    ["generate-appendix-indexes.mjs", ["--check"], "appendix indexes"],
    ["generate-code-tokens.mjs", ["--check"], "code token stylesheet"],
  ];
  for (const [name, args, label] of steps) {
    const script = path.join(siteDir, "scripts", name);
    if (!fs.existsSync(script)) {
      warnings.push("scripts/" + name + " not present yet (duckdb-gen); " + label + " not checked");
      continue;
    }
    try {
      execFileSync(process.execPath, [script, ...args], { stdio: "inherit" });
      console.log("check: " + label + " ok");
    } catch {
      errors.push("scripts/" + name + " failed (" + label + ")");
    }
  }
}

function checkGenerated() {
  const generatedPages = path.join(docsRoot, "_generated", "pages");
  if (!fs.existsSync(generatedPages)) {
    warnings.push("reference_manual/content/_generated/pages missing; only handwritten pages are built");
  }
  if (!fs.existsSync(path.join(docsRoot, "_meta"))) warnings.push("reference_manual/content/_meta missing");
}


/**
 * Source hygiene: no leftover editorial placeholders, no single-backtick code
 * fences, and every markdown table row has as many columns as its header.
 * Pipes inside inline code inside a table must be escaped or they split the
 * cell, so they are counted with the same escape-aware split.
 */
function checkSourceHygiene() {
  const BQ = String.fromCharCode(96);
  const singleFence = new RegExp('^' + BQ + '(sql|text|bash|console|json|toml|yaml|sh)\\s*$');
  const sepRow = /^\s*\|[\s:|-]+\|\s*$/;
  const cells = (line) => {
    let s = line.trim();
    if (s.startsWith('|')) s = s.slice(1);
    if (s.endsWith('|') && !s.endsWith('\\|')) s = s.slice(0, -1);
    return s.split(/(?<!\\)\|/).length;
  };
  let tables = 0;
  let rows = 0;
  for (const file of pageFiles(contentDir)) {
    const rel = relPage(file);
    const lines = fs.readFileSync(file, 'utf8').split(String.fromCharCode(10));
    let fence = null;
    for (let i = 0; i < lines.length; i += 1) {
      const line = lines[i];
      const s = line.trim();
      const fenceMatch = new RegExp('^(' + BQ + '{3,}|~{3,})').exec(s);
      if (fenceMatch) {
        const marker = fenceMatch[1][0];
        if (fence === null) fence = marker;
        else if (marker === fence && s.replace(new RegExp('[' + BQ + '~]', 'g'), '').trim() === '') fence = null;
        continue;
      }
      if (fence !== null) continue;
      if (s.includes(String.fromCharCode(167))) errors.push('editorial placeholder left in source: ' + rel + ':' + (i + 1));
      if (singleFence.test(s)) errors.push('single-backtick code fence in ' + rel + ':' + (i + 1) + '; use three backticks');
      if (s.startsWith('|') && i + 1 < lines.length && sepRow.test(lines[i + 1])) {
        const header = cells(line);
        tables += 1;
        let j = i;
        while (j < lines.length && lines[j].trim().startsWith('|')) {
          rows += 1;
          const count = cells(lines[j]);
          if (count !== header) errors.push('table row has ' + count + ' columns, header has ' + header + ': ' + rel + ':' + (j + 1));
          j += 1;
        }
        i = j - 1;
      }
    }
  }
  console.log('check: ' + tables + ' tables (' + rows + ' rows) and source hygiene scanned');
}


checkBilingual();
/**
 * Runtime parameters: SET and SHOW in code blocks or inline code must name a
 * setting that exists in the settings snapshot or config.yaml, or a session
 * parameter the wire layer handles itself. Catches invented settings before
 * they reach the published manual.
 */
function checkRuntimeParameters() {
  const BQ = String.fromCharCode(96);
  const snapshotFile = path.join(docsRoot, "_generated", "duckdb", "settings-snapshot.json");
  const metaFile = path.join(docsRoot, "_meta", "config.yaml");
  const known = new Set();
  if (fs.existsSync(snapshotFile)) {
    const snapshot = JSON.parse(fs.readFileSync(snapshotFile, "utf8"));
    const rows = snapshot.rows || snapshot.settings || snapshot;
    for (const row of Array.isArray(rows) ? rows : Object.values(rows)) {
      const name = row && (row.name || row.key);
      if (name) known.add(name);
    }
  } else {
    warnings.push("runtime parameter check skipped: missing settings snapshot");
  }
  if (fs.existsSync(metaFile)) {
    const meta = fs.readFileSync(metaFile, "utf8");
    for (const match of meta.matchAll(/^- name: (\S+)/gm)) known.add(match[1]);
  }
  const specials = new Set([
    "timezone", "search_path", "application_name", "server_version",
    "client_encoding", "transaction_isolation", "standard_conforming_strings",
    "default_transaction_read_only",
  ]);
  const inline = new RegExp(BQ + "([^" + BQ + "]+)" + BQ, "g");
  let checked = 0;
  for (const file of pageFiles(contentDir)) {
    const rel = relPage(file);
    const lines = fs.readFileSync(file, "utf8").split(String.fromCharCode(10));
    let fence = null;
    for (let i = 0; i < lines.length; i += 1) {
      const line = lines[i];
      const s = line.trim();
      const fenceMatch = new RegExp("^(" + BQ + "{3,}|~{3,})").exec(s);
      if (fenceMatch) {
        const marker = fenceMatch[1][0];
        if (fence === null) fence = marker;
        else if (marker === fence && s.replace(new RegExp("[" + BQ + "~]", "g"), "").trim() === "") fence = null;
        continue;
      }
      const candidates = [];
      if (fence !== null) {
        let m = /^SET\s+([a-z_][a-z0-9_]*)\b/.exec(s);
        if (!m) m = /^SHOW\s+([a-z_][a-z0-9_]*)\s*;/.exec(s);
        if (m) candidates.push(m[1]);
      }
      for (const span of line.matchAll(inline)) {
        let m = /^\s*SET\s+([a-z_][a-z0-9_]*)\s*=\s*(?:'[^']*'|[0-9]+(?:\.[0-9]+)?|true|false|[A-Z_]+)\s*;?\s*$/.exec(span[1]);
        if (!m) m = /^\s*SHOW\s+([a-z_][a-z0-9_]*)\s*;?\s*$/.exec(span[1]);
        if (m) candidates.push(m[1]);
      }
      for (const name of candidates) {
        checked += 1;
        if (!known.has(name) && !specials.has(name)) {
          errors.push("unknown runtime parameter in " + rel + ":" + (i + 1) + ": " + name + " (check _meta/config.yaml and the settings snapshot)");
        }
      }
    }
  }
  console.log("check: " + checked + " runtime settings scanned");
}

checkRuntimeParameters();
checkFrontmatterYaml();
checkLinks();
checkFrontmatter();
checkGenerated();
checkBranding();
checkProductDocs();
checkGeneratedScripts();

for (const warning of warnings) console.warn("WARN " + warning);
if (errors.length > 0) {
  for (const error of errors) console.error("ERROR " + error);
  console.error("check failed: " + errors.length + " error(s)");
  process.exit(1);
}
console.log("check: ok (" + warnings.length + " warning(s))");
