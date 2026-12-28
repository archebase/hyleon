#!/usr/bin/env node
// Generate the appendix indexes from committed sources so they can be reproduced
// and drift-checked:
//   - statement-index.mdx: inventory.json plus curated descriptions for the
//     handwritten statement pages
//   - function-index.mdx:  the normalised function model from build-functions.mjs
//
// Reads:  reference-manual/content/_generated/duckdb/inventory.json
//         reference-manual/content/_generated/duckdb/functions-snapshot.json
//         reference-manual/content/_meta/functions.yaml
// Writes: reference-manual/content/{zh,en}/appendixes/{statement-index,function-index}.mdx
//
// Deterministic: no timestamps, fixed ordering, no network.
// Usage: node generate-appendix-indexes.mjs [--check]
//   --check compares generated text with the committed files and exits non-zero on drift.
import fs from 'node:fs';
import path from 'node:path';
import { duckGenerated, metaDir, refDir } from './build-inventory.mjs';
import { buildFunctions } from './build-functions.mjs';
import { parse as parseYaml } from 'yaml';

const CHECK = process.argv.includes('--check');
const LANGS = ['zh', 'en'];
const STATEMENT_ORDER = 5;
const FUNCTION_ORDER = 6;

// Product-doc wording that must never reach a customer-visible appendix page.
// These mirror reference-manual/site/scripts/check-product-docs.mjs so a generated
// page cannot reintroduce wording the lint rejects.
const PROSE_RULES = [
  { pattern: /\bDuckDB\b|\bduckdb\b|\bDataFusion\b|\bdatafusion\b/gi, label: 'engine name' },
  { pattern: /\bLance\b|\bParquet\b|\bArrow\b|\bDelta Lake\b|\bIceberg\b|\bORC\b/g, label: 'storage-format name' },
  { pattern: /\bregistry\b|\bpgwire\b|PG\s+wire|wire\s+protocol/gi, label: 'internal registry / wire wording' },
  { pattern: /底层引擎|执行引擎|查询引擎|存储引擎|列式|内部实现|内部表/g, label: 'internal implementation wording' },
  { pattern: /生成页|手写页|generated page|handwritten page|Phase\s*1|phase\s*1|duckdb-gen/g, label: 'documentation-pipeline wording' },
  { pattern: /待补|Gaps|待实测|示例待补|\bTODO\b|\bTBD\b/g, label: 'internal status marker' },
  { pattern: /--\s*verify\s*:|verify:\s*skip/gi, label: 'verification directive' },
  { pattern: /\bfixtures?\b|测试表|内部测试表/gi, label: 'fixture reference' },
];

// Statement groups and their page order come from _meta/statement-order.yaml,
// the same file the sidebar and page generator read. DDL and DML are fixed
// sections; the remaining groups are the purpose groups of other statements.
function readStatementOrder() {
  const file = path.join(metaDir, 'statement-order.yaml');
  if (!fs.existsSync(file)) fail('missing statement order: ' + file);
  const parsed = parseYaml(fs.readFileSync(file, 'utf8')) || {};
  const rank = new Map();
  const otherGroups = [];
  const otherPageGroup = new Map();
  const ddlGroups = [];
  for (const chapter of parsed.chapters || []) {
    let index = 0;
    for (const group of chapter.groups || []) {
      if (chapter.id === 'other') otherGroups.push({ key: group.id, zh: group.zh, en: group.en });
      if (chapter.id === 'ddl') ddlGroups.push({ zh: group.zh, en: group.en });
      for (const pageId of group.pages || []) {
        if (rank.has(pageId)) fail('statement-order.yaml lists ' + pageId + ' more than once');
        rank.set(pageId, index);
        if (chapter.id === 'other') otherPageGroup.set(pageId, group.id);
        index += 1;
      }
    }
  }
  return { rank, otherGroups, otherPageGroup, ddlGroups };
}

const STATEMENT_ORDER_META = readStatementOrder();

const STATEMENT_GROUPS = [
  { key: 'ddl', zh: '数据定义（DDL）', en: 'Data definition (DDL)' },
  { key: 'dml', zh: '数据操纵（DML）', en: 'Data manipulation (DML)' },
  { key: 'udf', zh: '函数', en: 'Functions' },
  ...STATEMENT_ORDER_META.otherGroups,
];

