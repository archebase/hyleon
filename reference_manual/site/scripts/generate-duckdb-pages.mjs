#!/usr/bin/env node
// Generate the tier B DuckDB statement pages from the inventory + annotations.
//
// Reads:  reference_manual/content/_generated/duckdb/{inventory.json,grammar/*.ebnf,diagrams/*.svg}
//         reference_manual/content/_meta/duckdb-annotations.yaml (through build-inventory.mjs)
// Writes: reference_manual/content/_generated/pages/{zh,en}/<page>.mdx
// Tier A pages are hand-written by the content owners and are never generated here.
//
// Usage: node generate-duckdb-pages.mjs [--check]
//   --check   do not write; exit 1 if committed pages differ or stale pages exist.

import fs from 'node:fs';
import path from 'node:path';
import { buildInventory, generatedDir, repoRoot, duckGenerated, metaDir, readYaml } from './build-inventory.mjs';
import { parse as parseYaml } from 'yaml';

const ORDER_BASE = 100;
const FENCE = String.fromCharCode(96).repeat(3);

function cleanForm(form) {
  let text = form.trim();
  if (text.startsWith('( ') && text.endsWith(' )')) {
    let depth = 0;
    let balanced = true;
    for (let i = 0; i < text.length; i += 1) {
      if (text[i] === '(') depth += 1;
      if (text[i] === ')') depth -= 1;
      if (depth === 0 && i < text.length - 1) {
        balanced = false;
        break;
      }
    }
    if (balanced) text = text.slice(2, -2).trim();
  }
  return text;
}

function ebnfBlock(grammarFile) {
  const text = fs.readFileSync(grammarFile, 'utf8');
  return text
    .split(/\r?\n/)
    .filter((line) => line.trim() !== '' && !line.trim().startsWith('(*'))
    .join('\n');
}

function ebnfTokens(text) {
  const tokens = [];
  let i = 0;
  while (i < text.length) {
    const ch = text[i];
    if (ch === ' ') {
      i += 1;
      continue;
    }
    if (ch === '"' || ch === '?') {
      const end = ch;
      let j = i + 1;
      while (j < text.length && text[j] !== end) j += 1;
      tokens.push(text.slice(i, j + 1));
      i = j + 1;
      continue;
    }
    if ('()[]{}'.includes(ch) || ch === ';' || ch === '=') {
      tokens.push(ch);
      i += 1;
      continue;
    }
    let j = i;
    while (j < text.length && !' \t\r\n"?.()[]{};='.includes(text[j])) j += 1;
    if (j === i) j = i + 1;
    tokens.push(text.slice(i, j));
    i = j;
  }
  return tokens;
}

function isClosing(token) {
  return token === ')' || token === ']' || token === '}' || token === ';';
}

function spaced(prev, token) {
  if (prev === '') return token;
  if (isClosing(token) || token === ',') return prev + token;
  if (prev === '(' || prev === '[' || prev === '{') return prev + token;
  return prev + ' ' + token;
}

function wrapEbnf(text, width = 90) {
  const tokens = ebnfTokens(text);
  const lines = [];
  const indent = '    ';
  let line = '';
  let prev = '';
  let depth = 0;
  const flush = () => {
    if (line !== '') lines.push(line);
    line = '';
    prev = '';
  };
  for (const token of tokens) {
    if (token === '=') {
      line = line === '' ? token : line + ' ' + token;
      flush();
      continue;
    }
    const opens = token === '(' || token === '[' || token === '{';
    const closes = token === ')' || token === ']' || token === '}';
    const needsSpace = prev !== '' && token !== ',' && token !== ';' && !closes ? ' ' : closes ? ' ' : '';
    const start = line === '' ? (lines.length === 0 ? '' : indent) : line;
    const candidate = start + needsSpace + token;
    if (line !== '' && depth === 0 && candidate.length > width && token !== ',') {
      flush();
      line = indent + token;
    } else {
      line = candidate;
    }
    prev = token;
    if (opens) depth += 1;
    if (closes) depth = Math.max(0, depth - 1);
    if (token === ',' && depth === 0 && line.length > 60) flush();
  }
  flush();
  return lines.join('\n');
}

function relatedLinks(statement, locale) {
  const prefix = locale === 'en' ? '/en' : '';
  return statement.related
    .map((item) => '- [' + item.title + '](' + prefix + '/' + item.page + '/)')
    .join('\n');
}

function paramTable(params, zh) {
  const escapeCell = (text) =>
    String(text).replaceAll('|', '\\|').replaceAll('<', '&lt;').replaceAll('>', '&gt;');
  const rows = params.map(
    (param) =>
      '| \u0060' + escapeCell(param.name) + '\u0060 | ' +
      escapeCell(zh ? param.description_zh : param.description_en) + ' |'
  );
  return [
    '| ' + (zh ? '参数' : 'Parameter') + ' | ' + (zh ? '说明' : 'Notes') + ' |',
    '| --- | --- |',
    ...rows,
  ].join('\n');
}

