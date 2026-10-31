// Lobby, accounts and co-op signalling server for the Alien Shooter web port (research and educational use only).
//
//   node server.js [--port 8080] [--db data/lobby.sqlite] [--game ../build_web/out] [--data ../..] [--as2 dir]
//   (--data: your game install, read for the web shop's prices and item names; --as2: the Alien Shooter 2 web
//   build's output folder, served at /as2/)
//
// - Serves a page to pick the game (/), the lobby (/lobby) and the web build (/play/), which every player runs.
// - Accounts in SQLite (node:sqlite): scrypt-hashed passwords, random session tokens, match history.
// - WebSocket hub at /ws: presence (online players), rooms (server browser, max 4 players, join at any time)
//   and the online play relay. Every player runs the whole game; the host's page sends a boot package (its
//   save files and language at the moment its game started) and then one small binary input bundle per frame
//   (src/netplay.c). The server keeps both and relays the bundles to the guests, so a guest who joins later
//   boots from the same files and replays the log to catch up. Guests' inputs go back to the host.
'use strict';
const http = require('node:http');
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { DatabaseSync } = require('node:sqlite');
const { WebSocketServer } = require('ws');

// ---------------------------------------------------------------- options
const args = process.argv.slice(2);
const opt = (name, def) => { const i = args.indexOf('--' + name); return i >= 0 && args[i + 1] ? args[i + 1] : def; };
const PORT = Number(opt('port', process.env.PORT || 8080));
const DB_PATH = path.resolve(__dirname, opt('db', 'data/lobby.sqlite'));
const GAME_DIR = path.resolve(__dirname, opt('game', '../build_web/out'));
const WEB_DIR = path.resolve(__dirname, '../web');
const DATA_DIR = path.resolve(__dirname, opt('data', '../..'));
const AS2_DIR = opt('as2', '') ? path.resolve(__dirname, opt('as2', '')) : '';
const MAX_PLAYERS = 4;

// ---------------------------------------------------------------- database
fs.mkdirSync(path.dirname(DB_PATH), { recursive: true });
const db = new DatabaseSync(DB_PATH);
db.exec(`
  PRAGMA journal_mode = WAL;
  CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL UNIQUE COLLATE NOCASE,
    pass_hash TEXT NOT NULL,
    salt TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    last_seen INTEGER
  );
  CREATE TABLE IF NOT EXISTS sessions (
    token TEXT PRIMARY KEY,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    created_at INTEGER NOT NULL
  );
  CREATE TABLE IF NOT EXISTS matches (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    room_name TEXT NOT NULL,
    host_id INTEGER NOT NULL REFERENCES users(id),
    started_at INTEGER NOT NULL,
    ended_at INTEGER,
    peak_players INTEGER NOT NULL DEFAULT 1
  );
  CREATE TABLE IF NOT EXISTS match_players (
    match_id INTEGER NOT NULL REFERENCES matches(id) ON DELETE CASCADE,
    user_id INTEGER NOT NULL REFERENCES users(id),
    slot INTEGER NOT NULL,
    joined_at INTEGER NOT NULL,
    left_at INTEGER
  );
`);
const captcha = require('./captcha');
const inventory = require('./inventory').init(db, DATA_DIR, path.resolve(__dirname, '../lang/th'));
const levels = require('./levels');
const levelList = levels.load(DATA_DIR, path.resolve(__dirname, '../lang/th'));   // where a game can start
console.log(levelList ? `levels: ${levelList.en.modes.map(m => m.name + ' ' + m.levels.length).join(', ')}` : 'warning: no level list (Maps)');
const q = {
  userByName: db.prepare('SELECT * FROM users WHERE username = ?'),
  addUser: db.prepare('INSERT INTO users (username, pass_hash, salt, created_at) VALUES (?, ?, ?, ?)'),
  addSession: db.prepare('INSERT INTO sessions (token, user_id, created_at) VALUES (?, ?, ?)'),
  userByToken: db.prepare('SELECT users.* FROM sessions JOIN users ON users.id = sessions.user_id WHERE token = ?'),
  delSession: db.prepare('DELETE FROM sessions WHERE token = ?'),
  touch: db.prepare('UPDATE users SET last_seen = ? WHERE id = ?'),
  addMatch: db.prepare('INSERT INTO matches (room_name, host_id, started_at) VALUES (?, ?, ?)'),
  endMatch: db.prepare('UPDATE matches SET ended_at = ?, peak_players = ? WHERE id = ?'),
  addMatchPlayer: db.prepare('INSERT INTO match_players (match_id, user_id, slot, joined_at) VALUES (?, ?, ?, ?)'),
  leaveMatchPlayer: db.prepare('UPDATE match_players SET left_at = ? WHERE match_id = ? AND user_id = ? AND left_at IS NULL'),
  recentMatches: db.prepare(`SELECT m.id, m.room_name, u.username AS host, m.started_at, m.ended_at, m.peak_players
                               FROM matches m JOIN users u ON u.id = m.host_id ORDER BY m.started_at DESC LIMIT 20`),
  userCount: db.prepare('SELECT COUNT(*) AS n FROM users'),
};

