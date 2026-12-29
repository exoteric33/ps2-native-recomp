// The list of open netplay games. The game's side is host/lobby_list.cpp and host/lobby_meet.cpp.
//
// GET  /        one line of plain text: what this is
// GET  /rooms   the open games, without any address
// POST /host    a waiting host: keeps its room and waits up to 25 s for somebody who joins
// POST /join    gets the host's address and gives the caller's own to the host
// POST /leave   ends a room
//
// The Worker checks what comes in; one Durable Object (class Lobby) holds all rooms, in memory only. Nothing is written or logged. An address leaves
// this server in two places, both marked "ADDRESS" below: to the one who joins the host's, to the host the one of who joins.

import { DurableObject } from 'cloudflare:workers';
import { nameOf } from './names.js';

const APP_HEADER = 'X-PS2-App';
const APP_VALUE = 'ps2-native-recomp-lobby-1'; // a filter for random bots, not a secret: the public program sends it
const MAX_BODY = 1024;                         // bytes

// Every number of the document's table of limits. The tests shorten some with the variable SETTINGS (wrangler.jsonc has none).
const LIMITS = {
  hold: 25,            // s a host's request waits
  room: 40,            // s a room lives after its host's last request
  joiner: 20,          // s a joiner waits for the host's next request, and counts as one of the room's joiners
  left: 60,            // s in which a room that was ended cannot come back
  roomsPerAddress: 2,
  joinsPerHour: 30, hour: 3600,
  listsPerWindow: 60, window: 600,
  rooms: 300,
  listed: 100,
  joiners: 4,
  daySlow: 60000, dayFull: 80000,
  again: 10, againSlow: 60,
};

const ABOUT = 'ps2-lobby: the list of open netplay games of PS2 Native Recomp (github.com/exoteric33/ps2-native-recomp). ' +
  'It holds no addresses that anybody can look up, and nothing is stored.\n';

function json(status, obj) {
  return new Response(JSON.stringify(obj) + '\n', {
    status,
    headers: { 'content-type': 'application/json; charset=utf-8', 'cache-control': 'no-store' },
  });
}

// ---- the Worker: checks a request before the list sees it ----

class Refusal extends Error {
  constructor(status, sentence) { super(sentence); this.status = status; }
}

const hex = (digits) => { const p = new RegExp(`^[0-9a-f]{${digits}}$`); return (v) => typeof v === 'string' && p.test(v); };
const FIELDS = {
  token: hex(32),
  peer: hex(64),
  build: hex(10),
  id: (v) => typeof v === 'string' && /^[2-9A-HJ-NP-Z]{12}$/.test(v),
  serial: (v) => typeof v === 'string' && /^[A-Z]{4}-[0-9]{5}$/.test(v),
  pal: (v) => typeof v === 'boolean',
  delay: (v) => v === 0 || v === 1,
  port: (v) => Number.isInteger(v) && v >= 1 && v <= 65535,
};
const ROUTES = {
  '/rooms': { call: 'list', method: 'GET' },
  '/host': { call: 'host', method: 'POST', fields: ['token', 'peer', 'serial', 'pal', 'delay', 'build', 'port'] },
  '/join': { call: 'join', method: 'POST', fields: ['id', 'peer', 'port'] },
  '/leave': { call: 'leave', method: 'POST', fields: ['token'] },
};

async function readBody(request) {
  const tooBig = () => new Refusal(413, 'The request is too big (1 KB at most).');
  const type = (request.headers.get('content-type') || '').toLowerCase();
  if (!/^application\/json\s*(;|$)/.test(type)) throw new Refusal(415, 'The request must be sent as JSON.');
  if (Number(request.headers.get('content-length') || 0) > MAX_BODY) throw tooBig();
  const bytes = new Uint8Array(MAX_BODY);
  let size = 0;
  if (request.body) {
    const reader = request.body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (size + value.byteLength > MAX_BODY) { reader.cancel().catch(() => {}); throw tooBig(); }
      bytes.set(value, size);
      size += value.byteLength;
    }
  }
  let body;
  try { body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes.subarray(0, size))); } catch { body = null; }
  if (!body || typeof body !== 'object' || Array.isArray(body)) throw new Refusal(400, 'The request is not valid JSON.');
  return body;
}

// The caller's address, always from Cloudflare: its network sets this header itself and lets no caller choose it.
function callerAddress(request) {
  const address = request.headers.get('cf-connecting-ip') || '';
  const parts = address.split('.');
  if (parts.length !== 4 || !parts.every((p) => /^\d{1,3}$/.test(p) && Number(p) <= 255))
    throw new Refusal(400, 'The list of games works only over IPv4 so far.');
  return address;
}

