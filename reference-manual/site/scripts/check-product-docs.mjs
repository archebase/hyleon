#!/usr/bin/env node
// Public-docs product lint for the reference manual.
//
// The manual ships to customers: it must describe Hyleon's behaviour, not the engine,
// storage format vendor, registry or documentation pipeline behind it. This checker
// scans the source pages (reference-manual/content/{zh,en} and the generated pages) and reports
// user-visible wording that breaks that rule.
//
// Usage:
//   node reference-manual/site/scripts/check-product-docs.mjs [--json] [--quiet] [--warn-only]
//
// Rules:
//   * engine names and Hyleon's internal storage-format name are forbidden in prose and
//     in code comments; standard formats (Parquet/CSV/JSON/ORC) are allowed. SQL
//     identifiers that the grammar itself requires (FORMAT lance, TYPE LANCE,
//     lance_vector_search, .lance paths) are allowed inside fenced code blocks.
//   * registry, wire-protocol and engine-internal phrases are forbidden in prose.
//   * documentation-pipeline vocabulary (generated/handwritten pages, Phase 1) is
//     forbidden in prose.
//   * source/support badge markup is forbidden.
//   * internal status markers (待补 / Gaps / 待实测 / TODO / TBD / 示例待补) are forbidden.
//   * verification directives (-- verify:) and fixture/测试表 references are forbidden
//     in the source, not just in the rendered page.
//
// Exit code 1 when findings exist (0 with --warn-only). --json prints machine-readable
// findings for dispatch scripts.

import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(scriptDir, '..', '..', '..');
const docsRoot = path.join(repoRoot, 'reference-manual', 'content');

const SOURCE_ROOTS = [
  path.join(docsRoot, 'zh'),
  path.join(docsRoot, 'en'),
  path.join(docsRoot, '_generated', 'pages', 'zh'),
  path.join(docsRoot, '_generated', 'pages', 'en'),
];

const args = new Set(process.argv.slice(2));
const asJson = args.has('--json');
const quiet = args.has('--quiet');
const warnOnly = args.has('--warn-only');

// Words and phrases that must not reach a customer-visible page.
const PROSE_RULES = [
  ['engine-name', /\bDuckDB\b|\bduckdb\b|\bDataFusion\b|\bdatafusion\b/g, 'engine names must not appear in prose'],
  // Product decision: Parquet/CSV/JSON/ORC are standard open formats and may be
  // documented; only Hyleon's internal storage-format name must stay out of prose.
  ['storage-format-name', /\bLance\b/g, 'internal storage-format names must not appear in prose (SQL identifiers belong in code blocks only)'],
  ['internal-registry', /\bregistry\b|\bpgwire\b|PG\s+wire|wire\s+protocol/gi, 'internal implementation terms such as registry or wire protocol must not appear in prose (metadata store is public terminology)'],
  ['internal-engine-phrase', /底层引擎|执行引擎|查询引擎|存储引擎|列式|内部实现|内部表/g, 'internal implementation wording must not appear in prose'],
  ['pipeline-vocabulary', /生成页|手写页|generated page|handwritten page|Phase\s*1|phase\s*1|duckdb-gen/g, 'documentation-pipeline vocabulary must not appear in prose'],
  ['source-badge', /origin-badge|reference-badge|support-badge|OriginBadge|SupportBadge|reference-badges/g, 'source and support badges must not appear in prose'],
  ['status-marker', /待补|Gaps|待实测|示例待补|\bTODO\b|\bTBD\b/g, 'internal status markers must not remain in product documentation'],
  ['verification-directive', /--\s*verify\s*:|verify:\s*skip/gi, 'verification directives must be removed from source files'],
  ['fixture-reference', /\bfixtures?\b|测试表|内部测试表/gi, 'examples must not depend on fixtures or test tables'],
];

// Rules that also apply inside fenced code blocks (the code is rendered to readers).
const CODE_RULES = [
  ['engine-name', PROSE_RULES[0][1], 'engine names must not appear in code blocks'],
  ['verification-directive', PROSE_RULES[7][1], 'verification directives must be removed from source files'],
  ['fixture-reference', PROSE_RULES[8][1], 'examples must not depend on fixtures or test tables'],
  ['status-marker', PROSE_RULES[6][1], 'internal status markers must not remain in product documentation'],
];

