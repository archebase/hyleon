#!/usr/bin/env node
// Render ISO EBNF grammars from reference-manual/content/_generated/*/grammar into
// public/diagrams as standalone light/dark SVGs.
//
// Naming: <grammar-name>.svg for the first production (the root rule) and
// <grammar-name>--<rule>.svg for every extra production, so pages can embed
// sub-clause diagrams. _common.ebnf (if present) is prepended to every grammar
// and provides shared placeholders such as identifier/string.
//
// Diagrams committed by the generator under _generated/*/diagrams are copied as
// well, but never overwrite a diagram rendered from source. Run with --check to
// validate grammars without writing files.
import fs from "node:fs";
import path from "node:path";
import { createRequire } from "node:module";
import { docsRoot, publicDir, walkFiles, ensureDir } from "./lib/content.mjs";
import { parseEbnf } from "ebnf2railroad";

const require = createRequire(import.meta.url);
const { createDiagram } = require("ebnf2railroad/src/build-diagram");

const outDir = path.join(publicDir, "diagrams");
const grammarRoots = [
  path.join(docsRoot, "_generated", "hyleon", "grammar"),
  path.join(docsRoot, "_generated", "duckdb", "grammar"),
];
const diagramRoots = [
  path.join(docsRoot, "_generated", "hyleon", "diagrams"),
  path.join(docsRoot, "_generated", "duckdb", "diagrams"),
];
const MAX_ROOT_WIDTH = 700;

const LIGHT_CSS = [
  "svg.railroad-diagram path { stroke-width: 1.6; stroke: #334155; fill: none; }",
  'svg.railroad-diagram text { font: 600 13px "JetBrains Mono", ui-monospace, monospace; text-anchor: middle; fill: #334155; }',
  "svg.railroad-diagram text.diagram-text { font-size: 12px; }",
  "svg.railroad-diagram text.diagram-arrow { font-size: 16px; }",
  "svg.railroad-diagram text.label { text-anchor: start; }",
  "svg.railroad-diagram text.comment { font: italic 12px ui-monospace, monospace; }",
  "svg.railroad-diagram g.non-terminal rect { fill: #f8fafc; stroke: #334155; }",
  "svg.railroad-diagram g.terminal rect { fill: #ffffff; stroke: #334155; }",
  "svg.railroad-diagram g.special-sequence rect { fill: #eef2f7; stroke: #334155; }",
  "svg.railroad-diagram g.special-sequence text { font-style: italic; }",
  "svg.railroad-diagram rect { stroke-width: 1.6; }",
  "svg.railroad-diagram rect.group-box { stroke: #64748b; stroke-dasharray: 6 4; fill: none; }",
  "svg.railroad-diagram path.diagram-text { stroke: #334155; fill: #ffffff; }",
].join("\n");

const DARK_CSS = [
  "svg.railroad-diagram path { stroke-width: 1.6; stroke: #cbd5e1; fill: none; }",
  'svg.railroad-diagram text { font: 600 13px "JetBrains Mono", ui-monospace, monospace; text-anchor: middle; fill: #e2e8f0; }',
  "svg.railroad-diagram text.diagram-text { font-size: 12px; }",
  "svg.railroad-diagram text.diagram-arrow { font-size: 16px; }",
  "svg.railroad-diagram text.label { text-anchor: start; }",
  "svg.railroad-diagram text.comment { font: italic 12px ui-monospace, monospace; }",
  "svg.railroad-diagram g.non-terminal rect { fill: #1e293b; stroke: #cbd5e1; }",
  "svg.railroad-diagram g.terminal rect { fill: #111c2e; stroke: #cbd5e1; }",
  "svg.railroad-diagram g.special-sequence rect { fill: #1e293b; stroke: #cbd5e1; }",
  "svg.railroad-diagram g.special-sequence text { font-style: italic; }",
  "svg.railroad-diagram rect { stroke-width: 1.6; }",
  "svg.railroad-diagram rect.group-box { stroke: #64748b; stroke-dasharray: 6 4; fill: none; }",
  "svg.railroad-diagram path.diagram-text { stroke: #cbd5e1; fill: #111c2e; }",
].join("\n");

