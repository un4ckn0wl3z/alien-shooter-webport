// Account inventory and web shop for the Alien Shooter web port (research and educational use only).
//
// A signed-in player's inventory (money, weapons, ammo, items) belongs to the account: the game keeps it in
// its registry keys PlayerMoney, PlayerWeapon0-9, PlayerAmmo0-9 and PlayerItem0-11, and the port (src/profile.c)
// syncs those with this server. The web shop sells by the game's own rules, with prices and names read from
// the player's game install at startup (nothing from the game is stored in this repository). A guest in
// someone else's online game brings its weapons, ammo and armour (see loadout()).
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const { loadIcons } = require('./vidicons');

const NW = 10, NI = 12;
// PlayerItem indices (shop vids 720 + index)
const IMPLANTS = [0, 1, 2, 3], ARMOUR = [4, 5, 6], LIFE = 7, MAX_LIVES = 5, MAX_IMPLANT = 3;

function clampInt(v, lo, hi) { v = Math.trunc(Number(v) || 0); return v < lo ? lo : v > hi ? hi : v; }
function emptyProfile() {
  return { money: 0, weapons: Array(NW).fill(0), ammo: Array(NW).fill(0), items: Array(NI).fill(0), maxAmmo: null, undo: [] };
}
function sanitize(p) {
  const out = emptyProfile();
  if (!p || typeof p !== 'object') return out;
  out.money = clampInt(p.money, 0, 1e9);
  for (let i = 0; i < NW; i++) {
    out.weapons[i] = p.weapons && p.weapons[i] ? 1 : 0;
    out.ammo[i] = clampInt(p.ammo && p.ammo[i], 0, 1e7);
  }
  for (let i = 0; i < NI; i++) out.items[i] = clampInt(p.items && p.items[i], 0, 99);
  if (Array.isArray(p.maxAmmo)) out.maxAmmo = p.maxAmmo.slice(0, NW).map(v => clampInt(v, 0, 1e7));
  if (Array.isArray(p.undo)) out.undo = p.undo.slice(-50);
  return out;
}

// The game sends what its inventory was when it last heard from the server (base) and what it is now; the
// difference is applied to the stored inventory, so purchases made on the web in the meantime are kept.
function merge(cur, base, now) {
  now = sanitize(now);
  if (!cur || !base) return Object.assign(now, { undo: [] });
  base = sanitize(base);
  const out = sanitize(cur);
  out.money = clampInt(out.money + now.money - base.money, 0, 1e9);
  for (let i = 0; i < NW; i++) {
    if (now.weapons[i] !== base.weapons[i]) out.weapons[i] = now.weapons[i];
    out.ammo[i] = clampInt(out.ammo[i] + now.ammo[i] - base.ammo[i], 0, 1e7);
  }
  for (let i = 0; i < NI; i++) out.items[i] = clampInt(out.items[i] + now.items[i] - base.items[i], 0, 99);
  if (now.maxAmmo) out.maxAmmo = now.maxAmmo;
  out.undo = [];        // what the game has seen can't be sold back
  return out;
}

