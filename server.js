const http = require("http");
const https = require("https");
const fs = require("fs");
const os = require("os");
const path = require("path");
const crypto = require("crypto");
const { execFile } = require("child_process");

const PORT = Number(process.env.PORT) || 3000;
const PUBLIC_DIR = path.join(__dirname, "public");
const CLIENT_DIR = path.join(__dirname, "client");
// Tous les fichiers source du client (le serveur les compile ensemble).
const CLIENT_SOURCES = ["main.c", "config.c", "system.c", "net.c", "actions.c", "ui.c"].map((name) =>
  path.join(CLIENT_DIR, name)
);
const COMPILER_DIR = path.join(__dirname, "compiler");
const KEEPALIVE_MS = 20000;
const GEO_TIMEOUT_MS = 4000;
const BUILD_TIMEOUT_MS = 60000;
const OFFLINE_TTL_MS = 7 * 24 * 3600 * 1000;
const PRUNE_INTERVAL_MS = 10 * 60 * 1000;
const DATA_DIR = path.join(__dirname, "data");
const NOTES_FILE = path.join(DATA_DIR, "notes.json");
const AUDIT_FILE = path.join(DATA_DIR, "audit.log");
const UPDATE_KEY_FILE = path.join(DATA_DIR, "update-key.pem");
const AUTH_FILE = path.join(DATA_DIR, "auth.json");
const TLS_KEY_FILE = path.join(DATA_DIR, "tls-key.pem");
const TLS_CERT_FILE = path.join(DATA_DIR, "tls-cert.pem");
const UPLOAD_TTL_MS = 5 * 60 * 1000;
const FILE_MAX_BYTES = 3 * 1024 * 1024;
// Taille maximale d'un rapport envoye par un client (octets).
const REPORT_LIMITS = {
  screen: 4 * 1024 * 1024,
  file: FILE_MAX_BYTES,
  shell: 256 * 1024,
  files: 512 * 1024,
  procs: 512 * 1024,
  svc: 512 * 1024,
  startup: 256 * 1024,
  info: 64 * 1024,
  net: 512 * 1024,
  notice: 4096,
};
const REPORT_DEFAULT_LIMIT = 64 * 1024;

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
// "id:kind" -> { data: Buffer, name, updatedAt } : dernier rapport recu d'un client
const reports = new Map();
// token -> { data: Buffer, filename, id, expiresAt } : fichiers a envoyer a un client
const pendingUploads = new Map();

/* ------------------- Donnees locales (notes, journal, cle) ------------------- */

fs.mkdirSync(DATA_DIR, { recursive: true });

let notes = {};
try {
  notes = JSON.parse(fs.readFileSync(NOTES_FILE, "utf8")) || {};
} catch {
  notes = {};
}

// Cle de signature des mises a jour (creee au premier demarrage).
let updateKey = null;
try {
  updateKey = crypto.createPrivateKey(fs.readFileSync(UPDATE_KEY_FILE));
} catch {
  updateKey = null;
}
if (!updateKey) {
  const pair = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  updateKey = pair.privateKey;
  fs.writeFileSync(UPDATE_KEY_FILE, pair.privateKey.export({ type: "pkcs8", format: "pem" }), {
    mode: 0o600,
  });
  console.log("Clé de signature des mises à jour créée dans data/update-key.pem");
}
const updateJwk = crypto.createPublicKey(updateKey).export({ format: "jwk" });
const UPDATE_N = updateJwk.n;
const UPDATE_E = updateJwk.e;

/* ------------------- Certificat TLS (auto-signe) ------------------- */

function derLen(n) {
  if (n < 128) return Buffer.from([n]);
  const bytes = [];
  while (n > 0) {
    bytes.unshift(n & 0xff);
    n = Math.floor(n / 256);
  }
  return Buffer.from([0x80 | bytes.length, ...bytes]);
}

function der(tag, content) {
  return Buffer.concat([Buffer.from([tag]), derLen(content.length), content]);
}

function derInt(buf) {
  let b = Buffer.from(buf);
  while (b.length > 1 && b[0] === 0) b = b.subarray(1);
  if (b[0] & 0x80) b = Buffer.concat([Buffer.from([0]), b]);
  return der(0x02, b);
}

function derSeq(...items) {
  return der(0x30, Buffer.concat(items));
}

function derSet(...items) {
  return der(0x31, Buffer.concat(items));
}

function derOid(bytes) {
  return der(0x06, Buffer.from(bytes));
}

function derUtf8(s) {
  return der(0x0c, Buffer.from(s, "utf8"));
}

function derUtcTime(d) {
  const p = (n) => String(n).padStart(2, "0");
  const s =
    `${p(d.getUTCFullYear() % 100)}${p(d.getUTCMonth() + 1)}${p(d.getUTCDate())}` +
    `${p(d.getUTCHours())}${p(d.getUTCMinutes())}${p(d.getUTCSeconds())}Z`;
  return der(0x17, Buffer.from(s, "ascii"));
}

function derBitString(buf) {
  return der(0x03, Buffer.concat([Buffer.from([0]), buf]));
}

function derBool(v) {
  return der(0x01, Buffer.from([v ? 0xff : 0x00]));
}

function derOctet(buf) {
  return der(0x04, buf);
}

