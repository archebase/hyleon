#!/usr/bin/env node
// Verify every fenced ```sql example in the reference manual against a live hyleon-server.
//
// Usage:
//   node reference_manual/site/scripts/verify-examples.mjs [options]
//
// Options:
//   --server host:port   server to connect to (default: 127.0.0.1:15433)
//   --user USER          database user (default: hyleon)
//   --db DB              connection database (default: hyleon)
//   --psql PATH          psql binary (default: psql)
//   --out PATH           output JSON (default: reference_manual/content/_generated/verification.json)
//   --locale LOCALE      zh | en | all (default: all)
//   --only SUBSTR        only files whose path contains SUBSTR; repeatable
//   --timeout MS         per-block timeout (default: 60000)
//   --fixture MODE       auto | seed | empty (default: auto)
//                        auto  = seed the analytics fixture unless the page creates
//                                the analytics database itself
//                        seed  = always drop/purge owned databases, then seed
//                        empty = only drop/purge owned databases
//   --lake-root PATH     server-side root for generated fixture paths (default: /tmp/hyleon-example)
//   --analytics-location PATH  server-side location of the seeded analytics database (default: <lake-root>/analytics)
//   --reset-hook CMD     host-side shell command run before every scope reset (e.g. clean a
//                        container data dir that the examples also write to); optional.
//                        The command receives the generated paths (lake root, default
//                        storage location, analytics location) as arguments.
//   --no-server-paths    do not ask the server for its storage locations before seeding
//   --no-cleanup         do not drop/purge databases named in the corpus before a page
//   --reset-scope SCOPE  scenario | page | none (default: scenario)
//                        scenario = reset the fixture before every H3 scenario
//                        page     = reset once per page
//                        none     = keep state across pages
//   --no-reset           alias for --reset-scope none
//   --fail-on-error      exit 1 when any block fails
//   --max-blocks N       stop after N blocks (smoke testing)
//   --commit HASH        hyleon commit recorded in the output (also HYLEON_VERIFY_COMMIT)
//   --dry-run            parse and list blocks instead of executing them
//
// Execution contract:
//   * One psql invocation per SQL block, no wrapping transaction (Hyleon lifecycle DDL
//     must run under autocommit). ON_ERROR_STOP is set so a block stops at its first
//     error.
//   * A block whose lines contain an "-- ERROR" comment is expected to fail. A real
//     failure counts as "expected-fail-pass"; an unexpected success counts as
//     "expected-fail-fail".
//   * Blocks are executed in document order per page, so page-internal state carries
//     forward. State is reset at page boundaries by default.
//   * The reset drops/purges only database names that appear in a
//     "CREATE DATABASE <name>" statement somewhere in the corpus, plus "analytics".
//     hyleon / hyleon_ro / system / temp / memory are never touched. Pass --no-cleanup
//     on a shared server.
//   * Failures are recorded, not fatal; the JSON is always written. Use
//     --fail-on-error for a non-zero exit from block failures. Harness problems
//     (missing psql, unreachable server) exit 2.
//
// Output is deterministic: no timestamps, no durations, pages sorted by path.

import fs from 'node:fs';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(scriptDir, '..', '..', '..');
const refDir = path.join(repoRoot, 'reference_manual', 'content');
const defaultOut = path.join(refDir, '_generated', 'verification.json');

const PROTECTED_DATABASES = new Set(['hyleon', 'hyleon_ro', 'system', 'temp', 'memory']);
const MANUAL_ROOTS = ['zh', 'en'];
const GENERATED_ROOTS = ['_generated/pages/zh', '_generated/pages/en'];

function usage() {
  const text = fs.readFileSync(fileURLToPath(import.meta.url), 'utf8');
  const header = text.split('\n').filter((line) => line.startsWith('//')).map((line) => line.slice(2)).join('\n');
  console.log(header);
}