// Handwritten statement pages get product descriptions written here instead of
// reusing their SQL-page frontmatter, so the appendix stays stable and free of
// implementation wording.
const STATEMENT_DESCRIPTIONS = {
  explain: {
    zh: '显示语句的查询计划；可带 ANALYZE 与选项。',
    en: 'Show the query plan for a statement; optional ANALYZE and options.',
  },
  'describe-and-summarize': {
    zh: '查看表的列结构与类型，以及按列统计分布。',
    en: 'Show a table with its column names and types, plus per-column summary statistics.',
  },
  'create-database': {
    zh: '创建数据库并设置存储位置、只读属性与访问端点。',
    en: 'Create a database with its storage location, read-only flag and access endpoint.',
  },
  'drop-database': {
    zh: '逻辑删除数据库，数据保留，可用 RESTORE 恢复。',
    en: 'Logically drop a database; the data is kept and RESTORE can bring it back.',
  },
  restore: {
    zh: '恢复被 DROP 的数据库、schema 或表。',
    en: 'Restore a dropped database, schema or table.',
  },
  purge: {
    zh: '物理清理被 DROP 的对象，不可恢复。',
    en: 'Physically clean up dropped objects; the action cannot be undone.',
  },
  'alter-table': {
    zh: '交换表名、把表移到另一个 schema，或设置表位置。',
    en: 'Swap table names, move a table to another schema, or set a table location.',
  },
  'create-table-location': {
    zh: '在指定位置建表，或把已有数据集登记成表。',
    en: 'Create a table at a given location, or register an existing dataset as a table.',
  },
  'create-index': {
    zh: '在 catalog 表上创建或维护单列向量索引或标量索引。',
    en: 'Create or maintain a single-column vector or scalar index on a catalog table.',
  },
  'drop-index': {
    zh: '删除索引的元数据记录；索引文件由 VACUUM 回收。',
    en: "Remove the index's metadata record; VACUUM reclaims its files.",
  },
  'show-indexes': {
    zh: '列出表上的索引，默认只显示可用对象。',
    en: 'List the indexes on a table, showing only available objects by default.',
  },
  optimize: {
    zh: '压实数据集；索引整理由 CREATE INDEX 的维护模式完成。',
    en: 'Compact a dataset; index maintenance uses the CREATE INDEX modes.',
  },
  vacuum: {
    zh: '回收数据集中不再需要的旧版本文件。',
    en: 'Reclaim dataset version files that are no longer needed.',
  },
  'analyze-table': {
    zh: '为数据集的当前版本写一行统计摘要。',
    en: "Write a statistics summary row for the dataset's current version.",
  },
  copy: {
    zh: '在表、查询结果与 CSV、二进制文件之间导入导出数据。',
    en: 'Import and export data between tables, query results, and CSV or binary files.',
  },
  'copy-dataset': {
    zh: '用 COPY TO 把查询结果写成 Hyleon 数据集格式。',
    en: 'Write query results in Hyleon dataset format with COPY TO.',
  },
  attach: {
    zh: '把已有的数据集存储、对象存储前缀或远端命名空间挂载成 catalog。',
    en: 'Mount existing dataset storage, an object storage prefix, or a remote namespace as a catalog.',
  },
  'attach-dataset': {
    zh: '挂载数据集存储目录或远端命名空间，并给出完整选项。',
    en: 'Mount dataset storage directories or remote namespaces, with the full option list.',
  },
  'show-shortcuts': {
    zh: '列出数据库、schema、表、索引与重建语句。',
    en: 'List databases, schemas, tables, indexes and rebuild text.',
  },
  'create-function': {
    zh: '声明 C 函数库中的标量函数或表函数。',
    en: 'Declare a scalar or table function from a C library.',
  },
  'drop-function': {
    zh: '删除已声明的 C 函数，或删除同名 macro。',
    en: 'Drop a declared C function, or a macro with the same name.',
  },
};

function fail(message) {
  console.error('generate-appendix-indexes: ' + message);
  process.exit(1);
}

function normalize(text) {
  return String(text === null || text === undefined ? '' : text)
    .replace(/\s+/g, ' ')
    .trim();
}

function cell(text) {
  return normalize(text).replace(/\|/g, '\\|');
}

function compare(a, b) {
  const left = String(a).toLowerCase();
  const right = String(b).toLowerCase();
  if (left === right) return String(a) < String(b) ? -1 : 1;
  return left < right ? -1 : 1;
}

/** Drop inline code spans, then check the remaining prose against the product rules. */
function assertCleanProse(text, where) {
  const prose = text.replace(/\x60[^\x60]*\x60/g, ' ');
  for (const rule of PROSE_RULES) {
    rule.pattern.lastIndex = 0;
    const match = rule.pattern.exec(prose);
    if (match) fail(rule.label + ' in generated output (' + where + '): ' + match[0]);
  }
}