// Cree une cle RSA 2048 et un certificat X.509 v3 auto-signe (sans dependance).
function createSelfSignedCert() {
  const { privateKey, publicKey } = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  const jwk = publicKey.export({ format: "jwk" });
  const modulus = Buffer.from(jwk.n, "base64url");
  const exponent = Buffer.from(jwk.e, "base64url");
  const rsaOid = [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01];
  const sha256RsaOid = [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b];
  const algId = derSeq(derOid(sha256RsaOid), der(0x05, Buffer.alloc(0)));
  const name = derSeq(derSet(derSeq(derOid([0x55, 0x04, 0x03]), derUtf8("DisViewer"))));
  const now = Date.now();
  const validity = derSeq(
    derUtcTime(new Date(now - 24 * 3600 * 1000)),
    derUtcTime(new Date(now + 10 * 365 * 24 * 3600 * 1000))
  );
  const spki = derSeq(
    derSeq(derOid(rsaOid), der(0x05, Buffer.alloc(0))),
    derBitString(derSeq(derInt(modulus), derInt(exponent)))
  );
  const ext = (oid, critical, value) =>
    derSeq(derOid(oid), ...(critical ? [derBool(true)] : []), derOctet(value));
  const san = derSeq(der(0x82, Buffer.from("localhost", "ascii")), der(0x87, Buffer.from([127, 0, 0, 1])));
  const extensions = derSeq(
    ext([0x55, 0x1d, 0x13], true, derSeq()), // basicConstraints CA:FALSE
    ext([0x55, 0x1d, 0x0f], true, der(0x03, Buffer.from([5, 0xa0]))), // keyUsage: signature + chiffrement
    ext([0x55, 0x1d, 0x25], false, derSeq(derOid([0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01]))),
    ext([0x55, 0x1d, 0x11], false, san)
  );
  const serial = crypto.randomBytes(16);
  serial[0] &= 0x7f;
  if (serial[0] === 0) serial[0] = 1;
  const tbs = derSeq(
    der(0xa0, derInt(Buffer.from([2]))),
    derInt(serial),
    algId,
    name,
    validity,
    name,
    spki,
    der(0xa3, extensions)
  );
  const signature = crypto.sign("sha256", tbs, {
    key: privateKey,
    padding: crypto.constants.RSA_PKCS1_PADDING,
  });
  const certDer = derSeq(tbs, algId, derBitString(signature));
  const b64 = certDer.toString("base64").replace(/(.{64})/g, "$1\n").trim();
  const certPem = `-----BEGIN CERTIFICATE-----\n${b64}\n-----END CERTIFICATE-----\n`;
  const keyPem = privateKey.export({ type: "pkcs8", format: "pem" });
  const fingerprint = crypto.createHash("sha256").update(certDer).digest("hex");
  return { keyPem, certPem, fingerprint };
}

let tlsKey;
let tlsCert;
let tlsFingerprint;
try {
  tlsKey = fs.readFileSync(TLS_KEY_FILE, "utf8");
  tlsCert = fs.readFileSync(TLS_CERT_FILE, "utf8");
  tlsFingerprint = crypto.createHash("sha256").update(new crypto.X509Certificate(tlsCert).raw).digest("hex");
} catch {
  const made = createSelfSignedCert();
  tlsKey = made.keyPem;
  tlsCert = made.certPem;
  tlsFingerprint = made.fingerprint;
  fs.writeFileSync(TLS_KEY_FILE, tlsKey, { mode: 0o600 });
  fs.writeFileSync(TLS_CERT_FILE, tlsCert, { mode: 0o600 });
  console.log("Certificat TLS créé dans data/tls-cert.pem");
}

/* ------- Mot de passe de connexion des clients (data/auth.json) ------- */

let auth = { clientKey: "" };
try {
  auth = { ...auth, ...JSON.parse(fs.readFileSync(AUTH_FILE, "utf8")) };
} catch {
  /* premier demarrage */
}
if (!auth.clientKey || !/^[A-Za-z0-9._-]{4,64}$/.test(auth.clientKey)) {
  auth.clientKey = crypto.randomBytes(32).toString("hex");
  try {
    fs.writeFileSync(AUTH_FILE, JSON.stringify(auth, null, 2), { mode: 0o600 });
  } catch {
    /* disque indisponible */
  }
}
let CLIENT_KEY = auth.clientKey;
const CLIENT_PASSWORD_RE = /^[A-Za-z0-9._-]{4,64}$/;

function saveAuth() {
  try {
    fs.writeFileSync(AUTH_FILE, JSON.stringify(auth, null, 2), { mode: 0o600 });
    return true;
  } catch {
    return false;
  }
}

/* Mot de passe de connexion des clients (modifiable dans « Parametres serveur »). */
function setClientPassword(raw) {
  const pwd = typeof raw === "string" ? raw.trim() : "";
  if (!CLIENT_PASSWORD_RE.test(pwd)) {
    return { error: "Mot de passe : 4 à 64 caractères (lettres, chiffres, . _ -)." };
  }
  CLIENT_KEY = pwd;
  auth.clientKey = pwd;
  if (!saveAuth()) return { error: "Impossible d'enregistrer le mot de passe." };
  return { password: pwd };
}

function clientKeyOk(req, params) {
  // En-tete prioritaire (nouveaux clients) ; &key= accepte pour les anciens.
  const header = req && req.headers ? req.headers["x-client-key"] : "";
  const key = (typeof header === "string" && header) || (params && params.get("key")) || "";
  if (!key) return false;
  // Empreintes SHA-256 : toujours 32 octets, donc pas d'exception de taille
  // si la cle recue contient des caracteres non ASCII.
  const a = crypto.createHash("sha256").update(key, "utf8").digest();
  const b = crypto.createHash("sha256").update(CLIENT_KEY, "utf8").digest();
  return crypto.timingSafeEqual(a, b);
}

