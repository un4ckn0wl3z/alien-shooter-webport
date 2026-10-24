// Levels a game can start at (lobby "Host a game" → the game's --start option), read from the game install:
// every level map of the original campaign, the two expansions and survival, except the ending scenes (a level
// whose script loads maps\end.map). Mission titles come from the briefing texts the shop shows (Text/*.txt, Thai
// from lang/th), the mode and difficulty names from strings.ini.
'use strict';
const fs = require('fs');
const path = require('path');

function readText(file, encoding) {
  try { return new TextDecoder(encoding).decode(fs.readFileSync(file)); } catch (e) { return null; }
}
function findFile(dir, name) {     // game files are matched case-insensitively
  try {
    const hit = fs.readdirSync(dir).find(f => f.toLowerCase() === name.toLowerCase());
    return hit ? path.join(dir, hit) : null;
  } catch (e) { return null; }
}
function menuStrings(file, encoding) {   // [menu] section of strings.ini
  const out = {}, text = file && readText(file, encoding);
  let inMenu = false;
  for (const line of (text || '').split(/\r?\n/)) {
    const sec = line.match(/^\s*\[(.+)\]/);
    if (sec) { inMenu = sec[1].toLowerCase() === 'menu'; continue; }
    const kv = inMenu && line.match(/^\s*([^=]+?)\s*=\s*(.*?)\s*$/);
    if (kv) out[kv[1].toLowerCase()] = kv[2];
  }
  return out;
}
function title(text) {             // "MISSION 01:\npenetrating.\n..." → "Penetrating"
  const lines = (text || '').split(/\r?\n/).map(l => l.trim()).filter(Boolean);
  if (!lines.length) return '';
  const head = lines[0].match(/:\s*(.*)$/);
  const t = (head && head[1]) || lines[1] || '';
  return t.replace(/[.\s]+$/, '').replace(/^./, c => c.toUpperCase());
}

const MODES = [
  { id: 'campaign', key: 'campaign', dir: '', text: n => `level_${n}.txt` },
  { id: 'addon', key: 'addon', dir: 'ADDON', text: n => `addon_level_${n}.txt` },
  { id: 'addon2', key: 'addon2', dir: 'ADDON2', text: n => `addon2level_${n}.txt` },
];

function load(dataDir, langDir) {
  const maps = findFile(dataDir, 'Maps');
  if (!maps) return null;
  const strings = {
    en: menuStrings(findFile(dataDir, 'strings.ini'), 'windows-1251'),
    th: menuStrings(langDir && findFile(langDir, 'strings.ini'), 'windows-874'),
  };
  const textDirs = { en: [[findFile(dataDir, 'Text'), 'windows-1251']] };
  textDirs.th = [[langDir && findFile(langDir, 'Text'), 'windows-874'], ...textDirs.en];
  const out = {};
  for (const lang of ['en', 'th']) {
    const s = k => strings[lang][k] || strings.en[k] || k;
    const cap = t => t.charAt(0).toUpperCase() + t.slice(1).toLowerCase();
    const modes = [];
    for (const m of MODES) {
      const dir = m.dir ? findFile(maps, m.dir) : maps;
      const levels = [];
      for (let n = 1; dir && n <= 99; n++) {
        const nn = String(n).padStart(2, '0');
        const map = findFile(dir, `Level_${nn}.map`), script = findFile(dir, `Level_${nn}.lgc`);
        if (!map || !script) break;
        if (/maps\\\\end\.map/i.test(readText(script, 'latin1') || '')) continue;   // the ending, not a level
        let t = '';
        for (const [td, enc] of textDirs[lang]) { const f = td && findFile(td, m.text(nn)); if (f && (t = title(readText(f, enc)))) break; }
        levels.push({ n, title: t });
      }
      if (levels.length) modes.push({ id: m.id, name: cap(s(m.key)), levels });
    }
    if (findFile(maps, 'survive_01.map')) modes.push({ id: 'survival', name: cap(s('survive')), levels: [{ n: 1, title: '' }] });
    out[lang] = { modes, difficulties: ['easy', 'normal', 'hard'].map(k => cap(s(k))) };
  }
  return out;
}

// "<mode>:<level>:<difficulty>" as the game takes it, or '' (the main menu)
function check(list, spec) {
  const m = String(spec || '').match(/^([a-z0-9]+):(\d{1,2}):([0-2])$/);
  if (!m || !list) return '';
  const mode = list.en.modes.find(x => x.id === m[1]);
  return mode && mode.levels.some(l => l.n === Number(m[2])) ? `${m[1]}:${Number(m[2])}:${m[3]}` : '';
}
function label(list, spec, lang) {      // "Original · 3 Penetrating · Hard"
  const v = check(list, spec);
  if (!v) return '';
  const [id, n, d] = v.split(':'), l = list[lang] || list.en, mode = l.modes.find(x => x.id === id);
  const lv = mode.levels.find(x => x.n === Number(n));
  return [mode.name, id === 'survival' ? '' : (n + (lv.title ? ' ' + lv.title : '')), l.difficulties[d]].filter(Boolean).join(' · ');
}

module.exports = { load, check, label };
