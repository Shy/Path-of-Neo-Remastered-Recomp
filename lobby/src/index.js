// Path of Neo Remastered online co-op lobby (Cloudflare Worker + Durable Objects, free plan).
// The user's own Shinobi lobby (shinobi_port/tools/online/worker, 2026-12-09), copied as a SEPARATE worker ("pon-lobby",
// its own Durable Objects, "PON1:" codes) so Shinobi's live worker and players are never touched. NOT DEPLOYED.
// It only swaps the two players' connection codes; the game traffic goes straight between them.
// Routes: POST /room, GET /room/<R>, PUT|GET /room/<R>/guest, GET|PUT|DELETE /room/<R>/seat, GET /rooms?ver=N,
// POST /match, GET|DELETE /match/<ticket>, POST /match/<ticket>/room, GET /match?ver=N. Details: the Shinobi worker.

const ROOM_CHARS = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // no 0/O/1/I
const ROOM_TTL_MS = 24 * 60 * 60 * 1000; // 24 hours (a renewal starts it again; 2026-12-02: was 3 h - a long session that dropped got a new code the guest could not follow)
const MAX_CODE = 8192;

function json(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "content-type": "application/json", "access-control-allow-origin": "*" },
  });
}

function newRoomCode() {
  const bytes = new Uint8Array(6);
  crypto.getRandomValues(bytes);
  let code = "";
  for (const b of bytes) code += ROOM_CHARS[b % ROOM_CHARS.length];
  return code;
}

function newToken() {
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  return Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");
}

const SEAT_TTL_MS = 12 * 1000; // a room-screen seat not renewed for this long is empty
const LIST_TTL_MS = 35 * 1000; // a public room not refreshed for this long is not shown (2026-12-05: was 60 s; the
// launcher's room-screen seat refreshes it every 15 s)
const MAX_LISTED = 50; // rooms shown at once (newest first)
const MAX_PER_IP = 2; // live listed rooms from one address (2026-12-02: one person cannot fill the list)
const MAX_TOTAL = 200; // live listed rooms in all

