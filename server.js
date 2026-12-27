const http = require("http");
const fs = require("fs");
const os = require("os");
const path = require("path");
const crypto = require("crypto");
const { execFile } = require("child_process");

const PORT = Number(process.env.PORT) || 3000;
const PUBLIC_DIR = path.join(__dirname, "public");
const CLIENT_DIR = path.join(__dirname, "client");
// Tous les fichiers source du client (le serveur les compile ensemble).
const CLIENT_SOURCES = ["main.c", "config.c", "system.c", "net.c", "ui.c"].map((name) =>
  path.join(CLIENT_DIR, name)
);
const COMPILER_DIR = path.join(__dirname, "compiler");
const KEEPALIVE_MS = 20000;
const GEO_TIMEOUT_MS = 4000;
const BUILD_TIMEOUT_MS = 60000;
const OFFLINE_TTL_MS = 7 * 24 * 3600 * 1000;
const PRUNE_INTERVAL_MS = 10 * 60 * 1000;

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
};

// id -> { id, name, os, arch, version, user, ip, country, countryCode, status,
//         pingMs, idleSeconds, caption, connectedAt, lastSeen, statusUpdatedAt }
const clients = new Map();
// id -> { res, ping } : flux ouvert par chaque client executable
const clientStreams = new Map();
// flux ouverts par les navigateurs (interface)
const dashboards = new Set();
// ip -> { country, countryCode } (resultats reussis seulement)
const geoCache = new Map();
// Vrai pendant une compilation (une seule a la fois).
let buildRunning = false;
// id -> ordres en attente de remise au client (messages, ...)
const pendingOrders = new Map();

/* ---------------------------- Outils ---------------------------- */

function cleanText(value, fallback, max) {
  if (typeof value !== "string") return fallback;
  const v = value.replace(/[\u0000-\u001f\u007f]/g, " ").trim().slice(0, max);
  return v || fallback;
}

function cleanIp(address) {
  if (!address) return "inconnu";
  if (address === "::1") return "127.0.0.1";
  return address.replace(/^::ffff:/, "");
}

function isPrivateIp(ip) {
  if (!ip || ip === "inconnu") return true;
  if (ip === "127.0.0.1" || ip === "::1") return true;
  if (ip.startsWith("10.") || ip.startsWith("192.168.") || ip.startsWith("169.254.")) return true;
  if (ip.startsWith("172.")) {
    const second = Number(ip.split(".")[1]);
    if (second >= 16 && second <= 31) return true;
  }
  if (ip.startsWith("fe80:") || /^f[cd]/i.test(ip)) return true; // IPv6 local
  return false;
}

/* ------------------------- Geolocalisation ---------------------- */

function lookupGeo(ip, onResult) {
  if (isPrivateIp(ip)) {
    onResult({ country: "Réseau local", countryCode: "" });
    return;
  }
  if (geoCache.has(ip)) {
    onResult(geoCache.get(ip));
    return;
  }

  let done = false;
  const finish = (result, cache) => {
    if (done) return;
    done = true;
    if (cache) geoCache.set(ip, result);
    onResult(result);
  };

  const req = http.get(
    `http://ip-api.com/json/${encodeURIComponent(ip)}?fields=status,country,countryCode&lang=fr`,
    { timeout: GEO_TIMEOUT_MS },
    (res) => {
      let body = "";
      res.setEncoding("utf8");
      res.on("data", (chunk) => {
        body += chunk;
        if (body.length > 8192) req.destroy();
      });
      res.on("end", () => {
        let result = { country: "Inconnu", countryCode: "" };
        try {
          const data = JSON.parse(body);
          if (data && data.status === "success" && typeof data.country === "string") {
            result = {
              country: data.country.slice(0, 60),
              countryCode: String(data.countryCode || "").slice(0, 2).toUpperCase(),
            };
          }
        } catch {
          /* reponse illisible : on garde Inconnu */
        }
        finish(result, result.country !== "Inconnu");
      });
    }
  );
  req.on("timeout", () => req.destroy());
  req.on("error", () => finish({ country: "Inconnu", countryCode: "" }, false));
}

/* --------------------------- Clients ---------------------------- */

