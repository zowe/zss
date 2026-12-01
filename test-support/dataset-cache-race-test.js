#!/usr/bin/env node
/*
  This program and the accompanying materials are made available
  under the terms of the Eclipse Public License v2.0 which
  accompanies this distribution, and is available at
  https://www.eclipse.org/legal/epl-v20.html

  SPDX-License-Identifier: EPL-2.0

  Copyright Contributors to the Zowe Project.
*/

/*
 * dataset-cache-race-test.js  -  do concurrent dataset requests corrupt the
 * state the dataset services share?
 *
 * WHY: /datasetMetadata and /VSAMdatasetContents run every request in its own
 * subtask, and all requests share one cache each (service->userPointer). Before
 * the fix neither cache had a lock:
 *
 *   /datasetMetadata/hlq   the HLQ cache. A refresh (?updateCache=true) freed
 *                          every cached entry and parmblock at the START, kept
 *                          the pointer to the freed set while it re-queried the
 *                          catalog, and only stored the new set at the END. A
 *                          reader in that window read freed memory, and two
 *                          refreshes freed the same entries twice. The free
 *                          loop also indexed the 29-element parmblock array by
 *                          entry count, which reads past it when the catalog
 *                          returns more than 29 HLQ entries.
 *   /VSAMdatasetContents   the table of open ACBs. Requests for one dataset and
 *                          user share one ACB, RPL and cursor, nothing stopped
 *                          them using it at the same time, and ?closeAfter=true
 *                          freed the entry (and, on an already-open ACB, its key
 *                          twice) while another request could still hold it.
 *
 * WHAT IT DECIDES: it drives those endpoints the way that exposes the races and
 * records every failure signature it can see from outside: a transport error, a
 * timeout, a response cut short, a non-200 status, a body that is not the JSON
 * the endpoint produces, a dataset list that changes between responses when the
 * catalog did not, and ABEND lines in the ZSS log ("httpserver: ABEND ... averted
 * when handling ..." is how ZSS reports a recovered abend).
 *
 * THE FIX leaves one mark that is visible from outside, and the VSAM cases look
 * for it: a request that finds the dataset in use by another request is refused
 * with 429 and "Dataset is in use by another request". The old build served
 * every one of them, on a shared cursor.
 *
 * READ THE RESULT WITH CARE. Races are probabilistic, and freed memory on z/OS is
 * usually still mapped, so a use-after-free can go unnoticed. A run that sees a
 * failure is evidence. A run that sees none is only absence of evidence, which
 * is why the VSAM cases also need the 429 before the run reports success, and
 * why this is meant to be run through the A/B driver, where the old build is
 * expected to fail or fall short and the new one to pass:
 *
 *   exit 0  no failure seen (and, with --vsam, the busy refusal was seen)
 *   exit 1  a failure signature was seen: the defect is present
 *   exit 2  the run proves nothing: authentication failed, a sanity request
 *           failed, or the contention the VSAM cases need never happened
 *
 * CASES
 *
 *   hlq: plain GET                       sanity, the endpoint works at all
 *   hlq: refresh twice, one client       no concurrency; the old out-of-bounds
 *                                        free is reachable here when there are
 *                                        more than 29 HLQ entries
 *   hlq: refreshes vs readers            the race: --writers refreshes started
 *                                        together and --readers plain GETs
 *                                        spread across the refresh, --rounds times
 *   hlq: plain GET afterwards            the server and the cache still work
 *   vsam: GET                            sanity, needs --vsam
 *   vsam: closeAfter on an open ACB      no concurrency; the old double free
 *   vsam: parallel GETs                  --readers GETs at once, one dataset and
 *                                        user, from a cold cache: the fix lets
 *                                        one open the ACB and refuses the rest
 *   vsam: parallel GET and closeAfter    the same with closeAfter mixed in
 *   vsam: served again when quiet        no claim was left behind (a leaked claim
 *                                        would refuse this dataset for good)
 *
 * It only reads: GETs, and a refresh of the HLQ cache. It never POSTs, PUTs or
 * DELETEs, and it does not modify any dataset.
 *
 * Needs a running test ZSS with a working ZIS, and a VSAM dataset the userid can
 * read for the VSAM cases. A dataset with many records makes the contention
 * longer, but the cold-open race does not need one. Bring a server up with the
 * shared harness in test-support/ (see its README), then:
 *
 *   node test-support/dataset-cache-race-test.js --user MYUSER --vsam MY.TEST.KSDS
 *
 * To show the before-and-after against two builds, let the shared driver handle
 * the swap and the identity checks. It exports ZSS_TEST_ADDR, ZSS_TEST_PORT,
 * ZSS_TEST_USERID and ZSS_TEST_LOG, which are the defaults here. The password is
 * prompted for once per run, so twice:
 *
 *   test-support/zss-test compare --before bin/zssServer64.old \
 *                                 --after  bin/zssServer64.new \
 *                             -- node test-support/dataset-cache-race-test.js \
 *                                     --vsam MY.TEST.KSDS
 *
 * The catalog should be quiet while this runs. A dataset or HLQ created in the
 * middle changes the list legitimately and is reported as a difference.
 *
 * SAFETY: refuses port 7557, the shared production ZSS on the Marist box.
 */

