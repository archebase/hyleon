// Shared paths and helpers for the reference_manual site build scripts.
import fs from "node:fs";
import path from "node:path";
import { execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";

export const siteDir = path.dirname(path.dirname(path.dirname(fileURLToPath(import.meta.url))));
export const repoRoot = path.resolve(siteDir, "..", "..");
export const docsRoot = process.env.REFERENCE_DOCS_ROOT
  ? path.resolve(process.env.REFERENCE_DOCS_ROOT)
  : path.join(repoRoot, "reference_manual", "content");
export const contentDir = path.join(siteDir, "src", "content", "docs");
export const publicDir = path.join(siteDir, "public");

/** Normalize REFERENCE_BASE to "/" or "/prefix/". */
export function basePath() {
  const raw = process.env.REFERENCE_BASE ?? "/hyleon/";
  if (!raw.startsWith("/")) throw new Error("REFERENCE_BASE must start with /: " + raw);
  const trimmed = raw.replace(/\/+$/, "");
  return trimmed === "" ? "/" : trimmed + "/";
}

/** Prefix a root-absolute path with the site base (no-op for base "/"). */
export function withBase(url, base = basePath()) {
  if (base === "/") return url;
  const prefix = base.replace(/\/$/, "");
  if (url === prefix || url.startsWith(prefix + "/")) return url;
  return prefix + url;
}

export function walkFiles(dir, predicate = () => true, out = []) {
  if (!fs.existsSync(dir)) return out;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) walkFiles(full, predicate, out);
    else if (predicate(full)) out.push(full);
  }
  return out;
}

/** Minimal YAML frontmatter reader: top-level scalars plus one nested map. */
export function parseFrontmatter(source) {
  if (!source.startsWith("---\n")) return { data: {}, body: source };
  const end = source.indexOf("\n---", 4);
  if (end === -1) return { data: {}, body: source };
  const header = source.slice(4, end);
  const body = source.slice(end + 4).replace(/^\n/, "");
  const data = {};
  let current = null;
  for (const line of header.split("\n")) {
    if (!line.trim() || line.trim().startsWith("#")) continue;
    const nested = /^\s{2,}([A-Za-z0-9_-]+):\s*(.*)$/.exec(line);
    if (nested && current) {
      data[current][nested[1]] = unquote(nested[2].trim());
      continue;
    }
    const top = /^([A-Za-z0-9_-]+):\s*(.*)$/.exec(line);
    if (!top) continue;
    const value = top[2].trim();
    if (value === "") {
      current = top[1];
      data[current] = {};
    } else {
      current = null;
      data[top[1]] = unquote(value);
    }
  }
  return { data, body };
}

function unquote(value) {
  if ((value.startsWith('"') && value.endsWith('"')) || (value.startsWith("'") && value.endsWith("'"))) {
    return value.slice(1, -1);
  }
  return value;
}

/**
 * Drop build/verification directives that must not reach the rendered page, e.g. the
 * SQL comment `-- verify: ...` used by the example verifier. Source files keep them;
 * only the prepared copy is cleaned. Only fenced code blocks are touched.
 */