/** Vendor-word identifiers are allowed only as code spans and only in this list. */
function assertCleanIdentifiers(text, where) {
  const allowed = /FORMAT\s+lance|TYPE\s+LANCE|LANCE_READ_ONLY|lance_[a-z_]+|\.lance\b/i;
  const code = text.match(/\x60[^\x60]*\x60/g) || [];
  for (const span of code) {
    if (/\bLance\b|\bduckdb\b/i.test(span) && !allowed.test(span)) {
      fail('vendor word in code identifier (' + where + '): ' + span);
    }
  }
}

function frontmatter(title, description, order) {
  return ['---', 'title: ' + title, 'description: ' + description, 'sidebar:', '  order: ' + order, '---', ''];
}

function pageSkeleton(title, description, order, intro, where) {
  assertCleanProse(title + '\n' + description + '\n' + intro, where);
  return [...frontmatter(title, description, order), intro, ''];
}

// ---------------------------------------------------------------------------
// Statement index
// ---------------------------------------------------------------------------

function statementGroup(entry) {
  const chapter = entry.chapter || '';
  if (chapter.includes('functions-and-operators')) return 'udf';
  if (chapter === 'sql-language.ddl') return 'ddl';
  if (chapter === 'sql-language.dml') return 'dml';
  if (chapter === 'sql-language.other-statements') {
    const id = String(entry.page || '').split('/').pop();
    const group = STATEMENT_ORDER_META.otherPageGroup.get(id);
    if (!group) fail('statement-order.yaml has no group for other statement: ' + id);
    return group;
  }
  return entry.category || 'other';
}

function readStatementEntries() {
  const file = path.join(duckGenerated, 'inventory.json');
  if (!fs.existsSync(file)) fail('missing inventory: ' + file);
  const inventory = JSON.parse(fs.readFileSync(file, 'utf8'));
  const statements = Array.isArray(inventory.statements) ? inventory.statements : [];
  const handwritten = Array.isArray(inventory.hand_written) ? inventory.hand_written : [];
  if (statements.length + handwritten.length === 0) fail('inventory has no statement entries');

  const rows = { zh: {}, en: {} };
  for (const group of STATEMENT_GROUPS) {
    rows.zh[group.key] = [];
    rows.en[group.key] = [];
  }

  const addEntry = (entry) => {
    if (!entry || !entry.page || !entry.title) return;
    const group = statementGroup(entry);
    if (!rows.zh[group]) fail('unknown statement group ' + group + ' for ' + entry.id);
    const curated = STATEMENT_DESCRIPTIONS[entry.id];
    const pageId = String(entry.page || '').split('/').pop();
    for (const lang of LANGS) {
      const description = curated
        ? curated[lang]
        : normalize(lang === 'zh' ? entry.description_zh : entry.description_en);
      const route = (lang === 'en' ? '/en' : '') + '/' + entry.page + '/';
      const title = lang === 'en' ? normalize(entry.title_en || entry.title) : normalize(entry.title);
      rows[lang][group].push({ title, route, description, pageId });
    }
  };

  for (const entry of statements) addEntry(entry);
  for (const entry of handwritten) addEntry(entry);
  for (const lang of LANGS) {
    for (const group of STATEMENT_GROUPS) {
      if (group.key === 'udf') {
        rows[lang][group.key].sort((a, b) => compare(a.title, b.title));
        continue;
      }
      rows[lang][group.key].sort((a, b) => {
        const left = STATEMENT_ORDER_META.rank.has(a.pageId) ? STATEMENT_ORDER_META.rank.get(a.pageId) : Number.MAX_SAFE_INTEGER;
        const right = STATEMENT_ORDER_META.rank.has(b.pageId) ? STATEMENT_ORDER_META.rank.get(b.pageId) : Number.MAX_SAFE_INTEGER;
        return left !== right ? left - right : compare(a.title, b.title);
      });
    }
  }
  return rows;
}