function parseArgs(argv) {
  const options = {
    server: process.env.HYLEON_VERIFY_SERVER || '127.0.0.1:15433',
    user: process.env.PGUSER || 'hyleon',
    db: process.env.PGDATABASE || 'hyleon',
    psql: process.env.PSQL || 'psql',
    out: defaultOut,
    locale: 'all',
    only: [],
    timeoutMs: 60000,
    fixture: 'auto',
    lakeRoot: process.env.HYLEON_VERIFY_LAKE_ROOT || '/tmp/hyleon-example',
    analyticsLocation: process.env.HYLEON_VERIFY_ANALYTICS_LOCATION || null,
    defaultStorageLocation: process.env.HYLEON_VERIFY_DEFAULT_STORAGE_LOCATION || null,
    resetHook: process.env.HYLEON_VERIFY_RESET_HOOK || null,
    noServerPaths: false,
    cleanup: true,
    resetScope: 'scenario',
    failOnError: false,
    maxBlocks: 0,
    commit: process.env.HYLEON_VERIFY_COMMIT || null,
    dryRun: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const argument = argv[i];
    const next = () => {
      const value = argv[++i];
      if (value === undefined) throw new Error(argument + ' needs a value');
      return value;
    };
    switch (argument) {
      case '--server': options.server = next(); break;
      case '--user': options.user = next(); break;
      case '--db': options.db = next(); break;
      case '--psql': options.psql = next(); break;
      case '--out': options.out = path.resolve(next()); break;
      case '--locale': options.locale = next(); break;
      case '--only': options.only.push(next()); break;
      case '--timeout': options.timeoutMs = Number(next()); break;
      case '--fixture': options.fixture = next(); break;
      case '--lake-root': options.lakeRoot = next(); break;
      case '--analytics-location': options.analyticsLocation = next(); break;
      case '--default-storage-location': options.defaultStorageLocation = next(); break;
      case '--no-server-paths': options.noServerPaths = true; break;
      case '--reset-hook': options.resetHook = next(); break;
      case '--no-cleanup': options.cleanup = false; break;
      case '--no-reset': options.resetScope = 'none'; break;
      case '--reset-scope': options.resetScope = next(); break;
      case '--fail-on-error': options.failOnError = true; break;
      case '--max-blocks': options.maxBlocks = Number(next()); break;
      case '--commit': options.commit = next(); break;
      case '--dry-run': options.dryRun = true; break;
      case '-h':
      case '--help': usage(); process.exit(0); break;
      default: throw new Error('unknown argument: ' + argument);
    }
  }
  if (!['zh', 'en', 'all'].includes(options.locale)) throw new Error('--locale must be zh, en or all');
  if (!['auto', 'seed', 'empty'].includes(options.fixture)) throw new Error('--fixture must be auto, seed or empty');
  if (!['scenario', 'page', 'none'].includes(options.resetScope)) throw new Error('--reset-scope must be scenario, page or none');
  const [host, portText] = options.server.split(':');
  options.host = host || '127.0.0.1';
  options.port = Number(portText || 5432);
  if (!Number.isInteger(options.port) || options.port <= 0) throw new Error('bad --server port: ' + options.server);
  return options;
}

function walk(dir, files = []) {
  if (!fs.existsSync(dir)) return files;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) walk(full, files);
    else if (entry.isFile() && entry.name.endsWith('.mdx')) files.push(full);
  }
  return files;
}

function localeOf(file) {
  const relative = path.relative(refDir, file).split(path.sep);
  return relative.includes('en') ? 'en' : 'zh';
}

function groupOf(file) {
  return path.relative(refDir, file).split(path.sep).includes('_generated') ? 'generated' : 'manual';
}

