// Shared client helpers for the lobby and the game page (solo, online host or online guest).
// Research and educational use only.
(function () {
  'use strict';
  const store = {
    get(k) { try { return localStorage.getItem(k); } catch (e) { return null; } },
    set(k, v) { try { v == null ? localStorage.removeItem(k) : localStorage.setItem(k, v); } catch (e) {} },
  };

  const Net = {
    token: store.get('as_token'),
    username: store.get('as_user'),
    ws: null,
    conn: 0,
    handlers: {},
    _queue: [],
    _closed: false,

    signedIn() { return !!this.token; },
    saveLogin(token, username) {
      this.token = token; this.username = username;
      store.set('as_token', token); store.set('as_user', username);
    },
    logout() {
      if (this.token) fetch('/api/logout', { method: 'POST', headers: { Authorization: 'Bearer ' + this.token } });
      this.saveLogin(null, null);
      if (this.ws) { this._closed = true; this.ws.close(); }
    },
    async api(path, body) {
      const r = await fetch(path, {
        method: body ? 'POST' : 'GET',
        headers: Object.assign({ 'Content-Type': 'application/json' }, this.token ? { Authorization: 'Bearer ' + this.token } : {}),
        body: body ? JSON.stringify(body) : undefined,
      });
      const data = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(data.error || ('HTTP ' + r.status));
      return data;
    },
    on(type, fn) { this.handlers[type] = fn; return this; },
    send(msg) {
      if (this.ws && this.ws.readyState === 1 && this._authed) this.ws.send(JSON.stringify(msg));
      else this._queue.push(msg);
    },
    // binary messages (online play input bundles) keep their order with the JSON ones while reconnecting
    sendBinary(buf) {
      if (this.ws && this.ws.readyState === 1 && this._authed) this.ws.send(buf);
      else this._queue.push(buf);
    },
    _flush(x) { if (x instanceof Uint8Array || x instanceof ArrayBuffer) this.sendBinary(x); else this.send(x); },
    // Connect and authenticate; reconnects automatically. onReady runs after every successful (re)authentication.
    connect(onReady) {
      this._closed = false;
      const proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
      const ws = new WebSocket(proto + location.host + '/ws');
      ws.binaryType = 'arraybuffer';
      this.ws = ws; this._authed = false;
      ws.onopen = () => ws.send(JSON.stringify({ t: 'auth', token: this.token }));
      ws.onmessage = ev => {
        if (ev.data instanceof ArrayBuffer) { if (this.handlers.binary) this.handlers.binary(new Uint8Array(ev.data)); return; }
        let m; try { m = JSON.parse(ev.data); } catch (e) { return; }
        if (m.t === 'auth-ok') {
          this._authed = true; this.conn = m.conn; this.username = m.username;
          const q = this._queue; this._queue = [];
          if (onReady) onReady();
          q.forEach(x => this._flush(x));
        }
        const h = this.handlers[m.t];
        if (h) h(m);
      };
      ws.onclose = () => {
        this._authed = false;
        if (this.handlers.disconnected) this.handlers.disconnected();
        if (!this._closed) setTimeout(() => this.connect(onReady), 2000);
      };
    },
  };

  // Input encoding shared by guest and host: flags as understood by the engine's Control() (see src/coop.c).
  Net.INPUT = { LEFT: 0x80, RIGHT: 0x100, UP: 0x400, DOWN: 0x200, FIRE: 0x4000 | 0x21, MOVE: 0x8000 | 0x44 };
  Net.COLORS = ['#82e65a', '#5aaaff', '#ffd246', '#ff6e64'];
  window.Net = Net;
})();