// The public id comes from the secret token, so that a room has the same one after the server was restarted. Nobody can go the way back.
async function idOf(token) {
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', new TextEncoder().encode(`ps2-lobby id ${token}`)));
  const abc = '23456789ABCDEFGHJKLMNPQRSTUVWXYZ'; // 32 characters without 0/O and 1/I
  return Array.from(digest.subarray(0, 12), (b) => abc[b & 31]).join('');
}

let refusedHere = 0; // refused requests the list has not seen; they count for the day too and go along with the next good one

async function answer(request, env, path) {
  const route = Object.hasOwn(ROUTES, path) ? ROUTES[path] : null;
  if (!route) throw new Refusal(404, 'Not found.');
  if (request.method !== route.method) throw new Refusal(405, `Use ${route.method}.`);
  if (request.headers.get(APP_HEADER) !== APP_VALUE) throw new Refusal(403, 'This list is only for PS2 Native Recomp.');
  const q = { address: callerAddress(request) };
  if (route.fields) {
    const body = await readBody(request);
    for (const name of route.fields) {
      if (!Object.hasOwn(body, name) || !FIELDS[name](body[name])) throw new Refusal(400, `The field "${name}" is missing or wrong.`);
      q[name] = body[name];
    }
  }
  if (path === '/host') {
    q.id = await idOf(q.token);
    q.name = nameOf(q.serial);
  }
  q.count = 1 + refusedHere;
  refusedHere = 0;
  const lobby = env.LOBBY.get(env.LOBBY.idFromName('all'));
  try {
    const { status, body } = await lobby[route.call](q);
    return json(status, body);
  } catch { // the object was restarted, or the plan's limit is reached
    return json(503, { error: 'The list of games could not answer. It is tried again in a moment.', again: LIMITS.again });
  }
}

export default {
  async fetch(request, env) {
    const path = new URL(request.url).pathname;
    if (path === '/' && (request.method === 'GET' || request.method === 'HEAD')) {
      refusedHere++;
      return new Response(ABOUT, { headers: { 'content-type': 'text/plain; charset=utf-8' } });
    }
    try {
      return await answer(request, env, path);
    } catch (e) {
      refusedHere++;
      return e instanceof Refusal ? json(e.status, { error: e.message }) : json(500, { error: 'The list of games had a problem.', again: LIMITS.againSlow });
    }
  },
};

// ---- the list: one object for everybody ----
//
// No method waits for anything between its first look at the rooms and its last change (host() waits only at its very end), so two requests can
// never see half of each other's work. Times are in ms.

const ok = (body) => ({ status: 200, body });
const no = (status, error, again) => ({ status, body: again === undefined ? { error } : { error, again } });

