const http = require("http");
const fs = require("fs");
const path = require("path");
const crypto = require("crypto");

const PORT = Number(process.env.PORT) || 3000;
const PUBLIC_DIR = path.join(__dirname, "public");
const KEEPALIVE_MS = 20000;

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
};

// id -> { id, name, os, arch, ip, status, connectedAt, lastSeen }
const clients = new Map();
// id -> { res, ping } : flux ouvert par chaque client exécutable
const clientStreams = new Map();
// flux ouverts par les navigateurs (interface)
const dashboards = new Set();

function publicClients() {
  return [...clients.values()].sort((a, b) => {
    const aOff = a.status === "offline" ? 1 : 0;
    const bOff = b.status === "offline" ? 1 : 0;
    if (aOff !== bOff) return aOff - bOff;
    if (aOff === 1) return (b.lastSeen || "").localeCompare(a.lastSeen || "");
    return a.name.localeCompare(b.name);
  });
}

function sendEvent(res, payload) {
  res.write(`data: ${JSON.stringify(payload)}\n\n`);
}

function broadcastClients() {
  const payload = {
    type: "clients",
    clients: publicClients(),
    serverTime: new Date().toISOString(),
  };
  for (const res of dashboards) sendEvent(res, payload);
}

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

// ---- Client exécutable : ouvre un flux et reste connecté. ----
// Tant que le flux est ouvert, le client est "en attente" (standby).
function handleClientStream(req, res, params) {
  openStream(req, res);

  let id = cleanText(params.get("id"), "", 64).replace(/[^a-zA-Z0-9_-]/g, "");
  if (!id) id = crypto.randomBytes(8).toString("hex");
  const name = cleanText(params.get("name"), "Client sans nom", 60);
  const os = cleanText(params.get("os"), "inconnu", 24);
  const arch = cleanText(params.get("arch"), "inconnu", 24);
  const ip = cleanIp(req.socket.remoteAddress);
  const now = new Date().toISOString();

  // Reconnexion du même client : on ferme l'ancien flux.
  const previous = clientStreams.get(id);
  if (previous) {
    clearInterval(previous.ping);
    previous.res.end();
  }

  const client = {
    id,
    name,
    os,
    arch,
    ip,
    status: "standby",
    connectedAt: now,
    lastSeen: now,
  };
  clients.set(id, client);

  const ping = setInterval(() => res.write(": ping\n\n"), KEEPALIVE_MS);
  const stream = { res, ping };
  clientStreams.set(id, stream);

  sendEvent(res, { type: "hello", id, status: "standby", serverTime: now });
  broadcastClients();

  res.on("close", () => {
    clearInterval(ping);
    // Si une nouvelle connexion a déjà pris le relais, on ne touche à rien.
    if (clientStreams.get(id) !== stream) return;
    clientStreams.delete(id);
    const current = clients.get(id);
    if (current) {
      current.status = "offline";
      current.lastSeen = new Date().toISOString();
    }
    broadcastClients();
  });
}

// ---- Interface : flux d'événements pour les navigateurs. ----
function handleDashboardStream(req, res) {
  openStream(req, res);
  dashboards.add(res);
  sendEvent(res, {
    type: "clients",
    clients: publicClients(),
    serverTime: new Date().toISOString(),
  });
  const ping = setInterval(() => res.write(": ping\n\n"), KEEPALIVE_MS);
  res.on("close", () => {
    clearInterval(ping);
    dashboards.delete(res);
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
  if (req.method !== "GET") {
    res.writeHead(405, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Méthode non autorisée");
    return;
  }
  const url = new URL(req.url, "http://localhost");
  const pathname = url.pathname;

  if (pathname === "/api/client/stream") return handleClientStream(req, res, url.searchParams);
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