'use strict';

const https = require('node:https');
const http = require('node:http');
const fs = require('node:fs');

/* Keystrokes written as escapes, as in ras-rbac-test.js, so no reviewer has to
   find a literal control byte in the source. */
const KEY_ENTER = new Set(['\r', '\n', '\u0004']);  /* return, newline, Ctrl-D */
const KEY_INTERRUPT = '\u0003';                      /* Ctrl-C */
const KEY_ERASE = new Set(['\u007f', '\b']);         /* DEL, backspace */

const PRODUCTION_PORT = 7557;
const HLQ_PATH = '/datasetMetadata/hlq';
const VSAM_PATH = '/VSAMdatasetContents/';
/* hlqFirstChar[] in c/datasetjson.c: one csiResults element per HLQ first character */
const HLQ_FIRST_CHAR_COUNT = 29;
/* The refusal the fix sends, from c/datasetjson.c */
const BUSY_REASON = 'in use by another request';
const MAX_BODY = 64 * 1024 * 1024;
const MAX_PROBLEMS_SHOWN = 8;

const cfg = {
  host: '127.0.0.1', port: 17557, tls: true,
  user: null, pass: null,
  vsam: null, log: null, only: null,
  readers: 8, writers: 2, rounds: 5, staggerMs: 25,
  timeout: 120000, force: false,
};

function usage() {
  console.log([
    'dataset-cache-race-test.js - do concurrent dataset requests corrupt shared state?',
    '',
    '  --user <id>      userid for Basic auth; the password is prompted, never on the',
    '                   command line. Default: ZSS_TEST_USERID',
    '  --vsam <dsn>     a VSAM dataset to read, for the VSAM cases (skipped without it)',
    '  --only hlq|vsam  run one group of cases',
    '  --readers <n>    plain requests per racing round, default 8 (1-100)',
    '  --writers <n>    simultaneous HLQ refreshes per round, default 2 (1-10)',
    '  --rounds <n>     racing rounds per case, default 5 (1-1000)',
    '  --stagger <ms>   spacing between the requests of a round, default 25 (0-5000)',
    '  --log <path>     ZSS log to search for recovered ABENDs. Default: ZSS_TEST_LOG',
    '  --host <h>       default ZSS_TEST_ADDR, else 127.0.0.1',
    '  --port <p>       default ZSS_TEST_PORT, else 17557 (7557 refused without --force)',
    '  --http           plain HTTP instead of TLS',
    '  --timeout <ms>   per-request budget, default 120000',
    '  --force          allow a port we would otherwise refuse',
    '',
    'Exit 0 = no failure seen, 1 = failure seen (defect present), 2 = proves nothing.',
  ].join('\n'));
}

/*
 * Check what comes off the command line before it reaches a socket, as the
 * other test drivers do: a mistyped port used to become NaN and the request went
 * somewhere unintended, and a hostname is held to the characters a hostname or
 * address literal can contain.
 */
function numberArg(name, raw, lo, hi) {
  const n = Number.parseInt(raw, 10);
  if (!Number.isInteger(n) || n < lo || n > hi) {
    console.error(name + ' takes an integer from ' + lo + ' to ' + hi + ', not "' + raw + '"');
    process.exit(2);
  }
  return n;
}