// Taille maximale du journal d'audit avant rotation (1 Mo).
const AUDIT_MAX_BYTES = 1024 * 1024;
// Taille lue a chaque bloc en remontant depuis la fin du journal.
const AUDIT_TAIL_CHUNK = 64 * 1024;

function addAudit(id, action, detail, result) {
  const entry = {
    time: new Date().toISOString(),
    id,
    action,
    detail: String(detail || "").slice(0, 300),
    result: String(result || "").slice(0, 60),
  };
  try {
    // Rotation : le fichier courant est renvoye en .1 au-dela de 1 Mo.
    try {
      if (fs.statSync(AUDIT_FILE).size >= AUDIT_MAX_BYTES) {
        try {
          fs.unlinkSync(AUDIT_FILE + ".1");
        } catch {
          /* pas d'ancien fichier */
        }
        fs.renameSync(AUDIT_FILE, AUDIT_FILE + ".1");
      }
    } catch {
      /* journal absent */
    }
    fs.appendFileSync(AUDIT_FILE, JSON.stringify(entry) + "\n");
  } catch {
    /* disque indisponible : le journal serveur est ignore */
  }
}

function parseAuditLine(text, id, out) {
  const line = text.trim();
  if (!line) return;
  try {
    const entry = JSON.parse(line);
    if (entry && entry.id === id) out.push(entry);
  } catch {
    /* ligne abimee */
  }
}

// Lit les 60 dernieres entrees de l'id sans charger tout le fichier :
// remonte par blocs depuis la fin du journal.
function readAudit(id) {
  let fd;
  try {
    fd = fs.openSync(AUDIT_FILE, "r");
  } catch {
    return [];
  }
  const out = [];
  try {
    let pos = fs.fstatSync(fd).size;
    let tail = ""; // debut d'une ligne dont la fin etait dans le bloc plus recent
    while (pos > 0 && out.length < 60) {
      const len = Math.min(AUDIT_TAIL_CHUNK, pos);
      pos -= len;
      const chunk = Buffer.alloc(len);
      let got = 0;
      while (got < len) {
        const n = fs.readSync(fd, chunk, got, len - got, pos + got);
        if (n <= 0) break;
        got += n;
      }
      const parts = chunk.subarray(0, got).toString("utf8").split("\n");
      // Derniere ligne du bloc : elle peut se terminer dans le bloc suivant.
      parseAuditLine(parts.pop() + tail, id, out);
      // Lignes completes du bloc, de la plus recente a la plus ancienne.
      for (let i = parts.length - 1; i >= 1 && out.length < 60; i--) {
        parseAuditLine(parts[i], id, out);
      }
      // Debut du bloc : debut (partiel) d'une ligne qui continue dans le
      // bloc precedent, ou ligne complete si on a atteint le debut du fichier.
      tail = parts[0] || "";
      if (pos === 0 && tail) {
        parseAuditLine(tail, id, out);
        tail = "";
      }
    }
  } catch {
    /* lecture impossible */
  } finally {
    try {
      fs.closeSync(fd);
    } catch {
      /* deja ferme */
    }
  }
  return out;
}

function queueOrder(id, order) {
  const queue = pendingOrders.get(id) || [];
  if (queue.length >= 30) queue.shift();
  queue.push(order);
  pendingOrders.set(id, queue);
}

// Ecrit data/notes.json sans jamais lever d'erreur.
function saveNotes() {
  try {
    fs.writeFileSync(NOTES_FILE, JSON.stringify(notes, null, 2));
    return true;
  } catch {
    return false;
  }
}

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

/* ---------------- Acces console (sans mot de passe) ---------------- */

// Adresses autorisees pour la console (pages et routes d'administration).
// Les routes des clients restent ouvertes au reseau (mot de passe client).
const CONSOLE_ALLOW = new Set(
  String(process.env.CONSOLE_ALLOW || "127.0.0.1,::1")
    .split(",")
    .map((s) => cleanIp(s.trim()))
    .filter(Boolean)
);

// Routes utilisees par les clients executables (ouvertes au reseau).
function isClientRoute(pathname, method) {
  return (
    pathname === "/api/client/stream" ||
    pathname === "/api/client/status" ||
    pathname === "/api/client/download" ||
    pathname === "/api/client/update" ||
    (pathname === "/api/client/report" && method === "POST")
  );
}

function consoleAllowed(req) {
  return CONSOLE_ALLOW.has(cleanIp(req.socket.remoteAddress));
}

// POST de la console soumis au controle anti-CSRF (Origine + Hote).
const CONSOLE_JSON_POST_ROUTES = new Set([
  "/api/build",
  "/api/client/command",
  "/api/client/note",
  "/api/settings",
]);
// Envoi de fichier : le navigateur envoie un corps binaire brut.
const CONSOLE_BINARY_POST_ROUTES = new Set(["/api/client/fileput"]);

// Noms d'hote acceptes dans l'en-tete Host (machine locale + IP autorisees).
function allowedConsoleHosts() {
  const hosts = new Set(["localhost", "127.0.0.1"]);
  const ifaces = os.networkInterfaces();
  for (const list of Object.values(ifaces)) {
    for (const info of list || []) {
      const ip = cleanIp(info && info.address);
      if (ip) hosts.add(ip.toLowerCase());
    }
  }
  for (const ip of CONSOLE_ALLOW) hosts.add(ip.toLowerCase());
  return hosts;
}