function publicClients() {
  const nowMs = Date.now();
  return [...clients.values()]
    .map((c) => {
      const online = c.status !== "offline";
      let idleSeconds = c.idleSeconds;
      if (online && typeof idleSeconds === "number" && idleSeconds >= 0 && c.statusUpdatedAt) {
        idleSeconds += Math.max(0, Math.floor((nowMs - Date.parse(c.statusUpdatedAt)) / 1000));
      }
      return {
        id: c.id,
        name: c.name,
        os: c.os,
        arch: c.arch,
        version: c.version || "",
        user: c.user || "",
        ip: c.ip,
        country: c.country || "",
        countryCode: c.countryCode || "",
        status: c.status,
        pingMs: online && typeof c.pingMs === "number" ? c.pingMs : null,
        idleSeconds: online && typeof idleSeconds === "number" ? idleSeconds : -1,
        caption: online ? c.caption || "" : "",
        connectedAt: c.connectedAt,
        lastSeen: c.lastSeen,
      };
    })
    .sort((a, b) => {
      const aOff = a.status === "offline" ? 1 : 0;
      const bOff = b.status === "offline" ? 1 : 0;
      if (aOff !== bOff) return aOff - bOff;
      if (aOff === 1) return (b.lastSeen || "").localeCompare(a.lastSeen || "");
      return a.name.localeCompare(b.name);
    });
}

// Ecrit dans un flux SSE sans jamais lever d'erreur si le client est parti.
function writeRaw(res, chunk) {
  if (res.writableEnded || res.destroyed) return;
  try {
    res.write(chunk);
  } catch {
    /* flux deja ferme */
  }
}

function sendEvent(res, payload) {
  writeRaw(res, `data: ${JSON.stringify(payload)}\n\n`);
}

function broadcastClients() {
  const payload = {
    type: "clients",
    clients: publicClients(),
    serverTime: new Date().toISOString(),
  };
  for (const res of dashboards) sendEvent(res, payload);
}

// Retire les clients hors ligne depuis plus de 7 jours.
function pruneOfflineClients() {
  const limit = Date.now() - OFFLINE_TTL_MS;
  let removed = false;
  for (const [id, client] of clients) {
    if (client.status !== "offline" || clientStreams.has(id)) continue;
    const seen = Date.parse(client.lastSeen || "");
    if (Number.isFinite(seen) && seen < limit) {
      clients.delete(id);
      removed = true;
    }
  }
  if (removed) broadcastClients();
}

setInterval(pruneOfflineClients, PRUNE_INTERVAL_MS).unref();

function openStream(req, res) {
  res.writeHead(200, {
    "Content-Type": "text/event-stream; charset=utf-8",
    "Cache-Control": "no-cache, no-transform",
    Connection: "keep-alive",
    "X-Accel-Buffering": "no",
  });
  res.flushHeaders();
  if (res.socket) {
    res.socket.setTimeout(0);
    res.socket.setNoDelay(true);
  }
}

/* ---- Client executable : ouvre un flux et reste connecte. ---- */
function handleClientStream(req, res, params) {
  openStream(req, res);

  let id = cleanText(params.get("id"), "", 64).replace(/[^a-zA-Z0-9_-]/g, "");
  if (!id) id = crypto.randomBytes(8).toString("hex");
  const name = cleanText(params.get("name"), "Client sans nom", 60);
  const os = cleanText(params.get("os"), "inconnu", 40);
  const arch = cleanText(params.get("arch"), "inconnu", 24);
  const version = cleanText(params.get("ver"), "", 24).replace(/[^A-Za-z0-9._-]/g, "");
  const ip = cleanIp(req.socket.remoteAddress);
  const now = new Date().toISOString();

  const previous = clientStreams.get(id);
  if (previous) {
    clearInterval(previous.ping);
    if (!previous.res.writableEnded) previous.res.end();
  }
  pendingOrders.delete(id);

  const old = clients.get(id);
  const sameIp = old && old.ip === ip;

  const client = {
    id,
    name,
    os,
    arch,
    version: version || (sameIp ? old.version || "" : ""),
    user: sameIp ? old.user || "" : "",
    ip,
    country: sameIp ? old.country || "" : "",
    countryCode: sameIp ? old.countryCode || "" : "",
    status: "standby",
    pingMs: null,
    idleSeconds: -1,
    caption: "",
    connectedAt: now,
    lastSeen: now,
    statusUpdatedAt: null,
  };
  clients.set(id, client);

  const ping = setInterval(() => writeRaw(res, ": ping\n\n"), KEEPALIVE_MS);
  const stream = { res, ping };
  clientStreams.set(id, stream);

  sendEvent(res, { type: "hello", id, status: "standby", serverTime: now });
  broadcastClients();

  lookupGeo(ip, (geo) => {
    const current = clients.get(id);
    if (!current || current.ip !== ip) return;
    current.country = geo.country;
    current.countryCode = geo.countryCode;
    broadcastClients();
  });

  res.on("close", () => {
    clearInterval(ping);
    if (clientStreams.get(id) !== stream) return;
    clientStreams.delete(id);
    pendingOrders.delete(id);
    const current = clients.get(id);
    if (current) {
      current.status = "offline";
      current.lastSeen = new Date().toISOString();
    }
    broadcastClients();
  });
}

