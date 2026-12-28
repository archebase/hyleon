#!/usr/bin/env node
// Build the function reference model from the committed functions snapshot and
// the hand-maintained metadata in reference_manual/content/_meta/functions.yaml.
//
// Reads:  reference_manual/content/_generated/duckdb/functions-snapshot.json
//         reference_manual/content/_meta/functions.yaml
// Writes: nothing. The model is returned to the page generator and the checker.
//         The snapshot stays the only source of signatures, return types and
//         descriptions; this script only normalises it and assigns categories.
//
// Usage: node build-functions.mjs
// Prints a summary per category; exits non-zero only when the metadata or the
// snapshot cannot be parsed.

import fs from 'node:fs';
import path from 'node:path';
import { readYaml, metaDir, refDir, duckGenerated } from './build-inventory.mjs';

const META_FILE = path.join(metaDir, 'functions.yaml');
const DEFAULT_SNAPSHOT = path.join(duckGenerated, 'functions-snapshot.json');
const DESCRIPTIONS_DIR = path.join(metaDir, 'descriptions');

function pick(object, keys) {
  if (!object || typeof object !== 'object') return undefined;
  const lower = new Map();
  for (const key of Object.keys(object)) lower.set(key.toLowerCase(), object[key]);
  for (const key of keys) {
    if (lower.has(key.toLowerCase())) return lower.get(key.toLowerCase());
  }
  return undefined;
}

function text(value) {
  if (value === null || value === undefined) return '';
  return String(value).replace(/\s+/g, ' ').trim();
}

function splitArray(inner) {
  // Handles the array serialisations the snapshot may carry: PostgreSQL {a,b},
  // engine-style [a, b] and elements quoted because they contain commas, for
  // example ['MAP(K, V)', K].
  const out = [];
  let current = '';
  let quote = '';
  for (let i = 0; i < inner.length; i += 1) {
    const ch = inner[i];
    if (quote !== '') {
      if (ch === quote) {
        if (inner[i + 1] === quote) {
          current += quote;
          i += 1;
        } else {
          quote = '';
        }
      } else {
        current += ch;
      }
      continue;
    }
    if (ch === '"' || ch === "'" || ch === String.fromCharCode(96)) {
      quote = ch;
      continue;
    }
    if (ch === ',') {
      out.push(current.trim());
      current = '';
      continue;
    }
    current += ch;
  }
  out.push(current.trim());
  return out;
}

function cleanArrayItem(value) {
  // Array serialisations quote elements that contain [] (generic list types),
  // for example [VARCHAR, 'VARCHAR[]']; the quotes are not part of the type.
  let item = text(value);
  if (item.length >= 2 && item.startsWith("'") && item.endsWith("'")) item = item.slice(1, -1);
  return item;
}

export function asStringArray(value) {
  if (value === null || value === undefined) return [];
  if (Array.isArray(value)) {
    return value.map((item) => cleanArrayItem(item)).filter((item) => item !== '');
  }
  const raw = text(value);
  if (raw === '' || raw === '{}' || raw === '[]') return [];
  if (raw.startsWith('{') && raw.endsWith('}')) {
    return splitArray(raw.slice(1, -1)).map((item) => cleanArrayItem(item)).filter((item) => item !== '');
  }
  if (raw.startsWith('[')) {
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) {
        return parsed.map((item) => cleanArrayItem(item)).filter((item) => item !== '');
      }
    } catch {
      // fall through to comma splitting
    }
  }
  if (raw.startsWith('[') && raw.endsWith(']')) {
    return splitArray(raw.slice(1, -1)).map((item) => cleanArrayItem(item)).filter((item) => item !== '');
  }
  return raw.split(',').map((item) => cleanArrayItem(item)).filter((item) => item !== '');
}

