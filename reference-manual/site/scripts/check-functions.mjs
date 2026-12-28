#!/usr/bin/env node
// Check the generated one-entry-per-function pages.
import fs from 'node:fs';
import path from 'node:path';
import { buildFunctions } from './build-functions.mjs';
import { renderPages } from './generate-functions-pages.mjs';
import { repoRoot } from './build-inventory.mjs';
import { functionSlug, injectFunctionAnchors } from './lib/content.mjs';


const failures = [];
const warnings = [];
const FENCE_SQL = '^```sql$';
const FENCE_TEXT = '^```text$';

function fail(message) { failures.push(message); }
function read(file) { return fs.readFileSync(file, 'utf8'); }
function relative(file) { return path.relative(repoRoot, file); }

function bodyLines(text) {
  if (!text.startsWith('---\n')) return text.split('\n');
  const end = text.indexOf('\n---', 4);
  return (end === -1 ? text : text.slice(end + 4)).split('\n');
}

function frontmatter(text) {
  if (!text.startsWith('---\n')) return '';
  const end = text.indexOf('\n---', 4);
  return end === -1 ? '' : text.slice(4, end);
}

function codeCell(value) {
  return String.fromCharCode(96) + String(value).replace(/\|/g, '\\|') + String.fromCharCode(96);
}

function inlineCode(value) {
  return String.fromCharCode(96) + String(value) + String.fromCharCode(96);
}

function stripInlineCode(line) {
  return line.replace(new RegExp(String.fromCharCode(96) + '[^' + String.fromCharCode(96) + ']*' + String.fromCharCode(96), 'g'), '');
}

function checkStructure(label, text, expectedSections) {
  const fm = frontmatter(text);
  if (fm === '') fail(label + ': missing frontmatter');
  if (/^reference:/m.test(fm)) fail(label + ': exposes a reference badge block');
  if (!/^title:\s*/m.test(fm)) fail(label + ': missing title');
  if (!/^description:\s*/m.test(fm)) fail(label + ': missing description');
  const body = bodyLines(text);
  for (const section of expectedSections) {
    if (!body.includes('## ' + section)) fail(label + ': missing section "' + section + '"');
  }
  if (text.includes('暂无说明') || text.includes('No description yet.')) {
    fail(label + ': still renders a missing-description placeholder');
  }
  for (let index = 0; index < body.length; index += 1) {
    const visible = stripInlineCode(body[index]);
    if (/duckdb|\bLance\b|origin:\s|support:\s|引擎|engine-internal/i.test(visible)) {
      fail(label + ': exposes internal wording at line ' + (index + 1) + ': ' + body[index].trim());
    }
  }
}

function sectionTitles(category, locale) {
  const groups = (category.subcategories || []).map((group) => ({ id: group.id, title: locale === 'zh' ? group.title_zh : group.title_en }));
  const byId = new Map(groups.map((group) => [group.id, group]));
  for (const entry of category.functions) {
    if (!byId.has(entry.subcategory.id)) {
      const created = { id: entry.subcategory.id, title: locale === 'zh' ? entry.subcategory.titleZh : entry.subcategory.titleEn };
      byId.set(entry.subcategory.id, created);
      groups.push(created);
    }
  }
  return groups.filter((group) => category.functions.some((entry) => entry.subcategory.id === group.id));
}

function sanitizedEnglishDescription(value) {
  const raw = String(value || '').replace(/\bDuckDB\b/gi, 'Hyleon');
  if (/\bLance\b/i.test(raw)) return '';
  return raw.replace(/\s+/g, ' ').replace(new RegExp(String.fromCharCode(96), 'g'), '').trim();
}

function expectedDescription(entry, locale) {
  if (locale === 'zh') return entry.descriptionZh || '暂无说明';
  if (entry.descriptionEn) return entry.descriptionEn;
  const snapshot = sanitizedEnglishDescription(entry.snapshotDescription);
  if (snapshot !== '') return snapshot;
  return 'No description yet.';
}

