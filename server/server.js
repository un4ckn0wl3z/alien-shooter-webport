// Lobby, accounts and co-op signalling server for the Alien Shooter web port (research and educational use only).
//
//   node server.js [--port 8080] [--db data/lobby.sqlite] [--game ../build_web/out]
//
// - Serves the lobby (/), the guest viewer (/guest.html) and the web build (/play/).
// - Accounts in SQLite (node:sqlite): scrypt-hashed passwords, random session tokens, match history.
// - WebSocket hub at /ws: presence (online players), rooms (server browser, max 4 players, join at any time),
//   and relaying WebRTC signalling between a room's host and its guests. Game video/audio and inputs travel
//   peer-to-peer over WebRTC; this server never sees them.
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
    res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream',
                         'Content-Length': st.size, 'Cache-Control': 'no-cache' });
    fs.createReadStream(file).pipe(res);
  });
}

async function api(req, res, url) {
  try {
    if (req.method === 'POST' && url.pathname === '/api/register') {
      const { username, password } = await readBody(req);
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
  if (url.pathname === '/' ) return serveFile(res, WEB_DIR, 'lobby.html');
  if (url.pathname === '/play' ) { res.writeHead(302, { Location: '/play/' + url.search }); return res.end(); }
  if (url.pathname.startsWith('/play/')) return serveFile(res, GAME_DIR, url.pathname.slice(6) || 'index.html');
  if (['/guest.html', '/lobby.html', '/net.js'].includes(url.pathname)) return serveFile(res, WEB_DIR, url.pathname.slice(1));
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
    started: r.created,
  }));
}
function send(c, msg) { if (c && c.ws.readyState === 1) c.ws.send(JSON.stringify(msg)); }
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

const wss = new WebSocketServer({ server, path: '/ws', maxPayload: 256 * 1024 });
wss.on('connection', ws => {
  const c = { ws, id: nextConn++, user: null, room: null, role: null };
  clients.set(c.id, c);
  ws.on('message', raw => {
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
        rooms.set(id, { id, name, hostUser: c.user, hostConn: null, max, status: 'starting', players: new Map(),
                        match, peak: 1, created: now() });
        send(c, { t: 'created', room: id });
        return broadcastLobby();
      }
      case 'host': {       // the game page attaches as the host of a room it created
        const r = rooms.get(m.room);
        if (!r || r.hostUser.id !== c.user.id) return send(c, { t: 'error', msg: 'Room not found' });
        clearTimeout(r.closeTimer);
        if (r.hostConn && r.hostConn !== c.id) { const old = clients.get(r.hostConn); if (old) { old.room = null; old.role = null; } }
        r.hostConn = c.id; r.status = 'playing';
        c.room = r.id; c.role = 'host';
        send(c, { t: 'hosting', room: r.id, name: r.name });
        // guests already waiting get (re)connected
        for (const [slot, p] of r.players) send(c, { t: 'guest-join', peer: p.conn, slot, name: p.user.username });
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
        send(clients.get(r.hostConn), { t: 'guest-join', peer: c.id, slot, name: c.user.username });
        return broadcastLobby();
      }
      case 'leave': leaveRoom(c); return;
      case 'signal': {     // WebRTC offer/answer/ICE between members of the same room
        const to = clients.get(Number(m.to));
        if (!to || !c.room || to.room !== c.room) return;
        return send(to, { t: 'signal', from: c.id, data: m.data });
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