// ---------------------------------------------------------------- the game's shop data
function readText(file, encoding) {
  try { return new TextDecoder(encoding).decode(fs.readFileSync(file)); } catch (e) { return null; }
}
function findFile(dir, name) {     // game files are matched case-insensitively
  try {
    const hit = fs.readdirSync(dir).find(f => f.toLowerCase() === name.toLowerCase());
    return hit ? path.join(dir, hit) : null;
  } catch (e) { return null; }
}
function loadTables(dataDir) {
  const src = readText(findFile(findFile(dataDir, 'Maps') || dataDir, 'common_table.lgc') || '', 'windows-1251');
  if (!src) return null;
  const arr = name => {
    const m = src.match(new RegExp('static\\s+int\\s+' + name + '\\s*\\[\\d*\\]\\s*=\\s*\\{([^}]*)\\}'));
    return m ? m[1].split(',').map(s => parseInt(s, 10) || 0) : null;
  };
  const t = { weaponPrice: arr('WeaponPrice'), ammoPrice: arr('AmmoPrice'), itemPrice: arr('ItemPrice'), ammoPack: arr('GettingAmmo') };
  return t.weaponPrice && t.ammoPrice && t.itemPrice && t.ammoPack ? t : null;
}
// "WEAPON 02:\nshotgun\n\nPARAMETERS: ..." -> name "shotgun", the rest as the description. For weapons, ammo and
// equipment the first line is only a heading ("WEAPON 02:", "EQUIPMENT:"), so the second line is the name.
function describe(text, headed) {
  if (!text) return null;
  const lines = text.replace(/\r/g, '').split('\n').map(s => s.trim());
  const first = lines.find(Boolean) || '';
  let i = lines.indexOf(first), name = first.replace(/:$/, '');
  if (first.endsWith(':') && lines[i + 1]) {
    const detail = lines[i + 1];
    name = headed ? detail : name + ' (' + detail + ')';
    i++;
  }
  const desc = lines.slice(i + 1).join('\n').replace(/\n{3,}/g, '\n\n').trim();
  return { name: name.charAt(0).toUpperCase() + name.slice(1), desc };
}
function loadCatalog(dataDir, langDir, lang) {
  const tables = loadTables(dataDir);
  if (!tables) return null;
  const textDirs = [];
  if (lang === 'th' && langDir) textDirs.push([findFile(langDir, 'Text'), 'windows-874']);
  textDirs.push([findFile(dataDir, 'Text'), 'windows-1251']);
  const text = (name, headed) => {
    for (const [dir, enc] of textDirs) { const f = dir && findFile(dir, name); if (f) return describe(readText(f, enc), headed); }
    return null;
  };
  const pad = i => String(i).padStart(2, '0');
  const weapons = [];
  for (let i = 0; i < NW; i++) {
    const w = text('weapon_' + pad(i) + '.txt', true), a = text('ammo_' + pad(i) + '.txt', true);
    if (!w) continue;
    weapons.push({ i, name: w.name, desc: w.desc, price: tables.weaponPrice[i] || 0, icon: 'weapon_' + i, ammoIcon: 'ammo_' + i,
                   ammoName: a ? a.name : '', ammoPrice: tables.ammoPrice[i] || 0, ammoPack: tables.ammoPack[i] || 0 });
  }
  const items = [];
  for (let i = 0; i < NI; i++) {
    const t = text('item_' + (720 + i) + '.txt', i >= LIFE);
    items.push({ i, name: t ? t.name : 'Item ' + (720 + i), desc: t ? t.desc : '', price: tables.itemPrice[i] || 0, icon: 'item_' + i,
                 kind: IMPLANTS.includes(i) ? 'implant' : ARMOUR.includes(i) ? 'armour' : i === LIFE ? 'life' : 'equipment',
                 max: IMPLANTS.includes(i) ? MAX_IMPLANT : i === LIFE ? MAX_LIVES : 1 });
  }
  return { weapons, items, tables };
}

// ---------------------------------------------------------------- shop rules (the game's own, from SHOP.LGC)
function buy(p, cat, kind, i) {
  const t = cat.tables;
  if (kind === 'weapon') {
    const price = t.weaponPrice[i] || 0;
    if (!(price > 0) || i < 0 || i >= NW) return 'Not for sale';
    if (p.weapons[i]) return 'You already have it';
    if (p.money < price) return 'Not enough money';
    p.money -= price; p.weapons[i] = 1;
    p.undo.push({ kind, i, refund: price });
    return null;
  }
  if (kind === 'ammo') {
    const price = t.ammoPrice[i] || 0, pack = t.ammoPack[i] || 0;
    if (!(price > 0) || !(pack > 0) || i < 0 || i >= NW) return 'Not for sale';
    const max = p.maxAmmo && p.maxAmmo[i];
    if (!max) return 'Play the game once so it can report how much ammo each weapon holds';
    if (p.ammo[i] >= max) return 'Full';
    if (p.money < price) return 'Not enough money';
    const before = p.ammo[i];
    p.money -= price; p.ammo[i] = Math.min(max, p.ammo[i] + pack);
    p.undo.push({ kind, i, refund: price, ammo: p.ammo[i] - before });
    return null;
  }
  if (kind === 'item') {
    if (i < 0 || i >= NI) return 'Not for sale';
    const price = t.itemPrice[i] || 0;
    if (IMPLANTS.includes(i)) {
      if (p.items[i] >= MAX_IMPLANT) return 'Already at the maximum';
      if (p.money < price) return 'Not enough money';
      p.money -= price; p.items[i]++;
      p.undo.push({ kind, i, refund: price });
      return null;
    }
    if (ARMOUR.includes(i)) {
      // one armour at a time; the one you wear is traded in at full price
      if (p.items[i]) return 'You already wear it';
      const tradeIn = ARMOUR.reduce((s, k) => s + (t.itemPrice[k] || 0) * p.items[k], 0);
      if (p.money + tradeIn < price) return 'Not enough money';
      const before = ARMOUR.map(k => p.items[k]);
      ARMOUR.forEach(k => { p.items[k] = 0; });
      p.money -= price - tradeIn; p.items[i] = 1;
      p.undo.push({ kind, i, refund: price - tradeIn, armourBefore: before });
      return null;
    }
    const max = i === LIFE ? MAX_LIVES : 1;
    if (p.items[i] >= max) return i === LIFE ? 'Already at the maximum' : 'You already have it';
    if (p.money < price) return 'Not enough money';
    p.money -= price; p.items[i]++;
    p.undo.push({ kind, i, refund: price });
    return null;
  }
  return 'Unknown item';
}
// Like the game's shop, only what was bought here since the game last synced can be sold back (full refund).
function undoLast(p, kind, i) {
  for (let k = p.undo.length - 1; k >= 0; k--) {
    const u = p.undo[k];
    if (u.kind !== kind || u.i !== i) continue;
    p.undo.splice(k, 1);
    p.money += u.refund;
    if (kind === 'weapon') p.weapons[i] = 0;
    else if (kind === 'ammo') p.ammo[i] = Math.max(0, p.ammo[i] - u.ammo);
    else if (u.armourBefore) ARMOUR.forEach((a, j) => { p.items[a] = u.armourBefore[j]; });
    else p.items[i] = Math.max(0, p.items[i] - 1);
    return null;
  }
  return 'Only items bought here since you last played can be sold back';
}