/* ---- Infos envoyees par le client toutes les 2 s. ---- */
function handleClientStatus(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  const client = clients.get(id);

  if (!client || !clientStreams.has(id)) {
    res.writeHead(404, { "Content-Type": "application/json; charset=utf-8" });
    res.end(JSON.stringify({ ok: false, error: "client inconnu ou hors ligne" }));
    return;
  }

  const user = cleanText(params.get("user"), "", 40);
  const caption = cleanText(params.get("caption"), "", 120);
  const idleRaw = Number.parseInt(params.get("idle") || "", 10);
  const pingRaw = Number.parseInt(params.get("ping") || "", 10);

  if (user) client.user = user;
  client.caption = caption;
  client.idleSeconds =
    Number.isFinite(idleRaw) && idleRaw >= 0 ? Math.min(idleRaw, 30 * 24 * 3600) : -1;
  if (Number.isFinite(pingRaw) && pingRaw >= 0 && pingRaw <= 60000) {
    client.pingMs = pingRaw;
  }
  client.statusUpdatedAt = new Date().toISOString();

  broadcastClients();

  // Ordres en attente : remis une seule fois, dans cette reponse.
  const orders = pendingOrders.get(id);
  if (orders && orders.length) pendingOrders.delete(id);

  res.writeHead(200, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store",
  });
  res.end(JSON.stringify(orders && orders.length ? { ok: true, orders } : { ok: true }));
}

/* ---- Interface : flux d'evenements pour les navigateurs. ---- */
function handleDashboardStream(req, res) {
  openStream(req, res);
  dashboards.add(res);
  sendEvent(res, {
    type: "clients",
    clients: publicClients(),
    serverTime: new Date().toISOString(),
  });
  const ping = setInterval(() => writeRaw(res, ": ping\n\n"), KEEPALIVE_MS);
  res.on("close", () => {
    clearInterval(ping);
    dashboards.delete(res);
  });
}

/* ---------------------- Creation d'un client --------------------- */

// Cherche gcc : variable DISVIEWER_CC, puis dossier compiler/ du serveur.
function findCompiler() {
  const candidates = [];
  if (process.env.DISVIEWER_CC) candidates.push(process.env.DISVIEWER_CC);
  candidates.push(
    path.join(COMPILER_DIR, "bin", "gcc.exe"), // w64devkit
    path.join(COMPILER_DIR, "gcc.exe"),
    path.join(COMPILER_DIR, "w64devkit", "bin", "gcc.exe")
  );
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  return null;
}

// Verifie l'adresse et le port. Rend { host, port, url } ou { error }.
function validateTarget(hostRaw, portRaw) {
  const host = typeof hostRaw === "string" ? hostRaw.trim() : "";
  if (!host || host.length > 253 || !/^[A-Za-z0-9]([A-Za-z0-9.-]*[A-Za-z0-9])?$/.test(host) || host.includes("..")) {
    return { error: "Adresse invalide. Utilise une adresse IP ou un nom de machine." };
  }
  const port = Number(portRaw);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    return { error: "Port invalide (1 à 65535)." };
  }
  return { host, port, url: `http://${host}:${port}` };
}