// a shown name: at most 24 characters of letters, digits, spaces and a little punctuation
function cleanName(name) {
  const s = String(name || "").replace(/[^\p{L}\p{N} _\-.'!?&()]/gu, "").replace(/\s+/g, " ").trim();
  return (s || "Player").slice(0, 24);
}

function directory(env) {
  return env.DIRECTORY.get(env.DIRECTORY.idFromName("directory"));
}

async function readCode(request) {
  const text = (await request.text()).trim();
  if (!/^PON\d:/.test(text) || text.length > MAX_CODE) return null;
  return text;
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const parts = url.pathname.split("/").filter(Boolean);
    if (request.method === "OPTIONS") return new Response(null, { headers: { "access-control-allow-origin": "*", "access-control-allow-methods": "GET,POST,PUT,DELETE", "access-control-allow-headers": "content-type,x-room-token" } });
    // GET /turn -> {"host","port","username","credential"}: short-lived (24 h) relay credentials from Cloudflare Realtime
    // TURN, for players whose routers block a direct connection. Needs the Worker secrets TURN_KEY_ID and
    // TURN_KEY_API_TOKEN (README); without them -> 404 and the players try direct only.
    if (parts[0] === "turn" && parts.length === 1 && request.method === "GET") {
      if (!env.TURN_KEY_ID || !env.TURN_KEY_API_TOKEN) return json({ error: "no relay set up" }, 404);
      const res = await fetch(`https://rtc.live.cloudflare.com/v1/turn/keys/${env.TURN_KEY_ID}/credentials/generate-ice-servers`, {
        method: "POST",
        headers: { authorization: `Bearer ${env.TURN_KEY_API_TOKEN}`, "content-type": "application/json" },
        body: JSON.stringify({ ttl: 86400 }),
      });
      if (!res.ok) return json({ error: "relay credentials failed" }, 502);
      const data = await res.json();
      const servers = Array.isArray(data.iceServers) ? data.iceServers : [data.iceServers];
      for (const s of servers) {
        const urls = Array.isArray(s?.urls) ? s.urls : [s?.urls];
        // the game's ICE library (libjuice) relays over UDP: the first turn: ...?transport=udp address (not port 53)
        const udp = urls.find((u) => typeof u === "string" && /^turn:/.test(u) && /transport=udp/.test(u) && !/:53\?/.test(u));
        if (udp && s.username && s.credential) {
          const m = /^turn:([^:?]+):(\d+)/.exec(udp);
          if (m) return json({ host: m[1], port: Number(m[2]), username: s.username, credential: s.credential });
        }
      }
      return json({ error: "no UDP relay in the answer" }, 502);
    }
    if (parts[0] === "rooms" && parts.length === 1 && request.method === "GET")
      return directory(env).fetch("https://directory/list" + new URL(request.url).search);
    // Quick match (2026-12-09): two players looking at the same time are paired; the one who waited longer hosts.
    if (parts[0] === "match") {
      const mm = env.MATCH.get(env.MATCH.idFromName("match"));
      const ip = request.headers.get("cf-connecting-ip") || "";
      const fwd = { method: request.method, headers: { "x-ip": ip } };
      if (request.method === "POST" || request.method === "PUT") fwd.body = (await request.text()).slice(0, 1024);
      if (parts.length === 1 && request.method === "POST") return mm.fetch("https://match/new", fwd);
      if (parts.length === 1 && request.method === "GET") return mm.fetch("https://match/count" + url.search, fwd);
      const t = parts[1] || "";
      if (!/^[0-9a-f]{32}$/.test(t)) return json({ error: "bad ticket" }, 400);
      if (parts.length === 2 && (request.method === "GET" || request.method === "DELETE")) return mm.fetch("https://match/t/" + t, fwd);
      if (parts.length === 3 && parts[2] === "room" && request.method === "POST") return mm.fetch("https://match/room/" + t, fwd);
      return json({ error: "not found" }, 404);
    }
    if (parts[0] !== "room") return json({ error: "not found" }, 404);

    if (request.method === "POST" && parts.length === 1) {
      const code = await readCode(request);
      if (!code) return json({ error: "not a Path of Neo code" }, 400);
      for (let attempt = 0; attempt < 5; attempt++) {
        const room = newRoomCode();
        const stub = env.ROOMS.get(env.ROOMS.idFromName(room));
        const token = newToken();
        const res = await stub.fetch("https://room/create", { method: "POST", body: code, headers: { "x-room-token": token } });
        if (res.status === 200) return json({ room, token });
      }
      return json({ error: "busy, try again" }, 503);
    }

    const room = (parts[1] || "").toUpperCase();
    if (!/^[A-Z0-9]{6}$/.test(room)) return json({ error: "bad room code" }, 400);
    const stub = env.ROOMS.get(env.ROOMS.idFromName(room));
    if (parts.length === 2 && request.method === "GET") return stub.fetch("https://room/host");
    if (parts.length === 3 && parts[2] === "host" && request.method === "PUT") {
      const code = await readCode(request);
      if (!code) return json({ error: "not a Path of Neo code" }, 400);
      return stub.fetch("https://room/renew", { method: "PUT", body: code, headers: { "x-room-token": request.headers.get("x-room-token") || "" } });
    }
    if (parts.length === 3 && parts[2] === "list" && (request.method === "PUT" || request.method === "DELETE")) {
      let name = "";
      let ver = 0;
      if (request.method === "PUT") {
        try {
          const body = await request.json();
          name = cleanName(body.name);
          ver = Number.isInteger(body.ver) ? body.ver : 0; // (the game's online protocol: the launcher marks other versions)
        } catch {
          return json({ error: "body must be {\"name\":\"...\"}" }, 400);
        }
      }
      // (2026-12-02) the host's country (Cloudflare knows it: players pick nearby hosts) and address (at most 2 listed
      // rooms per address: one person cannot fill the list)
      const country = /^[A-Z]{2}$/.test(request.cf?.country || "") ? request.cf.country : "";
      const ip = request.headers.get("cf-connecting-ip") || "";
      return stub.fetch("https://room/list", {
        method: request.method,
        body: request.method === "PUT" ? JSON.stringify({ room, name, ver, country, ip }) : null,
        headers: { "x-room-token": request.headers.get("x-room-token") || "" },
      });
    }
    if (parts.length === 3 && parts[2] === "seat" && ["GET", "PUT", "DELETE"].includes(request.method)) {
      let body = null;
      if (request.method !== "GET") {
        try {
          body = await request.json();
        } catch {
          return json({ error: "bad seat" }, 400);
        }
        body.room = room;
        body.country = /^[A-Z]{2}$/.test(request.cf?.country || "") ? request.cf.country : "";
        body.ip = request.headers.get("cf-connecting-ip") || "";
      }
      return stub.fetch("https://room/seat", {
        method: request.method,
        body: body ? JSON.stringify(body) : null,
        headers: { "x-room-token": request.headers.get("x-room-token") || "" },
      });
    }
    if (parts.length === 3 && parts[2] === "guest" && request.method === "PUT") {
      const code = await readCode(request);
      if (!code) return json({ error: "not a Path of Neo code" }, 400);
      return stub.fetch("https://room/guest", { method: "PUT", body: code });
    }
    if (parts.length === 3 && parts[2] === "guest" && request.method === "GET") return stub.fetch("https://room/guest");
    return json({ error: "not found" }, 404);
  },
};

export class Room {
  constructor(state, env) {
    this.state = state;
    this.env = env;
  }

  async fetch(request) {
    const path = new URL(request.url).pathname;
    const storage = this.state.storage;
    if (path === "/list") {
      // the server browser: only the room's host (its token) lists, refreshes or unlists it
      const token = await storage.get("token");
      if (!token || token !== request.headers.get("x-room-token")) return json({ error: "not this room's host" }, 403);
      if (request.method === "DELETE") {
        const room = await storage.get("listedAs");
        await storage.delete("listedAs");
        if (room) await directory(this.env).fetch("https://directory/remove", { method: "POST", body: JSON.stringify({ room }) });
        return json({ ok: true });
      }
      const body = await request.text();
      const { room } = JSON.parse(body);
      await storage.put("listedAs", room);
      return directory(this.env).fetch("https://directory/add", { method: "POST", body });
    }
    if (path === "/create") {
      if (await storage.get("host")) return json({ error: "taken" }, 409);
      await storage.put("host", await request.text());
      await storage.put("token", request.headers.get("x-room-token") || "");
      await storage.setAlarm(Date.now() + ROOM_TTL_MS);
      return json({ ok: true });
    }
    if (path === "/renew") {
      // the same room for the host's next session (player 2 left or was cut off): only with the room's token
      const token = await storage.get("token");
      if (!token || token !== request.headers.get("x-room-token")) return json({ error: "not this room's host" }, 403);
      await storage.put("host", await request.text());
      await storage.delete("guest");
      await storage.setAlarm(Date.now() + ROOM_TTL_MS);
      return json({ ok: true });
    }
    const host = await storage.get("host");
    if (!host) return json({ error: "no such room (or it expired)" }, 404);
    if (path === "/host") return json({ host });
    if (path === "/seat") return this.seat(request, host);
    if (path === "/guest" && request.method === "PUT") {
      await storage.put("guest", await request.text());
      return json({ ok: true });
    }
    if (path === "/guest") {
      const guest = await storage.get("guest");
      return guest ? json({ guest }) : json({ waiting: true }, 404);
    }
    return json({ error: "not found" }, 404);
  }

  // the room screen: who is in, kept alive by each launcher every 2 s (a seat not renewed for 12 s is empty)
  async seat(request, hostCode) {
    const storage = this.state.storage;
    const now = Date.now();
    const live = (x) => (x && now - x.beat < SEAT_TTL_MS ? x : null);
    let b = null;
    if (request.method !== "GET") {
      b = await request.json();
      const role = b.role === "host" ? "host" : "guest";
      if (role === "host") {
        const token = await storage.get("token");
        if (!token || token !== request.headers.get("x-room-token")) return json({ error: "not this room's host" }, 403);
      }
      if (request.method === "DELETE") {
        if (role === "host") {
          const listed = await storage.get("listedAs");
          if (listed) await directory(this.env).fetch("https://directory/remove", { method: "POST", body: JSON.stringify({ room: listed }) });
          await storage.deleteAll();
          return json({ ok: true, closed: true });
        }
        const g = await storage.get("seat_guest");
        if (g && g.id === String(b.id || "")) await storage.delete("seat_guest");
        await this.relist(now, true);
        return json({ ok: true });
      }
      const id = String(b.id || "").slice(0, 40);
      if (role === "guest") {
        const g = live(await storage.get("seat_guest"));
        if (g && g.id !== id) return json({ error: "full" }, 409);
      }
      const old = await storage.get("seat_" + role);
      await storage.put("seat_" + role, {
        id, name: cleanName(b.name), ver: Number.isInteger(b.ver) ? b.ver : 0, playing: !!b.playing, beat: now,
        since: old && old.id === id && now - old.beat < SEAT_TTL_MS ? old.since : now,
        pub: !!b.public, country: b.country || "", ip: b.ip || "",
      });
      await storage.put("roomCode", b.room);
    }
    const h = live(await storage.get("seat_host"));
    const g = live(await storage.get("seat_guest"));
    const show = (x) => (x ? { name: x.name, ver: x.ver, playing: x.playing, age: Math.round((now - x.since) / 1000) } : null);
    if (b) await this.relist(now, false);
    return json({
      host: show(h), guest: show(g), players: (h ? 1 : 0) + (g ? 1 : 0),
      started: !!(h && h.playing && hostCode && hostCode !== "PON1:pending"),
    });
  }

  // the public list entry follows the host's seat: listed while "public" is on, with players and in-game (refreshed
  // every 15 s, or at once when something shown changes)
  async relist(now, force) {
    const storage = this.state.storage;
    const h = await storage.get("seat_host");
    const room = await storage.get("roomCode");
    if (!room) return;
    const listed = await storage.get("listedAs");
    if (!h || !h.pub || now - h.beat >= SEAT_TTL_MS) {
      if (listed) {
        await storage.delete("listedAs");
        await storage.delete("listSig");
        await directory(this.env).fetch("https://directory/remove", { method: "POST", body: JSON.stringify({ room: listed }) });
      }
      return;
    }
    const g = await storage.get("seat_guest");
    const players = 1 + (g && now - g.beat < SEAT_TTL_MS ? 1 : 0);
    const sig = h.name + "|" + players + "|" + (h.playing ? 1 : 0);
    const last = (await storage.get("listSig")) || { sig: "", at: 0 };
    if (!force && listed && last.sig === sig && now - last.at < 15000) return;
    const res = await directory(this.env).fetch("https://directory/add", {
      method: "POST",
      body: JSON.stringify({ room, name: h.name, ver: h.ver, country: h.country, ip: h.ip, players, playing: h.playing }),
    });
    if (res.status === 200) {
      await storage.put("listedAs", room);
      await storage.put("listSig", { sig, at: now });
    }
  }

  async alarm() {
    const room = await this.state.storage.get("listedAs");
    if (room) await directory(this.env).fetch("https://directory/remove", { method: "POST", body: JSON.stringify({ room }) });
    await this.state.storage.deleteAll();
  }
}

// The public room list (one object). Entries: "r:<ROOM>" -> {name, beat}. Not refreshed for 60 s = not shown (and
// deleted the next time the list is read).
export class Directory {
  constructor(state) {
    this.state = state;
  }

  async fetch(request) {
    const path = new URL(request.url).pathname;
    const storage = this.state.storage;
    if (path === "/add") {
      const { room, name, ver, country, ip, players, playing } = await request.json();
      if (!/^[A-Z0-9]{6}$/.test(room)) return json({ error: "bad room code" }, 400);
      const now = Date.now();
      const old = await storage.get("r:" + room);
      if (!old) {
        // a new listing: at most 2 live rooms per address, MAX_TOTAL live rooms in all
        const all = await storage.list({ prefix: "r:" });
        let fromIp = 0, live = 0;
        for (const [, v] of all) {
          if (now - v.beat > LIST_TTL_MS) continue;
          ++live;
          if (ip && v.ip === ip) ++fromIp;
        }
        if (fromIp >= MAX_PER_IP) return json({ error: "too many rooms listed from this address" }, 429);
        if (live >= MAX_TOTAL) return json({ error: "the room list is full, try again soon" }, 429);
      }
      await storage.put("r:" + room, {
        name: cleanName(name), beat: now, since: old ? old.since : now,
        ver: Number.isInteger(ver) ? ver : 0, country: country || "", ip: ip || "",
        players: players === 2 ? 2 : players === 1 ? 1 : 0, playing: !!playing,
      });
      return json({ ok: true });
    }
    if (path === "/remove") {
      const { room } = await request.json();
      await storage.delete("r:" + room);
      return json({ ok: true });
    }
    if (path === "/list") {
      const now = Date.now();
      const all = await storage.list({ prefix: "r:" });
      const rooms = [];
      const stale = [];
      for (const [key, v] of all) {
        if (now - v.beat > LIST_TTL_MS) stale.push(key);
        else rooms.push({ room: key.slice(2), name: v.name, age: Math.round((now - (v.since || v.beat)) / 1000),
                          ver: v.ver || 0, country: v.country || "",
                          players: v.players || 0, playing: !!v.playing }); // (the address is never shown)
      }
      if (stale.length) await storage.delete(stale.slice(0, 128));
      // (2026-12-02, X20) ?ver=N: rooms of the asker's version first (rooms it cannot join do not crowd the 50 out),
      // then newest first; "total" tells the launcher how many are open when the list is cut
      const me = Number(new URL(request.url).searchParams.get("ver") || 0);
      rooms.sort((a, b) => ((me && b.ver === me) - (me && a.ver === me)) || a.age - b.age);
      return json({ rooms: rooms.slice(0, MAX_LISTED), total: rooms.length });
    }
    return json({ error: "not found" }, 404);
  }
}

// Quick match queue (see the top of the file). In memory: if the object restarts, tickets answer 404 and the launchers
// simply look again.
const MATCH_IDLE_MS = 15 * 1000; // a ticket not read for this long is dropped (its launcher closed)
const MATCH_ROOM_MS = 30 * 1000; // the host must make its room this soon after the pairing
const MATCH_DONE_MS = 60 * 1000; // a finished pairing is forgotten after this
const MATCH_MAX = 500; // tickets in all
const MATCH_PER_IP = 20; // tickets from one address (2026-12-09: was 4; many players can share one address behind carrier NAT)

export class Matchmaker {
  constructor(state, env) {
    this.state = state;
    this.perIp = Number(env.MATCH_PER_IP) || MATCH_PER_IP; // (wrangler dev --var MATCH_PER_IP:1000 for load tests)
    this.tickets = new Map(); // ticket -> {id,name,ver,ip,made,seen,state:"waiting"|"host"|"guest"|"lost",partner,room,paired}
  }

  sweep(now) {
    for (const [t, k] of this.tickets) {
      const idle = now - k.seen > MATCH_IDLE_MS;
      const old = k.paired && now - k.paired > MATCH_DONE_MS;
      if (idle || old) {
        this.tickets.delete(t);
        this.dropPartner(k); // (gone before player 2 had the room: the other looks again)
      }
    }
    for (const k of this.tickets.values())
      if (k.state === "host" && !k.room && now - k.paired > MATCH_ROOM_MS) {
        k.state = "lost";
        const p = this.tickets.get(k.partner);
        if (p) p.state = "lost";
      }
  }

  // k is going: its partner looks again unless the pairing finished (player 2 has read the room code)
  dropPartner(k) {
    const p = k.partner && this.tickets.get(k.partner);
    if (!p || p.state === "lost") return;
    const guest = k.state === "guest" ? k : p;
    if (!guest.roomRead) p.state = "lost";
  }

  pair(t, now) {
    const k = this.tickets.get(t);
    if (!k || k.state !== "waiting") return;
    let best = null, bestT = null;
    for (const [ot, o] of this.tickets)
      if (ot !== t && o.state === "waiting" && o.ver === k.ver && o.id !== k.id && (!best || o.made < best.made)) {
        best = o;
        bestT = ot;
      }
    if (!best) return;
    const [hostT, guestT] = best.made <= k.made ? [bestT, t] : [t, bestT];
    const h = this.tickets.get(hostT), g = this.tickets.get(guestT);
    h.state = "host"; h.partner = guestT; h.paired = now;
    g.state = "guest"; g.partner = hostT; g.paired = now;
  }

  view(t, now) {
    const k = this.tickets.get(t);
    if (!k) return json({ state: "gone" }, 404);
    const p = k.partner ? this.tickets.get(k.partner) : null;
    if (k.state === "waiting") {
      let looking = 0;
      for (const o of this.tickets.values()) if (o.state === "waiting" && o.ver === k.ver) looking++;
      return json({ ticket: t, state: "waiting", waited: Math.round((now - k.made) / 1000), looking });
    }
    if (k.state === "lost") return json({ ticket: t, state: "lost" });
    if (k.state === "host") return json({ ticket: t, state: "host", partner: p ? p.name : "Player", room: k.room || null });
    const room = p && p.room ? p.room : null;
    if (room) k.roomRead = true;
    return json({ ticket: t, state: "guest", partner: p ? p.name : "Player", room });
  }

  async fetch(request) {
    const url = new URL(request.url);
    const path = url.pathname;
    const now = Date.now();
    this.sweep(now);
    const ip = request.headers.get("x-ip") || "";
    if (path === "/count") {
      const ver = Number(url.searchParams.get("ver")) || 0;
      let looking = 0;
      for (const o of this.tickets.values()) if (o.state === "waiting" && (!ver || o.ver === ver)) looking++;
      return json({ looking });
    }
    if (path === "/new") {
      let body = {};
      try { body = JSON.parse(await request.text()); } catch { return json({ error: "bad body" }, 400); }
      const ver = Number(body.ver) || 0;
      const id = String(body.id || "").slice(0, 64);
      if (!ver || !id) return json({ error: "bad body" }, 400);
      // one ticket per launcher: a new look replaces its old one
      for (const [ot, o] of this.tickets) if (o.id === id && o.ip === ip) this.tickets.delete(ot);
      let fromIp = 0;
      for (const o of this.tickets.values()) if (o.ip === ip) fromIp++;
      if (fromIp >= this.perIp) return json({ error: "too many from this address" }, 429);
      if (this.tickets.size >= MATCH_MAX) return json({ error: "busy, try again" }, 503);
      const t = newToken();
      this.tickets.set(t, { id, name: cleanName(body.name), ver, ip, made: now, seen: now, state: "waiting" });
      this.pair(t, now);
      return this.view(t, now);
    }
    const m = /^\/(t|room)\/([0-9a-f]{32})$/.exec(path);
    if (!m) return json({ error: "not found" }, 404);
    const t = m[2];
    const k = this.tickets.get(t);
    if (!k) return json({ state: "gone" }, 404);
    if (m[1] === "t" && request.method === "DELETE") {
      this.tickets.delete(t);
      this.dropPartner(k);
      return json({ ok: true });
    }
    k.seen = now;
    if (m[1] === "room") {
      if (k.state !== "host") return json({ error: "not the host" }, 409);
      let body = {};
      try { body = JSON.parse(await request.text()); } catch { return json({ error: "bad body" }, 400); }
      const room = String(body.room || "").toUpperCase();
      if (!/^[A-Z0-9]{6}$/.test(room)) return json({ error: "bad room code" }, 400);
      k.room = room;
      return this.view(t, now);
    }
    this.pair(t, now);
    return this.view(t, now);
  }
}
