#!/usr/bin/env node
// Merge authored pages (reference_manual/content/{zh,en}) and generated pages
// (reference_manual/content/_generated/pages/{zh,en}) into src/content/docs for Starlight.
//
// - The merged tree is gitignored; this script is the only writer.
// - Root-absolute links/assets are prefixed with REFERENCE_BASE so the same
//   sources work at "/" (local) and at "/hyleon/" (GitHub Pages).
// - Handwritten pages win over generated pages on the same route.
import fs from "node:fs";
import path from "node:path";
import {
  contentDir,
  docsRoot,
  ensureDir,
  parseFrontmatter,
  publicDir,
  shortCommit,
  siteDir,
  walkFiles,
  applyBaseToMarkdown,
  applyBaseToFrontmatter,
  stripRenderOnlyDirectives,
  injectFunctionAnchors,
  basePath,
} from "./lib/content.mjs";

const pageSources = [
  { dir: path.join(docsRoot, "zh"), target: "", label: "zh (handwritten)" },
  { dir: path.join(docsRoot, "en"), target: "en", label: "en (handwritten)" },
  { dir: path.join(docsRoot, "_generated", "pages", "zh"), target: "", label: "zh (generated)" },
  { dir: path.join(docsRoot, "_generated", "pages", "en"), target: "en", label: "en (generated)" },
];

/**
 * Presentation-only frontmatter tweaks for nested index pages (never touches body text):
 * 1. give them sidebar order 0 so the overview is the first item of its group;
 * 2. label them "Overview" in each locale so the group header is not repeated as the first link.
 * Existing sidebar.order / sidebar.label written by content owners are preserved.
 */
function normalizeIndexFrontmatter(source, isEn) {
  if (!source.startsWith("---\n")) return source;
  const end = source.indexOf("\n---", 4);
  if (end === -1) return source;
  let header = source.slice(4, end);
  const label = isEn ? "Overview" : "概览";
  const hasOrder = /^\s+order:\s*/m.test(header);
  const hasLabel = /^\s+label:\s*/m.test(header);
  const sidebarBlock = /^sidebar:\s*$/m.test(header);
  if (sidebarBlock) {
    const additions = [];
    if (!hasLabel) additions.push("  label: " + label);
    if (!hasOrder) additions.push("  order: 0");
    if (additions.length > 0) header = header.replace(/^sidebar:\s*$/m, ["sidebar:", ...additions].join("\n"));
  } else if (!/^sidebar:\s*\S/m.test(header)) {
    const additions = [];
    if (!hasLabel) additions.push("  label: " + label);
    if (!hasOrder) additions.push("  order: 0");
    if (additions.length > 0) header = header.replace(/\s*$/, "\nsidebar:\n" + additions.join("\n"));
  }
  return "---\n" + header + source.slice(end);
}

function isPage(file) {
  return /\.(md|mdx)$/.test(file) && !path.basename(file).startsWith("_");
}

function main() {
  const base = basePath();
  console.log("prepare-content: docs root = " + docsRoot);
  console.log("prepare-content: base = " + base);

  fs.rmSync(contentDir, { recursive: true, force: true });
  ensureDir(contentDir);

  const written = new Map();
  const collisions = [];
  const perSource = [];
  let stripped = 0;
  let anchors = 0;

  for (const source of pageSources) {
    if (!fs.existsSync(source.dir)) {
      perSource.push(source.label + ": missing (" + source.dir + ")");
      continue;
    }
    let count = 0;
    for (const file of walkFiles(source.dir, isPage)) {
      const rel = path.relative(source.dir, file);
      const target = path.join(contentDir, source.target, rel);
      if (written.has(target)) {
        collisions.push(path.relative(contentDir, target) + " (" + written.get(target) + " < " + source.label + ")");
        continue;
      }
      let raw = fs.readFileSync(file, "utf8");
      if (path.basename(file).replace(/\.mdx?$/, "") === "index" && rel.split(path.sep).length > 1) {
        raw = normalizeIndexFrontmatter(raw, source.target === "en");
      }
      const cleaned = stripRenderOnlyDirectives(raw);
      stripped += cleaned.removed;
      const isFunctionPage = /(functions-and-operators\/|appendixes\/function-index\.mdx$)/.test(rel.split(path.sep).join("/"));
      if (isFunctionPage) {
        const anchored = injectFunctionAnchors(cleaned.body);
        cleaned.body = anchored.body;
        anchors += anchored.injected;
      }
      const rewritten = applyBaseToMarkdown(applyBaseToFrontmatter(cleaned.body, base), base);
      ensureDir(path.dirname(target));
      fs.writeFileSync(target, rewritten);
      written.set(target, source.label);
      count += 1;
    }
    perSource.push(source.label + ": " + count + " pages");
  }

  console.log(perSource.map((line) => "  " + line).join("\n"));
  if (stripped > 0) console.log("  stripped " + stripped + " render-only directive line(s)");
  if (anchors > 0) console.log("  function anchors: " + anchors + " alias id(s)");
  if (collisions.length > 0) {
    console.warn("WARN handwritten/generated collisions (kept first):");
    for (const collision of collisions) console.warn("  " + collision);
  }
  if (written.size === 0) {
    console.warn("WARN no pages found under " + docsRoot + "; site will be empty");
  }

  // 404 is a real page route (src/pages/404.astro), not a docs entry: keeping it out of
  // the content collection avoids Starlight's "route /404 conflicts" build warning.


  const assetsSrc = path.join(docsRoot, "assets");
  const assetsDest = path.join(publicDir, "assets");
  fs.rmSync(assetsDest, { recursive: true, force: true });
  if (fs.existsSync(assetsSrc)) {
    fs.cpSync(assetsSrc, assetsDest, { recursive: true });
    console.log("  assets: copied " + walkFiles(assetsSrc).length + " files");
  }

  const dataDir = path.join(siteDir, "src", "data");
  ensureDir(dataDir);
  const version = {
    label: "latest",
    commit: shortCommit(),
    builtAt: new Date().toISOString(),
  };
  fs.writeFileSync(path.join(dataDir, "version.json"), JSON.stringify(version, null, 2) + "\n");
  console.log("  version: " + version.label + " · " + version.commit);
}

main();
