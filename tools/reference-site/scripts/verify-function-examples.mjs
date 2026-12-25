#!/usr/bin/env node
// Verify function-examples.json against a live hyleon-server.
//
// For every status=ok record the stored example is executed again and its
// measured output is compared with the recorded output. Volatile functions
// (random, uuid, current_*, sequence state, ...) are only checked for a
// successful execution because their output changes between runs.
// status=needs-input and status=no-example records are validated structurally
// but never executed. Every documented function name must have a record.
// Outputs are re-captured with `psql -X -P pager=off` (default aligned shape) and
// compared after trimming trailing whitespace per line.
//
// Usage:
//   node verify-function-examples.mjs [--server host:port] [--user USER] [--db DB]
//        [--only NAME] [--limit N] [--timeout MS] [--report FILE]

import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { buildFunctions } from './build-functions.mjs';
import { duckGenerated, repoRoot } from './build-inventory.mjs';

const EXAMPLES = path.join(duckGenerated, 'function-examples.json');

function parseArgs(argv) {
  const options = {
    server: process.env.HYLEON_VERIFY_SERVER || '127.0.0.1:15444',
    user: process.env.PGUSER || 'hyleon',
    db: process.env.PGDATABASE || 'hyleon',
    psql: process.env.PSQL || 'psql',
    only: [],
    limit: 0,
    timeoutMs: 15000,
    report: '',
  };
  for (let i = 0; i < argv.length; i += 1) {
    const next = () => {
      const value = argv[++i];
      if (value === undefined) throw new Error(argv[i - 1] + ' needs a value');
      return value;
    };
    switch (argv[i]) {
      case '--server': options.server = next(); break;
      case '--user': options.user = next(); break;
      case '--db': options.db = next(); break;
      case '--psql': options.psql = next(); break;
      case '--only': options.only.push(next()); break;
      case '--limit': options.limit = Number(next()); break;
      case '--timeout': options.timeoutMs = Number(next()); break;
      case '--report': options.report = path.resolve(next()); break;
      default: throw new Error('unknown argument ' + argv[i]);
    }
  }
  const [host, port] = options.server.split(':');
  options.host = host;
  options.port = port || '5432';
  return options;
}

const VOLATILE = /^(random|gen_random_uuid|uuid|uuidv4|uuidv7|now|today|current_|txid_|pg_backend_pid|nextval|currval|setval|lastval|version|session_user|current_user|stats|sleep_ms)/i;

// Same capture shape as build-function-examples.mjs: psql default aligned output
// with per-line trailing whitespace trimmed.
function runSql(options, sql) {
  const result = spawnSync(
    options.psql,
    [
      '-h', options.host,
      '-p', options.port,
      '-U', options.user,
      '-d', options.db,
      '-X', '-P', 'pager=off',
      '-v', 'ON_ERROR_STOP=1',
      '-c', sql,
    ],
    { encoding: 'utf8', timeout: options.timeoutMs, maxBuffer: 8 * 1024 * 1024 }
  );
  return {
    ok: !result.error && result.status === 0 && (result.stderr || '').trim() === '',
    output: normalize(result.stdout || ''),
    error: result.error ? result.error.message : (result.stderr || '').trim().replace(/\s+/g, ' ').slice(0, 300),
  };
}

// Trim trailing whitespace per line and drop trailing blank lines; leading spaces on a
// line are part of the aligned table layout and must stay.
function normalize(output) {
  const lines = String(output).split('\n').map((line) => line.replace(/\s+$/, ''));
  while (lines.length > 0 && lines[lines.length - 1] === '') lines.pop();
  return lines.join('\n');
}

function main() {
  const options = parseArgs(process.argv.slice(2));
  if (!fs.existsSync(EXAMPLES)) throw new Error('missing ' + EXAMPLES);
  const document = JSON.parse(fs.readFileSync(EXAMPLES, 'utf8'));
  const functions = document.functions || {};
  let documented = new Set(Object.keys(functions));
  try {
    const model = buildFunctions();
    if (model.status === 'ok') {
      documented = new Set();
      for (const category of model.categories) for (const entry of category.functions) documented.add(entry.name);
    }
  } catch (error) {
    console.error('warning: functions model unavailable (' + error.message + '); checking against the recorded names');
  }
  const failures = [];
  const extra = Object.keys(functions).filter((name) => !documented.has(name));
  const missing = [...documented].filter((name) => !functions[name]);
  if (extra.length > 0) failures.push('extra names: ' + extra.slice(0, 10).join(', '));
  if (missing.length > 0) failures.push('missing names: ' + missing.slice(0, 10).join(', '));
  const stats = { names: Object.keys(functions).length, ok: 0, needs_input: 0, no_example: 0, compared: 0, volatile: 0, mismatched: 0, executed_failed: 0 };
  const mismatches = [];
  let names = [...documented].sort((a, b) => a.localeCompare(b));
  if (options.only.length > 0) names = names.filter((name) => options.only.some((needle) => name.includes(needle)));
  if (options.limit > 0) names = names.slice(0, options.limit);
  for (const name of names) {
    const record = functions[name];
    if (!record) continue;
    if (!Array.isArray(record.signatures) || record.signatures.length === 0) failures.push(name + ': no signatures');
    if (record.status === 'ok') {
      stats.ok += 1;
      if (typeof record.example !== 'string' || record.example === '') { failures.push(name + ': ok without example'); continue; }
      if (typeof record.output !== 'string' || record.output === '') { failures.push(name + ': ok without output'); continue; }
      const result = runSql(options, record.example);
      if (!result.ok) {
        stats.executed_failed += 1;
        failures.push(name + ': example failed: ' + result.error);
        continue;
      }
      if (record.deterministic === false || VOLATILE.test(name)) {
        stats.volatile += 1;
        continue;
      }
      stats.compared += 1;
      if (normalize(result.output) !== normalize(record.output)) {
        stats.mismatched += 1;
        mismatches.push({ name, recorded: record.output, actual: result.output });
      }
    } else if (record.status === 'needs-input') {
      stats.needs_input += 1;
      if (typeof record.example !== 'string' || record.example === '') failures.push(name + ': needs-input without example');
      if (typeof record.error !== 'string' || record.error === '') failures.push(name + ': needs-input without prerequisite');
    } else if (record.status === 'no-example') {
      stats.no_example += 1;
      if (typeof record.error !== 'string' || record.error === '') failures.push(name + ': no-example without reason');
    } else {
      failures.push(name + ': unknown status ' + record.status);
    }
  }
  for (const mismatch of mismatches.slice(0, 10)) {
    failures.push(mismatch.name + ': output changed: recorded=' + JSON.stringify(mismatch.recorded.slice(0, 80)) + ' actual=' + JSON.stringify(mismatch.actual.slice(0, 80)));
  }
  if (options.report) fs.writeFileSync(options.report, JSON.stringify({ stats, failures, mismatches }, null, 2) + '\n');
  console.log(
    'function examples: names=' + stats.names + ' ok=' + stats.ok + ' compared=' + stats.compared + ' volatile=' + stats.volatile +
      ' needs-input=' + stats.needs_input + ' no-example=' + stats.no_example + ' failed=' + (stats.executed_failed + stats.mismatched)
  );
  if (failures.length > 0) {
    for (const failure of failures.slice(0, 40)) console.error('  ' + failure);
    console.error('verify-function-examples: ' + failures.length + ' failure(s)');
    return 1;
  }
  console.log('verify-function-examples: ok');
  return 0;
}

try {
  process.exit(main());
} catch (error) {
  console.error('verify-function-examples: ' + error.message);
  process.exit(1);
}