let richAnnotations = null;

function richExamples() {
  if (richAnnotations === null) {
    const file = path.join(metaDir, 'duckdb-annotations.yaml');
    richAnnotations = readYaml(file).statements || {};
  }
  return richAnnotations;
}

function exampleSection(statement, zh) {
  const lines = [];
  const rich = (richExamples()[statement.id] || {}).examples || [];
  statement.examples.forEach((example, index) => {
    const detail = rich[index] || {};
    lines.push('### ' + (zh ? example.title_zh : example.title_en));
    lines.push('');
    lines.push(zh ? example.note_zh : example.note_en);
    lines.push('');
    if (detail.setup) {
      lines.push('#### ' + (zh ? '准备' : 'Prepare'));
      lines.push('');
      lines.push(FENCE + 'sql');
      lines.push(detail.setup);
      lines.push(FENCE);
      lines.push('');
    }
    lines.push('#### ' + (zh ? '执行' : 'Execute'));
    lines.push('');
    lines.push(FENCE + 'sql');
    lines.push(detail.action || example.sql);
    lines.push(FENCE);
    lines.push('');
    if (detail.output) {
      lines.push('#### ' + (zh ? '实际输出' : 'Actual output'));
      lines.push('');
      lines.push(FENCE + 'text');
      lines.push(detail.output);
      lines.push(FENCE);
      lines.push('');
    }
    if (detail.verify) {
      lines.push('#### ' + (zh ? '验证' : 'Verification'));
      lines.push('');
      lines.push(FENCE + 'sql');
      lines.push(detail.verify);
      lines.push(FENCE);
      lines.push('');
      if (detail.verify_output) {
        lines.push(FENCE + 'text');
        lines.push(detail.verify_output);
        lines.push(FENCE);
        lines.push('');
      }
    }
  });
  return lines;
}

function pageText(statement, statements, locale) {
  const zh = locale === 'zh';
  const description = zh ? statement.description_zh : statement.description_en;
  const note = zh ? statement.note_zh : statement.note_en;
  const grammarFile = path.join(duckGenerated, 'grammar', statement.grammar);
  const heading = zh
    ? { syntax: '语法', params: '参数', description: '描述', examples: '常见场景', limits: '限制', related: '相关', summary: 'EBNF' }
    : { syntax: 'Syntax', params: 'Parameters', description: 'Description', examples: 'Common scenarios', limits: 'Limits', related: 'Related', summary: 'EBNF' };
  const alt = statement.title + ' syntax diagram';
  const lines = [
    '---',
    'title: ' + JSON.stringify(statement.title),
    'description: ' + JSON.stringify(description),
    'sidebar:',
    '  order: ' + statement.sidebarOrder,
    'reference:',
    '  chapter: ' + statement.chapter,
    '---',
    '',
    "import Diagram from '@components/Diagram.astro';",
    '',
    description,
    '',
    '<Diagram',
    '  src="' + statement.diagram_light + '"',
    '  darkSrc="' + statement.diagram_dark + '"',
    '  alt="' + alt + '"',
    '/>',
    '',
    '## ' + heading.syntax,
    '',
    FENCE + 'text',
    wrapEbnf(ebnfBlock(grammarFile)),
    FENCE,
    '',
    '## ' + heading.params,
    '',
    paramTable(statement.params, zh),
    '',
    '## ' + heading.description,
    '',
    description,
  ];
  if (note) lines.push('', note);
  lines.push('', '## ' + heading.examples, '');
  lines.push(...exampleSection(statement, zh));
  lines.push('## ' + heading.limits, '');
  lines.push((zh ? statement.limits_zh : statement.limits_en).map((item) => '- ' + item).join('\n'));
  lines.push('', '## ' + heading.related, '');
  lines.push(relatedLinks(statement, locale));
  lines.push('');
  return lines.join('\n');
}


/**
 * Page order comes from _meta/statement-order.yaml, shared with the sidebar and
 * the statement index. Page overview (index) is order 1; statements start at 10
 * and step by 10 in chapter order.
 */
function readStatementOrder() {
  const file = path.join(metaDir, 'statement-order.yaml');
  if (!fs.existsSync(file)) throw new Error('missing statement order: ' + file);
  const parsed = parseYaml(fs.readFileSync(file, 'utf8')) || {};
  const order = new Map();
  for (const chapter of parsed.chapters || []) {
    let index = 0;
    for (const group of chapter.groups || []) {
      for (const pageId of group.pages || []) {
        if (order.has(pageId)) throw new Error('statement-order.yaml lists ' + pageId + ' more than once');
        order.set(pageId, { order: 10 * (index + 1), chapter: chapter.id, group: group.id });
        index += 1;
      }
    }
  }
  return order;
}

