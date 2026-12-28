#!/usr/bin/env node
// Generate the function reference pages and the function index page.
//
// One H3 entry per function name, grouped by H2 subcategory. The site renderer
// injects #fn-<slug> alias anchors and the in-page function directory, so the
// generator never writes anchors.
//
// Reads:  reference-manual/content/_generated/duckdb/functions-snapshot.json (through build-functions.mjs)
//         reference-manual/content/_generated/duckdb/function-examples.json (through build-functions.mjs)
//         reference-manual/content/_meta/functions.yaml
// Writes: reference-manual/content/{zh,en}/sql-language/functions-and-operators/<category>.mdx
//         reference-manual/content/{zh,en}/sql-language/functions-and-operators/index.mdx
//         reference-manual/content/{zh,en}/sql-language/functions-and-operators/function-index.mdx
// The udf/ pages are hand-written and are never touched here.
//
// Usage: node generate-functions-pages.mjs [--check]

import fs from 'node:fs';
import path from 'node:path';
import { buildFunctions } from './build-functions.mjs';
import { refDir, repoRoot } from './build-inventory.mjs';

const FORBIDDEN = /\bDuckDB\b|\bLance\b|origin:\s|support:\s|引擎|engine-internal/i;
const STRING_BACKTICK_G = new RegExp(String.fromCharCode(96), 'g');

const STRINGS = {
  zh: {
    overviewLabel: '概览',
    functionIndexLabel: '函数索引',
    signature: '签名',
    aliases: '别名',
    limitations: '限制',
    example: '示例',
    output: '输出',
    noDescription: '暂无说明',
    noExample: '暂无实测示例。',
    prerequisite: '前置条件',
    runtimeOutput: '取决于运行环境。',
    capturedOutput: '示例输出为捕获值，每次执行可能不同。',
    categoryNav: '分类导航',
    functionIndex: '函数索引',
    functionIndexIntro: '按 {count} 个分类查看函数；每个分类页顶部提供按名称筛选与首字母跳转。',
    functionIndexLink: '完整函数索引',
    overviewIndexNotes: '按分类浏览，或打开函数索引从 {count} 个分类进入。',
    udf: '自建函数',
    notes: '说明',
    related: '相关',
    categoriesColumn: '分类',
    descriptionColumn: '说明',
    countColumn: '函数数',
    categoryPageIntro: '按函数名列出签名、说明与实测示例；同一函数的重载合并在一个条目里。',
    summaryTitle: '函数总表',
    summaryFunction: '函数',
    summaryDescription: '说明',
    pending: '函数清单尚未生成。',
    emptyCategory: '本分类暂未列出函数。',
    functionCount: (names, signatures) => '本页 ' + names + ' 个函数名，合计 ' + signatures + ' 条签名。',
    exampleMissing: '示例：暂无实测示例。',
    functionIndexPageIntro: '函数参考按 {count} 个分类组织，包含通用类型与 Hyleon 业务域。选择分类进入；分类页内可按名称筛选、按首字母跳转。',
  },
  en: {
    overviewLabel: 'Overview',
    functionIndexLabel: 'Function index',
    signature: 'Signatures',
    aliases: 'Also known as',
    limitations: 'Limitations',
    example: 'Example',
    output: 'Output',
    noDescription: 'No description yet.',
    noExample: 'No measured example yet.',
    prerequisite: 'Prerequisites',
    runtimeOutput: 'Depends on the runtime environment.',
    capturedOutput: 'The sample output is a captured value; later runs may differ.',
    categoryNav: 'Category navigation',
    functionIndex: 'Function index',
    functionIndexIntro: 'Browse the {count} categories; every category page has a name filter and first-letter jumps.',
    functionIndexLink: 'Full function index',
    overviewIndexNotes: 'Browse by category, or open the function index to start from one of the {count} categories.',
    udf: 'User-defined functions',
    notes: 'Notes',
    related: 'Related',
    categoriesColumn: 'Category',
    descriptionColumn: 'Description',
    countColumn: 'Functions',
    categoryPageIntro: 'Each function name lists its signatures, description and measured example; overloads are merged into one entry.',
    summaryTitle: 'Function summary',
    summaryFunction: 'Function',
    summaryDescription: 'Description',
    pending: 'The function listing has not been generated yet.',
    emptyCategory: 'No functions are listed in this category.',
    functionCount: (names, signatures) => 'This page lists ' + names + ' function names covering ' + signatures + ' signatures.',
    exampleMissing: 'Example: no measured example yet.',
    functionIndexPageIntro: 'The function reference is organised into {count} categories, covering general types and Hyleon business domains. Pick a category; each category page supports filtering by name and jumping by first letter.',
  },
};