function readFrontmatter(text) {
  if (!text.startsWith('---')) return {};
  const end = text.indexOf('\n---', 3);
  if (end < 0) return {};
  const raw = text.slice(3, end).split('\n');
  const meta = {};
  for (const line of raw) {
    const match = line.match(/^([A-Za-z_][A-Za-z0-9_-]*):\s*(.*)$/);
    if (match) meta[match[1]] = match[2].replace(/^['"]|['"]$/g, '');
  }
  return meta;
}

function extractSqlBlocks(text) {
  const lines = text.split('\n');
  const blocks = [];
  for (let index = 0; index < lines.length; index++) {
    const open = lines[index].match(/^```([A-Za-z0-9_-]*)\s*$/);
    if (!open) continue;
    const language = open[1].toLowerCase();
    let end = index + 1;
    while (end < lines.length && !/^```\s*$/.test(lines[end])) end++;
    if (language === 'sql') {
      blocks.push({
        line: index + 1,
        sql: lines.slice(index + 1, end).join('\n'),
      });
    }
    index = end;
  }
  return blocks;
}

function findSections(lines) {
  const starts = [];
  for (let index = 0; index < lines.length; index++) {
    if (/^### /.test(lines[index])) starts.push(index);
  }
  const sections = [];
  let start = 0;
  for (const heading of starts) {
    sections.push({ start, end: heading });
    start = heading;
  }
  sections.push({ start, end: lines.length });
  return sections.map((section, index) => ({
    index,
    start: section.start,
    end: section.end,
    text: lines.slice(section.start, section.end).join('\n'),
  }));
}

function sectionIndexForLine(line, sections) {
  const target = line - 1;
  let result = 0;
  for (let index = 0; index < sections.length; index++) {
    if (sections[index].start <= target) result = index;
    else break;
  }
  return result;
}

function collectAttachAliases(files) {
  const aliases = new Set();
  const pattern = /\bATTACH\s+'[^']*'\s+AS\s+("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi;
  for (const file of files) {
    const text = fs.readFileSync(file, 'utf8');
    for (const match of text.matchAll(pattern)) {
      const name = match[1].replace(/^"|"$/g, '');
      if (!PROTECTED_DATABASES.has(name.toLowerCase())) aliases.add(name);
    }
  }
  return [...aliases].sort((a, b) => a.localeCompare(b));
}

function collectDatabaseNames(files) {
  const names = new Set(['analytics']);
  const patterns = [
    /\bCREATE\s+DATABASE\s+(?:IF\s+NOT\s+EXISTS\s+)?("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi,
    /\bDROP\s+DATABASE\s+(?:IF\s+EXISTS\s+)?("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi,
    /\bPURGE\s+DATABASE\s+(?:IF\s+EXISTS\s+)?("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi,
    /\bRESTORE\s+DATABASE\s+(?:IF\s+EXISTS\s+)?("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)(?:\s+AS\s+("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*))?/gi,
    /\bATTACH\s+'[^']*'\s+AS\s+("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi,
    /\bALTER\s+DATABASE\s+("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)\s+(?:SET\s+ALIAS\s+TO|RENAME\s+TO)\s+("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi,
  ];
  for (const file of files) {
    const text = fs.readFileSync(file, 'utf8');
    for (const pattern of patterns) {
      for (const match of text.matchAll(pattern)) {
        for (const captured of match.slice(1)) {
          if (!captured) continue;
          const name = captured.replace(/^"|"$/g, '');
          if (!PROTECTED_DATABASES.has(name.toLowerCase())) names.add(name);
        }
      }
    }
  }
  return [...names].sort((a, b) => a.localeCompare(b));
}

function quoteIdentifier(name) {
  return '"' + name.replaceAll('"', '""') + '"';
}

function makeRunner(options) {
  const psqlArgs = (stopOnError) => [
    '-X', '-q', '-A', '-t',
    '-v', 'ON_ERROR_STOP=' + (stopOnError ? '1' : '0'),
    '-v', 'VERBOSITY=default',
    '-h', options.host, '-p', String(options.port), '-U', options.user, '-d', options.db,
    '-f', '-',
  ];
  return function run(sql, stopOnError = true) {
    const result = spawnSync(options.psql, psqlArgs(stopOnError), {
      input: sql.endsWith('\n') ? sql : sql + '\n',
      encoding: 'utf8',
      timeout: options.timeoutMs,
      maxBuffer: 32 * 1024 * 1024,
      env: { ...process.env, PGCONNECT_TIMEOUT: '10', PGCLIENTENCODING: 'UTF8' },
    });
    return {
      ok: result.status === 0 && !result.error,
      status: result.status,
      timedOut: result.error?.code === 'ETIMEDOUT',
      error: result.error ? String(result.error.message || result.error) : null,
      stdout: result.stdout || '',
      stderr: result.stderr || '',
    };
  };
}

// One psql process per page, fed block by block. All blocks of a page share the psql
// session, so SET/USE/\set and temp objects written by one example are visible to the next,
// which is how a reader would run them. A marker line after each block tells us where one
// block ends; the block failed if stderr gained an ERROR or psql's :ERROR variable is true.
const RESULT_MARKER = '__VERIFY_EXAMPLE_RESULT__';

function openSession(options) {
  const child = spawn(options.psql, [
    '-X', '-q', '-A', '-t',
    '-v', 'ON_ERROR_STOP=0',
    '-v', 'VERBOSITY=default',
    '-h', options.host, '-p', String(options.port), '-U', options.user, '-d', options.db,
  ], { stdio: ['pipe', 'pipe', 'pipe'] });

  let buffer = '';
  let stderr = '';
  let pending = null;
  let closed = false;
  let spawnError = null;

  const settle = (result) => {
    if (!pending) return;
    const current = pending;
    pending = null;
    clearTimeout(current.timer);
    current.resolve(result);
  };

  const onMarker = () => {
    if (!pending) return;
    const index = buffer.indexOf(RESULT_MARKER);
    if (index < 0) return;
    const lineEnd = buffer.indexOf('\n', index);
    if (lineEnd < 0) return;
    const markerLine = buffer.slice(index, lineEnd).trim();
    const parts = markerLine.split(/\s+/);
    const markerError = parts[1] === 'true';
    const markerSqlState = parts[2] && parts[2] !== '00000' ? parts[2] : null;
    buffer = buffer.slice(lineEnd + 1);
    const current = pending;
    pending = null;
    clearTimeout(current.timer);
    const delta = stderr.slice(current.stderrOffset);
    stderr = stderr.slice(current.stderrOffset);
    const failed = markerError || /ERROR:/.test(delta);
    current.resolve({
      ok: !failed,
      timedOut: false,
      exited: false,
      stdout: '',
      stderr: delta,
      sqlstate: extractSqlState(delta) || markerSqlState,
      error: failed ? errorSummary({ stderr: delta, error: null }) : null,
    });
  };

  child.stdout.on('data', (chunk) => {
    buffer += chunk.toString();
    onMarker();
  });
  child.stderr.on('data', (chunk) => {
    stderr += chunk.toString();
    if (stderr.length > 256 * 1024) stderr = stderr.slice(-128 * 1024);
  });
  child.on('error', (error) => {
    spawnError = error;
    settle({ ok: false, timedOut: false, exited: true, stdout: '', stderr: '', sqlstate: null, error: String(error.message || error) });
  });
  child.on('exit', () => {
    closed = true;
    settle({ ok: false, timedOut: false, exited: true, stdout: '', stderr, sqlstate: null, error: 'psql session exited' });
  });

  return {
    run(sql, timeoutMs) {
      if (closed || spawnError) {
        return Promise.resolve({ ok: false, timedOut: false, exited: true, stdout: '', stderr: '', sqlstate: null, error: spawnError ? String(spawnError.message || spawnError) : 'psql session is closed' });
      }
      return new Promise((resolve) => {
        const entry = { resolve, stderrOffset: stderr.length, timer: null };
        pending = entry;
        entry.timer = setTimeout(() => {
          if (pending === entry) {
            pending = null;
            child.kill('SIGKILL');
            closed = true;
            resolve({ ok: false, timedOut: true, exited: true, stdout: '', stderr, sqlstate: null, error: 'timed out after ' + timeoutMs + 'ms' });
          }
        }, timeoutMs);
        const text = sql.endsWith('\n') ? sql : sql + '\n';
        child.stdin.write(text + '\\echo ' + RESULT_MARKER + ' :ERROR :SQLSTATE\n');
      });
    },
    close() {
      if (closed) return;
      try {
        child.stdin.write('\\q\n');
        child.stdin.end();
      } catch {
        // ignore: the process may already be gone
      }
      setTimeout(() => {
        if (!closed) child.kill('SIGKILL');
      }, 500).unref?.();
    },
  };
}

function errorSummary(result) {
  if (result.timedOut) return 'timed out';
  const line = (result.error || result.stderr || '').split('\n').map((part) => part.trim()).find((part) => part.length > 0) || '';
  return line.replace(/^psql:<stdin>:\d+:\s*/, '');
}

function extractSqlState(text) {
  const match = text.match(/ERROR:\s+([0-9A-Z]{5})\b/);
  return match ? match[1] : null;
}

function isExpectedError(sql) {
  // The convention allows "-- ERROR: ..." inline after the statement as well as on its
  // own line, so match anywhere in the block.
  return /--\s*ERROR\b/i.test(sql);
}

function isSkipped(sql) {
  if (/--\s*verify:\s*skip\b/i.test(sql)) return true;
  return false;
}

function isFatalServerError(text) {
  return /has been invalidated|FATAL:\s/i.test(text || '');
}

function fixtureForBlocks(blocks, text, options) {
  if (options.fixture === 'empty') return { database: false, table: false, index: false };
  if (options.fixture === 'seed') return { database: true, table: true, index: true };
  // A scope whose first reference to an object creates it must not start with that
  // object seeded, otherwise its own CREATE fails with "already exists". Looking at the
  // first reference (not the whole page) keeps a page that drops the fixture and later
  // recreates it in an expected-error block on the seeded path.
  const firstMentioning = (pattern) => blocks.find((block) => pattern.test(block.sql));
  const databases = (sql) => [...sql.matchAll(/\bCREATE\s+DATABASE\s+(?:IF\s+NOT\s+EXISTS\s+)?("[A-Za-z_][A-Za-z0-9_]*"|[A-Za-z_][A-Za-z0-9_]*)/gi)]
    .map((match) => match[1].replace(/^"|"$/g, '').toLowerCase())
    .filter((name) => !PROTECTED_DATABASES.has(name));
  // A scope can open with an unrelated database (a session catalog such as `hyleon` or a
  // helper database) before it uses `analytics` at all. Look for the first mention of the
  // analytics name itself, and for the statement that creates its `events` table in any
  // catalog (three-part `analytics.public.events` writes on the seeded path would otherwise
  // fail with "schema does not exist" before the page's own CREATE TABLE runs).
  const analyticsMention = firstMentioning(/\banalytics\b/i);
  const analyticsCreate = blocks.find((block) => databases(block.sql).includes('analytics'));
  const createsAnalytics = Boolean(
    (analyticsMention &&
      /\bATTACH\s+'[^']*'\s+AS\s+analytics\b/i.test(analyticsMention.sql)) ||
      analyticsCreate,
  );
  const createsEvents = Boolean(
    blocks.find((block) => /\bCREATE\s+(?:OR\s+REPLACE\s+)?TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?(?:analytics\.)?(?:public\.)?events\b/i.test(block.sql)),
  );
  const indexBlock = firstMentioning(/\bevents_idx\b/i);
  const createsIndex = Boolean(
    indexBlock && /\bCREATE\s+(?:UNIQUE\s+)?INDEX\s+(?:IF\s+NOT\s+EXISTS\s+)?events_idx\b/i.test(indexBlock.sql),
  );
  return {
    database: !createsAnalytics,
    table: !createsAnalytics && !createsEvents,
    index: !createsAnalytics && !createsEvents && !createsIndex,
  };
}

function cleanupSql(run, databaseNames, attachAliases, cleanup) {
  if (!cleanup) return true;
  // ATTACHed directory/REST catalogs are removed with DETACH, not DROP DATABASE.
  for (const alias of attachAliases) run('DETACH ' + quoteIdentifier(alias) + ';', false);
  const ordered = [...databaseNames].filter((name) => name !== 'analytics');
  ordered.push('analytics');
  for (const name of ordered) {
    run('DROP DATABASE IF EXISTS ' + quoteIdentifier(name) + ';', false);
    run('PURGE DATABASE IF EXISTS ' + quoteIdentifier(name) + ';', false);
  }
  // A dropped database keeps its tombstone row, and the tombstone still records the dataset
  // directory it owned: the reset hook cannot remove the directory without the row noticing
  // ("left a tombstone that still owns the datasets below the storage location"), and the
  // next CREATE DATABASE at the same location is then refused. Clear the dropped rows of the
  // example databases so the hook can clear the disk and every scope starts clean.
  const listed = run('SELECT datname, state FROM pg_catalog.pg_database ORDER BY datname;', false);
  for (const line of (listed.stdout || '').split('\n')) {
    const [datname, state] = line.split('|').map((part) => (part || '').trim());
    if (!datname || state !== 'dropped' || PROTECTED_DATABASES.has(datname.toLowerCase())) continue;
    if (!databaseNames.has(datname) && datname !== 'analytics') continue;
    const literal = datname.replaceAll("'", "''");
    run("DELETE FROM pg_catalog.pg_database WHERE datname = '" + literal + "' AND state = 'dropped';", false);
    run("DELETE FROM pg_catalog.pg_relations WHERE catalog_name = '" + literal + "' AND state = 'dropped';", false);
  }
  return true;
}

function seedSql(fixture, analyticsLocation) {
  const statements = [];
  if (fixture.database) {
    // The manual's examples use the literal server-side path /tmp/hyleon-example/... for the
    // analytics database (read-only registrations, ATTACH, COPY), so seed it there.
    statements.push("CREATE DATABASE analytics LOCATION '" + analyticsLocation.replaceAll("'", "''") + "';");
  }
  if (fixture.table) {
    statements.push('CREATE TABLE analytics.public.events (id BIGINT, label VARCHAR);');
  }
  if (fixture.index) {
    statements.push('CREATE INDEX events_idx ON analytics.public.events USING BTREE (id);');
  }
  return statements.join('\n');
}

function shellQuote(value) {
  return "'" + String(value).replaceAll("'", "'\\''") + "'";
}

function resetHookRoots(options) {
  const roots = [options.lakeRoot];
  if (options.defaultStorageLocation) roots.push(options.defaultStorageLocation);
  if (options.analyticsLocation) roots.push(options.analyticsLocation);
  return [...new Set(roots)];
}

// Ask the server for the locations the examples address by absolute path, so one run works
// against any deployment (local worktree instance, shared verify lake, ...) without per-host
// flags: `pg_database` reports the mounted catalogs, `pg_settings` the default storage
// location that page examples also write to.
function discoverServerPaths(options) {
  const psqlRun = (sql) => spawnSync(options.psql, [
    '-X', '-q', '-A', '-t', '-v', 'ON_ERROR_STOP=0',
    '-h', options.host, '-p', String(options.port), '-U', options.user, '-d', options.db, '-c', sql,
  ], { encoding: 'utf8', timeout: 15000 });
  const paths = { lakeRoot: null, analyticsLocation: null, defaultStorageLocation: null };
  const listed = psqlRun("SELECT datname, location FROM pg_catalog.pg_database WHERE state = 'live' ORDER BY datname;");
  const databases = [];
  for (const line of (listed.stdout || '').split('\n')) {
    const parts = line.split('|');
    if (parts.length >= 2 && parts[1].startsWith('/')) databases.push({ name: parts[0].trim(), location: parts[1].trim() });
  }
  const analytics = databases.find((entry) => entry.name === 'analytics');
  if (analytics) paths.analyticsLocation = analytics.location;
  const base = databases.find((entry) => entry.name === 'hyleon');
  if (base) paths.lakeRoot = path.posix.dirname(base.location);
  const setting = psqlRun("SELECT setting FROM pg_catalog.pg_settings WHERE name = 'hyleon_default_storage_location';");
  const value = (setting.stdout || '').trim().split('\n')[0];
  if (value && value.startsWith('/')) paths.defaultStorageLocation = value;
  return paths;
}

function jsonText(value) {
  return JSON.stringify(value, null, 2) + '\n';
}

async function main() {
  const options = parseArgs(process.argv.slice(2));
  const manualFiles = MANUAL_ROOTS.flatMap((root) => walk(path.join(refDir, root)));
  const generatedFiles = GENERATED_ROOTS.flatMap((root) => walk(path.join(refDir, root)));
  let files = [...manualFiles, ...generatedFiles]
    .filter((file) => options.locale === 'all' || localeOf(file) === options.locale)
    .filter((file) => options.only.length === 0 || options.only.some((needle) => file.includes(needle)))
    .sort((a, b) => a.localeCompare(b));
  if (files.length === 0) throw new Error('no MDX files matched');

  const databaseNames = new Set(collectDatabaseNames([...manualFiles, ...generatedFiles]));
  const attachAliases = collectAttachAliases([...manualFiles, ...generatedFiles]);
  const pages = files.map((file) => {
    const text = fs.readFileSync(file, 'utf8');
    const frontmatter = readFrontmatter(text);
    const lines = text.split('\n');
    const sections = findSections(lines);
    const blocks = extractSqlBlocks(text);
    for (const block of blocks) block.section = sectionIndexForLine(block.line, sections);
    return {
      file,
      relative: path.relative(repoRoot, file),
      locale: localeOf(file),
      group: groupOf(file),
      text,
      lines,
      sections,
      verify: frontmatter.verify !== 'false',
      blocks,
    };
  });

  if (!options.noServerPaths && options.fixture !== 'empty') {
    const discovered = discoverServerPaths(options);
    if (discovered.lakeRoot && !process.env.HYLEON_VERIFY_LAKE_ROOT && options.lakeRoot === '/tmp/hyleon-example') options.lakeRoot = discovered.lakeRoot;
    if (discovered.analyticsLocation && !process.env.HYLEON_VERIFY_ANALYTICS_LOCATION && !options.analyticsLocation) options.analyticsLocation = discovered.analyticsLocation;
    if (discovered.defaultStorageLocation && !process.env.HYLEON_VERIFY_DEFAULT_STORAGE_LOCATION && !options.defaultStorageLocation) options.defaultStorageLocation = discovered.defaultStorageLocation;
  }

  if (options.dryRun) {
    const summary = pages.map((page) => ({
      file: page.relative,
      locale: page.locale,
      group: page.group,
      blocks: page.blocks.length,
      scenarios: page.sections.length,
      expected_error: page.blocks.filter((block) => isExpectedError(block.sql)).length,
      skipped: page.blocks.filter((block) => isSkipped(block.sql)).length,
    }));
    console.log(JSON.stringify(summary, null, 2));
    return 0;
  }

  const run = makeRunner(options);

  const probe = run('SELECT 1;', true);
  if (!probe.ok) {
    console.error('cannot reach ' + options.host + ':' + options.port + ' with ' + options.psql);
    console.error(errorSummary(probe));
    return 2;
  }
  const versionResult = run('SELECT version();', true);
  const hyleonVersion = versionResult.ok ? versionResult.stdout.trim() : null;

  const summary = {
    pages: 0,
    pages_with_blocks: 0,
    blocks: 0,
    pass: 0,
    fail: 0,
    skip: 0,
    expected_error_pass: 0,
    expected_error_fail: 0,
  };
  const pageResults = [];
  let executed = 0;

  for (const page of pages) {
    const record = {
      file: page.relative,
      locale: page.locale,
      group: page.group,
      blocks: [],
    };
    summary.pages += 1;
    if (!page.verify || page.blocks.length === 0) {
      pageResults.push(record);
      continue;
    }
    summary.pages_with_blocks += 1;

    // Function category pages have one H3 per function entry; resetting per entry would
    // restart the fixture over a thousand times per locale, so they reset once per page.
    // Function category pages have one H3 per entry; the migration guide is a sequential
    // walkthrough whose later sections build on earlier ones. Both reset once per page.
    const pageLevelReset = /\/functions-and-operators\//.test(page.relative) || /\/appendixes\/migration-guide\.mdx$/.test(page.relative);
    const effectiveResetScope = pageLevelReset && options.resetScope === 'scenario' ? 'page' : options.resetScope;
    let session = openSession(options);
    let sessionUsesAnalytics = false;
    let preparedSection = -1;
    let pagePrepared = false;

    const runViaSession = async (sql) => {
      let result = await session.run(sql, options.timeoutMs);
      if (result.exited) {
        // The session can end when an example detaches/drops the database it is attached to.
        // Open a fresh session, restore the fixture database selection and retry once.
        session = openSession(options);
        await session.run('USE hyleon;', options.timeoutMs);
        if (sessionUsesAnalytics) await session.run('USE analytics;', options.timeoutMs);
        result = await session.run(sql, options.timeoutMs);
      }
      return result;
    };

    const prepareScope = async (sectionIndex) => {
      if (effectiveResetScope === 'none') return true;
      if (effectiveResetScope === 'page' && pagePrepared) return true;
      if (effectiveResetScope === 'scenario' && sectionIndex === preparedSection) return true;
      const section = page.sections[sectionIndex] || page.sections[0];
      const scopeBlocks =
        effectiveResetScope === 'page' ? page.blocks : page.blocks.filter((block) => block.section === sectionIndex);
      const scopeText = effectiveResetScope === 'page' ? page.text : section.text;
      const fixture = fixtureForBlocks(scopeBlocks, scopeText, options);
      const referencesEvents = scopeBlocks.some((block) => /\b(?:analytics\.public\.)?events\b/i.test(block.sql));
      if (page.group === 'generated' && referencesEvents) {
        // Generated DML/other pages assume the analytics database and its events table exist;
        // they are not lifecycle pages themselves, so seed both unless the scenario creates
        // (or drops) the database itself.
        const ownsDatabase = /\b(?:CREATE|DROP|PURGE|RESTORE)\s+DATABASE\s+(?:IF\s+(?:NOT\s+)?EXISTS\s+)?analytics\b/i.test(scopeText);
        if (!ownsDatabase || fixture.database) {
          fixture.database = true;
          fixture.table = true;
        }
      }
      // Leave analytics before dropping it and before the optional directory cleanup,
      // otherwise DROP DATABASE is refused because the session is still attached.
      await session.run('USE hyleon;', options.timeoutMs);
      if (!cleanupSql(run, databaseNames, attachAliases, options.cleanup)) {
        console.error('fixture cleanup failed before ' + page.relative);
        return false;
      }
      // Optional host-side cleanup for a server whose data directory is shared with the
      // examples (for example a container): the hook receives the generated paths as
      // arguments after the registry cleanup, so no database still owns the directories
      // while they are removed.
      if (options.resetHook) {
        const hook = spawnSync('bash', ['-lc', options.resetHook + ' ' + resetHookRoots(options).map(shellQuote).join(' ')], { encoding: 'utf8', timeout: options.timeoutMs });
        if (hook.status !== 0) {
          console.error('reset hook failed before ' + page.relative + ': ' + (hook.stderr || hook.error || ''));
          return false;
        }
      }
      const analyticsLocation = options.analyticsLocation || path.join(options.lakeRoot, 'analytics');
      const result = run(seedSql(fixture, analyticsLocation), false);
      if (!result.ok && result.error) {
        console.error('fixture reset failed before ' + page.relative + ': ' + errorSummary(result));
        return false;
      }
      const touchesAnalyticsLifecycle =
        /(?:DROP|PURGE|RESTORE)\s+DATABASE\s+(?:IF\s+(?:NOT\s+)?EXISTS\s+)?analytics\b/i.test(scopeText);
      sessionUsesAnalytics = false;
      if (options.fixture !== 'empty' && fixture.database && !touchesAnalyticsLifecycle) {
        // Unqualified names such as public.events in the manual assume the session is in the
        // analytics database; make that true without changing examples that drop it.
        const use = await session.run('USE analytics;', options.timeoutMs);
        if (use.exited) {
          session = openSession(options);
          await session.run('USE hyleon;', options.timeoutMs);
        } else {
          sessionUsesAnalytics = true;
        }
      }
      preparedSection = sectionIndex;
      pagePrepared = true;
      return true;
    };

    for (let index = 0; index < page.blocks.length; index++) {
      const block = page.blocks[index];
      if (effectiveResetScope !== 'none') {
        const ready = await prepareScope(block.section ?? 0);
        if (!ready) {
          session.close();
          return 2;
        }
      }
      const expectedError = isExpectedError(block.sql);
      const sectionText = (page.sections[block.section ?? 0] || {}).text || '';
      const needsInput = /前置条件|Prerequisite|prerequisite/.test(sectionText) && !/\*\*(?:输出|Output)\*\*/i.test(sectionText);
      const skip = isSkipped(block.sql) || needsInput;
      const item = {
        index: index + 1,
        line: block.line,
        outcome: 'pass',
        expected_error: expectedError,
        error: null,
        sqlstate: null,
        sql: block.sql,
      };
      if (skip) {
        item.outcome = 'skip';
        item.error = needsInput
          ? 'needs-input example: requires prerequisites documented on the page'
          : 'marked with -- verify: skip';
        summary.skip += 1;
      } else {
        let result = await runViaSession(block.sql);
        if (!result.ok && !expectedError && options.resetHook && /holds data but carries no ownership|already exists at/i.test(result.stderr || '')) {
          // A previous example can leave files in a shared server-side directory. Retry
          // once after the reset hook has moved that directory aside.
          spawnSync('bash', ['-lc', options.resetHook + ' ' + resetHookRoots(options).map(shellQuote).join(' ')], { encoding: 'utf8', timeout: options.timeoutMs });
          result = await runViaSession(block.sql);
        }
        executed += 1;
        if (!result.ok && isFatalServerError(result.stderr)) {
          console.error('server became unusable at ' + page.relative + ':' + block.line + ': ' + errorSummary(result));
          console.error('aborting; earlier pages are not written. Restart hyleon-server and re-run.');
          session.close();
          return 2;
        }
        if (expectedError) {
          if (!result.ok) {
            item.outcome = 'expected-fail-pass';
            item.error = errorSummary(result);
            item.sqlstate = extractSqlState(result.stderr);
            summary.expected_error_pass += 1;
          } else {
            item.outcome = 'expected-fail-fail';
            item.error = 'expected an error but the block succeeded';
            summary.expected_error_fail += 1;
          }
        } else if (result.ok) {
          item.outcome = 'pass';
          summary.pass += 1;
        } else {
          item.outcome = 'fail';
          item.error = errorSummary(result);
          item.sqlstate = extractSqlState(result.stderr);
          summary.fail += 1;
        }
      }
      summary.blocks += 1;
      record.blocks.push(item);
      if (options.maxBlocks > 0 && executed >= options.maxBlocks) break;
    }
    session.close();
    pageResults.push(record);
    if (options.maxBlocks > 0 && executed >= options.maxBlocks) break;
  }

  const output = {
    schema_version: 1,
    generated_by: 'reference_manual/site/scripts/verify-examples.mjs',
    server: {
      host: options.host,
      port: options.port,
      user: options.user,
      database: options.db,
      version: hyleonVersion,
    },
    hyleon: {
      commit: options.commit,
      verified_worktree: repoRoot,
    },
    mode: {
      locale: options.locale,
      fixture: options.fixture,
      session: 'per-page',
      reset_scope: options.resetScope,
      cleanup_databases: options.cleanup,
      analytics_location: options.analyticsLocation,
      reset_hook: options.resetHook ? 'configured' : null,
      timeout_ms: options.timeoutMs,
    },
    summary,
    pages: pageResults,
  };
  fs.mkdirSync(path.dirname(options.out), { recursive: true });
  fs.writeFileSync(options.out, jsonText(output));
  console.log(
    'verification: pages=' + summary.pages +
    ' blocks=' + summary.blocks +
    ' pass=' + summary.pass +
    ' fail=' + summary.fail +
    ' skip=' + summary.skip +
    ' expected-error-pass=' + summary.expected_error_pass +
    ' expected-error-fail=' + summary.expected_error_fail,
  );
  console.log('wrote ' + path.relative(repoRoot, options.out));
  if (options.failOnError && (summary.fail > 0 || summary.expected_error_fail > 0)) return 1;
  return 0;
}

main()
  .then((code) => process.exit(code))
  .catch((error) => {
    console.error('verify-examples: ' + (error && error.message ? error.message : error));
    process.exit(2);
  });
