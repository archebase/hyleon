#!/usr/bin/env node
// Build the committed DuckDB / Hyleon inventories from _meta YAML and the committed grammar.
//
// Deterministic, no network, no DuckDB checkout needed:
//   reference_manual/content/_meta/*.yaml            hand-maintained mapping + annotations
//   reference_manual/content/_generated/*/grammar/   committed EBNF (regenerated only when the DuckDB pin moves)
//   reference_manual/content/_generated/*/diagrams/  committed SVG
// Writes:
//   _generated/duckdb/inventory.json
//   _generated/duckdb/functions-snapshot.json
//   _generated/duckdb/settings-snapshot.json
//   _generated/hyleon/inventory.json
//
// Usage: node build-inventory.mjs [--check]
//   --check   do not write; exit 1 if the files on disk differ from the computed ones.

import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
export const repoRoot = path.resolve(scriptDir, '..', '..', '..');
export const refDir = path.join(repoRoot, 'reference_manual', 'content');
export const metaDir = path.join(refDir, '_meta');
export const generatedDir = path.join(refDir, '_generated');
export const duckGenerated = path.join(generatedDir, 'duckdb');
export const hyleonGenerated = path.join(generatedDir, 'hyleon');

const ORIGINS = ['hyleon', 'hyleon-override', 'duckdb', 'postgres-compat', 'unsupported'];
const SUPPORTS = ['full', 'partial', 'extension', 'unsupported'];
const CATEGORIES = ['ddl', 'dml', 'other'];

function parseScalar(raw) {
  const text = raw.trim();
  if (text === '') return '';
  if (text === 'true') return true;
  if (text === 'false') return false;
  if (text === 'null' || text === '~') return null;
  if (/^-?\d+$/.test(text)) return Number(text);
  if (text.startsWith("'")) {
    if (!text.endsWith("'") || text.length < 2) throw new Error('unterminated single-quoted scalar: ' + text);
    return text.slice(1, -1).replaceAll("''", "'");
  }
  if (text.startsWith('"')) {
    if (!text.endsWith('"') || text.length < 2) throw new Error('unterminated double-quoted scalar: ' + text);
    try {
      return JSON.parse(text);
    } catch {
      return text.slice(1, -1);
    }
  }
  if (text.startsWith('[')) {
    if (!text.endsWith(']')) throw new Error('unterminated inline array: ' + text);
    const inner = text.slice(1, -1).trim();
    if (inner === '') return [];
    return splitInline(inner).map((item) => parseScalar(item));
  }
  return text;
}

function splitInline(text) {
  const parts = [];
  let depth = 0;
  let current = '';
  let quote = '';
  for (const ch of text) {
    if (quote) {
      current += ch;
      if (ch === quote) quote = '';
      continue;
    }
    if (ch === "'" || ch === '"') {
      quote = ch;
      current += ch;
      continue;
    }
    if (ch === '[' || ch === '{') depth += 1;
    if (ch === ']' || ch === '}') depth -= 1;
    if (ch === ',' && depth === 0) {
      parts.push(current);
      current = '';
      continue;
    }
    current += ch;
  }
  if (current.trim() !== '') parts.push(current);
  return parts;
}

function splitKeyValue(text) {
  let quote = '';
  for (let i = 0; i < text.length; i += 1) {
    const ch = text[i];
    if (quote) {
      if (ch === quote) quote = '';
      continue;
    }
    if (ch === "'" || ch === '"') {
      quote = ch;
      continue;
    }
    if (ch === ':' && (i + 1 === text.length || text[i + 1] === ' ')) {
      return [text.slice(0, i).trim(), text.slice(i + 1).trim()];
    }
  }
  return null;
}

function isBlockScalar(value) {
  return value === '|' || value === '|-' || value === '|+' || value === '>' || value === '>-' || value === '>+';
}