function checkCategory(build, category, locale, page) {
  const label = relative(page.file);
  checkStructure(label, page.text, locale === 'zh' ? ['说明', '相关'] : ['Notes', 'Related']);
  const body = bodyLines(page.text);
  const headings = body.filter((line) => line.startsWith('### '));
  if (headings.length !== category.functions.length) {
    fail(label + ': has ' + headings.length + ' function H3 headings, expected ' + category.functions.length);
  }
  const anchored = injectFunctionAnchors(page.text).body;
  for (const entry of category.functions) {
    const heading = '### ' + inlineCode(entry.name);
    const count = body.filter((line) => line.trim() === heading).length;
    if (count !== 1) fail(label + ': function ' + entry.name + ' has ' + count + ' H3 entries');
    const anchorId = 'fn-' + functionSlug(entry.name);
    const anchorCount = (anchored.match(new RegExp('id="' + anchorId + '"', 'g')) || []).length;
    if (anchorCount !== 1) fail(label + ': function ' + entry.name + ' has ' + anchorCount + ' rendered anchors, expected 1');
    for (const signature of entry.signatures) {
      if (!page.text.includes(inlineCode(signature.signature))) fail(label + ': ' + entry.name + ' is missing signature ' + signature.signature);
    }
    if (entry.descriptionZh === '') fail(label + ': ' + entry.name + ' has no Chinese description');
    if (entry.descriptionEn === '') fail(label + ': ' + entry.name + ' has no English description');
    if (!page.text.includes(expectedDescription(entry, locale))) fail(label + ': ' + entry.name + ' is missing its description');
  }
  const titles = sectionTitles(category, locale).map((group) => group.title);
  const h2 = body.filter((line) => line.startsWith('## ')).map((line) => line.slice(3).trim());
  for (const title of titles) if (!h2.includes(title)) fail(label + ': missing subcategory heading "' + title + '"');
  if (h2.includes('函数索引') || h2.includes('Function index')) fail(label + ': keeps an A-Z master index section');
  const measuredExamples = category.functions.filter((entry) => entry.example && entry.example.status === 'ok' && entry.example.example !== '');
  const capturedExamples = measuredExamples.filter((entry) => entry.example.deterministic === false);
  const pendingExamples = category.functions.filter((entry) => !measuredExamples.includes(entry));
  const sqlFences = (page.text.match(new RegExp(FENCE_SQL, 'gm')) || []).length;
  const textFences = (page.text.match(new RegExp(FENCE_TEXT, 'gm')) || []).length;
  if (sqlFences !== category.functions.length) fail(label + ': has ' + sqlFences + ' sql example fences, expected ' + category.functions.length);
  if (textFences !== measuredExamples.length) fail(label + ': has ' + textFences + ' output fences, expected ' + measuredExamples.length);
  for (const entry of measuredExamples) {
    const firstLine = entry.example.example.split('\n')[0].trim();
    if (firstLine !== '' && !page.text.includes(firstLine)) fail(label + ': ' + entry.name + ' is missing its example input');
    const outputLine = (entry.example.output || '').split('\n').find((line) => line.trim() !== '');
    if (outputLine && !page.text.includes(outputLine)) fail(label + ': ' + entry.name + ' is missing its example output');
  }
  if (pendingExamples.length > 0 && !page.text.includes(locale === 'zh' ? '**前置条件**' : '**Prerequisites**')) {
    fail(label + ': pending examples are missing prerequisites');
  }
  const needsInput = pendingExamples.filter((entry) => entry.example && entry.example.status === 'needs-input').length;
  const runtimeNotes = (page.text.match(new RegExp(locale === 'zh' ? '取决于运行环境。' : 'Depends on the runtime environment.', 'g')) || []).length;
  if (runtimeNotes !== pendingExamples.length - needsInput) fail(label + ': has ' + runtimeNotes + ' runtime-output notes, expected ' + (pendingExamples.length - needsInput));
  const capturedNotes = (page.text.match(new RegExp(locale === 'zh' ? '示例输出为捕获值' : 'captured value', 'g')) || []).length;
  if (capturedNotes !== capturedExamples.length) fail(label + ': has ' + capturedNotes + ' captured-output notes, expected ' + capturedExamples.length);
}

function checkOverview(build, locale, page) {
  const label = relative(page.file);
  checkStructure(label, page.text, locale === 'zh' ? ['分类导航', '函数索引', '自建函数', '说明', '相关'] : ['Category navigation', 'Function index', 'User-defined functions', 'Notes', 'Related']);
  const prefix = locale === 'en' ? '/en' : '';
  if (!page.text.includes(prefix + '/sql-language/functions-and-operators/function-index/')) fail(label + ': does not link the function index page');
  for (const category of build.categories) {
    if (!page.text.includes(prefix + '/sql-language/functions-and-operators/' + category.id + '/')) fail(label + ': does not link category ' + category.id);
  }
}

function checkFunctionIndex(build, locale, page) {
  const label = relative(page.file);
  checkStructure(label, page.text, []);
  const prefix = locale === 'en' ? '/en' : '';
  const h3 = bodyLines(page.text).filter((line) => line.startsWith('### '));
  if (h3.length !== 0) fail(label + ': must not contain per-function H3 entries, found ' + h3.length);
  for (const category of build.categories) {
    if (!page.text.includes(prefix + '/sql-language/functions-and-operators/' + category.id + '/')) fail(label + ': missing category link ' + category.id);
  }
}

function main() {
  let build;
  try { build = buildFunctions(); } catch (error) { console.error('check-functions: ' + error.message); return 1; }
  console.log('functions snapshot: ' + build.snapshot.status + '; names: ' + build.totals.names + '; signatures: ' + build.totals.signatures + '; examples ok: ' + build.totals.examplesOk + '; missing: ' + build.totals.examplesMissing + '; excluded: ' + build.totals.excluded);
  if (build.descriptions.missingZh > 0 || build.descriptions.missingEn > 0) {
    fail('description coverage incomplete: missing zh ' + build.descriptions.missingZh + ', missing en ' + build.descriptions.missingEn);
  }
  const pages = renderPages(build);
  for (const locale of ['zh', 'en']) {
    const dirSuffix = path.sep + locale + path.sep;
    for (const page of pages.filter((item) => item.file.includes(dirSuffix))) {
      const name = path.basename(page.file);
      if (name === 'index.mdx') checkOverview(build, locale, page);
      else if (name === 'function-index.mdx') checkFunctionIndex(build, locale, page);
      else {
        const category = build.categories.find((item) => item.id === name.replace(/\.mdx$/, ''));
        if (!category) fail(relative(page.file) + ': unknown category page');
        else checkCategory(build, category, locale, page);
      }
    }
  }
  for (const page of pages.filter((item) => !fs.existsSync(item.file) || read(item.file) !== item.text)) fail(relative(page.file) + ': differs from generator output');
  if (build.examples.available && build.totals.examplesMissing > 0) warnings.push(build.totals.examplesMissing + ' function names still have no measured example');
  if (!build.examples.available) warnings.push('function-examples.json is missing; pages show no measured examples');
  for (const warning of warnings) console.warn('WARN ' + warning);
  if (failures.length > 0) {
    console.error('function reference check failed (' + failures.length + '):');
    for (const failure of failures) console.error('  ' + failure);
    return 1;
  }
  console.log('function reference check ok (' + pages.length + ' pages)');
  return 0;
}

process.exit(main());