const now = () => Date.now();
function hashPassword(password, salt) {
  return crypto.scryptSync(password, salt, 64).toString('hex');
}
function validName(s) { return typeof s === 'string' && /^[\p{L}\p{N}_.\- ]{2,20}$/u.test(s.trim()); }

// ---------------------------------------------------------------- HTTP
const MIME = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript', '.wasm': 'application/wasm',
               '.data': 'application/octet-stream', '.css': 'text/css', '.json': 'application/json',
               '.png': 'image/png', '.ico': 'image/x-icon', '.svg': 'image/svg+xml' };

function sendJSON(res, code, obj) {
  res.writeHead(code, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
  res.end(JSON.stringify(obj));
}
function readBody(req) {
  return new Promise((resolve, reject) => {
    let data = '';
    req.on('data', c => { data += c; if (data.length > 1e5) { reject(new Error('too large')); req.destroy(); } });
    req.on('end', () => { try { resolve(data ? JSON.parse(data) : {}); } catch (e) { reject(e); } });
  });
}
function serveFile(res, root, rel) {
  const file = path.resolve(root, '.' + path.posix.normalize('/' + rel));
  if (!file.startsWith(root)) { res.writeHead(403); return res.end(); }
  fs.stat(file, (err, st) => {
    if (err || !st.isFile()) { res.writeHead(404); return res.end('not found'); }
    // revalidated on every load, so an unchanged file (the game data packages are hundreds of MB) isn't sent again
    const etag = '"' + st.size.toString(36) + '-' + Math.floor(st.mtimeMs).toString(36) + '"';
    if (res.req && res.req.headers['if-none-match'] === etag) { res.writeHead(304, { ETag: etag }); return res.end(); }
    res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream',
                         'Content-Length': st.size, 'Cache-Control': 'no-cache', ETag: etag });
    fs.createReadStream(file).pipe(res);
  });
}

// the client's address (behind a reverse proxy on this machine, the address it forwarded)
function clientIp(req) {
  const a = req.socket.remoteAddress || '';
  const local = a === '127.0.0.1' || a === '::1' || a === '::ffff:127.0.0.1';
  return local && req.headers['x-forwarded-for'] ? String(req.headers['x-forwarded-for']).split(',')[0].trim() : a;
}
// at most 5 new accounts per address per hour
const registrations = new Map();   // address -> [times]
function registrationAllowed(ip) {
  const now = Date.now(), recent = (registrations.get(ip) || []).filter(t => now - t < 3600e3);
  if (recent.length >= 5) { registrations.set(ip, recent); return false; }
  recent.push(now); registrations.set(ip, recent);
  if (registrations.size > 50000) registrations.clear();
  return true;
}