function withCount(text, build) {
  return String(text).replace('{count}', String(build.categories.length));
}

function localePrefix(locale) {
  return locale === 'en' ? '/en' : '';
}

function cell(value) {
  return String(value)
    .replace(/\|/g, '\\|')
    .replace(/</g, '&lt;')
    .replace(/{/g, '&#123;')
    .replace(/}/g, '&#125;');
}

function codeCell(value) {
  return String.fromCharCode(96) + String(value).replace(/\|/g, '\\|') + String.fromCharCode(96);
}

function inlineCode(value) {
  return String.fromCharCode(96) + String(value) + String.fromCharCode(96);
}

function plain(value) {
  return String(value).replace(/\s+/g, ' ').replace(STRING_BACKTICK_G, '').trim();
}

function sanitizedEnglishDescription(value) {
  const raw = String(value || '').replace(/\bDuckDB\b/gi, 'Hyleon');
  if (/\bLance\b/i.test(raw)) return '';
  return plain(raw);
}

function fenceFor(text) {
  return text.includes(String.fromCharCode(96).repeat(3)) ? String.fromCharCode(96).repeat(4) : String.fromCharCode(96).repeat(3);
}

function descriptionOf(entry, locale, strings) {
  if (locale === 'zh') return entry.descriptionZh || strings.noDescription;
  return entry.descriptionEn || sanitizedEnglishDescription(entry.snapshotDescription) || strings.noDescription;
}

function subcategoryGroups(category, locale) {
  const known = (category.subcategories || []).map((group) => ({
    id: group.id,
    title: locale === 'zh' ? group.title_zh : group.title_en,
    functions: [],
  }));
  const byId = new Map(known.map((group) => [group.id, group]));
  for (const entry of category.functions) {
    const id = entry.subcategory.id;
    if (!byId.has(id)) {
      const fallback = { id, title: locale === 'zh' ? entry.subcategory.titleZh : entry.subcategory.titleEn, functions: [] };
      byId.set(id, fallback);
      known.push(fallback);
    }
    byId.get(id).functions.push(entry);
  }
  return known.filter((group) => group.functions.length > 0);
}

function signatureLines(entry, strings) {
  const lines = [];
  for (const signature of entry.signatures) {
    const returnType = signature.returnType === '' ? '—' : inlineCode(signature.returnType);
    lines.push('- ' + inlineCode(signature.signature) + ' → ' + returnType);
  }
  return lines;
}

