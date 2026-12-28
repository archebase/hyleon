// Read reference-manual/content/_meta/manual.yaml (single source for chapter order/labels).
// The file is a small, stable YAML subset; keep this parser minimal instead of
// pulling a YAML dependency into the site build.
import fs from "node:fs";
import path from "node:path";
import { docsRoot } from "./content.mjs";

const FALLBACK_CHAPTERS = [
  { id: "preface", label_zh: "前言", label_en: "Preface" },
  { id: "tutorial", label_zh: "教程", label_en: "Tutorial" },
  { id: "sql-language", label_zh: "SQL 语言", label_en: "SQL Language" },
  { id: "administration", label_zh: "管理", label_en: "Administration" },
  { id: "clients", label_zh: "客户端", label_en: "Clients" },
  { id: "internals", label_zh: "内部机制", label_en: "Internals" },
  { id: "appendixes", label_zh: "附录", label_en: "Appendixes" },
];

export function readManual() {
  const file = path.join(docsRoot, "_meta", "manual.yaml");
  const fallback = {
    title: "Hyleon Reference Manual",
    titleZh: "Hyleon 参考手册",
    chapters: FALLBACK_CHAPTERS,
    duckdbPin: null,
  };
  if (!fs.existsSync(file)) return fallback;
  const text = fs.readFileSync(file, "utf8");
  const title = /^\s{2}title:\s*(.+)$/m.exec(text)?.[1]?.trim() ?? fallback.title;
  const titleZh = /^\s{2}title_zh:\s*(.+)$/m.exec(text)?.[1]?.trim() ?? fallback.titleZh;
  const duckdbPin = /^duckdb_pin:\s*(\S+)/m.exec(text)?.[1] ?? null;
  const chapters = [];
  const block = /^- id:\s*(\S+)\s*\n\s*label_zh:\s*(.+)\n\s*label_en:\s*(.+)$/gm;
  let match = block.exec(text);
  while (match) {
    chapters.push({ id: match[1].trim(), label_zh: match[2].trim(), label_en: match[3].trim() });
    match = block.exec(text);
  }
  return {
    title,
    titleZh,
    chapters: chapters.length > 0 ? chapters : FALLBACK_CHAPTERS,
    duckdbPin,
  };
}