function normalizeEntry(raw) {
  const name = text(pick(raw, ['function_name', 'name']));
  if (name === '') return null;
  const rawParameterTypes = pick(raw, ['parameter_types', 'parameterTypes', 'parameters']);
  const parameterNames = asStringArray(pick(raw, ['parameters']));
  let parameterTypes;
  if (Array.isArray(rawParameterTypes)) {
    parameterTypes = rawParameterTypes.map((item, index) => {
      const value = text(item);
      if (value !== '') return value;
      return parameterNames[index] || '?';
    });
  } else {
    parameterTypes = asStringArray(rawParameterTypes);
  }
  const varargs = text(pick(raw, ['varargs']));
  const signatureParameters = parameterTypes.slice();
  if (varargs !== '') signatureParameters.push('VARIADIC ' + varargs);
  const functionType = (text(pick(raw, ['function_type', 'functionType', 'type'])) || 'scalar').toLowerCase();
  const schema = text(pick(raw, ['schema_name', 'schema']));
  const database = text(pick(raw, ['database_name', 'database']));
  const returnType = text(pick(raw, ['return_type', 'returnType']));
  const description = text(pick(raw, ['description'])) || text(pick(raw, ['comment']));
  const aliasOf = text(pick(raw, ['alias_of', 'aliasOf']));
  const categories = asStringArray(pick(raw, ['categories'])).map((item) => item.toLowerCase());
  const stability = text(pick(raw, ['stability']));
  const hasSideEffects = pick(raw, ['has_side_effects', 'hasSideEffects']);
  const functionOid = pick(raw, ['function_oid', 'functionOid']);
  const internal = pick(raw, ['internal']);
  const signature = name + '(' + signatureParameters.join(', ') + ')';
  const source = [database, schema].filter((part) => part !== '').join('.') || 'main';
  return {
    key: [source, name, functionType, signatureParameters.join(','), returnType].join('\u0000'),
    name,
    signature,
    signatureParameters,
    parameterTypes,
    returnType,
    functionType,
    database,
    schema,
    source,
    description,
    aliasOf,
    categories,
    stability,
    hasSideEffects: hasSideEffects === true || String(hasSideEffects).toLowerCase() === 'true',
    functionOid: functionOid === undefined ? '' : String(functionOid),
    internal: internal === true || String(internal).toLowerCase() === 'true',
  };
}

export function readSnapshot(meta) {
  const configured = process.env.REFERENCE_FUNCTIONS_SNAPSHOT;
  const file = configured ? path.resolve(configured) : path.resolve(refDir, meta.snapshot || path.relative(refDir, DEFAULT_SNAPSHOT));
  if (!fs.existsSync(file)) {
    return { status: 'missing', file, pin: meta.pin || '', functions: [], duplicates: 0, reason: 'snapshot file is missing' };
  }
  let raw;
  try {
    raw = JSON.parse(fs.readFileSync(file, 'utf8'));
  } catch (error) {
    throw new Error('cannot parse ' + file + ': ' + error.message);
  }
  const list = Array.isArray(raw)
    ? raw
    : Array.isArray(raw.functions)
      ? raw.functions
      : Array.isArray(raw.rows)
        ? raw.rows
        : [];
  const entries = [];
  const seen = new Set();
  const duplicateSamples = [];
  let duplicates = 0;
  for (const item of list) {
    const entry = normalizeEntry(item);
    if (!entry) continue;
    if (seen.has(entry.key)) {
      duplicates += 1;
      if (duplicateSamples.length < 5) duplicateSamples.push(entry.name + ' :: ' + entry.signature + ' :: ' + entry.functionType);
      continue;
    }
    seen.add(entry.key);
    entries.push(entry);
  }
  const status = text(raw && raw.status) || (entries.length > 0 ? 'ok' : 'empty');
  return {
    status,
    file,
    pin: text(raw && raw.pin) || meta.pin || '',
    reason: text(raw && raw.reason),
    generatedBy: text(raw && raw.generated_by) || '',
    functions: entries,
    duplicates,
    duplicateSamples,
  };
}

