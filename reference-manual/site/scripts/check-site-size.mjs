#!/usr/bin/env node
// Published-artifact size guard for the reference site.
//
// The Pages publish guard rejects an artifact above 100 MiB (104,857,600 bytes). When that
// happens the `pages` job still reports success and only the platform's hidden deploy job
// fails, leaving the site on the previous version. This check runs after `astro build`
// (through the `postbuild` script) and fails early with an explicit message when the built
// site crosses the budget.
//
// Usage:
//   node scripts/check-site-size.mjs [--dir dist] [--limit-mb 100] [--warn-only] [--json]
//
// Environment:
//   REFERENCE_SITE_SIZE_LIMIT_MB  override the limit in MiB (default 100)
//   REFERENCE_SITE_SIZE_WARN_MB   warn when remaining headroom drops below this (default 5)
//
// The limit is compared against the on-disk size of the built directory, which is what the
// `pages` job copies to `public/` and uploads as the pages artifact.

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(scriptDir, "..");
const MiB = 1024 * 1024;
const DEFAULT_LIMIT_MB = 100;
const DEFAULT_WARN_MB = 5;

function parseArgs(argv) {
  const options = {
    dir: "dist",
    limitMb: Number(process.env.REFERENCE_SITE_SIZE_LIMIT_MB) || DEFAULT_LIMIT_MB,
    warnMb: Number(process.env.REFERENCE_SITE_SIZE_WARN_MB) || DEFAULT_WARN_MB,
    warnOnly: false,
    json: false,
  };
  for (let i = 0; i < argv.length; i += 1) {
    const argument = argv[i];
    const next = () => {
      const value = argv[++i];
      if (value === undefined) throw new Error(argument + " needs a value");
      return value;
    };
    switch (argument) {
      case "--dir": options.dir = next(); break;
      case "--limit-mb": options.limitMb = Number(next()); break;
      case "--warn-mb": options.warnMb = Number(next()); break;
      case "--warn-only": options.warnOnly = true; break;
      case "--json": options.json = true; break;
      case "-h":
      case "--help":
        console.log(fs.readFileSync(fileURLToPath(import.meta.url), "utf8").split("\n").filter((line) => line.startsWith("//")).map((line) => line.slice(3)).join("\n"));
        process.exit(0);
        break;
      default:
        throw new Error("unknown argument: " + argument);
    }
  }
  if (!(options.limitMb > 0)) throw new Error("--limit-mb must be positive");
  if (!(options.warnMb >= 0)) throw new Error("--warn-mb must not be negative");
  return options;
}

function walk(dir, root, out = { total: 0, files: 0, html: 0, pagefind: 0, svg: 0, byExt: {} }) {
  for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      walk(full, root, out);
      continue;
    }
    const size = fs.statSync(full).size;
    out.total += size;
    out.files += 1;
    const relative = path.relative(root, full).split(path.sep).join("/");
    if (relative.endsWith(".html")) out.html += size;
    if (relative.startsWith("pagefind/")) out.pagefind += size;
    if (relative.endsWith(".svg")) out.svg += size;
    const ext = path.extname(entry.name).slice(1) || "(none)";
    out.byExt[ext] = (out.byExt[ext] || 0) + size;
  }
  return out;
}

function mb(bytes) {
  return (bytes / MiB).toFixed(2) + " MiB";
}

function main() {
  const options = parseArgs(process.argv.slice(2));
  const target = path.resolve(siteRoot, options.dir);
  if (!fs.existsSync(target)) {
    console.error("check-site-size: build output not found: " + target);
    process.exit(1);
  }
  const stats = walk(target, target);
  const limit = Math.round(options.limitMb * MiB);
  const headroom = limit - stats.total;
  const over = headroom < 0;
  const warn = !over && headroom < options.warnMb * MiB;

  if (options.json) {
    process.stdout.write(
      JSON.stringify(
        {
          dir: path.relative(siteRoot, target),
          total: stats.total,
          files: stats.files,
          html: stats.html,
          pagefind: stats.pagefind,
          svg: stats.svg,
          limit,
          headroom,
          over,
          warn,
        },
        null,
        2
      ) + "\n"
    );
  } else {
    const lines = [
      "check-site-size: " + path.relative(siteRoot, target) + " = " + mb(stats.total) + " (" + stats.files + " files)",
      "  html " + mb(stats.html) + ", pagefind " + mb(stats.pagefind) + ", svg " + mb(stats.svg),
      "  limit " + mb(limit) + " (" + options.limitMb + " MiB), headroom " + (headroom >= 0 ? mb(headroom) : "-" + mb(-headroom)),
    ];
    console.log(lines.join("\n"));
  }

  if (over) {
    console.error(
      "check-site-size: the published pages artifact is over the size limit (" +
        mb(stats.total) +
        " > " +
        mb(limit) +
        "); the published site would reject it and keep the previous version. " +
        "Reduce the repeated page frame (see reference-manual/site/README.md, sidebar and published artifact size) " +
        "before merging."
    );
    process.exit(options.warnOnly ? 0 : 1);
  }
  if (warn) {
    console.warn(
      "check-site-size: only " + mb(headroom) + " headroom left against " + mb(limit) +
        " (warning threshold " + options.warnMb + " MiB); CI builds can differ by 2-3 MB, so treat this as near the limit."
    );
  }
}

main();