async function api(req, res, url) {
  try {
    const authUser = q.userByToken.get((req.headers.authorization || '').replace(/^Bearer /, ''));
    if (await inventory.api(req, res, url, authUser, readBody, sendJSON)) return;
    if (req.method === 'GET' && url.pathname === '/api/captcha') return sendJSON(res, 200, captcha.create());
    if (req.method === 'GET' && url.pathname === '/api/levels')
      return sendJSON(res, 200, (levelList && levelList[url.searchParams.get('lang') === 'th' ? 'th' : 'en']) || { modes: [], difficulties: [] });
    if (req.method === 'POST' && url.pathname === '/api/register') {
      const { username, password, captchaId, captchaAnswer } = await readBody(req);
      if (!captcha.check(captchaId, captchaAnswer)) return sendJSON(res, 400, { error: 'Wrong code, try the new one', captcha: true });
      if (!registrationAllowed(clientIp(req))) return sendJSON(res, 429, { error: 'Too many new accounts from your address; try again later' });
      if (!validName(username)) return sendJSON(res, 400, { error: 'Username: 2-20 letters, digits, space, _ . -' });
      if (typeof password !== 'string' || password.length < 6) return sendJSON(res, 400, { error: 'Password: at least 6 characters' });
      if (q.userByName.get(username.trim())) return sendJSON(res, 409, { error: 'That username is taken' });
      const salt = crypto.randomBytes(16).toString('hex');
      const info = q.addUser.run(username.trim(), hashPassword(password, salt), salt, now());
      const token = crypto.randomBytes(32).toString('hex');
      q.addSession.run(token, Number(info.lastInsertRowid), now());
      return sendJSON(res, 200, { token, username: username.trim() });
    }
    if (req.method === 'POST' && url.pathname === '/api/login') {
      const { username, password } = await readBody(req);
      const u = typeof username === 'string' ? q.userByName.get(username.trim()) : null;
      if (!u || typeof password !== 'string' ||
          !crypto.timingSafeEqual(Buffer.from(hashPassword(password, u.salt), 'hex'), Buffer.from(u.pass_hash, 'hex')))
        return sendJSON(res, 401, { error: 'Wrong username or password' });
      const token = crypto.randomBytes(32).toString('hex');
      q.addSession.run(token, u.id, now());
      return sendJSON(res, 200, { token, username: u.username });
    }
    if (req.method === 'POST' && url.pathname === '/api/logout') {
      const token = (req.headers.authorization || '').replace(/^Bearer /, '');
      q.delSession.run(token);
      return sendJSON(res, 200, { ok: true });
    }
    if (req.method === 'GET' && url.pathname === '/api/me') {
      const u = q.userByToken.get((req.headers.authorization || '').replace(/^Bearer /, ''));
      return u ? sendJSON(res, 200, { username: u.username }) : sendJSON(res, 401, { error: 'Not signed in' });
    }
    if (req.method === 'GET' && url.pathname === '/api/stats') {
      return sendJSON(res, 200, { online: onlineUsers().length, registered: q.userCount.get().n,
                                  rooms: roomList(), recent: q.recentMatches.all() });
    }
    sendJSON(res, 404, { error: 'unknown endpoint' });
  } catch (e) {
    sendJSON(res, 400, { error: 'Bad request' });
  }
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url, 'http://localhost');
  if (url.pathname.startsWith('/api/')) return api(req, res, url);
  if (url.pathname === '/' ) return serveFile(res, WEB_DIR, 'home.html');
  if (url.pathname === '/lobby' || url.pathname === '/as2/lobby') return serveFile(res, WEB_DIR, 'lobby.html');
  if (url.pathname === '/as2' ) { res.writeHead(302, { Location: '/as2/' + url.search }); return res.end(); }
  if (url.pathname.startsWith('/as2/')) {
    if (!AS2_DIR) { res.writeHead(404); return res.end('not installed'); }
    return serveFile(res, AS2_DIR, url.pathname.slice(5) || 'index.html');
  }
  if (url.pathname === '/play' ) { res.writeHead(302, { Location: '/play/' + url.search }); return res.end(); }
  if (url.pathname.startsWith('/play/')) return serveFile(res, GAME_DIR, url.pathname.slice(6) || 'index.html');
  if (url.pathname === '/guest.html') {   // old guest viewer links: everyone plays in the game page now
    res.writeHead(302, { Location: '/play/?role=guest&' + url.search.slice(1) }); return res.end();
  }
  if (url.pathname === '/inventory') return serveFile(res, WEB_DIR, 'inventory.html');
  if (url.pathname.startsWith('/icons/')) return inventory.icon(res, url);
  if (['/lobby.html', '/net.js'].includes(url.pathname)) return serveFile(res, WEB_DIR, url.pathname.slice(1));
  res.writeHead(404); res.end('not found');
});