function matchRule(name, rule) {
  const lowered = name.toLowerCase();
  if (Array.isArray(rule.exact) && rule.exact.some((item) => String(item).toLowerCase() === lowered)) {
    return 'exact';
  }
  if (Array.isArray(rule.prefixes)) {
    for (const prefix of rule.prefixes) {
      if (prefix && lowered.startsWith(String(prefix).toLowerCase())) return 'prefix:' + prefix;
    }
  }
  if (Array.isArray(rule.patterns)) {
    for (const source of rule.patterns) {
      let regex;
      try {
        regex = new RegExp(source, 'i');
      } catch (error) {
        throw new Error('invalid function classification pattern ' + JSON.stringify(source) + ': ' + error.message);
      }
      if (regex.test(name)) return 'pattern:' + source;
    }
  }
  return '';
}

export function classify(entry, meta) {
  const overrides = meta.overrides || {};
  const override = overrides[entry.name] || overrides[entry.name.toLowerCase()];
  if (override && override.category) return { category: override.category, rule: 'override' };
  const lowered = entry.name.toLowerCase();
  for (const prefix of meta.internal_prefixes || []) {
    if (prefix && lowered.startsWith(String(prefix).toLowerCase())) {
      return { category: meta.default_category || 'other', rule: 'internal-prefix:' + prefix };
    }
  }
  const domainCategories = meta.domain_categories || [];
  for (const domain of domainCategories) {
    for (const source of domain.patterns || []) {
      let regex;
      try {
        regex = new RegExp(source, 'i');
      } catch (error) {
        throw new Error('invalid domain category pattern ' + JSON.stringify(source) + ': ' + error.message);
      }
      if (regex.test(entry.name)) return { category: domain.category, rule: 'domain:' + domain.category };
    }
  }
  const typeMap = meta.function_types || {};
  if (typeMap[entry.functionType]) return { category: typeMap[entry.functionType], rule: 'type:' + entry.functionType };
  const tagMap = meta.tag_categories || {};
  for (const tag of entry.categories) {
    if (tagMap[tag]) return { category: tagMap[tag], rule: 'tag:' + tag };
  }
  const rules = meta.rules || {};
  for (const category of meta.classify_order || []) {
    const rule = rules[category];
    if (!rule) continue;
    const hit = matchRule(entry.name, rule);
    if (hit) return { category, rule: category + ':' + hit };
  }
  return { category: meta.default_category || 'other', rule: 'default' };
}

export function nameExclusionReason(entry, meta) {
  const exclude = meta.exclude || {};
  const lowered = entry.name.toLowerCase();
  for (const prefix of exclude.prefixes || []) {
    if (prefix && lowered.startsWith(String(prefix).toLowerCase())) return 'prefix:' + prefix;
  }
  for (const exact of exclude.exact || []) {
    if (String(exact).toLowerCase() === lowered) return 'exact:' + exact;
  }
  for (const source of exclude.patterns || []) {
    let regex;
    try {
      regex = new RegExp(source, 'i');
    } catch (error) {
      throw new Error('invalid function exclusion pattern ' + JSON.stringify(source) + ': ' + error.message);
    }
    if (regex.test(entry.name)) return 'pattern:' + source;
  }
  return '';
}

export function typeExclusionReason(entry, meta) {
  const types = (meta.exclude || {}).function_types || [];
  const lowered = entry.functionType.toLowerCase();
  return types.some((type) => String(type).toLowerCase() === lowered) ? 'function_type:' + lowered : '';
}

export function exclusionReason(entry, meta) {
  return nameExclusionReason(entry, meta) || typeExclusionReason(entry, meta);
}

export function readFunctionsMeta() {
  if (!fs.existsSync(META_FILE)) throw new Error('missing functions metadata: ' + META_FILE);
  return readYaml(META_FILE);
}