function readBlockScalar(indicator, lines, parentIndent) {
  const folded = indicator.startsWith('>');
  const chomp = indicator.length > 1 ? indicator[1] : '';
  const content = lines.map((line) => line.raw);
  let base = Infinity;
  for (const line of content) {
    if (line.trim() === '') continue;
    base = Math.min(base, line.match(/^ */)[0].length);
  }
  if (!Number.isFinite(base)) base = parentIndent + 2;
  const stripped = content.map((line) => (line.trim() === '' ? '' : line.slice(base)));
  let text = stripped.join(folded ? ' ' : '\n');
  if (chomp !== '-' && stripped.length > 0) text += '\n';
  if (folded) text = text.replace(/\n/g, ' ');
  return text;
}

function parseBlock(lines) {
  if (lines.length === 0) return {};
  const first = lines[0];
  if (first.text.startsWith('- ') || first.text === '-') {
    const out = [];
    let index = 0;
    while (index < lines.length) {
      const line = lines[index];
      if (!(line.text.startsWith('- ') || line.text === '-')) {
        throw new Error('mixed list/map block at line ' + line.number + ': ' + line.text);
      }
      const rest = line.text.slice(1).trim();
      const nested = [];
      const pendingBlank = [];
      index += 1;
      while (index < lines.length && (lines[index].indent > line.indent || lines[index].blank)) {
        if (lines[index].blank) {
          pendingBlank.push(lines[index]);
        } else {
          nested.push(...pendingBlank, lines[index]);
          pendingBlank.length = 0;
        }
        index += 1;
      }
      if (rest === '') {
        out.push(parseBlock(nested));
      } else {
        const pair = splitKeyValue(rest);
        if (pair) {
          const [key, value] = pair;
          if (isBlockScalar(value)) {
            out.push({ [key]: readBlockScalar(value, nested, line.indent) });
          } else if (value === '') {
            out.push({ [key]: nested.length > 0 ? parseBlock(nested) : '' });
          } else if (nested.length > 0) {
            const extra = parseBlock(nested);
            if (!extra || Array.isArray(extra) || typeof extra !== 'object') {
              throw new Error('expected a map after "' + rest + '" at line ' + line.number);
            }
            out.push({ [key]: parseScalar(value), ...extra });
          } else {
            out.push({ [key]: parseScalar(value) });
          }
        } else {
          if (nested.length > 0) throw new Error('scalar list item has nested block at line ' + line.number);
          out.push(parseScalar(rest));
        }
      }
    }
    return out;
  }
  const out = {};
  let index = 0;
  while (index < lines.length) {
    const line = lines[index];
    const pair = splitKeyValue(line.text);
    if (!pair) throw new Error('expected key: value at line ' + line.number + ': ' + line.text);
    const [key, value] = pair;
    const nested = [];
    const pendingBlank = [];
    index += 1;
    while (index < lines.length && (lines[index].indent > line.indent || lines[index].blank)) {
      if (lines[index].blank) {
        pendingBlank.push(lines[index]);
      } else {
        nested.push(...pendingBlank, lines[index]);
        pendingBlank.length = 0;
      }
      index += 1;
    }
    if (isBlockScalar(value)) {
      out[key] = readBlockScalar(value, nested, line.indent);
    } else if (value === '') {
      out[key] = nested.length > 0 ? parseBlock(nested) : '';
    } else {
      if (nested.length > 0) throw new Error('unexpected nested block after scalar at line ' + line.number);
      out[key] = parseScalar(value);
    }
  }
  return out;
}

export function parseYaml(source) {
  const lines = [];
  source.split(/\r?\n/).forEach((raw, i) => {
    const number = i + 1;
    if (raw.trim().startsWith('#')) return;
    const indent = raw.match(/^ */)[0].length;
    if (raw.slice(0, indent).includes('\t')) throw new Error('tab indentation at line ' + number);
    lines.push({ indent, text: raw.slice(indent), raw, number, blank: raw.trim() === '' });
  });
  return parseBlock(stripBlankLines(lines));
}