// ---------------------------------------------------------------- WebSocket hub
const clients = new Map();   // id -> { ws, id, user, room, role }
const rooms = new Map();     // id -> { id, name, hostUser, hostConn, max, status, players: Map(slot -> {user, conn}), match, created }
let nextConn = 1;

function onlineUsers() {
  const seen = new Map();
  for (const c of clients.values()) {
    if (!c.user) continue;
    const prev = seen.get(c.user.id);
    const where = c.room ? rooms.get(c.room) : null;
    const status = where ? (c.role === 'host' ? 'hosting ' : 'playing in ') + where.name : 'in lobby';
    if (!prev || c.room) seen.set(c.user.id, { name: c.user.username, status });
  }
  return [...seen.values()].sort((a, b) => a.name.localeCompare(b.name));
}
function roomList() {
  return [...rooms.values()].map(r => ({
    id: r.id, name: r.name, host: r.hostUser.username, max: r.max, status: r.status,
    players: [r.hostUser.username, ...[...r.players.values()].map(p => p.user.username)],
    started: r.created, start: r.start, game: r.game,
  }));
}
// A desync is saved for debugging: the room's boot package and every input bundle so far, which replay the game
// exactly (tools/replay_desync.py runs them in the native build). Kept: the 20 newest, one per room/player/frame.
const DESYNC_DIR = path.join(__dirname, 'data', 'desync');
function saveDesync(r, c, frame) {
  if (!r.boot || !r.log.length) return;
  try {
    fs.mkdirSync(DESYNC_DIR, { recursive: true });
    const slot = [...r.players].find(([, p]) => p.conn === c.id)?.[0] ?? 0;
    const base = `${Date.now()}-${r.id}-${String(c.user.username).replace(/[^\w.-]/g, '_')}-s${slot}-f${frame}`;
    if (fs.readdirSync(DESYNC_DIR).some(f => f.includes(`-${r.id}-`) && f.includes(`-s${slot}-f${frame}.`))) return;
    fs.writeFileSync(path.join(DESYNC_DIR, base + '.boot.json'), r.boot);
    fs.writeFileSync(path.join(DESYNC_DIR, base + '.log.bin'), Buffer.concat(r.log));
    const files = fs.readdirSync(DESYNC_DIR).filter(f => f.endsWith('.boot.json')).sort();
    for (const f of files.slice(0, Math.max(0, files.length - 20))) {
      fs.rmSync(path.join(DESYNC_DIR, f), { force: true });
      fs.rmSync(path.join(DESYNC_DIR, f.replace('.boot.json', '.log.bin')), { force: true });
    }
  } catch (e) { console.log('desync capture failed:', e.message); }
}
function send(c, msg) { if (c && c.ws.readyState === 1) c.ws.send(JSON.stringify(msg)); }