function readFunctionExamples() {
  const file = path.join(duckGenerated, 'function-examples.json');
  if (!fs.existsSync(file)) {
    return { available: false, file, byName: new Map(), totals: null, generatedBy: '' };
  }
  let document;
  try {
    document = JSON.parse(fs.readFileSync(file, 'utf8'));
  } catch (error) {
    throw new Error('cannot parse ' + file + ': ' + error.message);
  }
  const functions = document.functions && typeof document.functions === 'object' ? document.functions : {};
  const byName = new Map();
  for (const [name, record] of Object.entries(functions)) {
    if (!record || typeof record !== 'object') continue;
    byName.set(name, {
      name,
      signatures: Array.isArray(record.signatures) ? record.signatures : [],
      example: typeof record.example === 'string' ? record.example : '',
      output: typeof record.output === 'string' ? record.output : '',
      format: typeof record.format === 'string' ? record.format : '',
      status: typeof record.status === 'string' ? record.status : 'no-example',
      error: typeof record.error === 'string' ? record.error : '',
      prerequisite: typeof record.prerequisite === 'string' ? record.prerequisite : '',
      deterministic: typeof record.deterministic === 'boolean' ? record.deterministic : null,
    });
  }
  return {
    available: true,
    file,
    byName,
    totals: document.totals || null,
    generatedBy: document.generated_by || '',
    source: document.source || '',
  };
}

function subcategoryOf(name, meta, categoryId) {
  const groups = (meta.subcategories || {})[categoryId] || [];
  for (const group of groups) {
    for (const source of group.patterns || []) {
      let regex;
      try {
        regex = new RegExp(source, 'i');
      } catch (error) {
        throw new Error('invalid subcategory pattern ' + JSON.stringify(source) + ': ' + error.message);
      }
      if (regex.test(name)) {
        return {
          id: group.id,
          titleZh: group.title_zh || group.id,
          titleEn: group.title_en || group.id,
        };
      }
    }
  }
  return { id: 'other', titleZh: '其他', titleEn: 'Other' };
}



function splitInlinePairs(raw) {
  const outer = raw.trim().replace(/^\{/, '').replace(/\}$/, '');
  const parts = [];
  let current = '';
  let quote = '';
  for (let index = 0; index < outer.length; index += 1) {
    const char = outer[index];
    if (quote !== '') {
      current += char;
      if (char === '\\') {
        current += outer[index + 1] || '';
        index += 1;
      } else if (char === quote) {
        quote = '';
      }
      continue;
    }
    if (char === '"' || char === "'") {
      quote = char;
      current += char;
      continue;
    }
    if (char === ',') {
      parts.push(current);
      current = '';
      continue;
    }
    current += char;
  }
  if (current.trim() !== '') parts.push(current);
  return parts;
}

function descriptionFields(value) {
  if (value && typeof value === 'object') return { zh: text(value.zh), en: text(value.en) };
  if (typeof value !== 'string') return { zh: '', en: '' };
  const trimmed = value.trim();
  if (!trimmed.startsWith('{') || !trimmed.endsWith('}')) return { zh: '', en: '' };
  const fields = { zh: '', en: '' };
  for (const part of splitInlinePairs(trimmed)) {
    const separator = part.indexOf(':');
    if (separator === -1) continue;
    const key = part.slice(0, separator).trim();
    let val = part.slice(separator + 1).trim();
    if ((val.startsWith('"') && val.endsWith('"')) || (val.startsWith("'") && val.endsWith("'"))) {
      val = val.slice(1, -1).replace(/\\"/g, '"').replace(/\\'/g, "'");
    }
    if (key === 'zh' || key === 'en') fields[key] = text(val);
  }
  return fields;
}