// Blank lines are significant inside block scalars (a `|-` output keeps the empty line
// between two result sets). Outside block scalars they carry no structure, so collapse
// runs and drop leading/trailing blanks before parsing a block.
function stripBlankLines(lines) {
  const out = [];
  let run = [];
  for (const line of lines) {
    if (line.blank) {
      run.push(line);
      continue;
    }
    if (run.length > 0) {
      if (out.length > 0) out.push(run[0]);
      run = [];
    }
    out.push(line);
  }
  return out;
}

export function readYaml(file) {
  return parseYaml(fs.readFileSync(file, 'utf8'));
}

export function readMeta() {
  return {
    statements: readYaml(path.join(metaDir, 'duckdb-statements.yaml')),
    annotations: readYaml(path.join(metaDir, 'duckdb-annotations.yaml')),
    hyleon: readYaml(path.join(metaDir, 'hyleon-statements.yaml')),
    allowlist: readYaml(path.join(metaDir, 'coverage-allowlist.yaml')),
  };
}

function listFiles(dir, suffix) {
  if (!fs.existsSync(dir)) return [];
  return fs
    .readdirSync(dir)
    .filter((name) => name.endsWith(suffix))
    .sort();
}

export function readGrammar(dir, filename) {
  const file = path.join(dir, filename);
  if (!fs.existsSync(file)) throw new Error('missing grammar file: ' + file);
  const text = fs.readFileSync(file, 'utf8');
  const form = (text.match(/^\(\* form: (.*) \*\)$/m) || [])[1] || '';
  const page = (text.match(/^\(\* page: (.*) \*\)$/m) || [])[1] || '';
  const productions = text
    .split(/\r?\n/)
    .filter((line) => line.includes(' = ') && !line.startsWith('(*') && !line.startsWith(' '))
    .map((line) => line.slice(0, line.indexOf(' = ')).trim());
  return { file, text, form, page, productions };
}

function stable(value) {
  if (Array.isArray(value)) return value.map(stable);
  if (value && typeof value === 'object') {
    const out = {};
    for (const key of Object.keys(value).sort()) out[key] = stable(value[key]);
    return out;
  }
  return value;
}

export function jsonText(value) {
  return JSON.stringify(stable(value), null, 2) + '\n';
}

export function pageSegment(category) {
  return category === 'other' ? 'other-statements' : category;
}

function chapterFor(page) {
  const parts = page.split('/');
  if (parts.length !== 3 || parts[0] !== 'sql-language') {
    throw new Error('page path must be sql-language/<category>/<id>: ' + page);
  }
  return 'sql-language.' + parts[1];
}

function requireString(value, message) {
  if (typeof value !== 'string' || value.trim() === '') throw new Error(message);
  return value;
}

export function validateAnnotation(id, annotation) {
  const params = annotation.params;
  if (!Array.isArray(params) || params.length === 0) {
    throw new Error(id + ': annotation needs a non-empty params list');
  }
  for (const param of params) {
    requireString(param.name, id + ': param without name');
    requireString(param.grammar, id + ': param ' + param.name + ' without grammar');
    requireString(param.description_zh, id + ': param ' + param.name + ' without zh description');
    requireString(param.description_en, id + ': param ' + param.name + ' without en description');
  }
  const examples = annotation.examples;
  if (!Array.isArray(examples) || examples.length === 0) {
    throw new Error(id + ': annotation needs at least one example');
  }
  for (const example of examples) {
    requireString(example.title_zh, id + ': example without zh title');
    requireString(example.title_en, id + ': example without en title');
    requireString(example.sql, id + ': example without sql');
    requireString(example.note_zh, id + ': example without zh note');
    requireString(example.note_en, id + ': example without en note');
  }
  for (const key of ['limits_zh', 'limits_en']) {
    if (!Array.isArray(annotation[key]) || annotation[key].length === 0) {
      throw new Error(id + ': annotation needs a non-empty ' + key + ' list');
    }
  }
  if (!Array.isArray(annotation.related) || annotation.related.length === 0) {
    throw new Error(id + ': annotation needs a non-empty related list');
  }
}

