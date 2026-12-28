#!/usr/bin/env node
// Output-block format gate for the manual pages.
//
// The conventions page defines result output as psql's default output. This script keeps
// the mechanical part of that rule honest: no trailing spaces, table-shaped blocks carry a
// row footer, separators match the header, and syntax sections never hold query output.
//
// Usage: node check-output-format.mjs [--json] [--warn-only]
//
// Exit code 1 when findings exist (0 with --warn-only).

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(scriptDir, "..", "..", "..");
const docsRoot = path.join(repoRoot, "reference-manual", "content");
const FENCE = String.fromCharCode(96).repeat(3);
const GENERATED_MARKER = "generate-functions-pages.mjs";
const args = new Set(process.argv.slice(2));
const asJson = args.has("--json");
const warnOnly = args.has("--warn-only");

const tableSeparator = /^\s*-{2,}(\+|-{2,})+\s*$/;
const rowFooter = /^\(\d+ rows?\)$/;
const psqlOutputLine = /^(CREATE |INSERT |UPDATE |DELETE |Count$|\(\d+ rows?\)$|SELECT \d| ok$)/;
const forkedError = /^psql:\S+:\d+:/;

function walk(dir, files = []) {
  if (!fs.existsSync(dir)) return files;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      if (entry.name === "_generated") continue;
      walk(full, files);
    } else if (entry.isFile() && entry.name.endsWith(".mdx")) {
      files.push(full);
    }
  }
  return files;
}

function finding(file, line, rule, message) {
  return { file: path.relative(repoRoot, file).split(path.sep).join("/"), line, rule, message };
}

function checkFile(file) {
  const text = fs.readFileSync(file, "utf8");
  if (text.includes(GENERATED_MARKER)) return [];
  const lines = text.split("\n");
  const findings = [];
  let section = "";
  for (let index = 0; index < lines.length; index += 1) {
    const line = lines[index];
    const heading = line.match(/^##\s+(.+)$/);
    if (heading) section = heading[1].trim();
    if (line.trim() !== FENCE + "text") continue;
    let end = index + 1;
    while (end < lines.length && lines[end].trim() !== FENCE) end += 1;
    const body = lines.slice(index + 1, end);
    const firstLine = index + 1;
    body.forEach((bodyLine, offset) => {
      if (/\s$/.test(bodyLine)) {
        findings.push(finding(file, firstLine + offset + 1, "trailing-space", "output block line has trailing whitespace"));
      }
      if (bodyLine.includes("\t")) {
        findings.push(finding(file, firstLine + offset + 1, "tab", "output block line contains a tab"));
      }
      if (forkedError.test(bodyLine.trim())) {
        findings.push(finding(file, firstLine + offset + 1, "psql-error-prefix", "drop the psql:<stdin> prefix from error output"));
      }
    });
    const isSyntax = /^(语法|syntax)/i.test(section);
    if (isSyntax) {
      const looksLikeOutput = body.some((bodyLine) => psqlOutputLine.test(bodyLine.trim()));
      if (looksLikeOutput) {
        findings.push(finding(file, firstLine, "syntax-holds-output", "a syntax block holds query output"));
      }
      index = end;
      continue;
    }
    const separators = body.filter((bodyLine) => tableSeparator.test(bodyLine));
    const separator = separators.length === 1 ? body.findIndex((bodyLine) => tableSeparator.test(bodyLine)) : -1;
    if (separator >= 0) {
      const header = body[separator - 1];
      if (header) {
        const columns = header.split("|").length;
        const separatorColumns = body[separator].split("+").length;
        if (columns !== separatorColumns) {
          findings.push(finding(file, firstLine + separator + 1, "separator-columns", "separator column count differs from the header"));
        }
      }
      const lastLine = body.filter((bodyLine) => bodyLine.trim() !== "").pop() || "";
      const commandTag = /^([A-Z][A-Z ]*( \d+)*|ok)$/;
      const hasDataRows = body.slice(separator + 1).some((bodyLine) => bodyLine.trim() !== "" && !rowFooter.test(bodyLine.trim()) && !commandTag.test(bodyLine.trim()));
      if (hasDataRows && !rowFooter.test(lastLine.trim()) && !commandTag.test(lastLine.trim())) {
        findings.push(finding(file, firstLine, "missing-row-footer", "table output block has no (N rows) footer"));
      }
    }
    index = end;
  }
  return findings;
}

function main() {
  const files = [...walk(path.join(docsRoot, "zh")), ...walk(path.join(docsRoot, "en"))];
  const findings = files.flatMap(checkFile);
  if (asJson) {
    process.stdout.write(JSON.stringify({ files: files.length, findings }, null, 2) + "\n");
  } else {
    for (const item of findings) {
      console.log(item.file + ":" + item.line + " [" + item.rule + "] " + item.message);
    }
    console.log("check-output-format: " + files.length + " pages, " + findings.length + " finding(s)");
  }
  process.exit(findings.length > 0 && !warnOnly ? 1 : 0);
}

main();