export function readDescriptionFragments() {
  const files = [];
  const entries = new Map();
  const conflicts = [];
  if (!fs.existsSync(DESCRIPTIONS_DIR)) return { files, entries, conflicts };
  const names = fs.readdirSync(DESCRIPTIONS_DIR).filter((name) => /\.ya?ml$/i.test(name)).sort();
  for (const name of names) {
    const file = path.join(DESCRIPTIONS_DIR, name);
    const parsed = readYaml(file);
    if (!parsed || typeof parsed !== 'object') continue;
    let count = 0;
    for (const [rawName, value] of Object.entries(parsed)) {
      let functionName = rawName.trim();
      if ((functionName.startsWith('"') && functionName.endsWith('"')) || (functionName.startsWith("'") && functionName.endsWith("'"))) {
        functionName = functionName.slice(1, -1).replace(/\\"/g, '"').replace(/\\'/g, "'");
      }
      const fields = descriptionFields(value);
      const zh = fields.zh;
      const en = fields.en;
      if (zh === '' && en === '') continue;
      const existing = entries.get(functionName);
      if (existing) {
        if (existing.zh !== '' && zh !== '' && existing.zh !== zh) conflicts.push({ name: functionName, field: 'zh', first: existing.file, second: name });
        if (existing.en !== '' && en !== '' && existing.en !== en) conflicts.push({ name: functionName, field: 'en', first: existing.file, second: name });
        if (existing.zh === '' && zh !== '') existing.zh = zh;
        if (existing.en === '' && en !== '') existing.en = en;
      } else {
        entries.set(functionName, { zh, en, file: name });
      }
      count += 1;
    }
    files.push({ name, entries: count });
  }
  return { files, entries, conflicts };
}