function readVerification() {
  const file = path.join(generatedDir, 'verification.json');
  if (!fs.existsSync(file)) {
    return { available: false, summary: null, pages: {} };
  }
  const data = JSON.parse(fs.readFileSync(file, 'utf8'));
  const pages = {};
  const allowed = new Set(['pass', 'expected_error_pass', 'expected-fail-pass', 'expected_error', 'skip']);
  for (const page of data.pages || []) {
    const filePath = String(page.file || page.path || page.mdx || '').replaceAll('\\', '/');
    const marker = filePath.indexOf('/pages/');
    if (marker < 0) continue;
    const parts = filePath.slice(marker + 1).split('/');
    if (parts.length !== 5 || parts[0] !== 'pages') continue;
    const locale = parts[1];
    const id = parts[4].replace(/\.mdx$/, '');
    const blocks = page.blocks || [];
    const outcomes = blocks.map((block) => String(block.outcome || 'unknown'));
    const current = pages[id] || { status: 'pass', blocks: 0, outcomes: [], locales: { zh: 0, en: 0 }, skips: { zh: 0, en: 0 }, sqls: { zh: [], en: [] } };
    current.blocks += blocks.length;
    current.outcomes.push(...outcomes);
    current.locales[locale] = (current.locales[locale] || 0) + blocks.length;
    current.skips[locale] = (current.skips[locale] || 0) + outcomes.filter((outcome) => outcome === 'skip').length;
    current.sqls[locale] = (current.sqls[locale] || []).concat(blocks.map((block) => String(block.sql || '').trim()));
    if (outcomes.some((outcome) => !allowed.has(outcome))) current.status = 'fail';
    pages[id] = current;
  }
  return { available: true, summary: data.summary || null, pages };
}