// Verifie le nom du mutex. Rend { mutex } ou { error }.
function validateMutex(raw) {
  const mutex = typeof raw === "string" ? raw.trim() : "";
  if (!/^[A-Za-z0-9_-]{3,64}$/.test(mutex)) {
    return { error: "Mutex invalide (3 à 64 caractères : lettres, chiffres, - ou _)." };
  }
  return { mutex };
}

// Genere un nom de mutex : MD5 de la date et de l'heure exacte (millisecondes).
let lastMutexTime = 0;
function generateMutex() {
  const t = Math.max(Date.now(), lastMutexTime + 1);
  lastMutexTime = t;
  const d = new Date(t);
  const p = (n, w = 2) => String(n).padStart(w, "0");
  const stamp =
    `${p(d.getDate())}/${p(d.getMonth() + 1)}/${d.getFullYear()} ` +
    `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}.${p(d.getMilliseconds(), 3)}`;
  return crypto.createHash("md5").update(stamp).digest("hex");
}

function sendJson(res, status, payload) {
  res.writeHead(status, { "Content-Type": "application/json; charset=utf-8", "Cache-Control": "no-store" });
  res.end(JSON.stringify(payload));
}

function readJsonBody(req, limit, callback) {
  const chunks = [];
  let size = 0;
  let tooLarge = false;
  let finished = false;

  req.on("data", (chunk) => {
    size += chunk.length;
    if (size > limit) {
      tooLarge = true;
      return;
    }
    chunks.push(chunk);
  });
  req.on("end", () => {
    if (finished) return;
    finished = true;
    if (tooLarge) return callback(new Error("too large"));
    try {
      callback(null, JSON.parse(Buffer.concat(chunks).toString("utf8")) || {});
    } catch {
      callback(new Error("bad json"));
    }
  });
  req.on("error", () => {
    if (finished) return;
    finished = true;
    callback(new Error("read error"));
  });
}

// POST /api/build { host, port, mutex } -> renvoie l'executable Windows compile.
function handleBuild(req, res) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });

    const target = validateTarget(body.host, body.port);
    if (target.error) return sendJson(res, 400, { ok: false, error: target.error });

    const mutexCheck = validateMutex(body.mutex);
    if (mutexCheck.error) return sendJson(res, 400, { ok: false, error: mutexCheck.error });

    const gcc = findCompiler();
    if (!gcc) {
      return sendJson(res, 500, {
        ok: false,
        error:
          "Compilateur introuvable. Décompresse w64devkit dans le dossier compiler/ du serveur (gcc.exe doit être dans compiler/bin/).",
      });
    }
    const missing = CLIENT_SOURCES.find((file) => !fs.existsSync(file));
    if (missing) {
      return sendJson(res, 500, {
        ok: false,
        error: `Source introuvable : client/${path.basename(missing)}.`,
      });
    }
    if (buildRunning) {
      return sendJson(res, 429, {
        ok: false,
        error: "Une compilation est déjà en cours. Réessaie dans un instant.",
      });
    }
    buildRunning = true;

    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "disviewer-build-"));
    const cfgPath = path.join(dir, "build_config.h");
    const outPath = path.join(dir, "disviewer-client.exe");
    fs.writeFileSync(
      cfgPath,
      `#define DEFAULT_SERVER "${target.url}"\n#define DEFAULT_MUTEX "${mutexCheck.mutex}"\n`,
      "utf8"
    );

    const args = [
      "-Os",
      "-s",
      "-mwindows",
      "-include",
      cfgPath,
      "-o",
      outPath,
      ...CLIENT_SOURCES,
      "-lwinhttp",
      "-lshell32",
      "-ladvapi32",
      "-lgdi32",
      "-luser32",
    ];

    execFile(gcc, args, { timeout: BUILD_TIMEOUT_MS, windowsHide: true }, (error, stdout, stderr) => {
      try {
        if (error || !fs.existsSync(outPath)) {
          const detail = String(stderr || stdout || (error && error.message) || "")
            .trim()
            .slice(0, 800);
          console.log(`Compilation échouée pour ${target.url}`);
          sendJson(res, 500, {
            ok: false,
            error: "La compilation a échoué." + (detail ? `\n${detail}` : ""),
          });
        } else {
          const data = fs.readFileSync(outPath);
          console.log(`Client compilé pour ${target.url}, mutex ${mutexCheck.mutex} (${data.length} octets)`);
          res.writeHead(200, {
            "Content-Type": "application/octet-stream",
            "Content-Disposition": 'attachment; filename="disviewer-client.exe"',
            "Content-Length": data.length,
            "Cache-Control": "no-store",
          });
          res.end(data);
        }
      } finally {
        buildRunning = false;
        try {
          fs.rmSync(dir, { recursive: true, force: true });
        } catch {
          /* dossier temporaire déjà supprimé */
        }
      }
    });
  });
}

