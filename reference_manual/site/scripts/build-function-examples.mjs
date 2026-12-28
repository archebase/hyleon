#!/usr/bin/env node
// Build measured examples for every documented function name.
//
// Reads:  reference_manual/content/_generated/duckdb/functions-snapshot.json
// Writes: reference_manual/content/_generated/duckdb/function-examples.json
//
// For each documented function name (the ones that survive the internal-name
// exclusions in build-functions.mjs) this script picks one signature, builds a
// safe one-statement example, executes it on a live hyleon-server and stores the
// real output. Examples come from the snapshot when it carries one; otherwise a
// type template is used for scalar/aggregate/window/macro functions. Table
// functions that need an external source are reported as status=no-example.
//
// Output is captured with `psql -X -P pager=off` (the manual's documented shape:
// header, separator, rows and the `(N rows)` footer), then each line is trimmed of
// trailing whitespace and the trailing blank line is dropped.
//
// Deterministic: input files and the server decide the output; no timestamps.
//
// Usage:
//   node build-function-examples.mjs [--server host:port] [--user USER] [--db DB]
//        [--limit N] [--only NAME] [--out FILE] [--timeout MS]

import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { buildFunctions } from './build-functions.mjs';
import { duckGenerated, repoRoot } from './build-inventory.mjs';

const SNAPSHOT = path.join(duckGenerated, 'functions-snapshot.json');
const OUTPUT = path.join(duckGenerated, 'function-examples.json');

// Server-readable example directory shared by the curated examples below. The manual
// documents /tmp/hyleon-example/... as the fixed example path, so the same root is used
// for the files the curated file, media and recording examples read.
const EXAMPLE_DIR = '/tmp/hyleon-example/functions';
// The built-in media samples ship with the repository; copy them into the example
// directory so the docs example path and the capture path are the same.
const MEDIA_SOURCES = {
  'frames.h264': 'src/physical_ai/video/test/data/frames.h264',
  'init.mp4': 'src/physical_ai/video/test/data/init.mp4',
  'fragment.m4s': 'src/physical_ai/video/test/data/fragment.m4s',
};

function parseArgs(argv) {
  const options = {
    server: process.env.HYLEON_VERIFY_SERVER || '127.0.0.1:15444',
    user: process.env.PGUSER || 'hyleon',
    db: process.env.PGDATABASE || 'hyleon',
    psql: process.env.PSQL || 'psql',
    limit: 0,
    only: [],
    out: OUTPUT,
    timeoutMs: 12000,
    sleepMs: 0,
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
      case '--limit': options.limit = Number(next()); break;
      case '--only': options.only.push(next()); break;
      case '--out': options.out = path.resolve(next()); break;
      case '--timeout': options.timeoutMs = Number(next()); break;
      default: throw new Error('unknown argument ' + argv[i]);
    }
  }
  const [host, port] = options.server.split(':');
  options.host = host;
  options.port = port || '5432';
  return options;
}

function text(value) {
  return value === null || value === undefined ? '' : String(value);
}

function asArray(value) {
  if (Array.isArray(value)) return value.map((item) => text(item));
  const raw = text(value).trim();
  if (raw === '' || raw === '{}' || raw === '[]') return [];
  if (raw.startsWith('[') && raw.endsWith(']')) {
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) return parsed.map((item) => text(item));
    } catch {
      // fall through
    }
  }
  return raw.replace(/^\{/, '').replace(/\}$/, '').split(',').map((item) => item.trim().replace(/^'|'$/g, ''));
}

