// The report inbox of the app's "Send a report" button.
//
// POST /report  JSON from the app: { version, game, serial, report, contact?, note?, test? }  ->  { "id": "K7M2QX9D" }
// GET  /        one line of plain text: what this is.
//
// Stored: the fields above, the time, and nothing else. The sender's IP address is never stored; for the per-sender limit only a
// salted hash of (day, IP) is kept, and only for that day (the daily cron deletes older ones). No request logs (wrangler.jsonc).
// Reports themselves are deleted after 90 days (KEEP_DAYS), or earlier by the reader.

const APP_HEADER = 'X-PS2-App';
const APP_VALUE = 'ps2-native-recomp-report-1'; // a junk filter, not a secret: the public app sends it
const MAX_BODY = 64 * 1024;                     // bytes
const PER_SENDER_PER_DAY = 5;
const PER_DAY = 300;
const BYTES_PER_DAY = 8 * 1024 * 1024;          // all reports of one day together
const KEEP_DAYS = 90;                           // reports older than this are deleted by the daily cron
const LIMITS = { version: 64, game: 120, serial: 24, contact: 200, note: 4000, report: 60000 }; // characters

const ABOUT = 'ps2-reports: the problem report inbox of the PS2 Native Recomp app (github.com/exoteric33/ps2-native-recomp). ' +
  'The app posts a report here only when a player presses Send.\n';

function json(status, obj) {
  return new Response(JSON.stringify(obj) + '\n', {
    status,
    headers: { 'content-type': 'application/json; charset=utf-8', 'cache-control': 'no-store' },
  });
}
const refuse = (status, error) => json(status, { error });

// Trim a field: a string, control characters out (tabs and line breaks kept only where allowed), cut to its length.
function clean(value, max, multiline) {
  if (value === undefined || value === null) return '';
  if (typeof value !== 'string') return null;
  let s = multiline
    ? value.replace(/\r\n?/g, '\n').replace(/[\u0000-\u0008\u000b-\u001f\u007f]/g, '')
    : value.replace(/[\u0000-\u001f\u007f]/g, ' ');
  s = s.trim();
  if (s.length > max) s = s.slice(0, max);
  return s;
}

function today() {
  return new Date().toISOString().slice(0, 10);
}

async function senderHash(env, day, ip) {
  const data = new TextEncoder().encode(`${env.IP_SALT}|${day}|${ip}`);
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', data));
  let hex = '';
  for (const b of digest.subarray(0, 16)) hex += b.toString(16).padStart(2, '0');
  return hex;
}

// 8 characters without look-alikes (no 0/O, 1/I/L): easy to read out or type.
function newId() {
  const abc = '23456789ABCDEFGHJKMNPQRSTUVWXYZ';
  const bytes = crypto.getRandomValues(new Uint8Array(8));
  let id = '';
  for (const b of bytes) id += abc[b % abc.length];
  return id;
}

async function postReport(request, env) {
  if (request.headers.get(APP_HEADER) !== APP_VALUE) return refuse(403, 'This inbox only takes reports from the PS2 Native Recomp app.');
  const type = (request.headers.get('content-type') || '').toLowerCase();
  if (!type.startsWith('application/json')) return refuse(415, 'The report must be sent as JSON.');
  const declared = Number(request.headers.get('content-length') || 0);
  if (declared > MAX_BODY) return refuse(413, 'The report is too big (64 KB at most).');
  const raw = await request.arrayBuffer();
  if (raw.byteLength > MAX_BODY) return refuse(413, 'The report is too big (64 KB at most).');

  let body;
  try { body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(raw)); } catch { return refuse(400, 'The report is not valid JSON.'); }
  if (!body || typeof body !== 'object' || Array.isArray(body)) return refuse(400, 'The report is not valid JSON.');

  const f = {
    version: clean(body.version, LIMITS.version, false),
    game: clean(body.game, LIMITS.game, false),
    serial: clean(body.serial, LIMITS.serial, false),
    contact: clean(body.contact, LIMITS.contact, false),
    note: clean(body.note, LIMITS.note, true),
    report: clean(body.report, LIMITS.report, true),
  };
  for (const [k, v] of Object.entries(f)) if (v === null) return refuse(400, `The field "${k}" must be text.`);
  if (!f.report) return refuse(400, 'The report is empty.');
  const test = body.test === true ? 1 : 0;

  if (!env.IP_SALT) return refuse(503, 'The report inbox is not set up yet.');
  const day = today();
  const ip = request.headers.get('cf-connecting-ip') || 'unknown';
  const hash = await senderHash(env, day, ip);

  // the per-sender limit first, so one sender cannot use up the day's global cap
  const s = await env.DB.prepare(
    'INSERT INTO senders (day, hash, count) VALUES (?1, ?2, 1) ON CONFLICT (day, hash) DO UPDATE SET count = count + 1 RETURNING count'
  ).bind(day, hash).first();
  if (s && s.count > PER_SENDER_PER_DAY) return refuse(429, `You sent ${PER_SENDER_PER_DAY} reports today already. Please try again tomorrow.`);

  const size = raw.byteLength;
  const d = await env.DB.prepare(
    'INSERT INTO days (day, count, bytes) VALUES (?1, 1, ?2) ON CONFLICT (day) DO UPDATE SET count = count + 1, bytes = bytes + ?2 RETURNING count, bytes'
  ).bind(day, size).first();
  if (d && (d.count > PER_DAY || d.bytes > BYTES_PER_DAY)) return refuse(503, 'The report inbox is full for today. Please try again tomorrow.');

  const id = newId();
  await env.DB.prepare(
    'INSERT INTO reports (id, created, version, game, serial, contact, note, report, test) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)'
  ).bind(id, new Date().toISOString(), f.version, f.game, f.serial, f.contact, f.note, f.report, test).run();
  return json(200, { id });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/report') {
      if (request.method !== 'POST') return refuse(405, 'Use POST.');
      try { return await postReport(request, env); } catch { return refuse(500, 'The report inbox had a problem. Please try again later.'); }
    }
    if (url.pathname === '/' && (request.method === 'GET' || request.method === 'HEAD')) {
      return new Response(ABOUT, { headers: { 'content-type': 'text/plain; charset=utf-8' } });
    }
    return new Response('Not found.\n', { status: 404, headers: { 'content-type': 'text/plain; charset=utf-8' } });
  },

  // daily: forget the per-sender hashes and day counters of past days, and reports older than KEEP_DAYS
  async scheduled(event, env) {
    const day = today();
    const old = new Date(Date.now() - KEEP_DAYS * 86400000).toISOString();
    await env.DB.batch([
      env.DB.prepare('DELETE FROM senders WHERE day < ?1').bind(day),
      env.DB.prepare('DELETE FROM days WHERE day < ?1').bind(day),
      env.DB.prepare('DELETE FROM reports WHERE created < ?1').bind(old),
    ]);
  },
};