export function buildFunctions() {
  const meta = readFunctionsMeta();
  const snapshot = readSnapshot(meta);
  const examples = readFunctionExamples();
  const categories = (meta.categories || []).map((category) => ({
    id: category.id,
    order: category.order,
    titleZh: category.title_zh || category.id,
    titleEn: category.title_en || category.id,
    descriptionZh: category.description_zh || '',
    descriptionEn: category.description_en || '',
    notesZh: category.notes_zh || [],
    notesEn: category.notes_en || [],
    subcategories: (meta.subcategories || {})[category.id] || [],
    functions: [],
  }));
  const byId = new Map(categories.map((category) => [category.id, category]));
  if (byId.size !== categories.length) throw new Error('duplicate function category id in functions.yaml');
  const curatedDescriptions = meta.descriptions || {};
  const fragments = readDescriptionFragments();
  const mergedDescriptions = {};
  const descriptionNames = new Set([...Object.keys(curatedDescriptions), ...fragments.entries.keys()]);
  let fragmentFilled = 0;
  for (const name of descriptionNames) {
    const curated = curatedDescriptions[name] || {};
    const fragment = fragments.entries.get(name) || {};
    const zh = text(curated.zh) || text(fragment.zh);
    const en = text(curated.en) || text(fragment.en);
    if (zh === '' && en === '') continue;
    mergedDescriptions[name] = { zh, en };
    if ((!text(curated.zh) && text(fragment.zh)) || (!text(curated.en) && text(fragment.en))) fragmentFilled += 1;
  }
  const excludedByName = new Map();
  for (const entry of snapshot.functions) {
    const reason = nameExclusionReason(entry, meta) || typeExclusionReason(entry, meta);
    if (reason !== '' && !excludedByName.has(entry.name)) excludedByName.set(entry.name, reason);
  }
  const excluded = [];
  const excludedBy = {};
  const categoryCounts = new Map();
  const signaturesByName = new Map();
  const rulesByName = new Map();
  for (const entry of snapshot.functions) {
    const reason = excludedByName.get(entry.name) || '';
    if (reason !== '') {
      excluded.push({ name: entry.name, signature: entry.signature, functionType: entry.functionType, reason });
      excludedBy[reason] = (excludedBy[reason] || 0) + 1;
      continue;
    }
    const result = classify(entry, meta);
    const category = byId.get(result.category);
    if (!category) throw new Error(entry.name + ': classified into unknown category ' + result.category);
    if (!categoryCounts.has(entry.name)) categoryCounts.set(entry.name, new Map());
    const counts = categoryCounts.get(entry.name);
    counts.set(result.category, (counts.get(result.category) || 0) + 1);
    if (!signaturesByName.has(entry.name)) signaturesByName.set(entry.name, new Map());
    signaturesByName.get(entry.name).set(entry.signature + '\u0000' + entry.returnType, {
      signature: entry.signature,
      signatureParameters: entry.signatureParameters,
      parameterTypes: entry.parameterTypes,
      returnType: entry.returnType,
      functionType: entry.functionType,
      hasSideEffects: entry.hasSideEffects,
      stability: entry.stability,
      aliasOf: entry.aliasOf,
      description: entry.description,
    });
    if (!rulesByName.has(entry.name)) rulesByName.set(entry.name, result.rule);
  }
  let documentedNames = 0;
  let documentedSignatures = 0;
  let exampleOk = 0;
  let exampleMissing = 0;
  const names = [...categoryCounts.keys()].sort((a, b) => a.toLowerCase().localeCompare(b.toLowerCase()));
  for (const name of names) {
    const counts = categoryCounts.get(name);
    let chosen = '';
    let chosenCount = -1;
    for (const category of categories) {
      const value = counts.get(category.id) || 0;
      if (value > chosenCount) {
        chosen = category.id;
        chosenCount = value;
      }
    }
    const category = byId.get(chosen);
    const curated = mergedDescriptions[name] || {};
    const scenario = examples.byName.get(name) || null;
    let signatureList;
    if (scenario && Array.isArray(scenario.signatures) && scenario.signatures.length > 0) {
      const merged = new Map();
      for (const signature of scenario.signatures) {
        const parameters = Array.isArray(signature.parameters) ? signature.parameters.map((item) => text(item)) : [];
        const signatureParameters = parameters.slice();
        if (signature.varargs) signatureParameters.push('VARIADIC ' + signature.varargs);
        const signatureText = name + '(' + signatureParameters.join(', ') + ')';
        if (merged.has(signatureText)) continue;
        merged.set(signatureText, {
          signature: signatureText,
          signatureParameters,
          parameterTypes: parameters,
          returnType: text(signature.return_type),
          functionType: text(signature.function_type),
          hasSideEffects: false,
          stability: '',
          aliasOf: text(signature.alias_of),
          description: text(signature.description),
        });
      }
      signatureList = [...merged.values()];
    } else {
      signatureList = [...signaturesByName.get(name).values()];
    }
    signatureList.sort((a, b) => a.signature.localeCompare(b.signature));
    const aliases = [...new Set(signatureList.map((item) => item.aliasOf).filter((value) => value !== ''))].sort();
    let example = scenario;
    if (example && /duckdb|\bLance\b/i.test(String(example.example) + '\n' + String(example.output))) {
      example = { ...example, status: 'blocked', error: 'example contains a product-forbidden term' };
    }
    if (example && example.status === 'ok') exampleOk += 1;
    else exampleMissing += 1;
    category.functions.push({
      name,
      category: category.id,
      subcategory: subcategoryOf(name, meta, category.id),
      signatures: signatureList,
      functionTypes: [...new Set(signatureList.map((item) => item.functionType))].sort(),
      aliases,
      snapshotDescription: text((signatureList.find((item) => item.description !== '') || {}).description || ''),
      descriptionZh: text(curated.zh),
      descriptionEn: text(curated.en),
      example,
      limitationsZh: text((meta.limitations || {})[name] && (meta.limitations[name].zh || '')),
      limitationsEn: text((meta.limitations || {})[name] && (meta.limitations[name].en || '')),
      categoryRule: rulesByName.get(name) || '',
    });
    documentedNames += 1;
    documentedSignatures += signatureList.length;
  }
  for (const category of categories) {
    const order = new Map((category.subcategories || []).map((group, index) => [group.id, index]));
    category.functions.sort((a, b) => {
      const left = order.has(a.subcategory.id) ? order.get(a.subcategory.id) : 1000;
      const right = order.has(b.subcategory.id) ? order.get(b.subcategory.id) : 1000;
      if (left !== right) return left - right;
      return a.name.toLowerCase().localeCompare(b.name.toLowerCase());
    });
  }
  let documentedMissingZh = 0;
  let documentedMissingEn = 0;
  for (const category of categories) {
    for (const functionEntry of category.functions) {
      if (functionEntry.descriptionZh === '') documentedMissingZh += 1;
      if (functionEntry.descriptionEn === '') documentedMissingEn += 1;
    }
  }
  const ruleCounts = {};
  for (const category of categories) {
    for (const functionEntry of category.functions) {
      ruleCounts[functionEntry.categoryRule] = (ruleCounts[functionEntry.categoryRule] || 0) + 1;
    }
  }
  const pin = snapshot.pin || meta.pin || '';
  return {
    meta,
    pin,
    snapshot: {
      status: snapshot.status,
      file: snapshot.file,
      reason: snapshot.reason,
      generatedBy: snapshot.generatedBy,
      duplicates: snapshot.duplicates,
      duplicateSamples: snapshot.duplicateSamples || [],
    },
    examples: {
      available: examples.available,
      file: examples.file,
      generatedBy: examples.generatedBy,
      source: examples.source,
      ok: exampleOk,
      missing: exampleMissing,
      totals: examples.totals,
    },
    status: snapshot.status === 'ok' && snapshot.functions.length > 0 ? 'ok' : 'gap',
    categories,
    excluded,
    totals: {
      snapshotEntries: snapshot.functions.length,
      entries: documentedNames,
      signatures: documentedSignatures,
      excluded: excluded.length,
      excludedBy,
      names: documentedNames,
      examplesOk: exampleOk,
      examplesMissing: exampleMissing,
      duplicates: snapshot.duplicates,
      categories: categories.length,
      byCategory: Object.fromEntries(categories.map((category) => [category.id, category.functions.length])),
      byRule: ruleCounts,
    },
    descriptions: {
      fragmentFiles: fragments.files,
      fragmentEntries: fragments.entries.size,
      fragmentFilled,
      conflicts: fragments.conflicts,
      missingZh: documentedMissingZh,
      missingEn: documentedMissingEn,
    },
    index: {
      titleZh: meta.index.title_zh,
      titleEn: meta.index.title_en,
      descriptionZh: meta.index.description_zh,
      descriptionEn: meta.index.description_en,
      introZh: meta.index.intro_zh,
      introEn: meta.index.intro_en,
      notesZh: meta.index.notes_zh || [],
      notesEn: meta.index.notes_en || [],
    },
  };
}