const TYPE_LITERAL_SETS = [
  [/^(INTEGER|BIGINT|SMALLINT|TINYINT|HUGEINT)\[\]$/i, ['[1, 2]', '[1]']],
  [/^(DOUBLE|REAL|FLOAT)\[\]$/i, ['[1.5, 2.5]', '[1.0]']],
  [/^(VARCHAR|TEXT|STRING)\[\]$/i, ["['a', 'b']", "['a']", '[]']],
  [/^ANY\[\]$/i, ['[1, 2]', "['a', 'b']"]],
  [/^GEOMETRY$/i, ["'POINT(1 1)'::GEOMETRY", 'NULL::GEOMETRY']],
  [/^(TINYINT|SMALLINT|INTEGER|BIGINT|HUGEINT|UTINYINT|USMALLINT|UINTEGER|UBIGINT|UHUGEINT|INT128|UINT128)$/i, ['1', '2', '0']],
  [/^(REAL|FLOAT|DOUBLE|DECIMAL|NUMERIC)$/i, ['1.5', '2.5', '0.5']],
  [/^(REAL|FLOAT|DOUBLE|DECIMAL|NUMERIC)\(/i, ['1.5', '2.5', '0.5']],
  [/^(VARCHAR|TEXT|STRING|CHAR|BPCHAR|NVARCHAR)$/i, ["'abc'", "''", "'a'"]],
  [/^(BOOLEAN|BOOL)$/i, ['true', 'false']],
  [/^DATE$/i, ["DATE '2026-01-01'", "DATE '2026-02-01'"]],
  [/^TIME$/i, ["TIME '12:00:00'"]],
  [/^(TIMESTAMP|TIMESTAMPTZ|TIMESTAMP WITH TIME ZONE|DATETIME|TIMESTAMP_NS|TIMESTAMP_S|TIMESTAMP_MS)$/i, ["TIMESTAMP '2026-01-01 12:00:00'"]],
  [/^INTERVAL$/i, ['INTERVAL 1 DAY']],
  [/^(BLOB|BYTEA|BINARY|VARBINARY)$/i, ["'abc'::BLOB", "'\\x00'::BLOB"]],
  [/^UUID$/i, ["'00000000-0000-0000-0000-000000000000'::UUID"]],
  [/^JSON$/i, ["'{}'::JSON", "'[]'::JSON"]],
  [/^(BIT|BITSTRING)$/i, ["'101'::BIT"]],
];

const MONO16_IMAGE = "{'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false, 'data': '\\x00\\x00\\x01\\x00\\x02\\x00\\x03\\x00'::BLOB}";
const GRAY_IMAGE = "{'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false, 'data': repeat('\\x80', 256)::BLOB}";
const CAMERA_INFO = "{'width': 16, 'height': 16, 'distortion_model': 'plumb_bob', 'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0], 'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0], 'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0], 'd': [0.0, 0.0, 0.0, 0.0, 0.0]}";
const CAMERA_INFO_RIGHT = CAMERA_INFO.replace("'p': [100.0, 0.0, 8.0, 0.0", "'p': [100.0, 0.0, 8.0, -10.0");
const POSE = "{'t_ns': TIMESTAMP '2026-01-01 00:00:00', 'position': [0.0, 0.0, 0.0], 'orientation': [0.0, 0.0, 0.0, 1.0]}";
const ZEROS63 = '[' + Array(63).fill('0.0').join(', ') + ']';
const SPECIAL_EXAMPLES = {
  depth_compress_png: ['SELECT octet_length(depth_compress_png(' + MONO16_IMAGE + ')) AS result;'],
  depth_compress_rvl: ['SELECT octet_length(depth_compress_rvl(' + MONO16_IMAGE + ')) AS result;'],
  depth_compress_ffv1: ['SELECT octet_length(depth_compress_ffv1(' + MONO16_IMAGE + ')) AS result;'],
  depth_decompress_png: ['SELECT depth_decompress_png(depth_compress_png(' + MONO16_IMAGE + ')) AS result;'],
  depth_decompress_rvl: ['SELECT depth_decompress_rvl(depth_compress_rvl(' + MONO16_IMAGE + ')) AS result;'],
  depth_decompress_ffv1: ['SELECT depth_decompress_ffv1(depth_compress_ffv1(' + MONO16_IMAGE + ')) AS result;'],
  depth_from_disparity: ['SELECT depth_from_disparity(' + MONO16_IMAGE + ', 0.1, 100.0) AS result;'],
  depth_valid_stats: ['SELECT depth_valid_stats(' + MONO16_IMAGE + ', 0, 100) AS result;'],
  image_pixels: ["SELECT image_pixels({'width': 1, 'height': 1, 'step': 3, 'encoding': 'rgb8', 'is_bigendian': false, 'data': '\\x00\\x00\\x00'::BLOB}, 'rgb8') AS result;"],
  image_resize: ["SELECT octet_length(image_resize(from_base64('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg=='), 2, 2)) AS result;"],
  stereo_rectify: ["SELECT octet_length(s.left_rect.data) AS result FROM (SELECT stereo_rectify(" + GRAY_IMAGE + ', ' + GRAY_IMAGE + ', ' + CAMERA_INFO + ', ' + CAMERA_INFO_RIGHT + ", 'pinhole') AS s);"],
  reproject_image_to_3d: ['SELECT reproject_image_to_3d(' + MONO16_IMAGE + ', ' + CAMERA_INFO + ', ' + POSE + ') AS result;'],
  hand_keypoints_smoothness: ['SELECT hand_keypoints_smoothness(TIMESTAMP \'2026-01-01 00:00:00\', ' + ZEROS63 + ', true) AS result;'],
  trajectory_smoothness: ["SELECT trajectory_smoothness(TIMESTAMP '2026-01-01 00:00:00', [0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0]) AS result;"],
  camera_reproject_error: ['SELECT camera_reproject_error([0.0, 0.0]::DOUBLE[], [0.0, 0.0, 1.0]::DOUBLE[], ' + CAMERA_INFO + ') AS result;'],
  // format_type(oid, typmod): a fixed type name avoids reading an oid that differs per instance.
  format_type: ["SELECT format_type('int4'::regtype, -1) AS result;"],
};

const GENERIC_LITERALS = ['1', "'abc'", '[1, 2]', 'true', "TIMESTAMP '2026-01-01 12:00:00'"];
const UNSAFE_TYPE = /[;\n\r]/;

function literalCandidates(type) {
  const raw = text(type).trim();
  if (raw === '' || raw === '?' || /^(ANY|UNKNOWN)$/i.test(raw)) return GENERIC_LITERALS.slice();
  for (const [pattern, literals] of TYPE_LITERAL_SETS) {
    if (pattern.test(raw)) return literals.slice();
  }
  if (/^STRUCT\(/i.test(raw)) {
    if (/distortion_model/i.test(raw)) {
      return [
        "{'width': 1, 'height': 1, 'distortion_model': 'plumb_bob', 'k': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0], 'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0], 'p': [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0], 'd': [0.0, 0.0, 0.0, 0.0, 0.0]}",
      ];
    }
    if (/t_ns/i.test(raw)) {
      return ["{'t_ns': TIMESTAMP '2026-01-01 00:00:00', 'position': [0.0, 0.0, 0.0], 'orientation': [0.0, 0.0, 0.0, 1.0]}"];
    }
    if (/width/i.test(raw) && /data/i.test(raw)) {
      return [
        "{'width': 1, 'height': 1, 'step': 1, 'encoding': 'mono', 'is_bigendian': false, 'data': '\\x00'::BLOB}",
        "{'width': 2, 'height': 1, 'step': 2, 'encoding': 'mono', 'is_bigendian': false, 'data': '\\x00\\x00'::BLOB}",
      ];
    }
    return ['NULL::' + raw];
  }
  const nullCast = UNSAFE_TYPE.test(raw) ? [] : ['NULL::' + raw];
  return [...nullCast, ...GENERIC_LITERALS];
}

function literalForType(type) {
  return literalCandidates(type)[0] || null;
}

function singleStatement(sql) {
  const trimmed = sql.trim().replace(/;\s*$/, '');
  if (/;/.test(trimmed)) return null;
  return trimmed;
}

const UNSAFE = /\b(DROP|CREATE|ALTER|INSERT|UPDATE|DELETE|COPY|EXPORT|IMPORT|INSTALL|LOAD|ATTACH|DETACH|SET|RESET|PRAGMA|CALL|CHECKPOINT|VACUUM|PURGE|RESTORE|GRANT|REVOKE|TRUNCATE|MERGE|USE)\b/i;

function neutralize(sql) {
  return sql
    .replace(/'Duck'\s*\|\|\s*'DB'/gi, "'All' || 'loy'")
    .replace(/duckdb\.org/gi, 'example.org')
    .replace(/duckdb/gi, 'hyleon')
    .replace(/duck/gi, 'hyleon')
    .replace(/\bLance\b/gi, 'dataset');
}

function safeExample(sql) {
  const statement = singleStatement(neutralize(sql));
  if (!statement) return null;
  if (/duckdb|\bLance\b/i.test(statement)) return null;
  if (!/^\s*(SELECT|WITH|VALUES)\b/i.test(statement)) return null;
  if (UNSAFE.test(statement)) return null;
  return statement + ';';
}

const TABLE_ALLOWLIST = new Set(['range', 'generate_series', 'unnest']);
const NO_EXAMPLE_PATTERN = /^(read|write|copy|scan|glob|sniff|http|https|s3|azure|gcs|parquet|avro|sqlite|postgres|mysql|mongo|iceberg|delta|duckdb_|pragma|install|load|export|import|secret|checkpoint|vacuum|attach|detach|hyleon_|lance_|glob_)/i;
const BLOCKED_SIDE_EFFECTS = /^(checkpoint|vacuum|attach|detach|pragma|install|load|export|import|copy|read|write|secret|ai_refresh_config|set_config)/i;

function signatureKey(entry) {
  return JSON.stringify([
    entry.signatureParameters || entry.parameters || [],
    entry.returnType || entry.return_type || '',
    entry.functionType || entry.function_type || '',
    entry.varargs || '',
  ]);
}

const OPERATOR_NAME = /^[^A-Za-z0-9_\s]+$/;

function combinations(list, limit) {
  let result = [[]];
  for (const values of list) {
    const next = [];
    for (const prefix of result) {
      for (const value of values) {
        next.push([...prefix, value]);
        if (next.length >= limit) break;
      }
      if (next.length >= limit) break;
    }
    result = next;
    if (result.length >= limit) break;
  }
  return result.slice(0, limit);
}

function nameHintedPools(name, parameters) {
  const pools = parameters.map((type) => literalCandidates(type));
  const lower = name.toLowerCase();
  if (/^(array_|list_)/.test(lower) && pools.length >= 2) {
    pools[0] = ['[1, 2]', '[]', "['a', 'b']"];
    pools[1] = ['1', "'abc'", '[1]'];
  } else if (/json/.test(lower) && pools.length >= 1) {
    for (let index = 0; index < pools.length; index += 1) pools[index] = ["'{}'::JSON", "'{\"a\": 1}'::JSON", '[]::JSON'];
    if (/^(from_json|json_transform)/.test(lower)) {
      pools[pools.length - 1] = ["'{\"a\": \"INTEGER\"}'", "'INTEGER'", "''"];
    }
    if (/json_serialize_sql/.test(lower)) pools[0] = ["'SELECT 1'", "''"];
  } else if (/^to_char/.test(lower) && pools.length >= 2) {
    pools[0] = ["DATE '2026-01-01'", "1"];
    pools[1] = ["'YYYY-MM-DD'", "'YYYY'"];
  } else if (/^(st_asgeojson|st_|geometry)/.test(lower) && pools.length >= 1) {
    pools[0] = ["'POINT(1 1)'::GEOMETRY", "NULL::GEOMETRY"];
  } else if (/(regexp|regex)/.test(lower) && pools.length >= 3) {
    pools[pools.length - 1] = ["''", "'c'", "'i'"];
  } else if (/(^|_)enum/.test(lower) && pools.length >= 1) {
    pools[0] = ["NULL", "'a'"];
  } else if (/^(lag|lead)/.test(lower) && pools.length >= 2) {
    pools[0] = ['1', "'abc'"];
  } else if (/(quantile|percentile|approx_quantile|approx_percentile)/.test(lower) && pools.length >= 2) {
    pools[pools.length - 1] = ['0.5', '0.1'];
  } else if (/^(isnan|isinf|isfinite|sign|abs|negate|ceil|floor|round|trunc)/.test(lower) && pools.length >= 1) {
    pools[0] = ['1', '1.5'];
  }
  return pools;
}

function argumentSets(entries, limit, name = '') {
  const sets = [];
  for (const entry of entries) {
    const parameters = entry.signatureParameters || [];
    const pools = nameHintedPools(name, parameters);
    if (parameters.length === 0) sets.push([]);
    const diagonal = Math.max(...pools.map((pool) => pool.length), 0);
    for (let index = 0; index < diagonal; index += 1) {
      sets.push(pools.map((pool) => pool[Math.min(index, pool.length - 1)]));
    }
    for (const combination of combinations(pools, limit)) sets.push(combination);
  }
  const unique = [];
  const seen = new Set();
  for (const set of sets) {
    const key = JSON.stringify(set);
    if (seen.has(key)) continue;
    seen.add(key);
    unique.push(set);
    if (unique.length >= limit) break;
  }
  return unique;
}

function exampleCandidates(name, entries, modelSignatures) {
  const candidates = [];
  const add = (sql) => {
    const safe = safeExample(sql);
    if (safe) candidates.push(safe);
  };
  for (const sql of SPECIAL_EXAMPLES[name] || []) add(sql);
  for (const entry of entries) {
    for (const example of entry.examples || []) {
      const raw = text(example).trim().replace(/;\s*$/, '');
      if (raw === '') continue;
      add(/^\s*(SELECT|WITH|VALUES)\b/i.test(raw) ? raw + ';' : 'SELECT ' + raw + ' AS result;');
    }
  }
  if (OPERATOR_NAME.test(name)) {
    const sets = argumentSets(entries, 8, name);
    for (const args of sets) {
      if (args.length === 1) {
        add('SELECT (' + name + ' ' + args[0] + ') AS result;');
        add('SELECT (' + args[0] + ' ' + name + ') AS result;');
      } else if (args.length >= 2) {
        add('SELECT (' + args[0] + ' ' + name + ' ' + args[1] + ') AS result;');
      }
    }
    return [...new Set(candidates)];
  }
  const functionTypes = new Set(entries.map((entry) => entry.functionType));
  const sets = argumentSets(entries, 12, name);
  const scalarSets = sets.slice(0, 8);
  if (functionTypes.has('scalar') || functionTypes.size === 0) {
    for (const args of scalarSets) add('SELECT ' + name + '(' + args.join(', ') + ') AS result;');
  }
  if (Object.keys(entries).length >= 0 && name.toLowerCase() === 'count_star') {
    add('SELECT count_star(*) AS result FROM (VALUES (1), (2)) AS t(v);');
  }
  if (functionTypes.has('aggregate')) {
    for (const args of sets.slice(0, 3)) {
      const columns = [];
      const types = entries.find((entry) => entry.functionType === 'aggregate')?.signatureParameters || [];
      const callArgs = args.map((value, index) => {
        const type = types[index] || '';
        const isAny = type === '' || type === '?' || /^(ANY|UNKNOWN)$/i.test(type);
        if (isAny && (value === '1' || value === '2' || value === '0')) {
          columns.push('v' + (columns.length + 1));
          return 'v' + columns.length;
        }
        return value;
      });
      if (callArgs.length === 0) callArgs.push('1');
      const row1 = columns.map((column, index) => (index === 0 ? '1' : '2')).join(', ');
      const row2 = columns.map((column, index) => (index === 0 ? '2' : '3')).join(', ');
      const from = columns.length > 0 ? ' FROM (VALUES (' + row1 + '), (' + row2 + ')) AS t(' + columns.join(', ') + ')' : ' FROM (VALUES (1), (2)) AS t(v1)';
      add('SELECT ' + name + '(' + callArgs.join(', ') + ') AS result' + from + ';');
    }
  }
  if (functionTypes.has('window')) {
    for (const args of sets.slice(0, 3)) add('SELECT ' + name + '(' + args.join(', ') + ') OVER () AS result;');
  }
  if (functionTypes.has('macro') || functionTypes.has('table_macro')) {
    const isTable = functionTypes.has('table_macro') || entries.some((entry) => /\bTABLE\b/i.test(entry.macroDefinition || ''));
    for (const args of sets.slice(0, 10)) {
      if (isTable) add('SELECT * FROM ' + name + '(' + args.join(', ') + ') LIMIT 3;');
      else add('SELECT ' + name + '(' + args.join(', ') + ') AS result;');
    }
  }
  if (functionTypes.has('table')) {
    for (const args of sets.slice(0, 4)) add('SELECT * FROM ' + name + '(' + args.join(', ') + ') LIMIT 3;');
  }
  void modelSignatures;
  return [...new Set(candidates)];
}

// Strip trailing whitespace from every line (psql pads header cells and right-aligned
// columns) and drop the trailing blank line psql prints after the row footer.
function trimOutputLines(value) {
  const lines = String(value).split('\n').map((line) => line.replace(/\s+$/, ''));
  while (lines.length > 0 && lines[lines.length - 1] === '') lines.pop();
  return lines.join('\n');
}

// Capture in psql's default aligned output (the same shape the manual documents):
// header row, separator, data rows and the `(N rows)` footer.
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
  const stdout = trimOutputLines(result.stdout || '');
  const stderr = (result.stderr || '').trim();
  if (result.error) return { ok: false, error: result.error.message };
  if (result.status !== 0) return { ok: false, error: stderr.replace(/\s+/g, ' ').slice(0, 300) || 'psql exited ' + result.status };
  if (stderr !== '') return { ok: false, error: stderr.replace(/\s+/g, ' ').slice(0, 300) };
  return { ok: true, output: stdout };
}



Object.assign(SPECIAL_EXAMPLES, {
  quantile: ["SELECT quantile(v1, 0.5) AS result FROM (VALUES (1.0), (2.0)) AS t(v1);"],
  quantile_disc: ["SELECT quantile_disc(v1, 0.5) AS result FROM (VALUES (1.0), (2.0)) AS t(v1);"],
  array_to_json: ["SELECT array_to_json([1, 2]) AS result;"],
  row_to_json: ["SELECT row_to_json({'a': 1}) AS result;"],
  st_asgeojson: ["SELECT st_asgeojson('POINT(1 1)'::GEOMETRY) AS result;"],
  st_geomfromgeojson: ['SELECT st_geomfromgeojson(\'{"type":"Point","coordinates":[1,1]}\') AS result;'],
  st_geomfromwkb: ["SELECT st_geomfromwkb('POINT(1 1)'::GEOMETRY) AS result;"],
  split_part: ["SELECT split_part('a-b', '-', 1) AS result;"],
  create_sort_key: ["SELECT create_sort_key(1, 'ASC NULLS LAST') AS result;"],
  invoke: ["SELECT invoke(lambda x: x + 1, 1) AS result;"],
  zstd_decompress: ["SELECT zstd_decompress(zstd_compress('abc'::BLOB, 3)) AS result;"],
  map_contains_entry: ["SELECT map_contains_entry(MAP {1: 'a'}, 1, 'a') AS result;"],
  map_contains_value: ["SELECT map_contains_value(MAP {1: 'a'}, 'a') AS result;"],
  generate_subscripts: ["SELECT generate_subscripts([1, 2], 1) AS result;"],
  switch: ["SELECT switch(MAP {'a': 'x'}, 'a') AS result;"],
  list_prepend: ["SELECT list_prepend(1, [2, 3]) AS result;"],
  array_prepend: ["SELECT array_prepend(1, [2, 3]) AS result;"],
  ago: ["SELECT ago(INTERVAL 1 DAY) AS result;"],
  setseed: ["SELECT setseed(0.5) AS result;"],
  sleep_ms: ["SELECT sleep_ms(1) AS result;"],
  list_bool_and: ["SELECT list_bool_and(v1) AS result FROM (VALUES ([true, true]), ([false])) AS t(v1);"],
  list_bool_or: ["SELECT list_bool_or(v1) AS result FROM (VALUES ([false, true]), ([false])) AS t(v1);"],
  query: ["SELECT * FROM query('SELECT 1 AS a') LIMIT 3;"],
  st_geomfromwkb: ["SELECT st_geomfromwkb(st_aswkb('POINT(1 1)'::GEOMETRY)) AS result;"],
  vertex_extract: ["SELECT vertex_extract('POINT Z (1 2 3)'::GEOMETRY, 'x') AS result;"],
  repeat_row: ["SELECT * FROM repeat_row('x', num_rows := 2) LIMIT 3;"],
  json_serialize_sql: ["SELECT json_serialize_sql('SELECT 1') AS result;"],
  json_deserialize_sql: ["SELECT json_deserialize_sql(json_serialize_sql('SELECT 1')) AS result;"],
});
const VOLATILE_NAMES = /^(ago|mode|random|gen_random_uuid|uuid|uuidv4|uuidv7|now|today|get_current_time|get_current_timestamp|get_current_date|current_|localtime|localtimestamp|curdate|curtime|pg_conf_load_time|pg_postmaster_start_time|transaction_timestamp|statement_timestamp|clock_timestamp|timeofday|txid_|pg_backend_pid|nextval|currval|setval|lastval|version|session_user|current_user|stats|sleep_ms)/i;

function needsInputExample(name, entries) {
  const lower = name.toLowerCase();
  if (lower.startsWith('ai_')) {
    if (lower === 'ai_refresh_config') return { sql: 'SELECT ai_refresh_config();', reason: '需要前置：配置 ai_model 或 ai_provider secret 后执行' };
    // Each AI function gets its own call shape: `ai_pred` / `ai_eval_json` / `*_with_img` take
    // different argument lists, so reuse the same template only for siblings with the same shape.
    if (lower === 'ai_pred') return { sql: "SELECT ai_pred('is the text positive?', 'hello');", reason: '需要前置：配置 ai_model 或 ai_provider secret' };
    if (lower === 'ai_pred_with_img') {
      return { sql: "SELECT ai_pred_with_img('does the image show a dog?', read_blob('/path/to/image.png'));", reason: '需要前置：配置 ai_model 或 ai_provider secret，并提供图片文件' };
    }
    if (lower === 'ai_eval_json_with_img') {
      return { sql: "SELECT ai_eval_json_with_img('describe the image', '{\"answer\": \"VARCHAR\"}', read_blob('/path/to/image.png'));", reason: '需要前置：配置 ai_model 或 ai_provider secret，并提供图片文件' };
    }
    if (lower === 'ai_eval_json') return { sql: "SELECT ai_eval_json('hello', '{\"answer\": \"VARCHAR\"}');", reason: '需要前置：配置 ai_model 或 ai_provider secret' };
    if (lower === 'ai_eval_with_img') return { sql: "SELECT ai_eval_with_img('describe the image', read_blob('/path/to/image.png'));", reason: '需要前置：配置 ai_model 或 ai_provider secret，并提供图片文件' };
    return { sql: "SELECT ai_eval('hello');", reason: '需要前置：配置 ai_model 或 ai_provider secret' };
  }
  if (lower.startsWith('mcap_')) return { sql: "SELECT * FROM " + name + "('/path/to/file.mcap') LIMIT 3;", reason: '需要前置：提供 MCAP 文件路径（服务端可读）' };
  if (lower === 'video_probe') return { sql: "SELECT * FROM video_probe('/path/to/video.mp4') LIMIT 3;", reason: '需要前置：提供视频文件路径（服务端可读）' };
  if (lower.startsWith('decode_h264_')) return { sql: "SELECT " + name + "(content) FROM read_blob('/path/to/frames.h264') AS t(content) LIMIT 3;", reason: '需要前置：提供 H.264 码流文件路径（服务端可读）' };
  if (lower.startsWith('decode_fmp4_')) return { sql: "SELECT " + name + "(init.content, frames.content) FROM read_blob('/path/to/init.mp4') AS init(content), read_blob('/path/to/frames.mp4') AS frames(content) LIMIT 3;", reason: '需要前置：提供 fMP4 初始化段与媒体片段路径（服务端可读）' };
  if (lower.startsWith('read_') || lower.startsWith('glob') || lower.startsWith('parquet') || lower.startsWith('sniff')) {
    return { sql: "SELECT * FROM " + name + "('/path/to/input') LIMIT 3;", reason: '需要前置：提供输入文件路径（服务端可读）' };
  }
  if (lower === 'hyleon_functions') {
    return { sql: 'SELECT name, state FROM hyleon_functions() ORDER BY name;', reason: '需要前置：先 CREATE FUNCTION 声明函数后执行' };
  }
  if (lower.startsWith('hyleon_') || lower.startsWith('lance_') || lower.startsWith('secret')) {
    return { sql: "SELECT * FROM " + name + "('/path/to/dataset') LIMIT 3;", reason: '需要前置：注册/挂载数据集或扩展后执行' };
  }
  if (/(^|_)enum/.test(lower)) {
    return { sql: "SELECT " + name + "('a'::my_enum);", reason: '需要前置：先 CREATE TYPE my_enum AS ENUM (\'a\', \'b\')' };
  }
  if (lower === 'nextval' || lower === 'currval' || lower === 'setval') {
    return { sql: "SELECT " + name + "('analytics.public.events_seq');", reason: '需要前置：先 CREATE SEQUENCE analytics.public.events_seq' };
  }
  if (lower === 'error') {
    return { sql: "SELECT error('manual failure');", reason: '该函数按设计抛出错误，用于测试错误路径' };
  }
  if (lower.includes('sleep') || lower.includes('refresh')) {
    return { sql: 'SELECT ' + name + '();', reason: '需要前置：该函数有副作用，只在明确授权的实例上执行' };
  }
  const candidates = exampleCandidates(name, entries);
  if (candidates.length > 0) return { sql: candidates[0], reason: '需要前置：外部数据源、扩展或模型服务' };
  return { sql: 'SELECT ' + name + '();', reason: '需要前置：外部数据源、扩展或模型服务' };
}

// Curated examples for function names whose default template cannot produce a
// deterministic result on an empty instance: they need an input file, a sequence, an
// enum type, a subquery argument or a recording generated first. Each entry runs a
// short idempotent setup (database, schema, sequence or input files) before the
// documented statement; only the documented statement's output is recorded.
//
// Paths are fixed at /tmp/hyleon-example/functions/... so the examples in the manual
// can be executed verbatim after running the same setup.
const CURATED_SETUP_SQL = [
  'CREATE DATABASE IF NOT EXISTS analytics;',
  "USE analytics;",
  'CREATE SCHEMA IF NOT EXISTS analytics.public;',
  'CREATE SEQUENCE IF NOT EXISTS analytics.public.events_seq;',
  "CREATE TYPE IF NOT EXISTS mood AS ENUM ('happy', 'sad');",
  'DROP TABLE IF EXISTS analytics.public.events;',
  'PURGE TABLE IF EXISTS analytics.public.events;',
  'CREATE TABLE analytics.public.events (id BIGINT, label VARCHAR, embedding FLOAT[2], text VARCHAR);',
  "INSERT INTO analytics.public.events VALUES (1, 'created', [0.1, 0.2]::FLOAT[2], 'puppy runs'), (2, 'processed', [0.9, 0.1]::FLOAT[2], 'kitten sleeps');",
];

// CDR-encoded sensor payloads for the recording example: a 2x1 mono8 image (frame id
// "cam") and an IMU sample with a 0.1 rad/s yaw rate and 9.81 m/s^2 gravity. Both are
// encoded as 0x0001 encapsulation + aligned little-endian fields, matching the
// schema names listed next to them in the COPY below.
const CDR_IMAGE_HEX = '0001000000000000000000000400000063616d000100000002000000060000006d6f6e6f3800000002000000020000007f7f';
const CDR_IMU_HEX =
  '00010000000000000000000004000000696d7500000000000000000000000000000000000000000000000000000000000000f03f000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000009a9999999999b93f000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001f85eb51b89e2340000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000';

function writeMcap(options, file, sql) {
  const result = runSql(options, sql + " TO '" + EXAMPLE_DIR + "/" + file + "' (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon');");
  if (!result.ok) console.error('warning: could not write example MCAP file ' + file + ' (' + result.error + ')');
}

function prepareExampleFixtures(options) {
  fs.mkdirSync(EXAMPLE_DIR, { recursive: true });
  for (const [name, relative] of Object.entries(MEDIA_SOURCES)) {
    const source = path.join(repoRoot, relative);
    if (fs.existsSync(source)) fs.copyFileSync(source, path.join(EXAMPLE_DIR, name));
  }
  fs.writeFileSync(path.join(EXAMPLE_DIR, 'events.csv'), 'id,label\n1,created\n2,processed\n');
  fs.writeFileSync(path.join(EXAMPLE_DIR, 'events.json'), '{"id": 1, "label": "created"}\n{"id": 2, "label": "processed"}\n');
  fs.writeFileSync(path.join(EXAMPLE_DIR, 'events.ndjson'), '{"id": 1, "label": "created"}\n{"id": 2, "label": "processed"}\n');
  const parquet = runSql(options, "COPY (SELECT 1 AS id, 'created' AS label UNION ALL SELECT 2, 'processed') TO '" + EXAMPLE_DIR + "/events.parquet' (FORMAT parquet);");
  if (!parquet.ok) console.error('warning: could not write example parquet file (' + parquet.error + ')');
  const mcapSelect =
    "COPY (SELECT c.topic, from_hex(c.payload_hex)::BLOB AS data, (i * 1000000)::BIGINT AS log_time_ns, (i + 1)::BIGINT AS sequence, " +
    "c.schema_name, 'ros2msg' AS schema_encoding, 'schema'::BLOB AS schema_data, 'cdr' AS message_encoding ";
  writeMcap(
    options,
    'episode.mcap',
    mcapSelect +
      "FROM (VALUES ('/camera/image_raw', 'sensor_msgs/msg/Image', '" + CDR_IMAGE_HEX + "', 2), ('/imu/data', 'sensor_msgs/msg/Imu', '" + CDR_IMU_HEX + "', 2)) c(topic, schema_name, payload_hex, messages) " +
      'CROSS JOIN generate_series(0, 1) t(i) WHERE i < c.messages)'
  );
  // Image-only recording: six 2x1 mono8 frames at 1 fps, used by mcap_images and the
  // mcap_images_fmp4_* encoder functions.
  writeMcap(
    options,
    'frames.mcap',
    mcapSelect +
      "FROM (VALUES ('/camera/image_raw', 'sensor_msgs/msg/Image', '" + CDR_IMAGE_HEX + "')) c(topic, schema_name, payload_hex) " +
      'CROSS JOIN generate_series(0, 5) t(i))'
  );
  writeMcap(
    options,
    'imu.mcap',
    mcapSelect +
      "FROM (VALUES ('/imu/data', 'sensor_msgs/msg/Imu', '" + CDR_IMU_HEX + "')) c(topic, schema_name, payload_hex) " +
      'CROSS JOIN generate_series(0, 0) t(i))'
  );
  for (const sql of CURATED_SETUP_SQL) {
    const result = runSql(options, sql);
    if (!result.ok) console.error('warning: curated setup failed (' + sql + '): ' + result.error);
  }
}

const CURATED_EXAMPLES = {
  // Enum-typed arguments: one enum type created by the setup above.
  enum_first: "SELECT enum_first(NULL::mood) AS first_value;",
  enum_last: "SELECT enum_last(NULL::mood) AS last_value;",
  enum_range: "SELECT enum_range(NULL::mood) AS values;",
  enum_code: "SELECT enum_code('happy'::mood) AS code;",
  enum_range_boundary: "SELECT enum_range_boundary('happy'::mood, 'sad'::mood) AS values;",
  // Sequence state: the sequence is created by the setup above.
  nextval: "SELECT nextval('analytics.public.events_seq') AS next_value;",
  currval: "SELECT setval('analytics.public.events_seq', 5);\nSELECT currval('analytics.public.events_seq') AS current_value;",
  setval: "SELECT setval('analytics.public.events_seq', 100) AS value;",
  // Table functions that take a subquery instead of a table name.
  summary: 'SELECT * FROM summary((SELECT 1 AS a, 2 AS b)) AS s;',
  // Fixture table created by CURATED_SETUP_SQL: query_table, retrieval and the
  // introspection helpers all read the same two rows.
  query_table: "SELECT * FROM query_table('analytics.public.events') ORDER BY id;",
  lance_vector_search:
    "SELECT id, _distance FROM lance_vector_search('analytics.public.events', 'embedding', [0.1, 0.2]::FLOAT[2], k => 2) ORDER BY _distance, id;",
  lance_fts:
    "SELECT id, _score FROM lance_fts('analytics.public.events', 'text', 'puppy', k => 2) ORDER BY _score DESC, id;",
  lance_hybrid_search:
    "SELECT id, _hybrid_score FROM lance_hybrid_search('analytics.public.events', 'embedding', [0.1, 0.2]::FLOAT[2], 'text', 'puppy', k => 3) ORDER BY id;",
  hyleon_functions: 'SELECT name, state FROM hyleon_functions() ORDER BY name;',
  ai_refresh_config: 'SELECT ai_refresh_config();',
  json_serialize_plan: "SELECT json_serialize_plan('SELECT 1 AS a') AS plan;",
  variant_bytes_to_variant:
    "WITH t AS (SELECT variant_to_parquet_variant('1'::JSON::VARIANT)::STRUCT(metadata BLOB, value BLOB) AS pv) SELECT variant_bytes_to_variant(pv.metadata || pv.value) AS value FROM t;",
  // Video sampling: the frames input supplies the columns the sampler reads.
  segment_frames:
    "SELECT * FROM segment_frames((SELECT 'ep1' AS episode_id, 1 AS channel_id, i::BIGINT AS frame_index, (i / 2)::INTEGER AS gop_index, (i % 2)::INTEGER AS frame_index_in_gop, (i * 100000000)::BIGINT AS log_time_ns, 10.0::DOUBLE AS nominal_fps FROM generate_series(0, 5) t(i)), 'ep1', 1, 0, 1000000000, 0.0::DOUBLE, 10, 5.0::DOUBLE) ORDER BY ord;",
  // Aggregate helpers that need state input or a map.
  switch: "SELECT switch('a', MAP {'a': 'x'}, 'z') AS result;",
  union_extract: "SELECT union_extract(union_value(a := 3), 'a') AS result;",
  reservoir_quantile: 'SELECT reservoir_quantile(v, 0.5, 128) AS result FROM (VALUES (1.0), (2.0), (3.0)) t(v);',
  variant_group_object: "SELECT variant_group_object(key, value) AS result FROM (VALUES ('a', '1'::VARIANT)) t(key, value);",
  set_config: "SELECT set_config('jit', 'false', true) AS result;",
  fill: 'SELECT fill(usage) OVER (PARTITION BY customer ORDER BY d) AS fill_usage FROM (VALUES (\'c1\', 1, 10.0), (\'c1\', 2, NULL), (\'c2\', 1, 5.0)) t(customer, d, usage) ORDER BY customer, d;',
  // File readers: the fixture files are written by prepareExampleFixtures above.
  glob: "SELECT * FROM glob('" + EXAMPLE_DIR + "/*.csv') ORDER BY file;",
  read_blob: "SELECT filename, size FROM read_blob('" + EXAMPLE_DIR + "/events.csv');",
  read_text: "SELECT filename, size FROM read_text('" + EXAMPLE_DIR + "/events.csv');",
  read_csv: "SELECT * FROM read_csv('" + EXAMPLE_DIR + "/events.csv', header = true) ORDER BY id;",
  read_csv_auto: "SELECT * FROM read_csv_auto('" + EXAMPLE_DIR + "/events.csv') ORDER BY id;",
  read_json: "SELECT * FROM read_json('" + EXAMPLE_DIR + "/events.json') ORDER BY id;",
  read_json_auto: "SELECT * FROM read_json_auto('" + EXAMPLE_DIR + "/events.json') ORDER BY id;",
  read_ndjson: "SELECT * FROM read_ndjson('" + EXAMPLE_DIR + "/events.ndjson') ORDER BY id;",
  read_ndjson_auto: "SELECT * FROM read_ndjson_auto('" + EXAMPLE_DIR + "/events.ndjson') ORDER BY id;",
  read_json_objects: "SELECT * FROM read_json_objects('" + EXAMPLE_DIR + "/events.json') ORDER BY json->>'id';",
  read_json_objects_auto: "SELECT * FROM read_json_objects_auto('" + EXAMPLE_DIR + "/events.json') ORDER BY json->>'id';",
  read_ndjson_objects: "SELECT * FROM read_ndjson_objects('" + EXAMPLE_DIR + "/events.ndjson') ORDER BY json->>'id';",
  read_single_csv_file: "SELECT * FROM read_single_csv_file('" + EXAMPLE_DIR + "/events.csv') ORDER BY id;",
  read_single_json_file: "SELECT * FROM read_single_json_file('" + EXAMPLE_DIR + "/events.json') ORDER BY id;",
  read_parquet: "SELECT * FROM read_parquet('" + EXAMPLE_DIR + "/events.parquet') ORDER BY id;",
  read_single_parquet_file: "SELECT * FROM read_single_parquet_file('" + EXAMPLE_DIR + "/events.parquet') ORDER BY id;",
  parquet_scan: "SELECT * FROM parquet_scan('" + EXAMPLE_DIR + "/events.parquet') ORDER BY id;",
  parquet_file_metadata: "SELECT file_name, num_rows, num_row_groups FROM parquet_file_metadata('" + EXAMPLE_DIR + "/events.parquet');",
  parquet_metadata: "SELECT row_group_id, row_group_num_rows, path_in_schema, stats_min, stats_max FROM parquet_metadata('" + EXAMPLE_DIR + "/events.parquet') ORDER BY path_in_schema;",
  parquet_bloom_probe: "SELECT row_group_id, bloom_filter_excludes FROM parquet_bloom_probe('" + EXAMPLE_DIR + "/events.parquet', 'label', 'created');",
  parquet_kv_metadata: "SELECT key, value FROM parquet_kv_metadata('" + EXAMPLE_DIR + "/events.parquet');",
  sniff_csv: "SELECT Delimiter, HasHeader, Columns FROM sniff_csv('" + EXAMPLE_DIR + "/events.csv');",
  // Media decoders: the samples ship with the repository (copied by prepareExampleFixtures).
  video_probe: "SELECT stream_index, codec, width, height, fps FROM video_probe('" + EXAMPLE_DIR + "/init.mp4');",
  decode_h264_all: "SELECT array_length(decode_h264_all(b.content), 1) AS frame_count FROM read_blob('" + EXAMPLE_DIR + "/frames.h264') b;",
  decode_h264_frame: "SELECT octet_length(decode_h264_frame(b.content, 0)) AS frame_bytes FROM read_blob('" + EXAMPLE_DIR + "/frames.h264') b;",
  decode_h264_frames: "SELECT array_length(decode_h264_frames(b.content, [0, 1]), 1) AS frame_count FROM read_blob('" + EXAMPLE_DIR + "/frames.h264') b;",
  decode_fmp4_frame: "SELECT octet_length(decode_fmp4_frame(i.content, f.content, 0)) AS frame_bytes FROM read_blob('" + EXAMPLE_DIR + "/init.mp4') i, read_blob('" + EXAMPLE_DIR + "/fragment.m4s') f;",
  decode_fmp4_frames: "SELECT array_length(decode_fmp4_frames(i.content, f.content, [0, 1]), 1) AS frame_count FROM read_blob('" + EXAMPLE_DIR + "/init.mp4') i, read_blob('" + EXAMPLE_DIR + "/fragment.m4s') f;",
  // MCAP readers: the recording is written by prepareExampleFixtures above.
  mcap_episode: "SELECT mcap_profile, mcap_library, recording_start_time_ns, recording_end_time_ns FROM mcap_episode('" + EXAMPLE_DIR + "/episode.mcap');",
  mcap_channels: "SELECT channel_id, topic, message_encoding FROM mcap_channels('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY channel_id;",
  mcap_schemas: "SELECT schema_id, name, encoding FROM mcap_schemas('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY schema_id;",
  mcap_topics: "SELECT topic, schema_name, message_count FROM mcap_topics('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY topic;",
  mcap_messages: "SELECT topic, sequence, log_time_ns, octet_length(data) AS data_bytes FROM mcap_messages('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY topic, sequence;",
  mcap_images: "SELECT source_topic, image_index, width, height, encoding FROM mcap_images('" + EXAMPLE_DIR + "/frames.mcap') ORDER BY source_topic, image_index;",
  mcap_poses: "SELECT source_topic, pose_index FROM mcap_poses('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY source_topic;",
  mcap_imu_samples: "SELECT source_topic, sample_index, linear_acceleration_z FROM mcap_imu_samples('" + EXAMPLE_DIR + "/imu.mcap') ORDER BY source_topic, sample_index;",
  mcap_camera_infos: "SELECT source_topic, camera_index FROM mcap_camera_infos('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY source_topic;",
  mcap_compressed_images: "SELECT source_topic, image_index FROM mcap_compressed_images('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY source_topic;",
  mcap_access_units: "SELECT source_topic, frame_index FROM mcap_access_units('" + EXAMPLE_DIR + "/episode.mcap') ORDER BY source_topic;",
  mcap_video_tracks: "SELECT source_topic, frame_id FROM mcap_video_tracks('" + EXAMPLE_DIR + "/episode.mcap', 16) ORDER BY source_topic;",
  mcap_video_frames: "SELECT source_topic, frame_index FROM mcap_video_frames('" + EXAMPLE_DIR + "/episode.mcap', 16) ORDER BY source_topic;",
  mcap_video_gops: "SELECT source_topic, gop_index FROM mcap_video_gops('" + EXAMPLE_DIR + "/episode.mcap', 16) ORDER BY source_topic;",
  mcap_images_fmp4_init: "SELECT source_topic, width, height, pixel_format, init_bytes FROM mcap_images_fmp4_init('" + EXAMPLE_DIR + "/frames.mcap', 3);",
  mcap_images_fmp4_gops: "SELECT source_topic, gop_index, image_count, width, height, pixel_format FROM mcap_images_fmp4_gops('" + EXAMPLE_DIR + "/frames.mcap', 3) ORDER BY gop_index;",
  mcap_images_fmp4_frames: "SELECT source_topic, image_index, gop_index, index_in_gop, width, height FROM mcap_images_fmp4_frames('" + EXAMPLE_DIR + "/frames.mcap', 3) ORDER BY image_index;",
  // Parquet metadata readers: the fixture file is written by prepareExampleFixtures above.
  // The schema projection keeps only the data columns (the nested root row has no type)
  // so the measured output names the file's columns, not the storage engine's root node.
  parquet_schema:
    "SELECT name, type, num_children FROM parquet_schema('" + EXAMPLE_DIR + "/events.parquet') WHERE type IS NOT NULL ORDER BY name;",
  parquet_full_metadata:
    "SELECT parquet_file_metadata[1].num_rows AS num_rows, parquet_file_metadata[1].num_row_groups AS row_groups FROM parquet_full_metadata('" + EXAMPLE_DIR + "/events.parquet');",
  // Histogram table function: the fixture table from CURATED_SETUP_SQL has ids 1 and 2.
  histogram_values: "SELECT * FROM histogram_values('analytics.public.events', id, bin_count := 2);",
  // JSON table functions: the generic template feeds an empty JSON value, which makes
  // every row-producing function return zero rows; use a small document instead.
  json_each: 'SELECT key, value FROM json_each(\'{"a": 1, "b": 2}\'::JSON) ORDER BY key;',
  jsonb_array_elements: 'SELECT value FROM jsonb_array_elements([1, 2]::JSON) ORDER BY value;',
  // Aggregate state helpers: an exported `sum` state is the input the templates cannot synthesize.
  combine:
    "SELECT finalize(combine((SELECT sum(x) EXPORT_STATE FROM (VALUES (1), (2)) t(x)), (SELECT sum(x) EXPORT_STATE FROM (VALUES (3)) t(x)))) AS total;",
  combine_aggr: "SELECT finalize(combine_aggr((SELECT sum(x) EXPORT_STATE FROM (VALUES (1), (2)) t(x)))) AS total;",
  finalize: "SELECT finalize((SELECT sum(x) EXPORT_STATE FROM (VALUES (1), (2)) t(x))) AS total;",
};

function main() {
  const options = parseArgs(process.argv.slice(2));
  if (!fs.existsSync(SNAPSHOT)) throw new Error('missing snapshot ' + SNAPSHOT);
  const raw = JSON.parse(fs.readFileSync(SNAPSHOT, 'utf8'));
  const rawFunctions = Array.isArray(raw.functions) ? raw.functions : [];
  const rawByName = new Map();
  for (const entry of rawFunctions) {
    const name = text(entry.function_name);
    if (name === '') continue;
    if (!rawByName.has(name)) rawByName.set(name, []);
    rawByName.get(name).push({
      examples: asArray(entry.examples),
      signatureParameters: asArray(entry.parameter_types),
      varargs: text(entry.varargs),
      returnType: text(entry.return_type),
      functionType: text(entry.function_type) || 'scalar',
      macroDefinition: text(entry.macro_definition),
      hasSideEffects: entry.has_side_effects === true || String(entry.has_side_effects).toLowerCase() === 'true',
    });
  }
  const documented = new Map();
  let model = null;
  try {
    model = buildFunctions();
  } catch (error) {
    console.error('warning: functions model unavailable (' + error.message + '); reusing signatures from the previous function-examples.json');
  }
  if (model && model.status === 'ok') {
    for (const category of model.categories) {
      for (const entry of category.functions) {
        if (!documented.has(entry.name)) documented.set(entry.name, { signatures: [], categories: new Set() });
        const item = documented.get(entry.name);
        for (const signature of entry.signatures || []) {
          item.signatures.push({
            parameters: signature.signatureParameters || [],
            return_type: signature.returnType || '',
            function_type: signature.functionType || 'scalar',
            varargs: '',
            alias_of: signature.aliasOf || '',
            description: signature.description || '',
          });
        }
        item.categories.add(category.id);
      }
    }
  } else if (fs.existsSync(OUTPUT)) {
    const previous = JSON.parse(fs.readFileSync(OUTPUT, 'utf8')).functions || {};
    for (const [name, record] of Object.entries(previous)) {
      documented.set(name, {
        signatures: (record.signatures || []).map((signature) => ({
          parameters: signature.parameters || [],
          return_type: signature.return_type || '',
          function_type: signature.function_type || 'scalar',
          varargs: signature.varargs || '',
          alias_of: signature.alias_of || '',
          description: signature.description || '',
        })),
        categories: new Set(),
      });
    }
  } else {
    throw new Error('functions model is unavailable and no previous function-examples.json exists');
  }
  let names = [...documented.keys()].sort((a, b) => a.localeCompare(b));
  if (options.only.length > 0) names = names.filter((name) => options.only.some((needle) => name.includes(needle)));
  if (options.limit > 0) names = names.slice(0, options.limit);
  prepareExampleFixtures(options);
  const functions = {};
  const totals = { names: 0, ok: 0, needs_input: 0, no_example: 0, signatures: 0, no_example_reasons: {}, needs_input_reasons: {} };
  let index = 0;
  for (const name of names) {
    index += 1;
    const item = documented.get(name);
    const signatures = item.signatures.filter(
      (signature, position, all) =>
        all.findIndex((other) => JSON.stringify(other.parameters || []) === JSON.stringify(signature.parameters || [])) === position
    );
    totals.signatures += signatures.length;
    totals.names += 1;
    const rawEntries = rawByName.get(name) || [];
    const modelEntries = signatures.map((signature) => ({
      examples: [],
      signatureParameters: signature.parameters,
      varargs: '',
      returnType: signature.return_type,
      functionType: signature.function_type,
      macroDefinition: '',
      hasSideEffects: false,
    }));
    const entries = [...rawEntries, ...modelEntries].sort(
      (left, right) => (left.signatureParameters || []).length - (right.signatureParameters || []).length
    );
    let record = null;
    let lastError = '';
    let candidates = [];
    // Curated examples come first: they are the deterministic statements for names the
    // generic templates cannot measure (needs an input file, enum, sequence or subquery).
    const curated = CURATED_EXAMPLES[name];
    if (curated !== undefined) {
      const result = runSql(options, curated);
      if (result.ok && result.output !== '' && !/duckdb|\bLance\b/i.test(result.output)) {
        record = { signatures, example: curated, output: result.output, format: 'psql', status: 'ok', deterministic: !VOLATILE_NAMES.test(name) };
      } else {
        lastError = result.ok ? '输出为空或包含产品禁用字面量' : result.error;
        console.error('warning: curated example for ' + name + ' failed: ' + lastError);
      }
    }
    const blocked =
      (entries.some((entry) => entry.hasSideEffects) && BLOCKED_SIDE_EFFECTS.test(name)) || NO_EXAMPLE_PATTERN.test(name);
    if (!record && !blocked) {
      candidates = exampleCandidates(name, entries);
      for (const sql of candidates) {
        const result = runSql(options, sql);
        if (result.ok && !/duckdb|\bLance\b/i.test(result.output)) {
          record = { signatures, example: sql, output: result.output, format: 'psql', status: 'ok', deterministic: !VOLATILE_NAMES.test(name) };
          break;
        }
        if (result.ok) lastError = '输出包含产品禁用字面量';
        lastError = result.error;
      }
    }
    if (!record) {
      let reason;
      if (blocked) {
        reason = entries.some((entry) => entry.hasSideEffects)
          ? '函数有副作用，不在共享实例上执行'
          : '需要外部数据源或扩展，无法在隔离实例安全执行';
      } else if (candidates.length === 0) {
        reason = '参数类型无法安全合成';
      } else if (/needs an ENUM|ENUM as an argument/i.test(lastError)) {
        reason = '需要枚举类型参数';
      } else if (/AGGREGATE_STATE/i.test(lastError)) {
        reason = '需要聚合状态输入';
      } else if (/must be a constant/i.test(lastError)) {
        reason = '参数必须是常量表达式';
      } else if (/Malformed JSON|JSON/i.test(lastError) && /from_json|json_/i.test(name)) {
        reason = '需要合法 JSON 输入';
      } else if (/Table with name|does not exist/i.test(lastError)) {
        reason = '表函数需要数据源';
      } else if (/No function matches/i.test(lastError)) {
        reason = '参数类型无法合成';
      } else {
        reason = '执行失败: ' + lastError;
      }
      const needsInput =
        blocked ||
        reason === '表函数需要数据源' ||
        /^(ai_|mcap_|video_|decode_|read_|write_|glob|parquet|sniff|hyleon_|lance_|secret)/i.test(name) ||
        /IO Error|Cannot open file|No such file|not found|Cannot measure|fMP4|decoder|AI functions require a model|prompt template|ai_model|ai_provider/i.test(lastError);
      if (needsInput) {
        const input = needsInputExample(name, entries);
        record = { signatures, example: input.sql, output: '', format: 'psql', status: 'needs-input', error: input.reason, deterministic: !VOLATILE_NAMES.test(name) };
        totals.needs_input += 1;
        totals.needs_input_reasons[input.reason] = (totals.needs_input_reasons[input.reason] || 0) + 1;
      } else {
        const input = candidates.length > 0 ? candidates[0] : 'SELECT ' + name + '();';
        record = {
          signatures,
          example: input,
          output: '',
          format: 'psql',
          status: 'needs-input',
          error: '需要前置：' + reason,
          deterministic: !VOLATILE_NAMES.test(name),
        };
        totals.needs_input += 1;
        const key = '需要前置：' + reason;
        totals.needs_input_reasons[key] = (totals.needs_input_reasons[key] || 0) + 1;
      }
    }
    if (record.status === 'ok') totals.ok += 1;
    functions[name] = record;
    if (index % 100 === 0) console.log('progress ' + index + '/' + names.length + ' ok=' + totals.ok + ' no-example=' + totals.no_example);
  }
  const document = {
    generated_by: 'reference_manual/site/scripts/build-function-examples.mjs',
    source: path.relative(repoRoot, SNAPSHOT),
    hyleon: raw.hyleon || null,
    duckdb_pin: raw.duckdb_pin || '',
    server: options.server,
    totals,
    functions,
  };
  fs.mkdirSync(path.dirname(options.out), { recursive: true });
  fs.writeFileSync(options.out, JSON.stringify(document, null, 2) + '\n');
  console.log('wrote ' + path.relative(repoRoot, options.out) + ': ' + totals.names + ' names, ' + totals.ok + ' ok, ' + totals.needs_input + ' needs-input, ' + totals.no_example + ' no-example');
  console.log('needs-input reasons: ' + JSON.stringify(totals.needs_input_reasons));
  console.log('no-example reasons: ' + JSON.stringify(totals.no_example_reasons));
  return 0;
}

try {
  process.exit(main());
} catch (error) {
  console.error('build-function-examples: ' + error.message);
  process.exit(1);
}