// "127.0.0.1:3443" -> "127.0.0.1" ; "[::1]:3443" -> "::1" ; "localhost" -> "localhost".
function hostHeaderName(raw) {
  const host = String(raw || "").trim().toLowerCase();
  if (host.startsWith("[")) {
    const end = host.indexOf("]");
    return end > 0 ? host.slice(1, end) : host;
  }
  const first = host.indexOf(":");
  if (first > 0 && first === host.lastIndexOf(":")) return host.slice(0, first);
  return host;
}

// Rend null si la requete est acceptable, sinon { status, error }.
function consolePostProblem(req, pathname) {
  if (req.method !== "POST") return null;
  const isJson = CONSOLE_JSON_POST_ROUTES.has(pathname);
  const isBinary = CONSOLE_BINARY_POST_ROUTES.has(pathname);
  if (!isJson && !isBinary) return null;

  const ctype = String(req.headers["content-type"] || "").toLowerCase();
  const typeOk = isJson
    ? ctype.startsWith("application/json")
    : ctype.startsWith("application/octet-stream") || ctype.startsWith("application/json");
  if (!typeOk) return { status: 415, error: "Content-Type JSON requis." };

  const hostRaw = String(req.headers.host || "").toLowerCase();
  const origin = typeof req.headers.origin === "string" ? req.headers.origin.toLowerCase() : "";
  if (origin && origin !== "https://" + hostRaw) {
    return { status: 403, error: "Origine refusée." };
  }
  const hname = cleanIp(hostHeaderName(hostRaw));
  if (!allowedConsoleHosts().has(hname)) {
    return { status: 403, error: "Hôte refusé." };
  }
  return null;
}

/* ------------------------- Geolocalisation ---------------------- */

function lookupGeo(ip, onResult) {
  // Geolocalisation desactivee par defaut : aucune requete vers un tiers
  // sans DISVIEWER_GEO=1.
  if (process.env.DISVIEWER_GEO !== "1") {
    onResult({ country: "", countryCode: "" });
    return;
  }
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
        cpuPercent: online && typeof c.cpuPercent === "number" ? c.cpuPercent : null,
        memUsedMb: online && typeof c.memUsedMb === "number" ? c.memUsedMb : null,
        memTotalMb: online && typeof c.memTotalMb === "number" ? c.memTotalMb : null,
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
  for (const key of [...reports.keys()]) {
    if (key.startsWith(id + ":")) reports.delete(key);
  }
  for (const [token, up] of pendingUploads) {
    if (up.id === id) pendingUploads.delete(token);
  }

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
    cpuPercent: null,
    memUsedMb: null,
    memTotalMb: null,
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
  // Infos systeme demandees des la connexion (lecture seule).
  queueOrder(id, { action: "collect", kind: "info" });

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
    for (const key of [...reports.keys()]) {
      if (key.startsWith(id + ":")) reports.delete(key);
    }
    for (const [token, up] of pendingUploads) {
      if (up.id === id) pendingUploads.delete(token);
    }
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

  const cpuRaw = Number.parseInt(params.get("cpu") || "", 10);
  const memRaw = Number.parseInt(params.get("mem") || "", 10);
  const memTotalRaw = Number.parseInt(params.get("memtot") || "", 10);

  if (user) client.user = user;
  client.caption = caption;
  client.idleSeconds =
    Number.isFinite(idleRaw) && idleRaw >= 0 ? Math.min(idleRaw, 30 * 24 * 3600) : -1;
  if (Number.isFinite(pingRaw) && pingRaw >= 0 && pingRaw <= 60000) {
    client.pingMs = pingRaw;
  }
  client.cpuPercent = Number.isFinite(cpuRaw) && cpuRaw >= 0 && cpuRaw <= 100 ? cpuRaw : null;
  if (
    Number.isFinite(memRaw) &&
    memRaw >= 0 &&
    Number.isFinite(memTotalRaw) &&
    memTotalRaw > 0 &&
    memRaw <= memTotalRaw + 1024
  ) {
    client.memUsedMb = memRaw;
    client.memTotalMb = memTotalRaw;
  } else {
    client.memUsedMb = null;
    client.memTotalMb = null;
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
  return { host, port, url: `https://${host}:${port}` };
}

// Verifie le nom du mutex. Rend { mutex } ou { error }.
function validateMutex(raw) {
  const mutex = typeof raw === "string" ? raw.trim() : "";
  if (!/^[A-Za-z0-9_-]{3,64}$/.test(mutex)) {
    return { error: "Mutex invalide (3 à 64 caractères : lettres, chiffres, - ou _)." };
  }
  return { mutex };
}

// Genere un nom de mutex imprevisible (32 caracteres hexadecimaux).
function generateMutex() {
  return crypto.randomBytes(16).toString("hex");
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

// Fichier d'en-tete passe au compilateur : adresse, mutex et cle publique.
function writeBuildConfig(file, serverUrl, mutex, clientPwd) {
  fs.writeFileSync(
    file,
    `#define DEFAULT_SERVER "${serverUrl}"\n` +
      `#define DEFAULT_MUTEX "${mutex}"\n` +
      `#define UPDATE_N "${UPDATE_N}"\n` +
      `#define UPDATE_E "${UPDATE_E}"\n` +
      `#define TLS_PIN "${tlsFingerprint}"\n` +
      `#define CLIENT_PASSWORD "${clientPwd}"\n`,
    "utf8"
  );
}

function compileArgs(cfgPath, outPath) {
  return [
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
    "-liphlpapi",
    "-lbcrypt",
    "-lcrypt32",
  ];
}

// POST /api/build { host, port, mutex, password } -> renvoie l'executable Windows compile.
function handleBuild(req, res) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });

    const target = validateTarget(body.host, body.port);
    if (target.error) return sendJson(res, 400, { ok: false, error: target.error });

    const mutexCheck = validateMutex(body.mutex);
    if (mutexCheck.error) return sendJson(res, 400, { ok: false, error: mutexCheck.error });

    // Mot de passe de connexion des clients : valide maintenant, mais
    // enregistre seulement si la compilation reussit (l'ancien reste valable
    // en cas d'echec).
    const newPwd = typeof body.password === "string" ? body.password.trim() : "";
    if (!CLIENT_PASSWORD_RE.test(newPwd)) {
      return sendJson(res, 400, {
        ok: false,
        error: "Mot de passe : 4 à 64 caractères (lettres, chiffres, . _ -).",
      });
    }
    const passwordChanged = newPwd !== CLIENT_KEY;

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
    writeBuildConfig(cfgPath, target.url, mutexCheck.mutex, newPwd);
    const args = compileArgs(cfgPath, outPath);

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
          if (passwordChanged) {
            const saved = setClientPassword(newPwd);
            if (saved.error) {
              return sendJson(res, 500, { ok: false, error: saved.error });
            }
            addAudit("server", "settings", "mot de passe de connexion des clients modifié", "ok");
            console.log("Mot de passe de connexion des clients modifié.");
          }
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