function renderStatementIndex(lang, rows) {
  const zh = lang === 'zh';
  const where = lang + '/appendixes/statement-index.mdx';
  const lines = pageSkeleton(
    zh ? '语句索引' : 'Statement index',
    zh ? '手册收录的全部 SQL 语句，按用途分组，组内按手册顺序排列。' : 'Every SQL statement covered by the manual, grouped by purpose and ordered as in the manual.',
    STATEMENT_ORDER,
    zh
      ? '本页按用途列出手册收录的全部 SQL 语句，组内顺序与手册导航一致：DDL 按对象层次（' + STATEMENT_ORDER_META.ddlGroups.map((group) => group.zh).join(' → ') + '），DML 先读后写（SELECT → INSERT → UPDATE → DELETE → MERGE INTO → TRUNCATE），其他语句按用途分组。每条语句一页，页面内包含语法、参数、描述、示例与限制。'
      : 'This page lists every SQL statement the manual covers, grouped by purpose and ordered as in the manual navigation: DDL by object level (' + STATEMENT_ORDER_META.ddlGroups.map((group) => group.en.replace(/^./, (c) => c.toLowerCase())).join(', ') + '), DML read-first (SELECT, INSERT, UPDATE, DELETE, MERGE INTO, TRUNCATE), and other statements by purpose. Each statement has its own page with syntax, parameters, description, examples and limitations.',
    where,
  );
  for (const group of STATEMENT_GROUPS) {
    const items = rows[lang][group.key];
    if (items.length === 0) continue;
    lines.push('## ' + (zh ? group.zh : group.en), '');
    lines.push(zh ? '| 语句 | 说明 |' : '| Statement | Description |');
    lines.push('| --- | --- |');
    for (const item of items) {
      lines.push('| [' + item.title + '](' + item.route + ') | ' + (cell(item.description) || '—') + ' |');
    }
    lines.push('');
  }
  lines.push('## ' + (zh ? '说明' : 'Notes'), '');
  if (zh) {
    lines.push('- 组内顺序来自语句编排表，与侧栏分组一致；调整顺序时同时更新概览页的分组表。');
    lines.push('- 语句覆盖范围以本手册页面为准；未列出的语句不在当前版本承诺范围内。');
    lines.push('- 语句的完整入口与分组见 [SQL 语言](/sql-language/)。');
    lines.push('- 函数清单见[函数索引](/appendixes/function-index/)；关键字、错误码与配置项见附录其他页面。');
  } else {
    lines.push('- Within-group order follows the statement order table and matches the sidebar groups; update the overview group tables when the order changes.');
    lines.push('- Coverage is defined by the pages in this manual; statements that are not listed are outside the current commitment.');
    lines.push('- For the full entry point and grouping, see [SQL Language](/en/sql-language/).');
    lines.push('- For functions see the [function index](/en/appendixes/function-index/); keywords, error codes and configuration keys are on the other appendix pages.');
  }
  lines.push('');
  const text = lines.join('\n');
  assertCleanProse(text, where);
  assertCleanIdentifiers(text, where);
  return text;
}

// ---------------------------------------------------------------------------
// Function index
// ---------------------------------------------------------------------------

function functionRoute(lang, categoryId) {
  return (lang === 'en' ? '/en' : '') + '/sql-language/functions-and-operators/' + categoryId + '/';
}