export function buildInventory() {
  const meta = readMeta();
  const statementPages = meta.statements.statements || [];
  const topLevel = meta.statements.top_level || [];
  const annotations = meta.annotations.statements || {};
  const hyleonPages = meta.hyleon.pages || [];
  const allowlist = meta.allowlist.allowlist || [];
  const waivers = meta.allowlist.waivers || [];
  const pin = meta.statements.pin || '';
  if (!pin) throw new Error('duckdb-statements.yaml is missing pin');

  const statementIds = new Set(statementPages.map((page) => page.id));
  const hyleonIds = new Set(hyleonPages.map((page) => page.id));
  const verification = readVerification();

  const tierA = hyleonPages.map((page) => ({
    id: page.id,
    title: page.title,
    title_en: page.title_en || page.title,
    page: page.page,
    chapter: page.chapter,
    tier: 'A',
    origin: page.origin,
    support: page.support,
    grammar: page.grammar || '',
    diagram: page.diagram || '',
    diagram_light: page.diagram ? '/diagrams/' + page.diagram + '.svg' : '',
    diagram_dark: page.diagram ? '/diagrams/' + page.diagram + '-dark.svg' : '',
    old_path: page.old_path,
  }));

  const pageIndex = new Map();
  for (const item of tierA) pageIndex.set(item.id, item);
  for (const page of statementPages) {
    pageIndex.set(page.id, {
      id: page.id,
      title: page.title,
      page: page.page,
      tier: 'B',
    });
  }

  const resolveRelated = (id, related) =>
    related.map((target) => {
      const page = pageIndex.get(target);
      if (!page) throw new Error(id + ': related page ' + target + ' does not exist');
      if (target === id) throw new Error(id + ': related list contains the page itself');
      return { id: page.id, title: page.title, page: page.page, tier: page.tier };
    });

  const statements = statementPages.map((page) => {
    if (page.page !== 'sql-language/' + pageSegment(page.category) + '/' + page.id) {
      throw new Error(page.id + ': page path must be sql-language/' + pageSegment(page.category) + '/' + page.id);
    }
    const grammar = readGrammar(path.join(duckGenerated, 'grammar'), page.grammar);
    if (grammar.page !== page.page) throw new Error(page.grammar + ': page comment mismatch');
    const annotation = annotations[page.id];
    if (!annotation) throw new Error('missing annotation for statement ' + page.id);
    validateAnnotation(page.id, annotation);
    const verified = verification.pages[page.id];
    return {
      id: page.id,
      title: page.title,
      category: page.category,
      page: page.page,
      chapter: chapterFor(page.page),
      tier: 'B',
      origin: page.origin,
      support: page.support,
      grammar: page.grammar,
      diagram: page.diagram,
      diagram_light: '/diagrams/' + page.diagram + '.svg',
      diagram_dark: '/diagrams/' + page.diagram + '-dark.svg',
      root: grammar.productions[0] || '',
      form: grammar.form,
      description_zh: annotation.description_zh,
      description_en: annotation.description_en,
      note_zh: page.note_zh || annotation.note_zh || '',
      note_en: page.note_en || annotation.note_en || '',
      params: annotation.params.map((param) => ({
        name: param.name,
        grammar: param.grammar,
        description_zh: param.description_zh,
        description_en: param.description_en,
      })),
      examples: annotation.examples.map((example) => ({
        title_zh: example.title_zh,
        title_en: example.title_en,
        sql: example.sql,
        note_zh: example.note_zh,
        note_en: example.note_en,
      })),
      limits_zh: annotation.limits_zh,
      limits_en: annotation.limits_en,
      related: resolveRelated(page.id, annotation.related),
      verification: verified ? verified.status : verification.available ? 'missing' : 'not-run',
      verification_blocks: verified ? verified.blocks : 0,
      verification_locales: verified ? verified.locales : { zh: 0, en: 0 },
      skip_examples: annotation.examples.filter((example) =>
        /--\s*verify:\s*skip\b/i.test(example.sql)
      ).length,
      verification_skips: verified ? verified.skips : { zh: 0, en: 0 },
      verification_sqls: verified ? verified.sqls : { zh: [], en: [] },
      generated_page_zh: '_generated/pages/zh/' + page.page + '.mdx',
      generated_page_en: '_generated/pages/en/' + page.page + '.mdx',
    };
  });

  for (const entry of topLevel) {
    for (const pageId of entry.pages || []) {
      if (!statementIds.has(pageId) && !hyleonIds.has(pageId)) {
        throw new Error('top_level ' + entry.alternative + ' references unknown page ' + pageId);
      }
    }
  }

  const categories = {};
  for (const category of CATEGORIES) {
    categories[category] = {
      statements: statements.filter((item) => item.category === category).length,
      hand_written: tierA.filter((item) => item.chapter === 'sql-language.' + category).length,
    };
  }

  const grammarFiles = listFiles(path.join(duckGenerated, 'grammar'), '.ebnf').filter(
    (name) => name !== '_common.ebnf'
  );
  const diagramFiles = listFiles(path.join(duckGenerated, 'diagrams'), '.svg');
  const hyleonGrammarFiles = listFiles(path.join(hyleonGenerated, 'grammar'), '.ebnf');
  const hyleonDiagramFiles = listFiles(path.join(hyleonGenerated, 'diagrams'), '.svg');

  const duckInventory = {
    pin,
    source: meta.statements.source,
    generated_by: 'reference_manual/site/scripts/build-inventory.mjs',
    top_level: topLevel.map((entry) => ({
      alternative: entry.alternative,
      tier: entry.tier,
      category: entry.category,
      pages: entry.pages,
    })),
    statements,
    hand_written: tierA,
    categories,
    totals: {
      top_level_alternatives: topLevel.length,
      generated_statements: statements.length,
      hand_written_pages: tierA.length,
      grammar_files: grammarFiles.length,
      diagram_files: diagramFiles.length,
      params: statements.reduce((sum, item) => sum + item.params.length, 0),
      examples: statements.reduce((sum, item) => sum + item.examples.length, 0),
      verified_statements: statements.filter((item) => item.verification === 'pass').length,
    },
    verification: {
      available: verification.available,
      summary: verification.summary,
    },
    gaps: allowlist.map((item) => ({ id: item.id, scope: item.scope, phase: item.phase, reason: item.reason })),
    waivers,
  };

  const hyleonInventory = {
    pin,
    legacy_site: meta.hyleon.legacy_site,
    generated_by: 'reference_manual/site/scripts/build-inventory.mjs',
    pages: tierA,
    grammar: hyleonGrammarFiles,
    diagrams: hyleonDiagramFiles,
    totals: {
      pages: tierA.length,
      grammar_files: hyleonGrammarFiles.length,
      diagram_files: hyleonDiagramFiles.length,
    },
  };

  const functionsSnapshot = readOrPlaceholder(
    path.join(duckGenerated, 'functions-snapshot.json'),
    {
      status: 'gap',
      pin,
      generated_by: 'reference_manual/site/scripts/build-inventory.mjs',
      reason:
        'No function snapshot has been committed yet. The verification environment (task-16) exports duckdb_functions() and writes this file.',
      functions: [],
    }
  );
  const settingsSnapshot = readOrPlaceholder(
    path.join(duckGenerated, 'settings-snapshot.json'),
    {
      status: 'gap',
      pin,
      generated_by: 'reference_manual/site/scripts/build-inventory.mjs',
      reason:
        'No settings snapshot has been committed yet. The verification environment (task-16) exports duckdb_settings() and writes this file.',
      settings: [],
    }
  );
  duckInventory.snapshots = {
    functions: {
      status: functionsSnapshot.status || 'gap',
      count: Array.isArray(functionsSnapshot.functions) ? functionsSnapshot.functions.length : 0,
      owned_by: functionsSnapshot.owned_by || 'build-inventory.mjs',
    },
    settings: {
      status: settingsSnapshot.status || 'gap',
      count: Array.isArray(settingsSnapshot.settings) ? settingsSnapshot.settings.length : 0,
      owned_by: settingsSnapshot.owned_by || 'build-inventory.mjs',
    },
  };

  return { duckInventory, hyleonInventory, functionsSnapshot, settingsSnapshot, hyleonPages, statementPages };
}