function placeholder(type) {
  const upper = String(type || '').toUpperCase();
  if (/^(BIGINT|INTEGER|INT|SMALLINT|TINYINT|HUGEINT|UBIGINT|UINTEGER|USMALLINT|UTINYINT|UHUGEINT)$/.test(upper)) return '1';
  if (/^(DOUBLE|FLOAT|REAL|DECIMAL|NUMERIC)/.test(upper)) return '1.0';
  if (/^(VARCHAR|TEXT|STRING|CHAR|BPCHAR)/.test(upper)) return String.fromCharCode(39) + 'text' + String.fromCharCode(39);
  if (/^(BOOLEAN|BOOL)$/.test(upper)) return 'true';
  if (/^(BLOB|BINARY|BYTEA|VARBINARY)/.test(upper)) return String.fromCharCode(39) + '\\x00' + String.fromCharCode(39) + '::BLOB';
  if (/^(DATE)$/.test(upper)) return 'DATE ' + String.fromCharCode(39) + '2026-01-01' + String.fromCharCode(39);
  if (/^(TIMESTAMP|DATETIME)/.test(upper)) return 'TIMESTAMP ' + String.fromCharCode(39) + '2026-01-01 00:00:00' + String.fromCharCode(39);
  if (/^(TIME)$/.test(upper)) return 'TIME ' + String.fromCharCode(39) + '00:00:00' + String.fromCharCode(39);
  if (/^(INTERVAL)$/.test(upper)) return 'INTERVAL 1 DAY';
  if (/^(UUID)$/.test(upper)) return String.fromCharCode(39) + '00000000-0000-0000-0000-000000000000' + String.fromCharCode(39) + '::UUID';
  if (/^(JSON|JSONB|VARIANT)$/.test(upper)) return String.fromCharCode(39) + '{}' + String.fromCharCode(39);
  if (/\[\]$|\(LIST|ARRAY/.test(upper)) return '[1, 2]';
  if (/^MAP/.test(upper)) return 'MAP {1: 2}';
  if (/^STRUCT/.test(upper)) return '{a: 1}';
  return 'NULL';
}

function derivedInput(entry) {
  const signature = entry.signatures[0];
  const types = signature.parameterTypes || [];
  const args = types.map(placeholder).join(', ');
  const name = entry.name;
  const functionType = String(signature.functionType || '').toLowerCase();
  if (functionType === 'table' || functionType === 'table_macro') return 'SELECT * FROM ' + name + '(' + args + ');';
  if (functionType === 'window') return 'SELECT ' + name + '(' + args + ') OVER () AS result;';
  return 'SELECT ' + name + '(' + args + ') AS result;';
}

function prerequisiteOf(entry, locale) {
  const reason = String((entry.example && entry.example.error) || '');
  const isZh = locale === 'zh';
  if (reason.includes('副作用')) return isZh ? '需要在可写实例上执行，语句会改变运行环境。' : 'Runs against a writable instance and changes the runtime state.';
  if (reason.includes('外部数据源') || reason.includes('数据源') || reason.includes('外部文件') || reason.includes('extension')) return isZh ? '需要先准备外部数据源或扩展。' : 'Requires an external data source or extension to be prepared first.';
  if (reason.includes('聚合状态')) return isZh ? '需要聚合状态输入。' : 'Requires aggregate state input.';
  if (reason.includes('枚举')) return isZh ? '需要枚举类型参数。' : 'Requires an enum-typed argument.';
  if (reason.includes('JSON')) return isZh ? '需要合法 JSON 输入。' : 'Requires valid JSON input.';
  if (reason.includes('参数类型') || reason.includes('合法参数')) return isZh ? '需要按签名准备合法参数。' : 'Requires valid arguments that match the signature.';
  return isZh ? '需要按运行环境准备输入。' : 'Requires input prepared for the runtime environment.';
}

function isMeasured(entry) {
  return Boolean(entry.example) && entry.example.status === 'ok' && entry.example.example !== '';
}

function prerequisiteText(entry, locale) {
  const isZh = locale === 'zh';
  if (entry.example && entry.example.deterministic === false && !entry.example.prerequisite && !entry.example.error) {
    return isZh ? '每次执行结果可能不同。' : 'Output may differ between runs.';
  }
  const direct = String((entry.example && (entry.example.prerequisite || entry.example.error)) || '').replace(/^需要前置[：:]\s*/, '');
  if (isZh && direct !== '' && !/execution-failed|ERROR:|Binder Error|Catalog Error|Parser Error/.test(direct)) return direct;
  const reason = direct;
  if (reason.includes('外部数据源') || reason.includes('扩展') || reason.includes('模型服务') || reason.includes('external')) {
    return isZh ? '需要先准备外部数据源、扩展或模型服务。' : 'Requires an external data source, extension or model service.';
  }
  if (reason.includes('ai_model') || reason.includes('ai_provider')) {
    return isZh ? '需要先配置 ai_model 或 ai_provider secret。' : 'Requires ai_model or ai_provider secret configuration.';
  }
  if (reason.includes('图片')) return isZh ? '需要先配置模型服务并提供服务端可读的图片文件。' : 'Requires model service configuration and a server-readable image file.';
  if (reason.includes('数据集') || reason.includes('挂载')) return isZh ? '需要先注册或挂载数据集或扩展。' : 'Requires a registered or mounted dataset or extension.';
  if (reason.includes('video') || reason.includes('init.mp4') || reason.includes('h264')) return isZh ? '需要仓库自带的视频测试数据。' : 'Requires the video sample data shipped with the repository.';
  if (reason.includes('MCAP')) return isZh ? '需要提供服务端可读的 MCAP 文件路径。' : 'Requires a server-readable MCAP file path.';
  if (reason.includes('文件路径')) return isZh ? '需要提供服务端可读的输入文件路径。' : 'Requires a server-readable input file path.';
  if (reason.includes('副作用')) return isZh ? '该函数有副作用，只在明确授权的实例上执行。' : 'Has side effects; runs only on an explicitly authorized instance.';
  return prerequisiteOf(entry, locale);
}

function entryBlock(entry, locale, strings) {
  const lines = [];
  lines.push('### ' + inlineCode(entry.name));
  lines.push('');
  lines.push(descriptionOf(entry, locale, strings));
  lines.push('');
  lines.push('**' + strings.signature + '**');
  lines.push('');
  lines.push(...signatureLines(entry, strings));
  lines.push('');
  if (entry.aliases.length > 0) {
    lines.push('**' + strings.aliases + '**: ' + entry.aliases.map((alias) => inlineCode(alias)).join('、'));
    lines.push('');
  }
  const limitations = locale === 'zh' ? entry.limitationsZh : entry.limitationsEn;
  if (limitations !== '') {
    lines.push('**' + strings.limitations + '**: ' + limitations);
    lines.push('');
  }
  lines.push('**' + strings.example + '**');
  lines.push('');
  if (isMeasured(entry)) {
    const inputFence = fenceFor(entry.example.example);
    lines.push(inputFence + 'sql');
    lines.push(entry.example.example.replace(/\n$/, ''));
    lines.push(inputFence);
    lines.push('');
    lines.push('**' + strings.output + '**');
    lines.push('');
    const outputFence = fenceFor(entry.example.output || '');
    lines.push(outputFence + 'text');
    lines.push((entry.example.output || '').replace(/\n$/, ''));
    lines.push(outputFence);
    lines.push('');
    if (entry.example.deterministic === false) {
      lines.push(strings.capturedOutput);
      lines.push('');
    }
  } else {
    const input = entry.example && entry.example.example !== '' ? entry.example.example : derivedInput(entry);
    const inputFence = fenceFor(input);
    lines.push(inputFence + 'sql');
    lines.push(input.replace(/\n$/, ''));
    lines.push(inputFence);
    lines.push('');
    lines.push('**' + strings.prerequisite + '**');
    lines.push('');
    lines.push(prerequisiteText(entry, locale));
    lines.push('');
    if (!entry.example || entry.example.status !== 'needs-input') {
      lines.push('**' + strings.output + '**');
      lines.push('');
      lines.push(strings.runtimeOutput);
      lines.push('');
    }
  }
  return lines;
}

function summarySlug(name) {
  const lowered = String(name).replace(new RegExp(String.fromCharCode(96), 'g'), '').trim().toLowerCase();
  const dashed = lowered.replace(/[^a-z0-9_]+/g, '-').replace(/^-+|-+$/g, '').replace(/-+/g, '-');
  if (dashed) return dashed;
  return 'op-' + Array.from(lowered).map((char) => char.codePointAt(0).toString(16)).join('-');
}

function summaryTable(category, locale, strings) {
  const lines = [];
  lines.push('## ' + strings.summaryTitle);
  lines.push('');
  lines.push('| ' + strings.summaryFunction + ' | ' + strings.summaryDescription + ' |');
  lines.push('| --- | --- |');
  const entries = [...category.functions].sort((a, b) => a.name.localeCompare(b.name, 'en'));
  for (const entry of entries) {
    const description = descriptionOf(entry, locale, strings).replace(/\|/g, '\\|').replace(/\n+/g, ' ').trim();
    lines.push('| [' + codeCell(entry.name) + '](#fn-' + summarySlug(entry.name) + ') | ' + description + ' |');
  }
  lines.push('');
  return lines;
}

function categoryPage(build, category, locale) {
  const strings = STRINGS[locale];
  const title = locale === 'zh' ? category.titleZh : category.titleEn;
  const description = locale === 'zh' ? category.descriptionZh : category.descriptionEn;
  const notes = locale === 'zh' ? category.notesZh : category.notesEn;
  const groups = subcategoryGroups(category, locale);
  const lines = [];
  lines.push('---');
  lines.push('title: ' + JSON.stringify(title));
  lines.push('description: ' + JSON.stringify(description));
  lines.push('sidebar:');
  lines.push('  order: ' + category.order);
  lines.push('---');
  lines.push('');
  lines.push('{/* Generated by reference-manual/site/scripts/generate-functions-pages.mjs; do not edit. */}');
  lines.push('');
  lines.push(description);
  lines.push('');
  if (build.status === 'ok' && category.functions.length > 0) {
    const signatures = category.functions.reduce((sum, entry) => sum + entry.signatures.length, 0);
    lines.push(strings.categoryPageIntro);
    lines.push('');
    lines.push(strings.functionCount(category.functions.length, signatures));
    lines.push('');
    lines.push(...summaryTable(category, locale, strings));
    for (const group of groups) {
      lines.push('## ' + group.title);
      lines.push('');
      for (const entry of group.functions) lines.push(...entryBlock(entry, locale, strings));
    }
  } else if (build.status === 'ok') {
    lines.push(strings.emptyCategory);
    lines.push('');
  } else {
    lines.push(strings.pending);
    lines.push('');
  }
  lines.push('## ' + strings.notes);
  lines.push('');
  for (const note of notes) lines.push('- ' + note);
  lines.push('');
  lines.push('## ' + strings.related);
  lines.push('');
  lines.push('- [' + (locale === 'zh' ? '函数与运算符总览' : 'Functions and operators overview') + '](' + localePrefix(locale) + '/sql-language/functions-and-operators/)');
  lines.push('- [' + (locale === 'zh' ? '函数索引' : 'Function index') + '](' + localePrefix(locale) + '/sql-language/functions-and-operators/function-index/)');
  lines.push('- [' + (locale === 'zh' ? '数据类型' : 'Data types') + '](' + localePrefix(locale) + '/sql-language/data-types/)');
  if (category.id === 'aggregation' || category.id === 'window') {
    lines.push('- [' + (locale === 'zh' ? '聚合与窗口函数：原理、示例与选型' : 'Aggregate and window functions: how they work, examples and selection') + '](' + localePrefix(locale) + '/sql-language/guides/aggregation-and-window/)');
  }
  if (category.id === 'collection') {
    lines.push('- [' + (locale === 'zh' ? '向量检索' : 'Vector search') + '](' + localePrefix(locale) + '/sql-language/vector-search/)');
  }
  if (category.id === 'table-functions') {
    lines.push('- [' + (locale === 'zh' ? '全文检索' : 'Full-text search') + '](' + localePrefix(locale) + '/sql-language/full-text-search/)');
    lines.push('- [' + (locale === 'zh' ? '混合检索' : 'Hybrid search') + '](' + localePrefix(locale) + '/sql-language/hybrid-search/)');
  }
  lines.push('');
  const text = lines.join('\n');
  assertNoForbidden(text, locale + '/' + category.id);
  return text;
}

function overviewPage(build, locale) {
  const strings = STRINGS[locale];
  const prefix = localePrefix(locale);
  const index = build.index;
  const title = locale === 'zh' ? index.titleZh : index.titleEn;
  const description = locale === 'zh' ? index.descriptionZh : index.descriptionEn;
  const intro = locale === 'zh' ? index.introZh : index.introEn;
  const notes = locale === 'zh' ? index.notesZh : index.notesEn;
  const lines = [];
  lines.push('---');
  lines.push('title: ' + JSON.stringify(title));
  lines.push('description: ' + JSON.stringify(description));
  lines.push('sidebar:');
  lines.push('  label: ' + JSON.stringify(strings.overviewLabel));
  lines.push('  order: 1');
  lines.push('---');
  lines.push('');
  lines.push('{/* Generated by reference-manual/site/scripts/generate-functions-pages.mjs; do not edit. */}');
  lines.push('');
  lines.push(intro);
  lines.push('');
  lines.push('## ' + strings.categoryNav);
  lines.push('');
  lines.push('| ' + strings.categoriesColumn + ' | ' + strings.descriptionColumn + ' | ' + strings.countColumn + ' |');
  lines.push('| --- | --- | --- |');
  for (const category of build.categories) {
    const label = locale === 'zh' ? category.titleZh : category.titleEn;
    const categoryDescription = locale === 'zh' ? category.descriptionZh : category.descriptionEn;
    lines.push('| [' + label + '](' + prefix + '/sql-language/functions-and-operators/' + category.id + '/) | ' + categoryDescription + ' | ' + String(category.functions.length) + ' |');
  }
  lines.push('');
  lines.push('## ' + strings.functionIndex);
  lines.push('');
  lines.push(withCount(strings.overviewIndexNotes, build));
  lines.push('');
  lines.push('- [' + strings.functionIndexLink + '](' + prefix + '/sql-language/functions-and-operators/function-index/)');
  lines.push('');
  lines.push('## ' + strings.udf);
  lines.push('');
  lines.push('- [CREATE FUNCTION](' + prefix + '/sql-language/functions-and-operators/udf/create-function/)');
  lines.push('- [DROP FUNCTION](' + prefix + '/sql-language/functions-and-operators/udf/drop-function/)');
  lines.push('');
  lines.push('## ' + strings.notes);
  lines.push('');
  for (const note of notes) lines.push('- ' + note);
  lines.push('');
  lines.push('## ' + strings.related);
  lines.push('');
  lines.push('- [' + (locale === 'zh' ? '全文检索' : 'Full-text search') + '](' + prefix + '/sql-language/full-text-search/)');
  lines.push('- [' + (locale === 'zh' ? '向量检索' : 'Vector search') + '](' + prefix + '/sql-language/vector-search/)');
  lines.push('- [' + (locale === 'zh' ? '混合检索' : 'Hybrid search') + '](' + prefix + '/sql-language/hybrid-search/)');
  lines.push('');
  const text = lines.join('\n');
  assertNoForbidden(text, locale + '/index');
  return text;
}

function functionIndexPage(build, locale) {
  const strings = STRINGS[locale];
  const prefix = localePrefix(locale);
  const title = locale === 'zh' ? '函数索引' : 'Function Index';
  const categoryCount = build.categories.length;
  const description = locale === 'zh' ? '按 ' + categoryCount + ' 个分类进入函数参考。' : 'Browse the function reference by its ' + categoryCount + ' categories.';
  const lines = [];
  lines.push('---');
  lines.push('title: ' + JSON.stringify(title));
  lines.push('description: ' + JSON.stringify(description));
  lines.push('sidebar:');
  lines.push('  label: ' + JSON.stringify(strings.functionIndexLabel));
  lines.push('  order: 14');
  lines.push('---');
  lines.push('');
  lines.push('{/* Generated by reference-manual/site/scripts/generate-functions-pages.mjs; do not edit. */}');
  lines.push('');
  lines.push(withCount(strings.functionIndexPageIntro, build));
  lines.push('');
  lines.push('| ' + strings.categoriesColumn + ' | ' + strings.descriptionColumn + ' | ' + strings.countColumn + ' |');
  lines.push('| --- | --- | --- |');
  for (const category of build.categories) {
    const label = locale === 'zh' ? category.titleZh : category.titleEn;
    const categoryDescription = locale === 'zh' ? category.descriptionZh : category.descriptionEn;
    lines.push('| [' + label + '](' + prefix + '/sql-language/functions-and-operators/' + category.id + '/) | ' + categoryDescription + ' | ' + String(category.functions.length) + ' |');
  }
  lines.push('');
  const text = lines.join('\n');
  assertNoForbidden(text, locale + '/function-index');
  return text;
}

function stripInlineCode(line) {
  return line.replace(new RegExp(String.fromCharCode(96) + '[^' + String.fromCharCode(96) + ']*' + String.fromCharCode(96), 'g'), '');
}

function assertNoForbidden(text, label) {
  const lines = text.split('\n');
  for (let index = 0; index < lines.length; index += 1) {
    const visible = stripInlineCode(lines[index]);
    if (FORBIDDEN.test(visible)) {
      throw new Error('generated page ' + label + ' exposes internal wording at line ' + (index + 1) + ': ' + lines[index].trim());
    }
  }
}

export function renderPages(build) {
  const pages = [];
  for (const locale of ['zh', 'en']) {
    const dir = path.join(refDir, locale, 'sql-language', 'functions-and-operators');
    pages.push({ file: path.join(dir, 'index.mdx'), text: overviewPage(build, locale) });
    pages.push({ file: path.join(dir, 'function-index.mdx'), text: functionIndexPage(build, locale) });
    for (const category of build.categories) {
      pages.push({ file: path.join(dir, category.id + '.mdx'), text: categoryPage(build, category, locale) });
    }
  }
  return pages;
}

function main() {
  const check = process.argv.includes('--check');
  let build;
  try {
    build = buildFunctions();
  } catch (error) {
    console.error('generate-functions-pages: ' + error.message);
    return 1;
  }
  const pages = renderPages(build);
  if (check) {
    const drift = pages.filter((page) => !fs.existsSync(page.file) || fs.readFileSync(page.file, 'utf8') !== page.text);
    if (drift.length > 0) {
      console.error('function page drift:');
      for (const page of drift) console.error('  ' + path.relative(repoRoot, page.file));
      return 1;
    }
    console.log('function pages ok: ' + pages.length + ' files');
    return 0;
  }
  for (const page of pages) {
    fs.mkdirSync(path.dirname(page.file), { recursive: true });
    fs.writeFileSync(page.file, page.text);
  }
  console.log('wrote ' + pages.length + ' function pages (' + build.totals.names + ' names, ' + build.totals.signatures + ' signatures, examples ok ' + build.totals.examplesOk + ')');
  return 0;
}

if (process.argv[1] && path.resolve(process.argv[1]) === path.resolve(new URL(import.meta.url).pathname)) {
  process.exit(main());
}