function hostArg(raw) {
  if (!/^[A-Za-z0-9.:_-]{1,253}$/.test(raw)) {
    console.error('--host takes a hostname or IP address, not "' + raw + '"');
    process.exit(2);
  }
  return raw;
}

/* The name goes into a URL path, so it is held to what a dataset name can be:
   qualifiers of 1-8 characters, 44 in all. */
function datasetArg(raw) {
  const dsn = raw.toUpperCase();
  if (dsn.length > 44 || !/^[A-Z0-9$@#-]{1,8}(\.[A-Z0-9$@#-]{1,8})*$/.test(dsn)) {
    console.error('--vsam takes a dataset name of up to 44 characters, not "' + raw + '"');
    process.exit(2);
  }
  return dsn;
}

/* Strip trailing CR and LF without a regex, and without trimEnd(), which would
   eat a trailing space that a password may legitimately have. */
function stripEol(str) {
  let end = str.length;
  while (end > 0 && (str[end - 1] === '\n' || str[end - 1] === '\r')) end--;
  return str.slice(0, end);
}

if (process.env.ZSS_TEST_ADDR) cfg.host = hostArg(process.env.ZSS_TEST_ADDR);
if (process.env.ZSS_TEST_PORT) cfg.port = numberArg('ZSS_TEST_PORT', process.env.ZSS_TEST_PORT, 1, 65535);
if (process.env.ZSS_TEST_USERID) cfg.user = process.env.ZSS_TEST_USERID;
if (process.env.ZSS_TEST_LOG) cfg.log = process.env.ZSS_TEST_LOG;

for (let i = 2; i < process.argv.length; i++) {
  const a = process.argv[i];
  const next = () => {
    const v = process.argv[++i];
    if (v === undefined) { console.error('missing value for ' + a); process.exit(2); }
    return v;
  };
  switch (a) {
    case '--user': cfg.user = next(); break;
    case '--vsam': cfg.vsam = datasetArg(next()); break;
    case '--only': {
      const v = next().toLowerCase();
      if (v !== 'hlq' && v !== 'vsam') { console.error('--only takes hlq or vsam'); process.exit(2); }
      cfg.only = v; break;
    }
    case '--readers': cfg.readers = numberArg('--readers', next(), 1, 100); break;
    case '--writers': cfg.writers = numberArg('--writers', next(), 1, 10); break;
    case '--rounds': cfg.rounds = numberArg('--rounds', next(), 1, 1000); break;
    case '--stagger': cfg.staggerMs = numberArg('--stagger', next(), 0, 5000); break;
    case '--log': cfg.log = next(); break;
    case '--host': cfg.host = hostArg(next()); break;
    case '--port': cfg.port = numberArg('--port', next(), 1, 65535); break;
    case '--http': cfg.tls = false; break;
    case '--timeout': cfg.timeout = numberArg('--timeout', next(), 1, 600000); break;
    case '--force': cfg.force = true; break;
    case '-h': case '--help': usage(); process.exit(0); break;
    default: console.error('unknown option: ' + a); usage(); process.exit(2);
  }
}
if (cfg.port === PRODUCTION_PORT && !cfg.force) {
  console.error('refusing port ' + PRODUCTION_PORT + ': that is the shared production ZSS on this box.');
  process.exit(2);
}
if (cfg.only === 'vsam' && !cfg.vsam) {
  console.error('--only vsam needs --vsam <dsn>');
  process.exit(2);
}

/*
 * Read a password without echoing it. Raw mode and our own line editing, so
 * nothing is written to the terminal and nothing redraws the prompt.
 */
function promptPassword(user) {
  return new Promise((resolve, reject) => {
    const stdin = process.stdin;
    process.stdout.write('password for ' + user + ' (not echoed): ');
    if (!stdin.isTTY) {
      /* Piped input: read a line, still without echoing anything ourselves. */
      let buf = '';
      stdin.setEncoding('utf8');
      stdin.on('data', (d) => { buf += d; });
      stdin.on('end', () => { process.stdout.write('\n'); resolve(stripEol(buf)); });
      return;
    }
    stdin.setRawMode(true);
    stdin.resume();
    stdin.setEncoding('utf8');
    let pw = '';
    const onKey = (ch) => {
      if (KEY_ENTER.has(ch)) {
        stdin.setRawMode(false);
        stdin.pause();
        stdin.removeListener('data', onKey);
        process.stdout.write('\n');
        resolve(pw);
      } else if (ch === KEY_INTERRUPT) {
        stdin.setRawMode(false);
        stdin.pause();
        stdin.removeListener('data', onKey);
        process.stdout.write('\n');
        reject(new Error('cancelled'));
      } else if (KEY_ERASE.has(ch)) {
        pw = pw.slice(0, -1);
      } else {
        pw += ch;
      }
    };
    stdin.on('data', onKey);
  });
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function snippet(text) {
  return String(text || '').replace(/\s+/g, ' ').slice(0, 120);
}

/*
 * One GET on its own connection, so a round of them really is concurrent and
 * not queued behind a keep-alive socket. Resolves with
 * {status, body, error, truncated}; never rejects.
 *
 * A response that is cut short is reported as an error and not as whatever
 * arrived. That is what a server dying in the middle of a chunked response looks
 * like, and the body so far would otherwise be parsed as if it were the answer.
 */
function request(path) {
  return new Promise((resolve) => {
    const lib = cfg.tls ? https : http;
    const headers = { Accept: '*/*', Connection: 'close' };
    if (cfg.user) {
      headers.Authorization = 'Basic ' + Buffer.from(cfg.user + ':' + (cfg.pass || '')).toString('base64');
    }
    const opts = { method: 'GET', hostname: cfg.host, port: cfg.port, path, headers, agent: false };
    if (cfg.tls) opts.rejectUnauthorized = false;

    let settled = false;
    const done = (v) => { if (!settled) { settled = true; clearTimeout(timer); resolve(v); } };
    /* The destination is what this tool is for: --host is held to the characters
       a hostname can contain, --port to 1-65535, and the shared production port
       is refused outright, all at parse time. */
    const req = lib.request(opts, (res) => {  // NOSONAR
      const chunks = [];
      let size = 0;
      let truncated = false;
      res.on('data', (d) => {
        if (size < MAX_BODY) { chunks.push(d); size += d.length; } else { truncated = true; }
      });
      res.on('end', () => done({
        status: res.statusCode, body: Buffer.concat(chunks).toString('utf8'), error: null, truncated,
      }));
      res.on('error', (e) => done({ status: res.statusCode, body: '', error: 'response error: ' + (e.code || e.message) }));
      res.on('close', () => {
        if (!res.complete) {
          done({ status: res.statusCode, body: '', error: 'connection closed before the response was complete' });
        }
      });
    });
    req.on('error', (e) => done({ status: null, body: '', error: 'request error: ' + (e.code || e.message) }));
    const timer = setTimeout(() => { req.destroy(); done({ status: null, body: '', error: 'timeout' }); }, cfg.timeout);
    req.end();
  });
}

/* Start every request at its own delay and wait for all of them */
function launch(specs) {
  return Promise.all(specs.map(async (spec) => {
    if (spec.delay) await sleep(spec.delay);
    return { spec, r: await request(spec.path) };
  }));
}

/*
 * The ZSS log. A recovered abend does not fail the request in a way the client
 * can always see, so the log is the other witness. It is optional: without a
 * readable log the run still looks at every response, and says that it did not
 * look here.
 */
const logState = { usable: false, offset: 0, why: '' };

function openLog() {
  if (!cfg.log) { logState.why = 'no log path given (--log, or ZSS_TEST_LOG)'; return; }
  try {
    const size = fs.statSync(cfg.log).size;
    const fd = fs.openSync(cfg.log, 'r');
    const head = Buffer.alloc(Math.min(size, 65536));
    fs.readSync(fd, head, 0, head.length, 0);
    fs.closeSync(fd);
    /* Every ZSS log starts with ZWES messages. If they do not read as text here
       the encoding is wrong, and a search that cannot find anything would read
       as a clean log. */
    if (!head.toString('utf8').includes('ZWES')) {
      logState.why = cfg.log + ' does not read as text here (encoding?), so it cannot be searched';
      return;
    }
    logState.offset = size;
    logState.usable = true;
  } catch (e) {
    logState.why = cfg.log + ': ' + (e.code || e.message);
  }
}

/* The lines the log gained since the last call that say an abend was averted */
function newAbendLines() {
  if (!logState.usable) return [];
  try {
    const size = fs.statSync(cfg.log).size;
    if (size < logState.offset) logState.offset = 0;   /* the log was replaced */
    if (size === logState.offset) return [];
    const fd = fs.openSync(cfg.log, 'r');
    const buf = Buffer.alloc(size - logState.offset);
    fs.readSync(fd, buf, 0, buf.length, logState.offset);
    fs.closeSync(fd);
    logState.offset = size;
    return buf.toString('utf8').split('\n')
      .filter((l) => /abend/i.test(l) && /averted/i.test(l))
      .map((l) => l.trim().slice(0, 200));
  } catch (e) {
    return [];
  }
}

/*
 * A case is a named tally. "problems" maps a message to how often it was seen,
 * and is what decides the verdict: a case with any problem is a failure seen.
 * A "sanity" case is different. If it has a problem the endpoint cannot be
 * exercised at all, which says nothing about races, so it makes the run
 * inconclusive and does not count as a defect.
 */
function newCase(name, sanity) {
  return { name, sanity: !!sanity, requests: 0, served: 0, refused: 0, problems: new Map(), notes: [] };
}

function addProblem(c, message) {
  c.problems.set(message, (c.problems.get(message) || 0) + 1);
}

/* assessment = {kind: 'served'|'busy'|'bad', problems: [...]} */
function tally(c, assessment, label) {
  c.requests++;
  if (assessment.kind === 'busy') c.refused++;
  else if (assessment.problems.length === 0) c.served++;
  for (const p of assessment.problems) addProblem(c, label ? '(' + label + ') ' + p : p);
}

function checkLog(c) {
  for (const line of newAbendLines()) addProblem(c, 'ZSS log: ' + line);
}

/* ---- the HLQ endpoint ---- */

function canonicalDatasets(j) {
  return j.datasets.map((d) => String(d.name) + '|' + String(d.type)).sort().join('\n');
}

/*
 * What a good /datasetMetadata/hlq response is: 200, valid JSON, one csiResults
 * element per HLQ first character, a datasets array. With a baseline, also the
 * same datasets as the baseline, because nothing here changes the catalog and a
 * reader that saw freed memory would not list the same names.
 */
function assessHlq(r, baseline) {
  const bad = (message) => ({ kind: 'bad', problems: [message], canon: null, count: 0 });
  if (r.error) return bad('transport failure: ' + r.error);
  if (r.status !== 200) return bad('HTTP ' + r.status + ': ' + snippet(r.body));
  if (r.truncated) return bad('response larger than the ' + MAX_BODY + ' byte limit of this test');
  let j;
  try {
    j = JSON.parse(r.body);
  } catch (e) {
    return bad('200 but the body is not valid JSON (' + r.body.length + ' characters)');
  }
  if (!j || !Array.isArray(j.csiResults) || j.csiResults.length !== HLQ_FIRST_CHAR_COUNT
      || !Array.isArray(j.datasets)) {
    return bad('200 but the body does not have csiResults and datasets as expected');
  }
  const canon = canonicalDatasets(j);
  const count = j.datasets.length;
  if (baseline && canon !== baseline.canon) {
    return { kind: 'bad', canon, count,
             problems: ['dataset list differs from the baseline (' + count + ' entries, baseline ' + baseline.count + ')'] };
  }
  return { kind: 'served', problems: [], canon, count };
}

async function runHlq(cases, ctx) {
  const sanity = newCase('hlq: plain GET', true);
  cases.push(sanity);
  const r0 = await request(HLQ_PATH);
  if (r0.status === 401) { ctx.authFailed = true; return; }
  const a0 = assessHlq(r0, null);
  tally(sanity, a0);
  if (a0.problems.length) {
    ctx.unusable.push('hlq: the plain GET failed, so the endpoint cannot be exercised here');
    return;
  }

  /* No concurrency. After this the cache holds a snapshot, and the second refresh
     frees it: with the old code that free loop ran off the end of the 29-element
     parmblock array whenever there were more than 29 entries. The first refresh
     also gives the freshest catalog to compare everything after it against. */
  const refresh = newCase('hlq: refresh twice, one client');
  cases.push(refresh);
  let baseline = { canon: a0.canon, count: a0.count };
  const ar1 = assessHlq(await request(HLQ_PATH + '?updateCache=true'), null);
  tally(refresh, ar1);
  if (ar1.canon !== null) baseline = { canon: ar1.canon, count: ar1.count };
  tally(refresh, assessHlq(await request(HLQ_PATH + '?updateCache=true'), baseline));
  if (baseline.count <= HLQ_FIRST_CHAR_COUNT) {
    refresh.notes.push('only ' + baseline.count + ' HLQ entries: the old out-of-bounds free needs more than '
                       + HLQ_FIRST_CHAR_COUNT + ', so this system cannot show it');
  }
  checkLog(refresh);

  /* The writers start together so they free the same cached set, and the readers
     are spread out so that some arrive while a refresh is still querying the
     catalog, which is the window in which the old code held a freed pointer. */
  const race = newCase('hlq: ' + cfg.writers + ' refreshes vs ' + cfg.readers + ' readers, x' + cfg.rounds);
  cases.push(race);
  for (let round = 0; round < cfg.rounds; round++) {
    const specs = [];
    for (let w = 0; w < cfg.writers; w++) {
      specs.push({ path: HLQ_PATH + '?updateCache=true', delay: 0, label: 'refresh' });
    }
    for (let i = 0; i < cfg.readers; i++) {
      specs.push({ path: HLQ_PATH, delay: (i + 1) * cfg.staggerMs, label: 'reader' });
    }
    const results = await launch(specs);  // NOSONAR rounds are sequential by design
    for (const { spec, r } of results) tally(race, assessHlq(r, baseline), spec.label);
    checkLog(race);
  }

  /* Let the server finish with the last round before asking for more */
  await sleep(500);
  const after = newCase('hlq: plain GET afterwards');
  cases.push(after);
  tally(after, assessHlq(await request(HLQ_PATH), baseline));
  checkLog(after);
  ctx.ranHlq = true;
}

/* ---- the VSAM endpoint ---- */

/*
 * What a good VSAM response is: 200 and, if the sanity request showed this
 * dataset answers with JSON, valid JSON. A 429 is good only where the case
 * allows it, and only with the reason the fix gives, because another 429 would
 * not be the fix refusing a busy dataset.
 */
function assessVsam(r, allowBusy, expectJson) {
  const bad = (message) => ({ kind: 'bad', problems: [message] });
  if (r.error) return bad('transport failure: ' + r.error);
  if (r.status === 429 && allowBusy) {
    if ((r.body || '').toLowerCase().includes(BUSY_REASON)) return { kind: 'busy', problems: [] };
    return bad('HTTP 429 but not for the expected reason: ' + snippet(r.body));
  }
  if (r.status !== 200) return bad('HTTP ' + r.status + ': ' + snippet(r.body));
  if (expectJson) {
    try {
      JSON.parse(r.body);
    } catch (e) {
      return bad('200 but the body is not valid JSON (' + r.body.length + ' characters)');
    }
  }
  return { kind: 'served', problems: [] };
}

/*
 * Close whatever ACB the user has cached for this dataset, so the next request
 * has to open one. closeAfter is the only way to do that. A 429 here only means
 * the previous round's requests are still finishing, because the client sees the
 * end of a response a moment before the server releases the dataset, so it is
 * retried. Anything else is a problem, reported against the case that needed it.
 */
async function closeCachedACB(c, path, expectJson) {
  for (let attempt = 0; attempt < 6; attempt++) {
    if (attempt > 0) await sleep(300);
    const r = await request(path + '?closeAfter=true');  // NOSONAR retry loop, sequential by design
    const a = assessVsam(r, true, expectJson);
    if (a.kind !== 'busy') { tally(c, a, 'setup'); return; }
  }
  addProblem(c, '(setup) still in use after 6 tries with no request outstanding');
}

async function runVsam(cases, ctx) {
  const path = VSAM_PATH + cfg.vsam;
  const sanity = newCase('vsam: GET', true);
  cases.push(sanity);
  const r0 = await request(path);
  if (r0.status === 401) { ctx.authFailed = true; return; }
  const a0 = assessVsam(r0, false, false);
  tally(sanity, a0);
  if (a0.problems.length) {
    ctx.unusable.push('vsam: the plain GET of ' + cfg.vsam + ' failed, so the endpoint cannot be exercised with it');
    return;
  }
  let expectJson = true;
  try {
    JSON.parse(r0.body);
  } catch (e) {
    expectJson = false;
    sanity.notes.push('the response is not valid JSON, so later responses are not checked for it');
  }

  /* No concurrency. The sanity GET left an ACB cached, so closeAfter now finds
     one already open. The old code freed that entry's key before using it again
     and freed it twice. Then the dataset has to open again. */
  const close = newCase('vsam: closeAfter on an open ACB');
  cases.push(close);
  tally(close, assessVsam(await request(path + '?closeAfter=true'), false, expectJson));
  tally(close, assessVsam(await request(path), false, expectJson));
  checkLog(close);

  /* From a cold cache, so every request misses and opens its own ACB at the same
     moment. The fix lets one add its ACB to the cache and refuses the others. */
  const parallel = newCase('vsam: ' + cfg.readers + ' parallel GETs, x' + cfg.rounds);
  cases.push(parallel);
  for (let round = 0; round < cfg.rounds; round++) {
    await closeCachedACB(parallel, path, expectJson);  // NOSONAR rounds are sequential by design
    const specs = [];
    for (let i = 0; i < cfg.readers; i++) specs.push({ path, delay: 0 });
    const results = await launch(specs);  // NOSONAR
    for (const { r } of results) tally(parallel, assessVsam(r, true, expectJson));
    checkLog(parallel);
    await sleep(300);
  }

  /* The same, with every third request closing the ACB when it is done, so entries
     are being freed while others are still looking for them. */
  const mix = newCase('vsam: parallel GET and closeAfter, x' + cfg.rounds);
  cases.push(mix);
  for (let round = 0; round < cfg.rounds; round++) {
    await closeCachedACB(mix, path, expectJson);  // NOSONAR
    const specs = [];
    for (let i = 0; i < cfg.readers; i++) {
      specs.push({ path: i % 3 === 2 ? path + '?closeAfter=true' : path, delay: 0 });
    }
    const results = await launch(specs);  // NOSONAR
    for (const { r } of results) tally(mix, assessVsam(r, true, expectJson));
    checkLog(mix);
    await sleep(300);
  }

  /* A claim that was never released would refuse this dataset for good. Give the
     server a moment to finish the last responses, then it must be served. */
  const quiet = newCase('vsam: served again when quiet');
  cases.push(quiet);
  let outcome = null;
  for (let attempt = 0; attempt < 6; attempt++) {
    await sleep(500);
    const a = assessVsam(await request(path), true, expectJson);  // NOSONAR
    if (a.kind === 'busy') { outcome = a; continue; }
    tally(quiet, a);
    outcome = null;
    break;
  }
  if (outcome) {
    quiet.requests++;
    addProblem(quiet, 'still refused as in use after every other request had finished: a claim was never released');
  }
  checkLog(quiet);
  ctx.ranVsam = true;
}

/* ---- reporting ---- */

function printTable(cases) {
  const width = Math.max(40, ...cases.map((c) => c.name.length)) + 2;
  console.log('  ' + 'case'.padEnd(width) + 'requests  served  busy(429)  problems');
  console.log('  ' + '-'.repeat(width - 2) + '  --------  ------  ---------  --------');
  for (const c of cases) {
    console.log('  ' + c.name.padEnd(width) + String(c.requests).padStart(8) + '  ' + String(c.served).padStart(6)
                + '  ' + String(c.refused).padStart(9) + '  ' + String(c.problems.size ? [...c.problems.values()].reduce((x, y) => x + y, 0) : 0).padStart(8));
  }
  for (const c of cases) {
    if (c.problems.size === 0 && c.notes.length === 0) continue;
    console.log('');
    console.log('  ' + c.name + (c.sanity && c.problems.size ? '   (sanity: not counted as a defect)' : ''));
    const rows = [...c.problems.entries()].sort((x, y) => y[1] - x[1]);
    for (const [message, count] of rows.slice(0, MAX_PROBLEMS_SHOWN)) {
      console.log('      ' + String(count).padStart(4) + 'x  ' + message);
    }
    if (rows.length > MAX_PROBLEMS_SHOWN) {
      console.log('      ... and ' + (rows.length - MAX_PROBLEMS_SHOWN) + ' more kinds');
    }
    for (const n of c.notes) console.log('      note: ' + n);
  }
}

function authenticationFailed() {
  console.log('AUTHENTICATION FAILED, so this run says nothing about the dataset services.');
  console.log('The first request came back 401. Check, in order:');
  console.log('  1. ZIS. The server log shows ZWES1014I; it must say cmsRC=0. A build with');
  console.log('     APF_AUTHORIZED=0 verifies passwords through ZIS, so without it a correct');
  console.log('     password is rejected exactly like a wrong one.');
  console.log('  2. The userid and password themselves, against the same system.');
  console.log('Re-run once ZWES1014I reports success.');
}

function finalVerdict(cases, ctx) {
  const raced = cases.filter((c) => !c.sanity);
  const failures = raced.filter((c) => c.problems.size > 0);
  const refusals = raced.reduce((n, c) => n + c.refused, 0);

  if (failures.length) {
    console.log('FAILURE SEEN in ' + failures.length + ' case(s): concurrent requests, or a refresh or close');
    console.log('followed by more requests, went wrong. This is the signature of the unlocked');
    console.log('shared caches: a build without the fix is expected to end up here.');
    return 1;
  }
  if (ctx.unusable.length) {
    for (const u of ctx.unusable) console.log('INCONCLUSIVE: ' + u);
    return 2;
  }
  if (raced.length === 0) {
    console.log('INCONCLUSIVE: no case ran.');
    return 2;
  }
  if (ctx.ranVsam && refusals === 0) {
    console.log('INCONCLUSIVE: no failure seen, but no request was ever refused as in use either.');
    console.log('The fixed build refuses a request that finds the dataset in use, and parallel');
    console.log('cold opens of one dataset always meet that. None did, so either this is a build');
    console.log('without the fix, which serves them all on one shared cursor, or the requests did');
    console.log('not overlap. Try more --readers or --rounds before reading anything into it.');
    return 2;
  }
  if (ctx.ranVsam) {
    console.log('NO FAILURE SEEN, and the fix was seen working: ' + refusals + ' request(s) were refused as in use');
    console.log('by another request while the rest were served.');
  } else {
    console.log('NO FAILURE SEEN. That is absence of evidence and not proof: nothing in the HLQ');
    console.log('responses tells a fixed build from an unlucky run of an unfixed one. Pass --vsam');
    console.log('to look for the refusal that only the fixed build gives, or compare two builds.');
  }
  if (!logState.usable) {
    console.log('The ZSS log was not searched for recovered ABENDs (' + logState.why + ').');
  }
  return 0;
}

async function main() {
  if (!cfg.user) {
    console.error('a userid is needed: pass --user, or run it under the harness. The races are');
    console.error('between authenticated requests, and nothing else reaches these services.');
    return 2;
  }
  cfg.pass = await promptPassword(cfg.user);

  const scheme = cfg.tls ? 'https' : 'http';
  console.log('dataset-cache-race-test: ' + scheme + '://' + cfg.host + ':' + cfg.port + '   auth ' + cfg.user);
  console.log('  ' + cfg.writers + ' refreshes + ' + cfg.readers + ' readers per round, ' + cfg.rounds + ' rounds, '
              + cfg.staggerMs + ' ms stagger');
  openLog();
  console.log('  ZSS log: ' + (logState.usable ? 'searching ' + cfg.log + ' for recovered ABENDs' : 'not searched (' + logState.why + ')'));
  const wantVsam = cfg.only !== 'hlq';
  if (wantVsam && !cfg.vsam) console.log('  VSAM cases skipped: no --vsam <dsn> given');
  if (cfg.vsam && cfg.only !== 'hlq') console.log('  VSAM dataset: ' + cfg.vsam);
  console.log('');

  const cases = [];
  const ctx = { authFailed: false, unusable: [], ranHlq: false, ranVsam: false };
  if (cfg.only !== 'vsam') await runHlq(cases, ctx);
  if (!ctx.authFailed && wantVsam && cfg.vsam) await runVsam(cases, ctx);

  if (ctx.authFailed) {
    authenticationFailed();
    return 2;
  }
  printTable(cases);
  console.log('');
  return finalVerdict(cases, ctx);
}

/* Top-level await needs ES modules. This is a CommonJS script run as
   "node dataset-cache-race-test.js", like the other drivers here. */
void (async () => {  // NOSONAR
  try {
    process.exit(await main());
  } catch (e) {
    console.error('dataset-cache-race-test failed: ' + (e?.stack ?? e));
    process.exit(2);
  }
})();