function renderFunctionIndex(lang, model) {
  const zh = lang === 'zh';
  const where = lang + '/appendixes/function-index.mdx';
  const entries = model.categories.flatMap((category) => category.functions);
  const signatures = entries.reduce((sum, entry) => sum + (entry.signatures ? entry.signatures.length : 0), 0);
  const uniqueReturnTypes = (entry) => {
    const seen = new Set();
    for (const signature of entry.signatures || []) {
      if (signature.returnType) seen.add(signature.returnType);
    }
    return [...seen];
  };
  const lines = pageSkeleton(
    zh ? '函数索引' : 'Function index',
    zh
      ? '按分类列出的全部函数名、重载与返回类型。'
      : 'Every function name with its overloads and return types, grouped by category.',
    FUNCTION_ORDER,
    zh
      ? '本页列出全部 ' + entries.length + ' 个函数名（' + signatures + ' 条签名），按 ' + model.categories.length + ' 个分类组织。一个函数名占一条，重载合并展示；别名单独标注。'
      : 'This page lists all ' + entries.length + ' function names (' + signatures + ' signatures) across ' + model.categories.length + ' categories. Each function name gets one entry with its overloads merged, and aliases are marked.',
    where,
  );

  lines.push('## ' + (zh ? '分类导航' : 'Category navigation'), '');
  lines.push(zh ? '| 分类 | 内容 | 函数数 |' : '| Category | Content | Functions |');
  lines.push('| --- | --- | --- |');
  for (const category of model.categories) {
    const description = zh ? category.descriptionZh : category.descriptionEn;
    const label = zh ? category.titleZh : category.titleEn;
    lines.push('| [' + label + '](' + functionRoute(lang, category.id) + ') | ' + (cell(description) || '—') + ' | ' + category.functions.length + ' |');
  }
  lines.push('');

  for (const category of model.categories) {
    if (category.functions.length === 0) continue;
    const label = zh ? category.titleZh : category.titleEn;
    lines.push('## ' + label, '');
    lines.push(zh ? '本类共 ' + category.functions.length + ' 个函数名。' : 'This category has ' + category.functions.length + ' function names.', '');
    lines.push(zh ? '| 函数 | 签名 | 返回类型 | 说明 |' : '| Function | Signatures | Return type | Notes |');
    lines.push('| --- | --- | --- | --- |');
    for (const entry of category.functions) {
      const overloads = entry.signatures || [];
      const signatureText = overloads.length === 1
        ? overloads[0].signature
        : (zh ? overloads.length + ' 个重载' : overloads.length + ' overloads');
      const returnText = uniqueReturnTypes(entry).join(', ');
      const aliases = entry.aliases || [];
      const alias = aliases.length > 0 ? (zh ? '别名：' + aliases.join(', ') : 'Aliases: ' + aliases.join(', ')) : '';
      lines.push('| \x60' + cell(entry.name) + '\x60 | ' + (overloads.length === 1 ? '\x60' + cell(signatureText) + '\x60' : cell(signatureText)) + ' | \x60' + cell(returnText) + '\x60 | ' + (alias ? cell(alias) : '—') + ' |');
    }
    lines.push('');
  }

  lines.push('## ' + (zh ? '相关' : 'Related'), '');
  if (zh) {
    lines.push('- [函数与运算符分类页](/sql-language/functions-and-operators/)');
    lines.push('- [向量检索](/sql-language/vector-search/)、[全文检索](/sql-language/full-text-search/)、[混合检索](/sql-language/hybrid-search/)');
    lines.push('- [CREATE FUNCTION](/sql-language/functions-and-operators/udf/create-function/)');
  } else {
    lines.push('- [Function category pages](/en/sql-language/functions-and-operators/)');
    lines.push('- [Vector search](/en/sql-language/vector-search/), [Full-text search](/en/sql-language/full-text-search/), [Hybrid search](/en/sql-language/hybrid-search/)');
    lines.push('- [CREATE FUNCTION](/en/sql-language/functions-and-operators/udf/create-function/)');
  }
  lines.push('');
  const text = lines.join('\n');
  assertCleanProse(text, where);
  assertCleanIdentifiers(text, where);
  return text;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

function main() {
  const model = buildFunctions();
  if (model.status !== 'ok' || model.categories.every((category) => category.functions.length === 0)) {
    fail('function snapshot is not usable (status=' + model.status + '); refusing to write an empty function index');
  }
  const statements = readStatementEntries();
  const outputs = [
    { file: path.join(refDir, 'zh', 'appendixes', 'statement-index.mdx'), text: renderStatementIndex('zh', statements) },
    { file: path.join(refDir, 'en', 'appendixes', 'statement-index.mdx'), text: renderStatementIndex('en', statements) },
    { file: path.join(refDir, 'zh', 'appendixes', 'function-index.mdx'), text: renderFunctionIndex('zh', model) },
    { file: path.join(refDir, 'en', 'appendixes', 'function-index.mdx'), text: renderFunctionIndex('en', model) },
  ];

  const drift = [];
  for (const output of outputs) {
    const current = fs.existsSync(output.file) ? fs.readFileSync(output.file, 'utf8') : null;
    if (current !== output.text) drift.push(path.relative(refDir, output.file));
  }

  if (CHECK) {
    if (drift.length > 0) {
      console.error('appendix index drift:');
      for (const file of drift) console.error('  ' + file);
      console.error('run node scripts/generate-appendix-indexes.mjs to refresh');
      process.exit(1);
    }
    console.log('appendix indexes ok: ' + outputs.length + ' files match');
    return;
  }

  for (const output of outputs) {
    fs.mkdirSync(path.dirname(output.file), { recursive: true });
    fs.writeFileSync(output.file, output.text);
  }
  const functionNames = model.categories.reduce((sum, category) => sum + category.functions.length, 0);
  const functionSignatures = model.categories.reduce(
    (sum, category) => sum + category.functions.reduce((inner, entry) => inner + (entry.signatures ? entry.signatures.length : 0), 0),
    0,
  );
  console.log('appendix indexes written: ' + outputs.length + ' files');
  console.log('  statement index: ' + [...new Set(Object.values(statements.zh).flat().map((row) => row.route))].length + ' entries per language');
  console.log('  function index: ' + functionNames + ' names / ' + functionSignatures + ' signatures across ' + model.categories.length + ' categories');
}

main();