// ---------------------------------------------------------------- online play relay
// r.boot: the host's boot package (JSON text); r.log: every input bundle since then (Buffers, in order).
// A guest is "synced" once it has been sent the boot package and the log; from then on it gets bundles live.
const LOG_CHUNK = 512 * 1024;
function syncGuest(r, p) {
  const c = clients.get(p.conn);
  if (!c || !r.boot || p.synced) return;
  c.ws.send(r.boot);
  send(c, { t: 'net-log', frames: r.logFrames });
  // the log goes out as a few large binary messages; each holds whole bundles back to back
  let parts = [], size = 0;
  for (const b of r.log) {
    parts.push(b); size += b.length;
    if (size >= LOG_CHUNK) { c.ws.send(Buffer.concat(parts)); parts = []; size = 0; }
  }
  if (parts.length) c.ws.send(Buffer.concat(parts));
  p.synced = true;
}
function onBundles(c, data) {
  const r = c.room && rooms.get(c.room);
  if (!r || c.role !== 'host' || !r.boot) return;
  r.log.push(data);
  r.logBytes += data.length;
  r.logFrames++;
  for (const p of r.players.values()) {
    if (!p.synced) continue;
    const g = clients.get(p.conn);
    if (g && g.ws.readyState === 1) g.ws.send(data);
  }
}
function broadcastLobby() {
  const msg = { t: 'lobby', online: onlineUsers(), rooms: roomList() };
  for (const c of clients.values()) if (c.user) send(c, msg);
}
function closeRoom(r, reason) {
  for (const [slot, p] of r.players) {
    send(clients.get(p.conn), { t: 'room-closed', reason });
    q.leaveMatchPlayer.run(now(), r.match, p.user.id);
  }
  q.endMatch.run(now(), r.peak, r.match);
  rooms.delete(r.id);
  for (const c of clients.values()) if (c.room === r.id) { c.room = null; c.role = null; }
  broadcastLobby();
}
function leaveRoom(c) {
  const r = c.room && rooms.get(c.room);
  c.room = null;
  const role = c.role; c.role = null;
  if (!r) return;
  if (role === 'host') {
    // the host page may be reloading or navigating: keep the room for a short grace period
    r.hostConn = null;
    clearTimeout(r.closeTimer);
    r.closeTimer = setTimeout(() => { if (!r.hostConn && rooms.has(r.id)) closeRoom(r, 'The host left'); }, 20000);
  } else {
    for (const [slot, p] of r.players) {
      if (p.conn === c.id) {
        r.players.delete(slot);
        q.leaveMatchPlayer.run(now(), r.match, p.user.id);
        send(clients.get(r.hostConn), { t: 'guest-leave', peer: c.id, slot });
      }
    }
  }
  broadcastLobby();
}