export function stripRenderOnlyDirectives(body) {
  const lines = body.split("\n");
  let fence = null;
  let removed = 0;
  const kept = [];
  for (const line of lines) {
    const fenceMatch = /^\s*(```+|~~~+)/.exec(line);
    if (fenceMatch) {
      if (fence === null) fence = fenceMatch[1][0];
      else if (fenceMatch[1][0] === fence) fence = null;
      kept.push(line);
      continue;
    }
    if (fence !== null && /^\s*--\s*verify:/i.test(line)) {
      removed += 1;
      continue;
    }
    kept.push(line);
  }
  return { body: kept.join("\n"), removed };
}

/** Slug used for function-entry deep links (#fn-<slug>). */
export function functionSlug(name) {
  const lowered = name.replace(/`/g, "").trim().toLowerCase();
  const dashed = lowered.replace(/[^a-z0-9_]+/g, "-").replace(/^-+|-+$/g, "").replace(/-+/g, "-");
  if (dashed) return dashed;
  return "op-" + Array.from(lowered).map((char) => char.codePointAt(0).toString(16)).join("-");
}

/**
 * Function reference pages use one H3 per function name. Insert an invisible alias
 * anchor before each entry so `#fn-<name>` works natively (no generator change).
 * Only ASCII function-name headings are considered; letter headings from the legacy
 * layout and localized section titles are skipped.
 */
export function injectFunctionAnchors(source) {
  const lines = source.split("\n");
  const used = new Map();
  let fence = null;
  let injected = 0;
  const out = [];
  for (const line of lines) {
    const fenceMatch = /^\s*(```+|~~~+)/.exec(line);
    if (fenceMatch) {
      if (fence === null) fence = fenceMatch[1][0];
      else if (fenceMatch[1][0] === fence) fence = null;
      out.push(line);
      continue;
    }
    if (fence !== null) {
      out.push(line);
      continue;
    }
    const heading = /^###\s+(.+?)\s*$/.exec(line);
    if (!heading) {
      out.push(line);
      continue;
    }
    const name = heading[1].replace(/`/g, "").trim();
    const isFunctionName =
      name.length > 0 &&
      name.length <= 80 &&
      /^[\x20-\x7e]+$/.test(name) &&
      /[^\s]/.test(name) &&
      !/^[A-Za-z]$/.test(name);
    if (!isFunctionName) {
      out.push(line);
      continue;
    }
    const base = "fn-" + functionSlug(name);
    const count = (used.get(base) || 0) + 1;
    used.set(base, count);
    const id = count === 1 ? base : base + "-" + count;
    out.push('<a id="' + id + '" class="fn-anchor-alias" aria-hidden="true"></a>');
    out.push(line);
    injected += 1;
  }
  return { body: out.join("\n"), injected };
}

/** Rewrite root-absolute links/assets so they keep working under a non-root base. */
export function applyBaseToMarkdown(body, base = basePath()) {
  if (base === "/") return body;
  const prefix = base.replace(/\/$/, "");
  const lines = body.split("\n");
  let fence = null;
  const out = lines.map((line) => {
    const fenceMatch = /^\s*(```+|~~~+)/.exec(line);
    if (fenceMatch) {
      if (fence === null) fence = fenceMatch[1][0];
      else if (fenceMatch[1][0] === fence) fence = null;
      return line;
    }
    if (fence !== null) return line;
    return line
      .replace(/(\]\()\/(?!\/)/g, "$1" + prefix + "/")
      .replace(/(\bsrc=")\/(?!\/)/g, "$1" + prefix + "/")
      .replace(/(\bhref=")\/(?!\/)/g, "$1" + prefix + "/")
      .replace(/(<a\s[^>]*?href=")\/(?!\/)/g, "$1" + prefix + "/");
  });
  return out.join("\n");
}

/** Rewrite root-absolute links in YAML frontmatter (hero actions, sidebar links, ...). */
export function applyBaseToFrontmatter(source, base = basePath()) {
  if (base === "/") return source;
  if (!source.startsWith("---\n")) return source;
  const end = source.indexOf("\n---", 4);
  if (end === -1) return source;
  const prefix = base.replace(/\/$/, "");
  const header = source
    .slice(4, end)
    .split("\n")
    .map((line) => line.replace(/^(\s+(?:link|url|href):\s*)(\/(?!\/))/, "$1" + prefix + "$2"))
    .join("\n");
  return "---\n" + header + source.slice(end);
}

export function shortCommit() {
  const fromCi = process.env.CI_COMMIT_SHORT_SHA;
  if (fromCi) return fromCi;
  try {
    return execFileSync("git", ["-C", repoRoot, "rev-parse", "--short", "HEAD"], { encoding: "utf8" }).trim();
  } catch {
    return "dev";
  }
}

export function ensureDir(dir) {
  fs.mkdirSync(dir, { recursive: true });
}