function frontmatterOrder(text) {
  const header = /^---\n([\s\S]*?)\n---/.exec(text);
  if (!header) return null;
  const match = /^\s+order:\s*(\d+)\s*$/m.exec(header[1]);
  return match ? Number(match[1]) : null;
}

function validateStatementOrder(build, statements, order) {
  const generated = new Set(statements.map((statement) => statement.page.split('/').pop()));
  const handWritten = build.duckInventory.hand_written || [];
  const handIds = new Set(handWritten.map((entry) => entry.page.split('/').pop()));
  for (const id of order.keys()) {
    if (!generated.has(id) && !handIds.has(id)) throw new Error('statement-order.yaml references an unknown statement page: ' + id);
  }
  for (const statement of statements) {
    const id = statement.page.split('/').pop();
    if (!order.has(id)) throw new Error('statement-order.yaml is missing generated statement: ' + id);
  }
  for (const entry of handWritten) {
    if (!/^sql-language\/(ddl|dml|other-statements)\//.test(entry.page)) continue;
    const id = entry.page.split('/').pop();
    const expected = order.get(id);
    if (!expected) throw new Error('statement-order.yaml is missing hand-written statement: ' + id);
    for (const locale of ['zh', 'en']) {
      const file = path.join(repoRoot, 'reference_manual', 'content', locale, entry.page + '.mdx');
      if (!fs.existsSync(file)) continue;
      const actual = frontmatterOrder(fs.readFileSync(file, 'utf8'));
      if (actual !== expected.order) {
        throw new Error(
          'hand-written page ' + locale + '/' + entry.page + ' has sidebar.order ' + actual +
            ', expected ' + expected.order + ' from statement-order.yaml'
        );
      }
    }
  }
}

function generatedPages() {
  const build = buildInventory();
  const statements = build.duckInventory.statements;
  const order = readStatementOrder();
  validateStatementOrder(build, statements, order);
  const perCategory = {};
  const pages = [];
  for (const statement of statements) {
    perCategory[statement.category] = (perCategory[statement.category] || 0) + 1;
    const id = statement.page.split('/').pop();
    const entry = order.get(id);
    const sidebarOrder = entry ? entry.order : ORDER_BASE + perCategory[statement.category];
    for (const locale of ['zh', 'en']) {
      const file = path.join(generatedDir, 'pages', locale, statement.page + '.mdx');
      pages.push({ file, text: pageText({ ...statement, sidebarOrder }, statements, locale), statement, locale });
    }
  }
  return { pages, build };
}

function stalePages(computed) {
  const expected = new Set(computed.pages.map((page) => page.file));
  const stale = [];
  for (const locale of ['zh', 'en']) {
    const root = path.join(generatedDir, 'pages', locale);
    if (!fs.existsSync(root)) continue;
    const walk = (dir) => {
      for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
        const full = path.join(dir, entry.name);
        if (entry.isDirectory()) walk(full);
        else if (entry.name.endsWith('.mdx') && !expected.has(full)) stale.push(full);
      }
    };
    walk(root);
  }
  return stale;
}

function pruneEmptyDirs(dir) {
  if (!fs.existsSync(dir)) return;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    if (entry.isDirectory()) pruneEmptyDirs(path.join(dir, entry.name));
  }
  if (fs.readdirSync(dir).length === 0) fs.rmdirSync(dir);
}

function main() {
  const check = process.argv.includes('--check');
  const computed = generatedPages();
  const drift = [];
  for (const page of computed.pages) {
    const disk = fs.existsSync(page.file) ? fs.readFileSync(page.file, 'utf8') : null;
    if (disk !== page.text) drift.push(page.file);
  }
  const stale = stalePages(computed);
  if (check) {
    if (drift.length > 0 || stale.length > 0) {
      console.error('generated page drift:');
      for (const file of drift) console.error('  changed ' + path.relative(repoRoot, file));
      for (const file of stale) console.error('  stale   ' + path.relative(repoRoot, file));
      return 1;
    }
    console.log('generated pages ok: ' + computed.pages.length + ' files');
    return 0;
  }
  for (const page of computed.pages) {
    fs.mkdirSync(path.dirname(page.file), { recursive: true });
    fs.writeFileSync(page.file, page.text);
  }
  for (const file of stale) fs.rmSync(file);
  for (const locale of ['zh', 'en']) pruneEmptyDirs(path.join(generatedDir, 'pages', locale));
  console.log('wrote ' + computed.pages.length + ' generated pages (' + stale.length + ' stale removed)');
  return 0;
}

process.exit(main());