function readOrPlaceholder(file, placeholder) {
  if (!fs.existsSync(file)) return placeholder;
  const data = JSON.parse(fs.readFileSync(file, 'utf8'));
  if (!data || data.status === 'gap') return placeholder;
  return { ...data, owned_by: 'verification environment (task-16)' };
}

function outputsFor(build) {
  const outputs = [
    [path.join(duckGenerated, 'inventory.json'), jsonText(build.duckInventory)],
    [path.join(hyleonGenerated, 'inventory.json'), jsonText(build.hyleonInventory)],
  ];
  if ((build.functionsSnapshot.status || 'gap') === 'gap') {
    outputs.push([path.join(duckGenerated, 'functions-snapshot.json'), jsonText(build.functionsSnapshot)]);
  }
  if ((build.settingsSnapshot.status || 'gap') === 'gap') {
    outputs.push([path.join(duckGenerated, 'settings-snapshot.json'), jsonText(build.settingsSnapshot)]);
  }
  return outputs;
}

export function applyOutputs(outputs, check) {
  if (check) {
    const drift = [];
    for (const [file, text] of outputs) {
      if (!fs.existsSync(file) || fs.readFileSync(file, 'utf8') !== text) drift.push(file);
    }
    if (drift.length > 0) {
      console.error('inventory drift:');
      for (const file of drift) console.error('  ' + path.relative(repoRoot, file));
      return 1;
    }
    console.log('inventory ok: ' + outputs.length + ' files match');
    return 0;
  }
  for (const [file, text] of outputs) {
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(file, text);
  }
  console.log('wrote ' + outputs.length + ' inventory files');
  return 0;
}

function main() {
  const check = process.argv.includes('--check');
  const code = applyOutputs(outputsFor(buildInventory()), check);
  process.exit(code);
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  main();
}

export { ORIGINS, SUPPORTS, CATEGORIES, chapterFor };