const wss = new WebSocketServer({ server, path: '/ws', maxPayload: 64 * 1024 * 1024 });
wss.on('connection', ws => {
  const c = { ws, id: nextConn++, user: null, room: null, role: null };
  clients.set(c.id, c);
  ws.on('message', (raw, isBinary) => {
    if (isBinary) { if (c.user) onBundles(c, Buffer.from(raw)); return; }
    let m;
    try { m = JSON.parse(raw); } catch { return; }
    if (m.t === 'auth') {
      const u = q.userByToken.get(String(m.token || ''));
      if (!u) return send(c, { t: 'auth-failed' });
      c.user = u;
      q.touch.run(now(), u.id);
      send(c, { t: 'auth-ok', username: u.username, conn: c.id });
      return broadcastLobby();
    }
    if (!c.user) return send(c, { t: 'error', msg: 'Sign in first' });
    switch (m.t) {
      case 'create': {
        leaveRoom(c);
        const name = String(m.name || '').trim().slice(0, 32) || c.user.username + "'s game";
        const max = Math.min(MAX_PLAYERS, Math.max(2, Number(m.max) || MAX_PLAYERS));
        const id = crypto.randomBytes(4).toString('hex');
        const match = Number(q.addMatch.run(name, c.user.id, now()).lastInsertRowid);
        const game = m.game === 'as2' ? 'as2' : 'as1';         // Alien Shooter 2 rooms start at its main menu
        const start = game === 'as1' ? levels.check(levelList, m.start) : '';     // '' = the game's main menu
        rooms.set(id, { id, name, game, hostUser: c.user, hostConn: null, max, start, status: 'starting', players: new Map(),
                        match, peak: 1, created: now(), boot: null, log: [], logBytes: 0, logFrames: 0 });
        send(c, { t: 'created', room: id, start });
        return broadcastLobby();
      }
      case 'host': {       // the game page attaches as the host of a room it created
        const r = rooms.get(m.room);
        if (!r || r.hostUser.id !== c.user.id) return send(c, { t: 'error', msg: 'Room not found' });
        clearTimeout(r.closeTimer);
        if (r.hostConn && r.hostConn !== c.id) { const old = clients.get(r.hostConn); if (old) { old.room = null; old.role = null; } }
        r.hostConn = c.id; r.status = 'playing';
        c.room = r.id; c.role = 'host';
        send(c, { t: 'hosting', room: r.id, name: r.name, start: r.start });
        // guests already waiting get (re)connected
        for (const [slot, p] of r.players) send(c, { t: 'guest-join', peer: p.conn, slot, name: p.user.username, loadout: p.loadout });
        return broadcastLobby();
      }
      case 'join': {       // a guest joins a room, also while the game is running
        const r = rooms.get(m.room);
        if (!r) return send(c, { t: 'error', msg: 'That game no longer exists' });
        if (r.hostUser.id === c.user.id) return send(c, { t: 'error', msg: 'You are the host of this game' });
        leaveRoom(c);
        let slot = 0;
        for (let s = 1; s < r.max; s++) if (!r.players.has(s)) { slot = s; break; }
        if (!slot) return send(c, { t: 'error', msg: 'The game is full' });
        r.players.set(slot, { user: c.user, conn: c.id });
        r.peak = Math.max(r.peak, r.players.size + 1);
        q.addMatchPlayer.run(r.match, c.user.id, slot, now());
        c.room = r.id; c.role = 'guest';
        send(c, { t: 'joined', room: r.id, name: r.name, slot, host: r.hostUser.username });
        // the guest gets the game so far before the host announces it, so the bundle carrying its join
        // event reaches it live
        syncGuest(r, r.players.get(slot));
        r.players.get(slot).loadout = r.game === 'as1' ? inventory.loadout(c.user.id) : null;   // AS2: no account inventory yet
        send(clients.get(r.hostConn), { t: 'guest-join', peer: c.id, slot, name: c.user.username, loadout: r.players.get(slot).loadout });
        return broadcastLobby();
      }
      case 'leave': leaveRoom(c); return;
      case 'close': {      // the host ends its game for everyone now (instead of the 20 s grace a dropped host gets)
        const r = c.room && rooms.get(c.room);
        if (!r || c.role !== 'host') return;
        c.room = null; c.role = null;
        closeRoom(r, 'The host closed the game');
        return;
      }
      case 'net-boot': {   // the host's game is starting: a new session (guests from an earlier one restart)
        const r = c.room && rooms.get(c.room);
        if (!r || c.role !== 'host') return;
        r.boot = JSON.stringify({ t: 'net-boot', lang: String(m.lang || 'en'), blood: m.blood === 'red' ? 'red' : 'green',
                                 host: r.hostUser.username, files: m.files || {},
                                 profile: typeof m.profile === 'string' ? m.profile : null, start: r.start });
        r.log = []; r.logBytes = 0; r.logFrames = 0;
        for (const p of r.players.values()) {
          if (p.synced) { send(clients.get(p.conn), { t: 'net-restart' }); p.synced = false; }
          else syncGuest(r, p);
        }
        return;
      }
      case 'input': {      // a guest's input, for the host
        const r = c.room && rooms.get(c.room);
        if (!r || c.role !== 'guest') return;
        let slot = 0;
        for (const [s, p] of r.players) if (p.conn === c.id) slot = s;
        if (!slot) return;
        return send(clients.get(r.hostConn), { t: 'gi', slot, f: m.f | 0, x: +m.x || 0, y: +m.y || 0, c: m.c | 0, k: m.k | 0 });
      }
      case 'desync': {     // a guest computed a different game state than the host
        const r = c.room && rooms.get(c.room);
        if (!r) return;
        console.log(`room ${r.name}: ${c.user.username} desynced at frame ${m.frame | 0}`);
        saveDesync(r, c, m.frame | 0);
        return send(clients.get(r.hostConn), { t: 'desync', name: c.user.username, frame: m.frame | 0 });
      }
      case 'lobby': return send(c, { t: 'lobby', online: onlineUsers(), rooms: roomList() });
    }
  });
  ws.on('close', () => {
    leaveRoom(c);
    clients.delete(c.id);
    if (c.user) q.touch.run(now(), c.user.id);
    broadcastLobby();
  });
});

// keep connections alive through proxies
setInterval(() => { for (const c of clients.values()) if (c.ws.readyState === 1) c.ws.ping(); }, 25000);

server.listen(PORT, () => {
  console.log(`Alien Shooter web port server: http://localhost:${PORT}  (game files: ${GAME_DIR}, db: ${DB_PATH})`);
  if (!fs.existsSync(path.join(GAME_DIR, 'index.html'))) console.log('warning: web build not found; run "make -f Makefile.web" first');
});