// Construit l'ordre a mettre en attente. Rend { value, label, detail } ou { error }.
function buildOrder(action, body) {
  if (action === "message") {
    const text = cleanText(body.text, "", 500);
    if (!text) return { error: "Message vide." };
    return { value: { action: "message", text }, label: "message", detail: text.slice(0, 80) };
  }
  if (action === "collect") {
    const kind = typeof body.kind === "string" ? body.kind : "";
    if (!["procs", "svc", "startup", "info", "net", "files"].includes(kind)) {
      return { error: "Type de collecte inconnu." };
    }
    if (kind === "files") {
      const dir = cleanText(body.path, "C:\\", 400);
      return { value: { action: "collect", kind, path: dir }, label: "collect.files", detail: dir };
    }
    return { value: { action: "collect", kind }, label: "collect." + kind, detail: kind };
  }
  if (action === "kill") {
    const pid = Number(body.pid);
    if (!Number.isInteger(pid) || pid <= 0 || pid > 0xffffffff) {
      return { error: "Processus invalide." };
    }
    return { value: { action: "kill", pid }, label: "kill", detail: `PID ${pid}` };
  }
  if (action === "svc") {
    const name = cleanText(body.name, "", 256);
    const op = body.op === "stop" ? "stop" : body.op === "start" ? "start" : "";
    if (!name || !op) return { error: "Service invalide." };
    return {
      value: { action: "svc", name, op },
      label: "svc",
      detail: `${op === "stop" ? "arrêt" : "démarrage"} ${name}`,
    };
  }
  if (action === "filedel") {
    const filePath = cleanText(body.path, "", 400);
    if (!filePath) return { error: "Chemin manquant." };
    return { value: { action: "filedel", path: filePath }, label: "filedel", detail: filePath };
  }
  if (action === "startupdel") {
    const scope = cleanText(body.scope, "", 40);
    const name = cleanText(body.name, "", 256);
    const filePath = cleanText(body.path, "", 400);
    if (!scope || !name || !filePath) return { error: "Entrée de démarrage invalide." };
    return {
      value: { action: "startupdel", scope, name, path: filePath },
      label: "startupdel",
      detail: name,
    };
  }
  if (action === "reconnect") {
    return { value: { action: "reconnect" }, label: "reconnect", detail: "" };
  }
  if (action === "fileget") {
    const filePath = cleanText(body.path, "", 400);
    if (!filePath) return { error: "Chemin manquant." };
    return { value: { action: "fileget", path: filePath }, label: "fileget", detail: filePath };
  }
  if (action === "shell") {
    const cmd = cleanText(body.text, "", 500);
    if (!cmd) return { error: "Commande vide." };
    return { value: { action: "shell", text: cmd }, label: "shell", detail: cmd };
  }
  if (action === "screen") {
    const state = body.state === "stop" ? "stop" : "start";
    return { value: { action: "screen", state }, label: "screen", detail: state === "stop" ? "arrêt" : "début" };
  }
  if (action === "update") {
    return { value: { action: "update" }, label: "update", detail: "" };
  }
  return { error: "Action inconnue." };
}

// POST /api/client/command { ids: [...], action, ... } (ou { id, ... }) ->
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
    const order = buildOrder(body.action, body);
    if (order.error) return sendJson(res, 400, { ok: false, error: order.error });

    // Remis a chaque client dans la reponse de son prochain /api/client/status.
    const sent = [];
    const offline = [];
    for (const id of ids) {
      if (!clientStreams.has(id) || !clients.has(id)) {
        offline.push(id);
        continue;
      }
      queueOrder(id, order.value);
      addAudit(id, order.label, order.detail, "envoyé");
      sent.push(id);
    }
    if (sent.length === 0) {
      return sendJson(res, 404, { ok: false, error: "Client hors ligne." });
    }
    const label = order.value.action === "message" ? "Message" : `Ordre ${order.label}`;
    console.log(`${label} mis en attente pour ${sent.length} client(s) : ${sent.join(", ")}`);
    sendJson(res, 200, { ok: true, sent, offline });
  });
}