// SQL identifiers that the grammar requires and that are therefore allowed inside code
// blocks even though they contain a vendor word.
const CODE_VENDOR_EXCEPTION = /(FORMAT\s+lance|TYPE\s+LANCE|lance_[a-z_]+|\.lance\b|LANCE_READ_ONLY|lance_vector_search|lance_fts|lance_hybrid_search)/i;

function walk(dir, files = []) {
  if (!fs.existsSync(dir)) return files;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) walk(full, files);
    else if (entry.isFile() && (entry.name.endsWith('.mdx') || entry.name.endsWith('.md'))) files.push(full);
  }
  return files;
}

function relative(file) {
  return path.relative(repoRoot, file).replace(/\\/g, '/');
}

function scanLine(line, rules) {
  const hits = [];
  for (const [rule, pattern, message] of rules) {
    pattern.lastIndex = 0;
    let match;
    while ((match = pattern.exec(line)) !== null) {
      hits.push({ rule, message, match: match[0] });
      if (match[0].length === 0) break;
    }
  }
  return hits;
}

function scanFile(file) {
  const source = fs.readFileSync(file, 'utf8');
  const lines = source.split('\n');
  const findings = [];
  let fence = null;
  let inFrontmatter = source.startsWith('---\n');
  let frontmatterEnded = false;

  for (let index = 0; index < lines.length; index++) {
    const line = lines[index];
    const lineNumber = index + 1;

    if (inFrontmatter) {
      if (index > 0 && line === '---') {
        inFrontmatter = false;
        frontmatterEnded = true;
        continue;
      }
      // title and description are rendered; internal reference metadata is not.
      if (/^(title|description):/.test(line)) {
        for (const hit of scanLine(line, PROSE_RULES)) {
          findings.push({ file: relative(file), line: lineNumber, rule: hit.rule, message: hit.message, text: line.trim().slice(0, 160) });
        }
      }
      continue;
    }

    const fenceMatch = /^\s*(```+|~~~+)/.exec(line);
    if (fenceMatch) {
      if (fence === null) fence = fenceMatch[1][0];
      else if (fenceMatch[1][0] === fence) fence = null;
      continue;
    }

    if (fence !== null) {
      const isComment = /^\s*(--|#|\/\/)/.test(line);
      for (const hit of scanLine(line, CODE_RULES)) {
        if (hit.rule === 'engine-name' && CODE_VENDOR_EXCEPTION.test(line)) continue;
        findings.push({ file: relative(file), line: lineNumber, rule: hit.rule + '-in-code', message: hit.message, text: line.trim().slice(0, 160) });
      }
      if (isComment) {
        for (const hit of scanLine(line, PROSE_RULES)) {
          if (hit.rule === 'engine-name' && CODE_VENDOR_EXCEPTION.test(line)) continue;
          if (hit.rule === 'verification-directive' || hit.rule === 'fixture-reference') continue; // already reported above
          findings.push({ file: relative(file), line: lineNumber, rule: hit.rule + '-in-code-comment', message: hit.message, text: line.trim().slice(0, 160) });
        }
      }
      continue;
    }

    for (const hit of scanLine(line, PROSE_RULES)) {
      findings.push({ file: relative(file), line: lineNumber, rule: hit.rule, message: hit.message, text: line.trim().slice(0, 160) });
    }
  }
  return findings;
}

const files = SOURCE_ROOTS.flatMap((root) => walk(root));
if (files.length === 0) {
  console.error('check-product-docs: no source pages under ' + path.relative(repoRoot, docsRoot));
  process.exit(2);
}

const findings = [];
for (const file of files) findings.push(...scanFile(file));

const byRule = new Map();
const byFile = new Map();
for (const finding of findings) {
  byRule.set(finding.rule, (byRule.get(finding.rule) || 0) + 1);
  byFile.set(finding.file, (byFile.get(finding.file) || 0) + 1);
}

if (asJson) {
  console.log(JSON.stringify({ files: files.length, findings }, null, 2));
} else {
  if (!quiet) {
    for (const finding of findings) {
      console.log(finding.file + ':' + finding.line + ' [' + finding.rule + '] ' + finding.message + ' :: ' + finding.text);
    }
  }
  console.log('check-product-docs: ' + files.length + ' pages, ' + findings.length + ' finding(s), ' + byFile.size + ' page(s) affected');
  if (!quiet) {
    for (const [rule, count] of [...byRule.entries()].sort((a, b) => b[1] - a[1])) console.log('  ' + count + '  ' + rule);
  }
}

if (findings.length > 0 && !warnOnly) process.exit(1);