function standalone(svg, css) {
  return svg
    .replace(/class="railroad-diagram"/, 'class="railroad-diagram" xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"')
    .replace(/ style="max-height: \d+px;"/, "")
    .replace(/(<svg[^>]*>)/, "$1<style>" + css + "</style>");
}

function slug(text) {
  return text.trim().replace(/\s+/g, "-").replace(/[^A-Za-z0-9_.-]/g, "_");
}

function readIfExists(file) {
  return fs.existsSync(file) ? fs.readFileSync(file, "utf8") : "";
}

function main() {
  const checkOnly = process.argv.includes("--check");
  const grammars = [];
  for (const root of grammarRoots) {
    if (!fs.existsSync(root)) {
      console.log("render-diagrams: skip missing " + path.relative(docsRoot, root));
      continue;
    }
    for (const file of fs.readdirSync(root).sort()) {
      if (file.endsWith(".ebnf") && !file.startsWith("_")) grammars.push({ root, file });
    }
  }
  if (grammars.length === 0) {
    console.warn("render-diagrams: no grammars under reference-manual/content/_generated/*/grammar; nothing to render");
    if (!checkOnly) {
      fs.rmSync(outDir, { recursive: true, force: true });
      ensureDir(outDir);
    }
    return;
  }
  if (!checkOnly) {
    fs.rmSync(outDir, { recursive: true, force: true });
    ensureDir(outDir);
  }

  let written = 0;
  let widest = 0;
  for (const { root, file } of grammars) {
    const name = path.basename(file, ".ebnf");
    const common = readIfExists(path.join(root, "_common.ebnf"));
    const source = (common ? common + "\n" : "") + readIfExists(path.join(root, file));
    let ast;
    try {
      ast = parseEbnf(source);
    } catch (error) {
      throw new Error("failed to parse " + path.relative(docsRoot, path.join(root, file)) + ": " + error.message);
    }
    const commonLength = common ? parseEbnf(common).length : 0;
    const own = ast.slice(commonLength).filter((production) => production.identifier);
    if (own.length === 0) throw new Error(file + ": no productions");
    const widths = [];
    for (const [index, production] of own.entries()) {
      const base = index === 0 ? name : name + "--" + slug(production.identifier);
      const options = { optimizeDiagrams: true, diagramWrap: true, overview: false, complex: false };
      const svg = createDiagram(production, {}, ast, options);
      const width = Math.round(Number((svg.match(/\bwidth="([\d.]+)"/) || [])[1] || 0));
      widths.push(width);
      widest = Math.max(widest, width);
      if (index === 0 && width > MAX_ROOT_WIDTH) {
        console.warn("WARN " + file + ": root diagram is " + width + "px wide (> " + MAX_ROOT_WIDTH + ")");
      }
      if (checkOnly) continue;
      fs.writeFileSync(path.join(outDir, base + ".svg"), standalone(svg, LIGHT_CSS));
      fs.writeFileSync(path.join(outDir, base + "-dark.svg"), standalone(svg, DARK_CSS));
      written += 2;
    }
    console.log((checkOnly ? "ok " : "rendered ") + name + " (" + own.length + " rules, widths " + widths.join("/") + ")");
  }

  if (!checkOnly) {
    for (const root of diagramRoots) {
      const files = walkFiles(root, (file) => file.endsWith(".svg"));
      for (const file of files) {
        const target = path.join(outDir, path.relative(root, file));
        if (fs.existsSync(target)) continue;
        ensureDir(path.dirname(target));
        fs.copyFileSync(file, target);
        written += 1;
      }
    }
    const total = fs.readdirSync(outDir).length;
    console.log("render-diagrams: " + written + " SVG written, " + total + " files in public/diagrams, widest " + widest + "px");
  }
}

main();