export class Lobby extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    this.limits = { ...LIMITS, ...JSON.parse(env.SETTINGS || '{}') };
    this.rooms = new Map();  // token -> { token, id, peer, serial, name, pal, delay, build, port, address, made, last, joiners, waiting }
    this.ids = new Map();    // id -> the same room
    this.left = new Map();   // token -> time: rooms that were ended
    this.joins = new Map();  // address -> times of its joins
    this.lists = new Map();  // address -> times of its list requests
    this.day = 0;
    this.requests = 0;
    this.swept = 0;
  }

  // Counts the request, forgets what is over, and says whether the day's share is used up.
  begin(q, now) {
    const day = Math.floor(now / 86400000);
    if (day !== this.day) { this.day = day; this.requests = 0; }
    this.requests += q.count;
    for (const room of this.rooms.values()) if (now - room.last >= this.limits.room * 1000) this.end(room, 'This game was too long without a sign of life.');
    if (now - this.swept >= 10000) { // the addresses go when they no longer count
      this.swept = now;
      for (const [token, time] of this.left) if (now - time >= this.limits.left * 1000) this.left.delete(token);
      for (const address of [...this.joins.keys()]) this.recent(this.joins, address, this.limits.hour, now);
      for (const address of [...this.lists.keys()]) this.recent(this.lists, address, this.limits.window, now);
    }
    if (this.requests <= this.limits.dayFull) return null;
    const midnight = Math.ceil(((day + 1) * 86400000 - now) / 1000);
    return no(503, 'The list of games is full for today. Joining by address still works.', Math.min(3600, midnight));
  }

  // The times of an address that still count.
  recent(map, address, seconds, now) {
    const times = (map.get(address) || []).filter((t) => now - t < seconds * 1000);
    if (times.length) map.set(address, times); else map.delete(address);
    return times;
  }

  // Answers the host's waiting request, if there is one.
  reply(room, result) {
    const waiting = room.waiting;
    if (!waiting) return;
    room.waiting = null;
    clearTimeout(waiting.timer);
    waiting.resolve(result);
  }

  end(room, sentence) {
    this.rooms.delete(room.token);
    this.ids.delete(room.id);
    this.reply(room, no(410, sentence));
  }

  // Who joined since the host's last answer.
  handOver(room, now) {
    const joiners = room.joiners.filter((j) => !j.given && now - j.time < this.limits.joiner * 1000);
    for (const j of joiners) j.given = true;
    return ok({ id: room.id, joiners: joiners.map((j) => ({ peer: j.peer, address: j.address })), again: 0 }); // ADDRESS, to the host
  }

  list(q) {
    const now = Date.now(), limits = this.limits;
    const full = this.begin(q, now);
    if (full) return full;
    const times = this.recent(this.lists, q.address, limits.window, now);
    if (times.length >= limits.listsPerWindow)
      return no(429, 'The list was asked for too often from your connection. It goes on in a moment.', Math.ceil((times[0] + limits.window * 1000 - now) / 1000));
    this.lists.set(q.address, [...times, now]);
    const rooms = [...this.rooms.values()].sort((a, b) => b.made - a.made).slice(0, limits.listed).map((r) => ({
      id: r.id, peer: r.peer, serial: r.serial, name: r.name, pal: r.pal, delay: r.delay, build: r.build, age: Math.floor((now - r.made) / 1000),
    }));
    return ok({ rooms, again: this.requests > limits.daySlow ? limits.againSlow : limits.again });
  }

  host(q) {
    const now = Date.now(), limits = this.limits;
    const full = this.begin(q, now);
    if (full) return full;
    if (this.left.has(q.token) && now - this.left.get(q.token) < limits.left * 1000) return no(410, 'This game has left the list.');
    let room = this.rooms.get(q.token);
    if (!room && this.rooms.size >= limits.rooms) return no(503, 'The list of games is full at the moment.', limits.againSlow);
    if (!room || room.address !== q.address) {
      let own = 0;
      for (const r of this.rooms.values()) if (r !== room && r.address === q.address) own++;
      if (own >= limits.roomsPerAddress) return no(429, `${limits.roomsPerAddress} games are already in the list from your connection.`, limits.room);
    }
    if (!room) {
      if (this.ids.has(q.id)) return no(409, 'This game needs a new token.');
      room = { token: q.token, id: q.id, made: now, joiners: [], waiting: null };
      this.rooms.set(room.token, room);
      this.ids.set(room.id, room);
    }
    for (const name of ['peer', 'serial', 'name', 'pal', 'delay', 'build', 'port', 'address']) room[name] = q[name];
    room.last = now;
    this.reply(room, no(409, 'A newer request of this game waits already.'));
    const result = this.handOver(room, now);
    if (result.body.joiners.length) return result;
    return new Promise((resolve) => {
      const timer = setTimeout(() => this.reply(room, this.handOver(room, Date.now())), limits.hold * 1000);
      room.waiting = { resolve, timer };
    });
  }

  join(q) {
    const now = Date.now(), limits = this.limits;
    const full = this.begin(q, now);
    if (full) return full;
    const room = this.ids.get(q.id);
    if (!room) return no(404, 'This game is no longer in the list.');
    if (room.peer === q.peer) return no(400, 'This is your own game.');
    const times = this.recent(this.joins, q.address, limits.hour, now);
    if (times.length >= limits.joinsPerHour)
      return no(429, 'Too many games were joined from your connection. Please wait a while.', Math.ceil((times[0] + limits.hour * 1000 - now) / 1000));
    const others = room.joiners.filter((j) => now - j.time < limits.joiner * 1000 && j.peer !== q.peer);
    if (others.length >= limits.joiners)
      return no(429, 'Several players are joining this game right now. Please try again in a moment.', Math.ceil((others[0].time + limits.joiner * 1000 - now) / 1000));
    this.joins.set(q.address, [...times, now]);
    room.joiners = [...others, { peer: q.peer, address: `${q.address}:${q.port}`, time: now, given: false }];
    if (room.waiting) this.reply(room, this.handOver(room, now));
    return ok({ peer: room.peer, address: `${room.address}:${room.port}` }); // ADDRESS, to the one who joins
  }

  // Works when the list is full for today too: it only makes the list shorter.
  leave(q) {
    const now = Date.now();
    this.begin(q, now);
    const room = this.rooms.get(q.token);
    if (room) {
      this.left.set(q.token, now);
      this.end(room, 'This game has left the list.');
    }
    return ok({});
  }
}