function main() {
  const build = buildFunctions();
  console.log('functions snapshot: ' + build.snapshot.status + ' (' + build.snapshot.file + ')');
  if (build.snapshot.reason) console.log('reason: ' + build.snapshot.reason);
  console.log(
    'snapshot entries: ' + build.totals.snapshotEntries + ', documented names: ' + build.totals.names + ', signatures: ' + build.totals.signatures + ', excluded internal: ' + build.totals.excluded + ', examples ok: ' + build.totals.examplesOk + ', missing: ' + build.totals.examplesMissing
  );
  if (build.totals.excluded > 0) console.log('excluded by rule: ' + JSON.stringify(build.totals.excludedBy));
  if (build.snapshot.duplicateSamples && build.snapshot.duplicateSamples.length > 0) {
    console.log('duplicate samples: ' + build.snapshot.duplicateSamples.join(' | '));
  }
  for (const category of build.categories) {
    console.log('  ' + category.id.padEnd(16) + String(category.functions.length).padStart(5));
  }
  if (build.status === 'gap') {
    console.log('model status: gap (the category pages stay skeletons until the snapshot is populated)');
    return 0;
  }
  console.log('descriptions: fragments ' + build.descriptions.fragmentFiles.length + ' file(s), ' + build.descriptions.fragmentEntries + ' entries, filled ' + build.descriptions.fragmentFilled + ', missing zh ' + build.descriptions.missingZh + ', missing en ' + build.descriptions.missingEn);
  if (build.descriptions.conflicts.length > 0) console.log('description conflicts: ' + JSON.stringify(build.descriptions.conflicts.slice(0, 5)));
  console.log('model status: ok');
  return 0;
}

if (process.argv[1] && path.resolve(process.argv[1]) === path.resolve(new URL(import.meta.url).pathname)) {
  try {
    process.exit(main());
  } catch (error) {
    console.error('build-functions: ' + error.message);
    process.exit(1);
  }
}