function init(db, dataDir, langDir) {
  db.exec(`CREATE TABLE IF NOT EXISTS profiles (
             user_id INTEGER PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
             data TEXT NOT NULL,
             rev INTEGER NOT NULL,
             updated_at INTEGER NOT NULL)`);
  const getQ = db.prepare('SELECT data, rev FROM profiles WHERE user_id = ?');
  const putQ = db.prepare(`INSERT INTO profiles (user_id, data, rev, updated_at) VALUES (?, ?, 1, ?)
                           ON CONFLICT(user_id) DO UPDATE SET data = excluded.data, rev = rev + 1, updated_at = excluded.updated_at`);
  const get = uid => { const r = getQ.get(uid); return r ? { profile: sanitize(JSON.parse(r.data)), rev: r.rev } : { profile: null, rev: 0 }; };
  const put = (uid, p) => { putQ.run(uid, JSON.stringify(p), Date.now()); return get(uid); };
  // the shop's pictures, from the install's sprite files (vidicons.js), served at /icons/<name>.png
  const icons = loadIcons(dataDir);
  console.log(`shop pictures: ${icons.size}`);
  const catalogs = {};
  const catalog = lang => (catalogs[lang] = catalogs[lang] || loadCatalog(dataDir, langDir, lang));
  if (!catalog('en')) console.log(`warning: no game shop data in ${dataDir} (Maps/common_table.lgc); the web shop is off`);

  // returns true when it handled the request
  // GET /icons/<name>.png (behind the site's password like the pages, not the account API)
  function icon(res, url) {
    const m = url.pathname.match(/^\/icons\/([a-z0-9_]+)\.png$/), img = m && icons.get(m[1]);
    if (!img) { res.writeHead(404); res.end(); return true; }
    res.writeHead(200, { 'Content-Type': 'image/png', 'Content-Length': img.length, 'Cache-Control': 'public, max-age=86400' });
    res.end(img);
    return true;
  }
  async function api(req, res, url, user, readBody, sendJSON) {
    if (!url.pathname.startsWith('/api/profile') && !url.pathname.startsWith('/api/shop')) return false;
    if (!user) { sendJSON(res, 401, { error: 'Not signed in' }); return true; }
    if (req.method === 'GET' && url.pathname === '/api/profile') { sendJSON(res, 200, get(user.id)); return true; }
    if (req.method === 'POST' && url.pathname === '/api/profile/sync') {
      const { base, now } = await readBody(req);
      const cur = get(user.id).profile;
      sendJSON(res, 200, put(user.id, merge(cur, base, now)));
      return true;
    }
    if (req.method === 'GET' && url.pathname === '/api/shop') {
      const cat = catalog(url.searchParams.get('lang') === 'th' ? 'th' : 'en');
      if (!cat) { sendJSON(res, 503, { error: 'The server has no game data for the shop' }); return true; }
      const { weapons, items } = cat;
      sendJSON(res, 200, Object.assign({ weapons, items }, get(user.id)));
      return true;
    }
    if (req.method === 'POST' && url.pathname === '/api/shop') {
      const { action, kind, index } = await readBody(req);
      const cat = catalog('en');
      if (!cat) { sendJSON(res, 503, { error: 'The server has no game data for the shop' }); return true; }
      const p = get(user.id).profile;
      if (!p) { sendJSON(res, 409, { error: 'Play the game once (signed in) to set up your inventory' }); return true; }
      const err = action === 'sell' ? undoLast(p, kind, index | 0) : buy(p, cat, kind, index | 0);
      if (err) { sendJSON(res, 400, { error: err }); return true; }
      sendJSON(res, 200, put(user.id, p));
      return true;
    }
    sendJSON(res, 404, { error: 'unknown endpoint' });
    return true;
  }
  // what a guest brings into someone else's online game: weapons, ammo and armour
  function loadout(uid) {
    const p = get(uid).profile;
    if (!p) return null;
    const armour = ARMOUR.findIndex(k => p.items[k] > 0);
    return { weapons: p.weapons, ammo: p.ammo, armour: armour >= 0 ? armour + 1 : 0 };
  }
  return { api, loadout, icon };
}

module.exports = { init, merge, sanitize };