// POST /api/client/command { ids: [...], action, text } (ou { id, ... }) ->
// met un ordre en attente pour un ou plusieurs clients.
function handleClientCommand(req, res) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });

    let ids = [];
    if (Array.isArray(body.ids)) {
      ids = body.ids.filter((v) => typeof v === "string").map((v) => v.trim());
    } else if (typeof body.id === "string") {
      ids = [body.id.trim()];
    }
    ids = [...new Set(ids.filter(Boolean))].slice(0, 100);
    if (ids.length === 0) {
      return sendJson(res, 404, { ok: false, error: "Client hors ligne." });
    }
    if (body.action !== "message") {
      return sendJson(res, 400, { ok: false, error: "Action inconnue." });
    }
    const text = cleanText(body.text, "", 500);
    if (!text) return sendJson(res, 400, { ok: false, error: "Message vide." });

    // Remis a chaque client dans la reponse de son prochain /api/client/status.
    const sent = [];
    const offline = [];
    for (const id of ids) {
      if (!clientStreams.has(id) || !clients.has(id)) {
        offline.push(id);
        continue;
      }
      const queue = pendingOrders.get(id) || [];
      if (queue.length >= 20) queue.shift();
      queue.push({ action: "message", text });
      pendingOrders.set(id, queue);
      sent.push(id);
    }
    if (sent.length === 0) {
      return sendJson(res, 404, { ok: false, error: "Client hors ligne." });
    }
    console.log(`Message mis en attente pour ${sent.length} client(s) : ${sent.join(", ")}`);
    sendJson(res, 200, { ok: true, sent, offline });
  });
}

function serveStatic(req, res, pathname) {
  const name = pathname === "/" ? "/index.html" : pathname;
  const filePath = path.normalize(path.join(PUBLIC_DIR, name));
  if (!filePath.startsWith(PUBLIC_DIR + path.sep)) {
    res.writeHead(403, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Interdit");
    return;
  }
  fs.readFile(filePath, (err, data) => {
    if (err) {
      res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" });
      res.end("Introuvable");
      return;
    }
    res.writeHead(200, {
      "Content-Type": MIME[path.extname(filePath)] || "application/octet-stream",
      "Cache-Control": "no-store",
    });
    res.end(data);
  });
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url, "http://localhost");
  const pathname = url.pathname;

  if (pathname === "/api/build") {
    if (req.method !== "POST") {
      sendJson(res, 405, { ok: false, error: "Méthode non autorisée." });
      return;
    }
    return handleBuild(req, res);
  }
  if (pathname === "/api/client/command") {
    if (req.method !== "POST") {
      sendJson(res, 405, { ok: false, error: "Méthode non autorisée." });
      return;
    }
    return handleClientCommand(req, res);
  }
  if (req.method !== "GET") {
    res.writeHead(405, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Méthode non autorisée");
    return;
  }

  if (pathname === "/api/mutex") {
    sendJson(res, 200, { ok: true, mutex: generateMutex() });
    return;
  }
  if (pathname === "/api/client/stream") return handleClientStream(req, res, url.searchParams);
  if (pathname === "/api/client/status") return handleClientStatus(req, res, url.searchParams);
  if (pathname === "/api/events") return handleDashboardStream(req, res);
  if (pathname === "/api/clients") {
    res.writeHead(200, { "Content-Type": "application/json; charset=utf-8", "Cache-Control": "no-store" });
    res.end(JSON.stringify({ clients: publicClients(), serverTime: new Date().toISOString() }));
    return;
  }
  serveStatic(req, res, pathname);
});

server.listen(PORT, "0.0.0.0", () => {
  console.log(`DisViewer démarré sur le port ${PORT}`);
});