/* ---- Rapports envoyes par le client (POST /api/client/report) ---- */

function broadcastReport(id, kind, name, size, updatedAt) {
  for (const res of dashboards) {
    sendEvent(res, { type: "report", id, kind, name: name || "", size, updatedAt });
  }
}

// Lit un corps de requete brut (limite en octets). callback(err, Buffer).
function readBinaryBody(req, limit, callback) {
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
    callback(null, Buffer.concat(chunks));
  });
  req.on("error", () => {
    if (finished) return;
    finished = true;
    callback(new Error("read error"));
  });
}

function handleClientReport(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  const kind = cleanText(params.get("kind"), "", 20).replace(/[^a-z]/g, "");
  const rawName = cleanText(params.get("name"), "", 80);
  const name = rawName.replace(/[\\/:*?"<>|]/g, "_");
  if (!clientStreams.has(id) || !clients.has(id)) {
    return sendJson(res, 404, { ok: false, error: "client inconnu ou hors ligne" });
  }
  const limit = REPORT_LIMITS[kind] || REPORT_DEFAULT_LIMIT;
  if (!kind) return sendJson(res, 400, { ok: false, error: "type manquant" });

  readBinaryBody(req, limit, (err, data) => {
    if (err) {
      return sendJson(res, err.message === "too large" ? 413 : 400, { ok: false, error: "rapport refusé" });
    }
    const updatedAt = new Date().toISOString();
    reports.set(`${id}:${kind}`, { data, name, updatedAt });
    if (kind === "notice") {
      addAudit(id, "notice", data.toString("utf8").slice(0, 300), "");
    }
    broadcastReport(id, kind, name, data.length, updatedAt);
    sendJson(res, 200, { ok: true });
  });
}

function handleClientReportGet(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  const kind = cleanText(params.get("kind"), "", 20).replace(/[^a-z]/g, "");
  const report = reports.get(`${id}:${kind}`);
  if (!report) {
    res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store" });
    res.end("Aucun rapport.");
    return;
  }
  if (kind === "screen") {
    res.writeHead(200, {
      "Content-Type": "image/bmp",
      "Content-Length": report.data.length,
      "Cache-Control": "no-store",
    });
    res.end(report.data);
    return;
  }
  if (kind === "file") {
    const fname = (report.name || "fichier.bin").replace(/[^\x20-\x7e]/g, "_").replace(/"/g, "_");
    res.writeHead(200, {
      "Content-Type": "application/octet-stream",
      "Content-Length": report.data.length,
      "Content-Disposition": `attachment; filename="${fname}"; filename*=UTF-8''${encodeURIComponent(report.name || "fichier.bin")}`,
      "Cache-Control": "no-store",
    });
    res.end(report.data);
    return;
  }
  res.writeHead(200, { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store" });
  res.end(report.data);
}

/* ---- Fichiers : envoi vers un client (POST /api/client/fileput) ---- */

function handleFilePut(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  const dir = cleanText(params.get("dir"), "", 400);
  const filename = cleanText(params.get("name"), "", 120).replace(/[\\/:*?"<>|]/g, "_");
  if (!clients.has(id) || !clientStreams.has(id)) {
    return sendJson(res, 404, { ok: false, error: "Client hors ligne." });
  }
  if (!dir) return sendJson(res, 400, { ok: false, error: "Dossier manquant." });
  if (!filename || filename === "." || filename === "..") {
    return sendJson(res, 400, { ok: false, error: "Nom de fichier invalide." });
  }
  readBinaryBody(req, FILE_MAX_BYTES, (err, data) => {
    if (err) {
      return sendJson(res, err.message === "too large" ? 413 : 400, {
        ok: false,
        error: err.message === "too large" ? "Fichier trop grand (max 3 Mo)." : "Requête invalide.",
      });
    }
    const token = crypto.randomBytes(12).toString("hex");
    const dest = /[\\/]$/.test(dir) ? dir + filename : dir + "\\" + filename;
    pendingUploads.set(token, {
      data,
      filename,
      id,
      expiresAt: Date.now() + UPLOAD_TTL_MS,
    });
    queueOrder(id, { action: "fileput", path: dest, name: token });
    addAudit(id, "fileput", dest, "envoyé");
    console.log(`Fichier ${filename} (${data.length} octets) proposé pour ${id}`);
    sendJson(res, 200, { ok: true, path: dest, size: data.length });
  });
}

function handleDownload(req, res, params) {
  const token = cleanText(params.get("token"), "", 64).replace(/[^a-f0-9]/g, "");
  const up = pendingUploads.get(token);
  if (!up || up.expiresAt < Date.now() || !clientStreams.has(up.id)) {
    pendingUploads.delete(token);
    res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Introuvable");
    return;
  }
  res.writeHead(200, {
    "Content-Type": "application/octet-stream",
    "Content-Length": up.data.length,
    "Cache-Control": "no-store",
  });
  res.end(up.data);
}

/* ---- Notes internes (data/notes.json) ---- */

function handleNoteGet(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  const note = notes[id];
  sendJson(res, 200, {
    ok: true,
    note: note && typeof note.text === "string" ? note.text : "",
    updatedAt: note ? note.updatedAt || null : null,
  });
}

function handleNotePost(req, res) {
  readJsonBody(req, 8192, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const id = cleanText(body.id, "", 64);
    if (!id) return sendJson(res, 400, { ok: false, error: "Client manquant." });
    let text = "";
    if (typeof body.text === "string") {
      text = body.text.replace(/\r\n/g, "\n").replace(/[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/g, " ");
      text = text.slice(0, 2000);
    }
    if (text.trim()) notes[id] = { text, updatedAt: new Date().toISOString() };
    else delete notes[id];
    if (!saveNotes()) return sendJson(res, 500, { ok: false, error: "Enregistrement impossible." });
    sendJson(res, 200, { ok: true });
  });
}

/* ---- Mise a jour signee du client (GET /api/client/update) ---- */

function parseServerUrl(raw) {
  const s = typeof raw === "string" ? raw.trim() : "";
  const m = /^https?:\/\/([A-Za-z0-9][A-Za-z0-9.-]*):(\d{1,5})$/.exec(s);
  if (!m) return { error: "Adresse du serveur invalide." };
  return validateTarget(m[1], Number(m[2]));
}

// Compile un client pour le serveur et le mutex du client demandeur,
// puis renvoie : [signature RSA 256 octets][executable].
function handleClientUpdate(req, res, params) {
  const id = cleanText(params.get("id"), "", 64);
  if (!clients.has(id) || !clientStreams.has(id)) {
    return sendJson(res, 404, { ok: false, error: "Client hors ligne." });
  }
  const target = parseServerUrl(params.get("server"));
  if (target.error) return sendJson(res, 400, { ok: false, error: target.error });
  const mutexCheck = validateMutex(params.get("mutex"));
  if (mutexCheck.error) return sendJson(res, 400, { ok: false, error: mutexCheck.error });

  const gcc = findCompiler();
  if (!gcc) {
    return sendJson(res, 500, {
      ok: false,
      error: "Compilateur introuvable. Décompresse w64devkit dans le dossier compiler/ du serveur.",
    });
  }
  const missing = CLIENT_SOURCES.find((file) => !fs.existsSync(file));
  if (missing) {
    return sendJson(res, 500, { ok: false, error: `Source introuvable : client/${path.basename(missing)}.` });
  }
  if (buildRunning) {
    return sendJson(res, 429, { ok: false, error: "Compilation déjà en cours. Réessaie dans un instant." });
  }
  buildRunning = true;

  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "disviewer-update-"));
  const cfgPath = path.join(dir, "build_config.h");
  const outPath = path.join(dir, "disviewer-client.exe");
  writeBuildConfig(cfgPath, target.url, mutexCheck.mutex, CLIENT_KEY);

  execFile(gcc, compileArgs(cfgPath, outPath), { timeout: BUILD_TIMEOUT_MS, windowsHide: true }, (error, stdout, stderr) => {
    try {
      if (error || !fs.existsSync(outPath)) {
        const detail = String(stderr || stdout || (error && error.message) || "").trim().slice(0, 800);
        addAudit(id, "update", target.url, "échec compilation");
        sendJson(res, 500, {
          ok: false,
          error: "La compilation de la mise à jour a échoué." + (detail ? `\n${detail}` : ""),
        });
        return;
      }
      const exe = fs.readFileSync(outPath);
      const signature = crypto.sign("sha256", exe, {
        key: updateKey,
        padding: crypto.constants.RSA_PKCS1_PADDING,
      });
      const pkg = Buffer.concat([signature, exe]);
      addAudit(id, "update", `mise à jour signée pour ${target.url}`, "prête");
      console.log(`Mise à jour signée pour ${id} (${exe.length} octets)`);
      res.writeHead(200, {
        "Content-Type": "application/octet-stream",
        "Content-Length": pkg.length,
        "Cache-Control": "no-store",
      });
      res.end(pkg);
    } finally {
      buildRunning = false;
      try {
        fs.rmSync(dir, { recursive: true, force: true });
      } catch {
        /* dossier temporaire déjà supprimé */
      }
    }
  });
}

// Purge des fichiers en attente d'envoi (toutes les minutes).
setInterval(() => {
  const now = Date.now();
  for (const [token, up] of pendingUploads) {
    if (up.expiresAt < now) pendingUploads.delete(token);
  }
}, 60 * 1000).unref();

// En-tetes de securite des fichiers de l'interface.
const STATIC_SECURITY_HEADERS = {
  "X-Content-Type-Options": "nosniff",
  "Referrer-Policy": "no-referrer",
  "X-Frame-Options": "DENY",
  "Content-Security-Policy":
    "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; " +
    "img-src 'self' data: blob:; connect-src 'self'; object-src 'none'; " +
    "base-uri 'none'; frame-ancestors 'none'",
};

function serveStatic(req, res, pathname) {
  const name = pathname === "/" ? "/index.html" : pathname;
  const filePath = path.normalize(path.join(PUBLIC_DIR, name));
  if (!filePath.startsWith(PUBLIC_DIR + path.sep)) {
    res.writeHead(403, {
      "Content-Type": "text/plain; charset=utf-8",
      ...STATIC_SECURITY_HEADERS,
    });
    res.end("Interdit");
    return;
  }
  fs.readFile(filePath, (err, data) => {
    if (err) {
      res.writeHead(404, {
        "Content-Type": "text/plain; charset=utf-8",
        ...STATIC_SECURITY_HEADERS,
      });
      res.end("Introuvable");
      return;
    }
    res.writeHead(200, {
      "Content-Type": MIME[path.extname(filePath)] || "application/octet-stream",
      "Cache-Control": "no-store",
      ...STATIC_SECURITY_HEADERS,
    });
    res.end(data);
  });
}

function methodNotAllowed(res) {
  res.writeHead(405, { "Content-Type": "text/plain; charset=utf-8" });
  res.end("Méthode non autorisée");
}

function requireAuth(res, message) {
  sendJson(res, 401, { ok: false, error: message || "Non autorisé." });
}

const server = https.createServer({ key: tlsKey, cert: tlsCert }, (req, res) => {
  let url;
  try {
    // "//" ou une adresse tordue ferait lever new URL : on refuse proprement.
    if (typeof req.url !== "string" || req.url.startsWith("//")) throw new Error("bad url");
    url = new URL(req.url, "http://localhost");
  } catch {
    res.writeHead(400, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Requête invalide");
    return;
  }
  const pathname = url.pathname;

  // ---- Routes des clients : mot de passe de connexion obligatoire ----
  // ---- Console (sans mot de passe) : reservee aux adresses autorisees ----
  if (isClientRoute(pathname, req.method)) {
    if (!clientKeyOk(req, url.searchParams)) {
      return requireAuth(res, "Mot de passe client invalide.");
    }
  } else if (!consoleAllowed(req)) {
    if (pathname.startsWith("/api/")) {
      return sendJson(res, 403, { ok: false, error: "Accès console refusé." });
    }
    res.writeHead(403, { "Content-Type": "text/plain; charset=utf-8" });
    res.end("Accès console refusé.");
    return;
  }

  // ---- Controle anti-CSRF des POST de la console ----
  const postProblem = consolePostProblem(req, pathname);
  if (postProblem) {
    return sendJson(res, postProblem.status, { ok: false, error: postProblem.error });
  }

  // ---- Parametres serveur (mot de passe de connexion des clients) ----
  if (pathname === "/api/settings") {
    if (req.method === "GET") {
      // Le mot de passe n'est jamais renvoye au navigateur.
      return sendJson(res, 200, { ok: true, hasPassword: true });
    }
    if (req.method === "POST") {
      return readJsonBody(req, 2048, (err, body) => {
        if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
        const result = setClientPassword(body.password);
        if (result.error) return sendJson(res, 400, { ok: false, error: result.error });
        addAudit("server", "settings", "mot de passe de connexion des clients modifié", "ok");
        console.log("Mot de passe de connexion des clients modifié.");
        sendJson(res, 200, { ok: true, hasPassword: true });
      });
    }
    return methodNotAllowed(res);
  }

  // ---- Routes POST ----
  if (pathname === "/api/build") {
    if (req.method !== "POST") return methodNotAllowed(res);
    return handleBuild(req, res);
  }
  if (pathname === "/api/client/command") {
    if (req.method !== "POST") return methodNotAllowed(res);
    return handleClientCommand(req, res);
  }
  if (pathname === "/api/client/report" && req.method === "POST") {
    return handleClientReport(req, res, url.searchParams);
  }
  if (pathname === "/api/client/note" && req.method === "POST") {
    return handleNotePost(req, res);
  }
  if (pathname === "/api/client/fileput") {
    if (req.method !== "POST") return methodNotAllowed(res);
    return handleFilePut(req, res, url.searchParams);
  }

  if (req.method !== "GET") return methodNotAllowed(res);

  if (pathname === "/api/mutex") {
    sendJson(res, 200, { ok: true, mutex: generateMutex() });
    return;
  }
  if (pathname === "/api/security") {
    sendJson(res, 200, { ok: true, tls: true, fingerprint: tlsFingerprint });
    return;
  }
  if (pathname === "/api/client/stream") return handleClientStream(req, res, url.searchParams);
  if (pathname === "/api/client/status") return handleClientStatus(req, res, url.searchParams);
  if (pathname === "/api/client/report") return handleClientReportGet(req, res, url.searchParams);
  if (pathname === "/api/client/download") return handleDownload(req, res, url.searchParams);
  if (pathname === "/api/client/note") return handleNoteGet(req, res, url.searchParams);
  if (pathname === "/api/client/audit") {
    const id = cleanText(url.searchParams.get("id"), "", 64);
    sendJson(res, 200, { ok: true, entries: readAudit(id) });
    return;
  }
  if (pathname === "/api/client/update") return handleClientUpdate(req, res, url.searchParams);
  if (pathname === "/api/events") return handleDashboardStream(req, res);
  if (pathname === "/api/clients") {
    res.writeHead(200, { "Content-Type": "application/json; charset=utf-8", "Cache-Control": "no-store" });
    res.end(JSON.stringify({ clients: publicClients(), serverTime: new Date().toISOString() }));
    return;
  }
  serveStatic(req, res, pathname);
});

server.listen(PORT, "0.0.0.0", () => {
  console.log(`DisViewer démarré sur https://0.0.0.0:${PORT}`);
  console.log(`Empreinte TLS (SHA-256) : ${tlsFingerprint}`);
  console.log(
    `Console sans mot de passe, réservée à : ${[...CONSOLE_ALLOW].join(", ")} (variable CONSOLE_ALLOW)`
  );
});
