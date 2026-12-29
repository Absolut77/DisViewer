"use strict";
/*
 * DisViewer - serveur d'administration (Node.js, zero dependance npm).
 *
 * - HTTPS (TLS 1.2+), certificat fourni par DISVIEWER_TLS_CERT/KEY ou auto-signe epingle.
 * - Console : mot de passe (scrypt) + 2FA TOTP + session cookie HttpOnly/Secure/SameSite=Strict.
 * - Roles : admin (tout), operator (actions, sans gestion des utilisateurs), reader (lecture seule).
 * - Agents : mTLS (certificat client emis par la CA locale), enrolement par jeton a usage unique,
 *   revocation, polling /api/checkin, resultats /api/result. Aucune cle partagee entre postes.
 * - Audit : entrees chainees par hash SHA-256, rotation sans suppression, identite de l'operateur.
 */
const http = require("http");
const https = require("https");
const fs = require("fs");
const os = require("os");
const path = require("path");
const crypto = require("crypto");
const { execFile } = require("child_process");

const PORT = Number(process.env.PORT) || 443;
const AGENT_VERSION = "2.0.0";
const PUBLIC_DIR = path.join(__dirname, "public");
const CLIENT_DIR = path.join(__dirname, "client");
// Tous les fichiers source du client (le serveur les compile ensemble).
const CLIENT_SOURCES = ["main.c", "config.c", "system.c", "net.c", "cert.c", "actions.c", "ui.c"].map(
  (name) => path.join(CLIENT_DIR, name)
);
const COMPILER_DIR = path.join(__dirname, "compiler");
const GEO_TIMEOUT_MS = 4000;
const BUILD_TIMEOUT_MS = 90000;
const DATA_DIR = path.join(__dirname, "data");
const NOTES_FILE = path.join(DATA_DIR, "notes.json");
const AUDIT_FILE = path.join(DATA_DIR, "audit.log");
const UPDATE_KEY_FILE = path.join(DATA_DIR, "update-key.pem");
const TLS_KEY_FILE = path.join(DATA_DIR, "tls-key.pem");
const TLS_CERT_FILE = path.join(DATA_DIR, "tls-cert.pem");
const CA_KEY_FILE = path.join(DATA_DIR, "ca-key.pem");
const CA_CERT_FILE = path.join(DATA_DIR, "ca-cert.pem");
const USERS_FILE = path.join(DATA_DIR, "users.json");
const AGENTS_FILE = path.join(DATA_DIR, "agents.json");
const SETTINGS_FILE = path.join(DATA_DIR, "settings.json");
const AUDIT_MAX_BYTES = 1024 * 1024;
const AUDIT_MAX_FILES = 200;
const UPLOAD_TTL_MS = 5 * 60 * 1000;
const FILE_MAX_BYTES = 3 * 1024 * 1024;
const SESSION_TTL_MS = 12 * 3600 * 1000;
const LOGIN_LOCK_MS = 60 * 1000;
const LOGIN_MAX_FAILS = 5;
const ENROLL_TOKEN_TTL_MS = 3600 * 1000;
// Un agent est considere en ligne si son dernier check-in a moins de 7 minutes
// (intervalle de polling 2 a 5 minutes + marge).
const ONLINE_TTL_MS = 7 * 60 * 1000;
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
const RESULT_BODY_LIMIT = 8 * 1024 * 1024;

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
};

const DEFAULT_SETTINGS = {
  consentMode: "visible", // "visible" (bandeau + bouton stop) ou "silent" (politique explicite)
  minVersion: AGENT_VERSION,
  agentVersion: AGENT_VERSION,
};

function cleanText(value, fallback, max) {
  if (typeof value !== "string") return fallback;
  const v = value.replace(/[\u0000-\u001f\u007f]/g, " ").trim().slice(0, max);
  return v || fallback;
}

function cleanIp(address) {
  if (!address) return "inconnu";
  if (address === "::1") return "127.0.0.1";
  return String(address).replace(/^::ffff:/, "");
}

function sendJson(res, status, payload, headers) {
  if (res.writableEnded) return;
  res.writeHead(status, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store",
    ...(headers || {}),
  });
  res.end(JSON.stringify(payload));
}

function methodNotAllowed(res) {
  if (res.writableEnded) return;
  res.writeHead(405, { "Content-Type": "text/plain; charset=utf-8" });
  res.end("Méthode non autorisée");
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

function semverParts(v) {
  const m = /^(\d+)\.(\d+)\.(\d+)$/.exec(String(v || "").trim());
  return m ? [Number(m[1]), Number(m[2]), Number(m[3])] : null;
}

function compareSemver(a, b) {
  const pa = semverParts(a) || [0, 0, 0];
  const pb = semverParts(b) || [0, 0, 0];
  for (let i = 0; i < 3; i++) {
    if (pa[i] !== pb[i]) return pa[i] < pb[i] ? -1 : 1;
  }
  return 0;
}

fs.mkdirSync(DATA_DIR, { recursive: true });

function writeSecure(file, data) {
  fs.writeFileSync(file, data, { mode: 0o600 });
}

/* ------------------- Certificats X.509 (DER pur JS) ------------------- */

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

function x509Name(cn) {
  return derSeq(derSet(derSeq(derOid([0x55, 0x04, 0x03]), derUtf8(cn))));
}

function spkiFromPublicKey(publicKey) {
  const jwk = publicKey.export({ format: "jwk" });
  const modulus = Buffer.from(jwk.n, "base64url");
  const exponent = Buffer.from(jwk.e, "base64url");
  const rsaOid = [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01];
  return derSeq(
    derSeq(derOid(rsaOid), der(0x05, Buffer.alloc(0))),
    derBitString(derSeq(derInt(modulus), derInt(exponent)))
  );
}

function newSerial() {
  const serial = crypto.randomBytes(16);
  serial[0] &= 0x7f;
  if (serial[0] === 0) serial[0] = 1;
  return serial;
}

const SHA256_RSA_OID = [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b];
const ALG_ID_SHA256_RSA = derSeq(derOid(SHA256_RSA_OID), der(0x05, Buffer.alloc(0)));

// Construit un certificat X.509 v3 signe (CA ou certificat client).
function buildCert(opts) {
  const ext = (oid, critical, value) =>
    derSeq(derOid(oid), ...(critical ? [derBool(true)] : []), derOctet(value));
  const extensions = [];
  if (opts.isCA) {
    // basicConstraints CA:TRUE, pathlen:0 (critical)
    extensions.push(ext([0x55, 0x1d, 0x13], true, derSeq(derBool(true), derInt(Buffer.from([0])))));
    // keyUsage : keyCertSign + cRLSign
    extensions.push(ext([0x55, 0x1d, 0x0f], true, der(0x03, Buffer.from([1, 0x06]))));
  } else {
    // basicConstraints CA:FALSE (critical)
    extensions.push(ext([0x55, 0x1d, 0x13], true, derSeq()));
    // keyUsage : digitalSignature
    extensions.push(ext([0x55, 0x1d, 0x0f], true, der(0x03, Buffer.from([7, 0x80]))));
    // extendedKeyUsage : clientAuth (1.3.6.1.5.5.7.3.2)
    extensions.push(
      ext([0x55, 0x1d, 0x25], false, derSeq(derOid([0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02])))
    );
  }
  const serial = opts.serial || newSerial();
  const tbs = derSeq(
    der(0xa0, derInt(Buffer.from([2]))),
    derInt(serial),
    ALG_ID_SHA256_RSA,
    x509Name(opts.issuerCN),
    derSeq(derUtcTime(opts.notBefore), derUtcTime(opts.notAfter)),
    x509Name(opts.subjectCN),
    spkiFromPublicKey(opts.publicKey),
    der(0xa3, derSeq(...extensions))
  );
  const signature = crypto.sign("sha256", tbs, {
    key: opts.signingKey,
    padding: crypto.constants.RSA_PKCS1_PADDING,
  });
  const certDer = derSeq(tbs, ALG_ID_SHA256_RSA, derBitString(signature));
  const b64 = certDer.toString("base64").replace(/(.{64})/g, "$1\n").trim();
  const certPem = `-----BEGIN CERTIFICATE-----\n${b64}\n-----END CERTIFICATE-----\n`;
  const fingerprint = crypto.createHash("sha256").update(certDer).digest("hex");
  return { certPem, certDer, fingerprint, serial: serial.toString("hex").toUpperCase() };
}

// Certificat TLS auto-signe du serveur (CN DisViewer, SAN localhost + 127.0.0.1).
function createSelfSignedCert() {
  const { privateKey, publicKey } = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  const ext = (oid, critical, value) =>
    derSeq(derOid(oid), ...(critical ? [derBool(true)] : []), derOctet(value));
  const san = derSeq(der(0x82, Buffer.from("localhost", "ascii")), der(0x87, Buffer.from([127, 0, 0, 1])));
  const extensions = derSeq(
    ext([0x55, 0x1d, 0x13], true, derSeq()), // basicConstraints CA:FALSE
    ext([0x55, 0x1d, 0x0f], true, der(0x03, Buffer.from([5, 0xa0]))), // keyUsage
    ext([0x55, 0x1d, 0x25], false, derSeq(derOid([0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01]))),
    ext([0x55, 0x1d, 0x11], false, san)
  );
  const name = x509Name("DisViewer");
  const now = Date.now();
  const serial = newSerial();
  const tbs = derSeq(
    der(0xa0, derInt(Buffer.from([2]))),
    derInt(serial),
    ALG_ID_SHA256_RSA,
    name,
    derSeq(derUtcTime(new Date(now - 24 * 3600 * 1000)), derUtcTime(new Date(now + 10 * 365 * 24 * 3600 * 1000))),
    name,
    spkiFromPublicKey(publicKey),
    der(0xa3, extensions)
  );
  const signature = crypto.sign("sha256", tbs, {
    key: privateKey,
    padding: crypto.constants.RSA_PKCS1_PADDING,
  });
  const certDer = derSeq(tbs, ALG_ID_SHA256_RSA, derBitString(signature));
  const b64 = certDer.toString("base64").replace(/(.{64})/g, "$1\n").trim();
  const certPem = `-----BEGIN CERTIFICATE-----\n${b64}\n-----END CERTIFICATE-----\n`;
  const keyPem = privateKey.export({ type: "pkcs8", format: "pem" });
  const fingerprint = crypto.createHash("sha256").update(certDer).digest("hex");
  return { keyPem, certPem, fingerprint };
}

let tlsKey;
let tlsCert;
let tlsFingerprint;
if (process.env.DISVIEWER_TLS_CERT && process.env.DISVIEWER_TLS_KEY) {
  // Certificat de production (AC reconnue ou certificat interne) : prioritaire.
  tlsCert = fs.readFileSync(process.env.DISVIEWER_TLS_CERT, "utf8");
  tlsKey = fs.readFileSync(process.env.DISVIEWER_TLS_KEY, "utf8");
  tlsFingerprint = crypto.createHash("sha256").update(new crypto.X509Certificate(tlsCert).raw).digest("hex");
  console.log("Certificat TLS fourni par DISVIEWER_TLS_CERT / DISVIEWER_TLS_KEY.");
} else {
  try {
    tlsKey = fs.readFileSync(TLS_KEY_FILE, "utf8");
    tlsCert = fs.readFileSync(TLS_CERT_FILE, "utf8");
    tlsFingerprint = crypto.createHash("sha256").update(new crypto.X509Certificate(tlsCert).raw).digest("hex");
  } catch {
    const made = createSelfSignedCert();
    tlsKey = made.keyPem;
    tlsCert = made.certPem;
    tlsFingerprint = made.fingerprint;
    writeSecure(TLS_KEY_FILE, tlsKey);
    writeSecure(TLS_CERT_FILE, tlsCert);
    console.log("Certificat TLS auto-signe créé dans data/tls-cert.pem (epingle dans les agents).");
  }
}

/* ------------------- CA des agents (mTLS) ------------------- */

let caKey;
let caCertPem;
let caCertObj;
try {
  caKey = crypto.createPrivateKey(fs.readFileSync(CA_KEY_FILE));
  caCertPem = fs.readFileSync(CA_CERT_FILE, "utf8");
  caCertObj = new crypto.X509Certificate(caCertPem);
} catch {
  const pair = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  const now = Date.now();
  const made = buildCert({
    subjectCN: "DisViewer Agent CA",
    issuerCN: "DisViewer Agent CA",
    publicKey: pair.publicKey,
    signingKey: pair.privateKey,
    isCA: true,
    notBefore: new Date(now - 24 * 3600 * 1000),
    notAfter: new Date(now + 10 * 365 * 24 * 3600 * 1000),
  });
  caKey = pair.privateKey;
  caCertPem = made.certPem;
  caCertObj = new crypto.X509Certificate(caCertPem);
  writeSecure(CA_KEY_FILE, caKey.export({ type: "pkcs8", format: "pem" }));
  writeSecure(CA_CERT_FILE, caCertPem);
  console.log("Autorité de certification des agents créée dans data/ca-cert.pem.");
}

function issueClientCert(id) {
  const { privateKey, publicKey } = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  const now = Date.now();
  const made = buildCert({
    subjectCN: "DisViewer Agent " + id,
    issuerCN: "DisViewer Agent CA",
    publicKey,
    signingKey: caKey,
    isCA: false,
    notBefore: new Date(now - 5 * 60 * 1000),
    notAfter: new Date(now + 365 * 24 * 3600 * 1000),
  });
  const jwk = privateKey.export({ format: "jwk" });
  return {
    certPem: made.certPem,
    fingerprint: made.fingerprint,
    serial: made.serial,
    key: { n: jwk.n, e: jwk.e, d: jwk.d, p: jwk.p, q: jwk.q, dp: jwk.dp, dq: jwk.dq, qi: jwk.qi },
  };
}

/* ------------------- Cle de signature des mises a jour ------------------- */

let updateKey = null;
try {
  updateKey = crypto.createPrivateKey(fs.readFileSync(UPDATE_KEY_FILE));
} catch {
  updateKey = null;
}
if (!updateKey) {
  const pair = crypto.generateKeyPairSync("rsa", { modulusLength: 2048 });
  updateKey = pair.privateKey;
  writeSecure(UPDATE_KEY_FILE, pair.privateKey.export({ type: "pkcs8", format: "pem" }));
  console.log("Clé de signature des mises à jour créée dans data/update-key.pem");
}
const updateJwk = crypto.createPublicKey(updateKey).export({ format: "jwk" });
const UPDATE_N = updateJwk.n;
const UPDATE_E = updateJwk.e;

/* ------------------- Reglages, utilisateurs, agents ------------------- */

let settings = { ...DEFAULT_SETTINGS };
try {
  settings = { ...DEFAULT_SETTINGS, ...JSON.parse(fs.readFileSync(SETTINGS_FILE, "utf8")) };
} catch {
  settings = { ...DEFAULT_SETTINGS };
}
if (!["visible", "silent"].includes(settings.consentMode)) settings.consentMode = "visible";
if (!semverParts(settings.minVersion)) settings.minVersion = AGENT_VERSION;
if (!semverParts(settings.agentVersion)) settings.agentVersion = AGENT_VERSION;

function saveSettings() {
  try {
    writeSecure(SETTINGS_FILE, JSON.stringify(settings, null, 2));
    return true;
  } catch {
    return false;
  }
}

let notes = {};
try {
  notes = JSON.parse(fs.readFileSync(NOTES_FILE, "utf8")) || {};
} catch {
  notes = {};
}

function saveNotes() {
  try {
    writeSecure(NOTES_FILE, JSON.stringify(notes, null, 2));
    return true;
  } catch {
    return false;
  }
}

// Registre des postes enroles (persiste) : id -> { id, hostname, os, arch, serial, fingerprint,
// issuedAt, revoked, revokedAt, version, name, server, mutex, lastSeen }
let agents = {};
try {
  const loaded = JSON.parse(fs.readFileSync(AGENTS_FILE, "utf8"));
  if (loaded && typeof loaded === "object") agents = loaded.agents || {};
} catch {
  agents = {};
}

function saveAgents() {
  try {
    writeSecure(AGENTS_FILE, JSON.stringify({ agents }, null, 2));
    return true;
  } catch {
    return false;
  }
}

// Etat volatil (non persiste) : id -> { lastSeen, onlineSince, ip, caption, idleSeconds,
// cpuPercent, memUsedMb, memTotalMb, pingMs, country, countryCode }
const agentState = new Map();
// id -> ordres en attente [{ cmdId, action, ... }]
const pendingOrders = new Map();
// cmdId -> { actor, role, action, id, at }
const cmdMeta = new Map();
// "id:kind" -> { data: Buffer, name, updatedAt, cmdId }
const reports = new Map();
// token -> { data, filename, id, expiresAt }
const pendingUploads = new Map();
// token -> { expiresAt, createdBy, used }
const enrollTokens = new Map();
// ip -> { count, until }
const loginFails = new Map();
// sha256(token) -> { username, role, expiresAt }
const sessions = new Map();
// flux SSE des navigateurs
const dashboards = new Set();
const geoCache = new Map();
let buildRunning = false;

const TERMINAL_ACTIONS = new Set(["message"]);

/* ------------------- Mots de passe, TOTP, sessions ------------------- */

function scryptKey(secret, salt, len) {
  return crypto.scryptSync(secret, salt, len, { N: 16384, r: 8, p: 1 });
}

function hashPassword(password, salt) {
  return scryptKey(password, salt, 64);
}

function passwordMatches(rec, password) {
  try {
    const salt = Buffer.from(rec.salt, "hex");
    const got = hashPassword(password, salt);
    const want = Buffer.from(rec.hash, "hex");
    return got.length === want.length && crypto.timingSafeEqual(got, want);
  } catch {
    return false;
  }
}

function encryptTotp(secret, password) {
  const salt = crypto.randomBytes(16);
  const key = scryptKey(password, salt, 32);
  const iv = crypto.randomBytes(12);
  const cipher = crypto.createCipheriv("aes-256-gcm", key, iv);
  const data = Buffer.concat([cipher.update(secret, "utf8"), cipher.final()]);
  const tag = cipher.getAuthTag();
  return {
    salt: salt.toString("hex"),
    iv: iv.toString("hex"),
    tag: tag.toString("hex"),
    data: data.toString("hex"),
  };
}

function decryptTotp(totp, password) {
  try {
    const salt = Buffer.from(totp.salt, "hex");
    const key = scryptKey(password, salt, 32);
    const decipher = crypto.createDecipheriv("aes-256-gcm", key, Buffer.from(totp.iv, "hex"));
    decipher.setAuthTag(Buffer.from(totp.tag, "hex"));
    return Buffer.concat([decipher.update(Buffer.from(totp.data, "hex")), decipher.final()]).toString("utf8");
  } catch {
    return null;
  }
}

const B32 = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
function base32Encode(buf) {
  let bits = 0;
  let value = 0;
  let out = "";
  for (const b of buf) {
    value = (value << 8) | b;
    bits += 8;
    while (bits >= 5) {
      out += B32[(value >>> (bits - 5)) & 31];
      bits -= 5;
    }
  }
  if (bits > 0) out += B32[(value << (5 - bits)) & 31];
  return out;
}

function base32Decode(str) {
  const clean = String(str || "").toUpperCase().replace(/=+$/, "").replace(/[^A-Z2-7]/g, "");
  let bits = 0;
  let value = 0;
  const out = [];
  for (const ch of clean) {
    const idx = B32.indexOf(ch);
    if (idx < 0) continue;
    value = (value << 5) | idx;
    bits += 5;
    if (bits >= 8) {
      out.push((value >>> (bits - 8)) & 0xff);
      bits -= 8;
    }
  }
  return Buffer.from(out);
}

function totpAt(secretB32, counter) {
  const key = base32Decode(secretB32);
  const buf = Buffer.alloc(8);
  buf.writeUInt32BE(Math.floor(counter / 0x100000000), 0);
  buf.writeUInt32BE(counter >>> 0, 4);
  const mac = crypto.createHmac("sha1", key).update(buf).digest();
  const off = mac[mac.length - 1] & 0x0f;
  const code = ((mac[off] & 0x7f) << 24) | ((mac[off + 1] & 0xff) << 16) | ((mac[off + 2] & 0xff) << 8) | (mac[off + 3] & 0xff);
  return String(code % 1000000).padStart(6, "0");
}

function verifyTotp(secretB32, code) {
  const c = String(code || "").replace(/\s+/g, "");
  if (!/^\d{6}$/.test(c)) return false;
  const step = Math.floor(Date.now() / 30000);
  for (const delta of [-1, 0, 1]) {
    const want = totpAt(secretB32, step + delta);
    if (crypto.timingSafeEqual(Buffer.from(want), Buffer.from(c))) return true;
  }
  return false;
}

function otpauthUrl(username, secret) {
  return `otpauth://totp/DisViewer:${encodeURIComponent(username)}?secret=${secret}&issuer=DisViewer&digits=6&period=30`;
}

let users = {};
try {
  const loaded = JSON.parse(fs.readFileSync(USERS_FILE, "utf8"));
  if (loaded && loaded.users && typeof loaded.users === "object") users = loaded.users;
} catch {
  users = {};
}

function saveUsers() {
  try {
    writeSecure(USERS_FILE, JSON.stringify({ users }, null, 2));
    return true;
  } catch {
    return false;
  }
}

function setUser(username, password, role, totpSecret) {
  const prev = users[username];
  const salt = crypto.randomBytes(16);
  users[username] = {
    role,
    salt: salt.toString("hex"),
    hash: hashPassword(password, salt).toString("hex"),
    totp: encryptTotp(totpSecret, password),
    createdAt: prev ? prev.createdAt : new Date().toISOString(),
    updatedAt: new Date().toISOString(),
  };
}

const PASSWORD_MIN = 10;
const ROLES = new Set(["admin", "operator", "reader"]);

function bootstrapUsers() {
  if (Object.keys(users).length > 0) return;
  const pwd = process.env.DISVIEWER_ADMIN_PASSWORD || crypto.randomBytes(12).toString("hex");
  const secret = process.env.DISVIEWER_TOTP_SECRET
    ? String(process.env.DISVIEWER_TOTP_SECRET).toUpperCase().replace(/[^A-Z2-7]/g, "")
    : base32Encode(crypto.randomBytes(20));
  setUser("admin", pwd, "admin", secret);
  if (!saveUsers()) console.log("ATTENTION : impossible d'enregistrer data/users.json.");
  console.log("Compte administrateur initial créé : admin");
  if (!process.env.DISVIEWER_ADMIN_PASSWORD) {
    console.log(`Mot de passe admin (affiché une seule fois) : ${pwd}`);
  } else {
    console.log("Mot de passe admin : issu de DISVIEWER_ADMIN_PASSWORD.");
  }
  console.log(`Secret TOTP (à enrôler dans l'application d'authentification) : ${secret}`);
  console.log(`URI TOTP : ${otpauthUrl("admin", secret)}`);
}

function parseCookies(req) {
  const out = {};
  const raw = req.headers.cookie;
  if (typeof raw !== "string") return out;
  for (const part of raw.split(";")) {
    const i = part.indexOf("=");
    if (i < 0) continue;
    out[part.slice(0, i).trim()] = part.slice(i + 1).trim();
  }
  return out;
}

const SESSION_COOKIE = "dv_session";

function sessionTokenFrom(req) {
  return parseCookies(req)[SESSION_COOKIE] || "";
}

function currentSession(req) {
  const token = sessionTokenFrom(req);
  if (!token) return null;
  const key = crypto.createHash("sha256").update(token).digest("hex");
  const s = sessions.get(key);
  if (!s) return null;
  if (s.expiresAt < Date.now()) {
    sessions.delete(key);
    return null;
  }
  return { ...s, key };
}

function createSession(username, role) {
  const token = crypto.randomBytes(32).toString("base64url");
  const key = crypto.createHash("sha256").update(token).digest("hex");
  sessions.set(key, { username, role, expiresAt: Date.now() + SESSION_TTL_MS });
  return token;
}

function setSessionCookie(res, token) {
  const maxAge = Math.floor(SESSION_TTL_MS / 1000);
  res.setHeader(
    "Set-Cookie",
    `${SESSION_COOKIE}=${token}; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=${maxAge}`
  );
}

function clearSessionCookie(res) {
  res.setHeader("Set-Cookie", `${SESSION_COOKIE}=; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=0`);
}

/* ------------------- Audit chaine par hash (immuable) ------------------- */

let auditSeq = 0;
let auditLastHash = "0".repeat(64);

function auditFileList() {
  let names = [];
  try {
    names = fs.readdirSync(DATA_DIR);
  } catch {
    return [];
  }
  const rotated = names.filter((n) => /^audit\.log\.\d+$/.test(n)).sort();
  const list = rotated.map((n) => path.join(DATA_DIR, n));
  if (names.includes("audit.log")) list.push(AUDIT_FILE);
  return list;
}

function lastLineOf(file) {
  let fd;
  try {
    fd = fs.openSync(file, "r");
  } catch {
    return "";
  }
  try {
    const size = fs.fstatSync(fd).size;
    if (size === 0) return "";
    const len = Math.min(64 * 1024, size);
    const buf = Buffer.alloc(len);
    fs.readSync(fd, buf, 0, len, size - len);
    const lines = buf.toString("utf8").trimEnd().split("\n");
    return lines[lines.length - 1] || "";
  } catch {
    return "";
  } finally {
    try {
      fs.closeSync(fd);
    } catch {
      /* deja ferme */
    }
  }
}

(function loadAuditTail() {
  const files = auditFileList();
  for (let i = files.length - 1; i >= 0; i--) {
    const line = lastLineOf(files[i]);
    if (!line) continue;
    try {
      const e = JSON.parse(line);
      if (e && typeof e.hash === "string" && Number.isInteger(e.seq)) {
        auditSeq = e.seq;
        auditLastHash = e.hash;
        return;
      }
    } catch {
      /* ligne abimee : on continue */
    }
  }
})();

function auditHash(e) {
  return crypto
    .createHash("sha256")
    .update(
      JSON.stringify([
        e.prev,
        e.seq,
        e.time,
        e.actor,
        e.role,
        e.ip,
        e.action,
        e.id,
        e.detail,
        e.result,
      ])
    )
    .digest("hex");
}

function rotateAuditIfNeeded() {
  try {
    if (fs.statSync(AUDIT_FILE).size < AUDIT_MAX_BYTES) return;
  } catch {
    return;
  }
  const existing = auditFileList().filter((f) => f !== AUDIT_FILE);
  if (existing.length >= AUDIT_MAX_FILES) {
    // Les fichiers anciens ne sont jamais supprimes automatiquement.
    return;
  }
  let n = 1;
  for (const f of existing) {
    const m = /^audit\.log\.(\d+)$/.exec(path.basename(f));
    if (m) n = Math.max(n, Number(m[1]) + 1);
  }
  try {
    fs.renameSync(AUDIT_FILE, `${AUDIT_FILE}.${n}`);
  } catch {
    /* rotation impossible : on continue dans le fichier courant */
  }
}

// entry : { actor, role, ip, action, id, detail, result }
function addAudit(entry) {
  const e = {
    seq: auditSeq + 1,
    time: new Date().toISOString(),
    actor: cleanText(String(entry.actor || "système"), "système", 60),
    role: cleanText(String(entry.role || ""), "", 20),
    ip: cleanText(String(entry.ip || ""), "", 60),
    action: cleanText(String(entry.action || ""), "", 60),
    id: cleanText(String(entry.id || ""), "", 64),
    detail: String(entry.detail || "").slice(0, 300),
    result: String(entry.result || "").slice(0, 60),
    prev: auditLastHash,
  };
  e.hash = auditHash(e);
  try {
    rotateAuditIfNeeded();
    fs.appendFileSync(AUDIT_FILE, JSON.stringify(e) + "\n");
    auditSeq = e.seq;
    auditLastHash = e.hash;
  } catch {
    /* disque indisponible : le journal serveur est ignore */
  }
  return e;
}

function auditFromRequest(req, session, action, detail, result, id) {
  return addAudit({
    actor: session ? session.username : "anonyme",
    role: session ? session.role : "",
    ip: cleanIp(req.socket.remoteAddress),
    action,
    id: id || "",
    detail,
    result,
  });
}

function verifyAuditChain() {
  const files = auditFileList();
  let prev = "0".repeat(64);
  let seq = 0;
  let count = 0;
  for (const file of files) {
    let text;
    try {
      text = fs.readFileSync(file, "utf8");
    } catch {
      continue;
    }
    for (const line of text.split("\n")) {
      const t = line.trim();
      if (!t) continue;
      let e;
      try {
        e = JSON.parse(t);
      } catch {
        return { ok: false, valid: false, entries: count, error: `ligne illisible dans ${path.basename(file)}` };
      }
      if (!e || e.prev !== prev) {
        return { ok: false, valid: false, entries: count, error: `chaîne rompue à l'entrée ${count + 1}` };
      }
      if (e.seq !== seq + 1) {
        return { ok: false, valid: false, entries: count, error: `numéro inattendu à l'entrée ${count + 1}` };
      }
      if (auditHash(e) !== e.hash) {
        return { ok: false, valid: false, entries: count, error: `empreinte invalide à l'entrée ${count + 1}` };
      }
      prev = e.hash;
      seq = e.seq;
      count++;
    }
  }
  return { ok: true, valid: true, entries: count, lastHash: prev };
}

// 60 dernieres entrees concernant un poste (lecture par blocs depuis la fin).
function readAuditFor(id, maxEntries) {
  const max = maxEntries || 60;
  const out = [];
  const files = auditFileList();
  for (let fi = files.length - 1; fi >= 0 && out.length < max; fi--) {
    let fd;
    try {
      fd = fs.openSync(files[fi], "r");
    } catch {
      continue;
    }
    try {
      let pos = fs.fstatSync(fd).size;
      let tail = "";
      while (pos > 0 && out.length < max) {
        const len = Math.min(64 * 1024, pos);
        pos -= len;
        const chunk = Buffer.alloc(len);
        let got = 0;
        while (got < len) {
          const n = fs.readSync(fd, chunk, got, len - got, pos + got);
          if (n <= 0) break;
          got += n;
        }
        const parts = chunk.subarray(0, got).toString("utf8").split("\n");
        const parse = (text) => {
          const line = text.trim();
          if (!line) return;
          try {
            const e = JSON.parse(line);
            if (e && e.id === id && out.length < max) out.push(e);
          } catch {
            /* ligne abimee */
          }
        };
        parse(parts.pop() + tail);
        for (let i = parts.length - 1; i >= 1 && out.length < max; i--) parse(parts[i]);
        tail = parts[0] || "";
        if (pos === 0 && tail) {
          parse(tail);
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
  }
  return out;
}

/* ------------------- Outils clients / interface ------------------- */

function agentOnline(id) {
  const st = agentState.get(id);
  return !!st && Date.now() - st.lastSeen <= ONLINE_TTL_MS;
}

function publicClients() {
  const nowMs = Date.now();
  return Object.values(agents)
    .map((rec) => {
      const st = agentState.get(rec.id);
      const online = !rec.revoked && agentOnline(rec.id);
      return {
        id: rec.id,
        name: rec.name || rec.hostname || "Client sans nom",
        os: rec.os || "inconnu",
        arch: rec.arch || "inconnu",
        version: rec.version || "",
        user: (st && st.user) || "",
        ip: (st && st.ip) || "inconnu",
        country: (st && st.country) || "",
        countryCode: (st && st.countryCode) || "",
        status: online ? "standby" : "offline",
        revoked: !!rec.revoked,
        pingMs: online && st && typeof st.pingMs === "number" ? st.pingMs : null,
        idleSeconds: online && st && typeof st.idleSeconds === "number" ? st.idleSeconds : -1,
        caption: online && st ? st.caption || "" : "",
        cpuPercent: online && st && typeof st.cpuPercent === "number" ? st.cpuPercent : null,
        memUsedMb: online && st && typeof st.memUsedMb === "number" ? st.memUsedMb : null,
        memTotalMb: online && st && typeof st.memTotalMb === "number" ? st.memTotalMb : null,
        connectedAt: (st && st.onlineSince) || rec.issuedAt || rec.lastSeen || "",
        lastSeen: (st && st.lastSeenIso) || rec.lastSeen || "",
        issuedAt: rec.issuedAt || "",
      };
    })
    .sort((a, b) => {
      const aOff = a.status === "offline" ? 1 : 0;
      const bOff = b.status === "offline" ? 1 : 0;
      if (aOff !== bOff) return aOff - bOff;
      if (aOff === 1) return String(b.lastSeen).localeCompare(String(a.lastSeen));
      return a.name.localeCompare(b.name);
    });
}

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
  const payload = { type: "clients", clients: publicClients(), serverTime: new Date().toISOString() };
  for (const res of dashboards) sendEvent(res, payload);
}

function broadcastReport(id, kind, name, size, updatedAt) {
  for (const res of dashboards) sendEvent(res, { type: "report", id, kind, name: name || "", size, updatedAt });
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

function handleDashboardStream(req, res) {
  openStream(req, res);
  dashboards.add(res);
  sendEvent(res, { type: "clients", clients: publicClients(), serverTime: new Date().toISOString() });
  const ping = setInterval(() => writeRaw(res, ": ping\n\n"), 20000);
  req.on("close", () => {
    clearInterval(ping);
    dashboards.delete(res);
  });
}

function isPrivateIp(ip) {
  if (!ip || ip === "inconnu") return true;
  if (ip === "127.0.0.1" || ip === "::1") return true;
  if (ip.startsWith("10.") || ip.startsWith("192.168.") || ip.startsWith("169.254.")) return true;
  if (ip.startsWith("172.")) {
    const second = Number(ip.split(".")[1]);
    if (second >= 16 && second <= 31) return true;
  }
  if (ip.startsWith("fe80:") || /^f[cd]/i.test(ip)) return true;
  return false;
}

function lookupGeo(ip, onResult) {
  // Geolocalisation desactivee par defaut : aucune requete vers un tiers sans DISVIEWER_GEO=1.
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
          /* reponse illisible */
        }
        finish(result, result.country !== "Inconnu");
      });
    }
  );
  req.on("timeout", () => req.destroy());
  req.on("error", () => finish({ country: "Inconnu", countryCode: "" }, false));
}

function queueOrder(id, order) {
  const queue = pendingOrders.get(id) || [];
  if (queue.length >= 30) queue.shift();
  queue.push(order);
  pendingOrders.set(id, queue);
}

/* ------------------- Authentification mutuelle (mTLS) ------------------- */

function verifyAgentCert(req) {
  let peer;
  try {
    peer = req.socket.getPeerCertificate(true);
  } catch {
    peer = null;
  }
  if (!peer || !peer.raw) return { status: 401, error: "Certificat client requis." };
  let x;
  try {
    x = new crypto.X509Certificate(peer.raw);
  } catch {
    return { status: 401, error: "Certificat client illisible." };
  }
  let issued = false;
  let signed = false;
  try {
    issued = x.checkIssued(caCertObj);
    signed = x.verify(caCertObj.publicKey);
  } catch {
    issued = false;
    signed = false;
  }
  if (!issued || !signed) return { status: 401, error: "Certificat client non reconnu." };
  const notBefore = Date.parse(x.validFrom);
  const notAfter = Date.parse(x.validTo);
  if (Number.isFinite(notBefore) && Date.now() + 60000 < notBefore) {
    return { status: 401, error: "Certificat client pas encore valide." };
  }
  if (Number.isFinite(notAfter) && Date.now() > notAfter) {
    return { status: 401, error: "Certificat client expiré." };
  }
  const fp = String(x.fingerprint256 || "").replace(/:/g, "").toLowerCase();
  const rec = Object.values(agents).find((a) => a.fingerprint === fp);
  if (!rec) return { status: 401, error: "Certificat client inconnu." };
  if (rec.revoked) return { status: 403, error: "Certificat révoqué." };
  return { agent: rec };
}

/* ------------------- Geographie / enrolement ------------------- */

function cleanHostname(raw) {
  return cleanText(raw, "", 64).replace(/[^A-Za-z0-9._-]/g, "");
}

function handleEnroll(req, res) {
  const ip = cleanIp(req.socket.remoteAddress);
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const token = typeof body.token === "string" ? body.token.trim() : "";
    const entry = token ? enrollTokens.get(token) : null;
    if (!entry || entry.used || entry.expiresAt < Date.now()) {
      addAudit({ actor: "inconnu", role: "", ip, action: "enroll", id: "", detail: "jeton invalide ou expiré", result: "refusé" });
      return sendJson(res, 401, { ok: false, error: "Jeton d'enrôlement invalide ou expiré." });
    }
    entry.used = true;
    const hostname = cleanHostname(body.hostname) || "poste";
    const osName = cleanText(body.os, "inconnu", 40);
    const arch = cleanText(body.arch, "inconnu", 24);
    const id = crypto.randomBytes(8).toString("hex");
    const issued = issueClientCert(id);
    agents[id] = {
      id,
      name: hostname,
      hostname,
      os: osName,
      arch,
      serial: issued.serial,
      fingerprint: issued.fingerprint,
      issuedAt: new Date().toISOString(),
      revoked: false,
      revokedAt: null,
      version: "",
      server: "",
      mutex: "",
      lastSeen: "",
      enrolledBy: entry.createdBy,
    };
    saveAgents();
    addAudit({
      actor: "enrôlement",
      role: entry.createdBy || "console",
      ip,
      action: "enroll",
      id,
      detail: `${hostname} (${osName}, ${arch})`,
      result: "certificat émis",
    });
    console.log(`Poste enrôlé : ${id} (${hostname})`);
    broadcastClients();
    sendJson(res, 200, {
      ok: true,
      id,
      cert: issued.certPem,
      ca: caCertPem,
      serial: issued.serial,
      key: issued.key,
      serverTime: new Date().toISOString(),
    });
  });
}

// Pre-provisionnement par la console (GPO/Intune/SCCM) : emet le certificat
// d'un poste avant son deploiement. Le fichier JSON produit est importe par
// l'agent (-import) puis supprime.
function handlePreprovision(req, res, session) {
  const ip = cleanIp(req.socket.remoteAddress);
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const hostname = cleanHostname(body.hostname) || "poste";
    const osName = cleanText(body.os, "inconnu", 40);
    const arch = cleanText(body.arch, "inconnu", 24);
    const id = crypto.randomBytes(8).toString("hex");
    const issued = issueClientCert(id);
    agents[id] = {
      id,
      name: cleanText(body.name, hostname, 60),
      hostname,
      os: osName,
      arch,
      serial: issued.serial,
      fingerprint: issued.fingerprint,
      issuedAt: new Date().toISOString(),
      revoked: false,
      revokedAt: null,
      version: "",
      server: "",
      mutex: "",
      lastSeen: "",
      enrolledBy: session.username,
    };
    saveAgents();
    addAudit({
      actor: session.username,
      role: session.role,
      ip,
      action: "preprovision",
      id,
      detail: `${hostname} (${osName}, ${arch})`,
      result: "certificat émis",
    });
    console.log(`Poste pré-provisionné : ${id} (${hostname}) par ${session.username}`);
    broadcastClients();
    sendJson(res, 200, {
      ok: true,
      id,
      cert: issued.certPem,
      ca: caCertPem,
      serial: issued.serial,
      key: issued.key,
      serverTime: new Date().toISOString(),
    });
  });
}

function handleEnrollToken(req, res, session) {
  readJsonBody(req, 2048, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    let ttlMs = ENROLL_TOKEN_TTL_MS;
    if (body.expiresInSec !== undefined) {
      const sec = Number(body.expiresInSec);
      if (!Number.isFinite(sec) || sec < 60 || sec > 3600) {
        return sendJson(res, 400, { ok: false, error: "Durée invalide (60 à 3600 secondes)." });
      }
      ttlMs = sec * 1000;
    }
    const token = crypto.randomBytes(24).toString("base64url");
    const expiresAt = Date.now() + ttlMs;
    enrollTokens.set(token, { expiresAt, createdBy: session.username, used: false });
    auditFromRequest(req, session, "enroll-token", `jeton à usage unique, valable ${Math.round(ttlMs / 1000)} s`, "créé");
    sendJson(res, 200, { ok: true, token, expiresAt: new Date(expiresAt).toISOString(), expiresInSec: Math.round(ttlMs / 1000) });
  });
}

/* ------------------- Requetes des agents (mTLS) ------------------- */

function handleCheckin(req, res, agent) {
  readJsonBody(req, 16 * 1024, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    if (cleanText(body.id, "", 64) !== agent.id) {
      return sendJson(res, 403, { ok: false, error: "Identité du poste non conforme au certificat." });
    }
    const ip = cleanIp(req.socket.remoteAddress);
    const now = Date.now();
    const prev = agentState.get(agent.id);
    const st = prev || { onlineSince: new Date(now).toISOString(), country: "", countryCode: "" };
    st.lastSeen = now;
    st.lastSeenIso = new Date(now).toISOString();
    st.ip = ip;
    if (!prev || !agentOnline(agent.id) || !prev.onlineSince) st.onlineSince = new Date(now).toISOString();

    const version = cleanText(body.version, "", 24).replace(/[^A-Za-z0-9._-]/g, "");
    if (version && version !== agent.version) agent.version = version;
    const name = cleanText(body.name, "", 60);
    if (name && name !== agent.name) agent.name = name;
    const hostname = cleanHostname(body.hostname);
    if (hostname && hostname !== agent.hostname) agent.hostname = hostname;
    const server = typeof body.server === "string" ? body.server.trim().slice(0, 300) : "";
    if (server && server !== agent.server) agent.server = server;
    const mutex = typeof body.mutex === "string" ? body.mutex.trim().slice(0, 64) : "";
    if (mutex && mutex !== agent.mutex) agent.mutex = mutex;
    if (version || name || hostname || server || mutex) saveAgents();

    const user = cleanText(body.user, "", 40);
    if (user) st.user = user;
    st.caption = cleanText(body.caption, "", 120);
    const idleRaw = Number.parseInt(body.idle, 10);
    st.idleSeconds = Number.isFinite(idleRaw) && idleRaw >= 0 ? Math.min(idleRaw, 30 * 24 * 3600) : -1;
    const pingRaw = Number.parseInt(body.ping, 10);
    if (Number.isFinite(pingRaw) && pingRaw >= 0 && pingRaw <= 60000) st.pingMs = pingRaw;
    const cpuRaw = Number.parseInt(body.cpu, 10);
    st.cpuPercent = Number.isFinite(cpuRaw) && cpuRaw >= 0 && cpuRaw <= 100 ? cpuRaw : null;
    const memRaw = Number.parseInt(body.mem, 10);
    const memTotalRaw = Number.parseInt(body.memtot, 10);
    if (Number.isFinite(memRaw) && memRaw >= 0 && Number.isFinite(memTotalRaw) && memTotalRaw > 0 && memRaw <= memTotalRaw + 1024) {
      st.memUsedMb = memRaw;
      st.memTotalMb = memTotalRaw;
    }
    agentState.set(agent.id, st);
    if (!prev) {
      lookupGeo(ip, (geo) => {
        const cur = agentState.get(agent.id);
        if (!cur) return;
        cur.country = geo.country;
        cur.countryCode = geo.countryCode;
        broadcastClients();
      });
    }

    const queue = pendingOrders.get(agent.id) || [];
    const command = queue.length ? queue.shift() : null;
    if (queue.length === 0) pendingOrders.delete(agent.id);

    broadcastClients();
    sendJson(res, 200, {
      ok: true,
      command: command || null,
      consentMode: settings.consentMode,
      minVersion: settings.minVersion,
      serverTime: new Date().toISOString(),
    });
  });
}

function handleResult(req, res, agent) {
  readJsonBody(req, RESULT_BODY_LIMIT, (err, body) => {
    if (err) {
      const status = err.message === "too large" ? 413 : 400;
      return sendJson(res, status, { ok: false, error: "Résultat invalide ou trop volumineux." });
    }
    if (cleanText(body.id, "", 64) !== agent.id) {
      return sendJson(res, 403, { ok: false, error: "Identité du poste non conforme au certificat." });
    }
    const cmdId = cleanText(body.cmdId, "", 40);
    let kind = cleanText(body.kind, "shell", 20).replace(/[^a-z]/g, "");
    if (!Object.prototype.hasOwnProperty.call(REPORT_LIMITS, kind)) kind = "shell";
    const limit = REPORT_LIMITS[kind] || REPORT_DEFAULT_LIMIT;
    const rawName = cleanText(body.name, "", 80);
    const name = rawName.replace(/[\\/:*?"<>|]/g, "_");
    let data;
    if (body.encoding === "base64") {
      if (typeof body.output !== "string") return sendJson(res, 400, { ok: false, error: "Sortie manquante." });
      data = Buffer.from(body.output, "base64");
    } else {
      data = Buffer.from(typeof body.output === "string" ? body.output : "", "utf8");
    }
    if (data.length > limit) {
      return sendJson(res, 413, { ok: false, error: "Résultat trop volumineux." });
    }
    const now = Date.now();
    const st = agentState.get(agent.id);
    if (st) {
      st.lastSeen = now;
      st.lastSeenIso = new Date(now).toISOString();
    }
    const updatedAt = new Date(now).toISOString();
    reports.set(`${agent.id}:${kind}`, { data, name, updatedAt, cmdId });
    const meta = cmdMeta.get(cmdId) || null;
    const actor = meta ? meta.actor : "agent";
    const action = meta ? meta.action : `result.${kind}`;
    addAudit({
      actor,
      role: meta ? meta.role : "",
      ip: cleanIp(req.socket.remoteAddress),
      action,
      id: agent.id,
      detail: `${kind}${name ? " " + name : ""} (${data.length} octets)`,
      result: cleanText(body.ok === false ? "échec" : "reçu", "reçu", 60),
    });
    if (body.ok === false && typeof body.error === "string") {
      addAudit({
        actor,
        role: meta ? meta.role : "",
        ip: cleanIp(req.socket.remoteAddress),
        action,
        id: agent.id,
        detail: cleanText(body.error, "", 200),
        result: "échec",
      });
    }
    if (kind === "notice") {
      /* le detail est deja dans l'audit ci-dessus */
    }
    broadcastReport(agent.id, kind, name, data.length, updatedAt);
    broadcastClients();
    sendJson(res, 200, { ok: true });
  });
}

/* ------------------- Creation d'un client ------------------- */

function findCompiler() {
  const candidates = [];
  if (process.env.DISVIEWER_CC) candidates.push(process.env.DISVIEWER_CC);
  candidates.push(
    path.join(COMPILER_DIR, "bin", "gcc.exe"),
    path.join(COMPILER_DIR, "gcc.exe"),
    path.join(COMPILER_DIR, "w64devkit", "bin", "gcc.exe")
  );
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  return null;
}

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

function validateMutex(raw) {
  const mutex = typeof raw === "string" ? raw.trim() : "";
  if (!/^[A-Za-z0-9_-]{3,64}$/.test(mutex)) {
    return { error: "Mutex invalide (3 à 64 caractères : lettres, chiffres, - ou _)." };
  }
  return { mutex };
}

function generateMutex() {
  return crypto.randomBytes(16).toString("hex");
}

// Fichier d'en-tete passe au compilateur.
function writeBuildConfig(file, serverUrl, mutex, version, minVersion) {
  fs.writeFileSync(
    file,
    `#define DEFAULT_SERVER "${serverUrl}"\n` +
      `#define DEFAULT_MUTEX "${mutex}"\n` +
      `#define APP_VERSION "${version}"\n` +
      `#define MIN_VERSION "${minVersion}"\n` +
      `#define UPDATE_N "${UPDATE_N}"\n` +
      `#define UPDATE_E "${UPDATE_E}"\n` +
      `#define TLS_PIN "${tlsFingerprint}"\n`,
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
    "-lwtsapi32",
    "-luserenv",
    "-lshell32",
    "-ladvapi32",
    "-lgdi32",
    "-luser32",
    "-liphlpapi",
    "-lbcrypt",
    "-lcrypt32",
  ];
}

// POST /api/build { host, port, mutex } -> executable Windows de l'agent.
function handleBuild(req, res, session) {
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
      return sendJson(res, 500, { ok: false, error: `Source introuvable : client/${path.basename(missing)}.` });
    }
    if (buildRunning) {
      return sendJson(res, 429, { ok: false, error: "Une compilation est déjà en cours. Réessaie dans un instant." });
    }
    buildRunning = true;

    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "disviewer-build-"));
    const cfgPath = path.join(dir, "build_config.h");
    const outPath = path.join(dir, "disviewer-agent.exe");
    writeBuildConfig(cfgPath, target.url, mutexCheck.mutex, settings.agentVersion, settings.minVersion);
    execFile(gcc, compileArgs(cfgPath, outPath), { timeout: BUILD_TIMEOUT_MS, windowsHide: true }, (error, stdout, stderr) => {
      try {
        if (error || !fs.existsSync(outPath)) {
          const detail = String(stderr || stdout || (error && error.message) || "").trim().slice(0, 800);
          auditFromRequest(req, session, "build", target.url, "échec compilation");
          console.log(`Compilation échouée pour ${target.url}`);
          sendJson(res, 500, { ok: false, error: "La compilation a échoué." + (detail ? `\n${detail}` : "") });
        } else {
          const data = fs.readFileSync(outPath);
          auditFromRequest(req, session, "build", `agent ${settings.agentVersion} pour ${target.url}`, "ok");
          console.log(`Agent compilé pour ${target.url} (${data.length} octets)`);
          res.writeHead(200, {
            "Content-Type": "application/octet-stream",
            "Content-Disposition": 'attachment; filename="disviewer-agent.exe"',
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

/* ------------------- Ordres de la console ------------------- */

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
    if (!Number.isInteger(pid) || pid <= 0 || pid > 0xffffffff) return { error: "Processus invalide." };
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
    return { value: { action: "startupdel", scope, name, path: filePath }, label: "startupdel", detail: name };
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

// POST /api/command { ids: [...], action, ... } (ou { id, ... })
function handleCommand(req, res, session) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    let ids = [];
    if (Array.isArray(body.ids)) {
      ids = body.ids.filter((v) => typeof v === "string").map((v) => v.trim());
    } else if (typeof body.id === "string") {
      ids = [body.id.trim()];
    }
    ids = [...new Set(ids.filter(Boolean))].slice(0, 100);
    if (ids.length === 0) return sendJson(res, 400, { ok: false, error: "Aucun poste sélectionné." });
    const order = buildOrder(body.action, body);
    if (order.error) return sendJson(res, 400, { ok: false, error: order.error });

    const ip = cleanIp(req.socket.remoteAddress);
    const sent = [];
    const offline = [];
    for (const id of ids) {
      const rec = agents[id];
      if (!rec || rec.revoked || !agentOnline(id)) {
        offline.push(id);
        continue;
      }
      const cmdId = crypto.randomBytes(8).toString("hex");
      queueOrder(id, { ...order.value, cmdId });
      if (cmdMeta.size > 5000) {
        const first = cmdMeta.keys().next().value;
        if (first) cmdMeta.delete(first);
      }
      cmdMeta.set(cmdId, { actor: session.username, role: session.role, action: order.label, id, at: Date.now() });
      addAudit({
        actor: session.username,
        role: session.role,
        ip,
        action: order.label,
        id,
        detail: `[${cmdId}] ${order.detail}`,
        result: "envoyé",
      });
      sent.push(id);
    }
    console.log(`Ordre ${order.label} mis en attente par ${session.username} pour ${sent.length} client(s)`);
    sendJson(res, 200, { ok: true, sent, offline });
  });
}

/* ---- Rapports consultes par la console ---- */

function handleReportGet(req, res, id, kindRaw) {
  const kind = cleanText(kindRaw, "", 20).replace(/[^a-z]/g, "");
  const report = reports.get(`${id}:${kind}`);
  if (!report) {
    res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store" });
    res.end("Aucun rapport.");
    return;
  }
  if (kind === "screen") {
    res.writeHead(200, { "Content-Type": "image/bmp", "Content-Length": report.data.length, "Cache-Control": "no-store" });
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

/* ---- Fichiers : envoi vers un poste ---- */

function handleFilePut(req, res, session, params) {
  const id = cleanText(params.get("id"), "", 64);
  const dir = cleanText(params.get("dir"), "", 400);
  const filename = cleanText(params.get("name"), "", 120).replace(/[\\/:*?"<>|]/g, "_");
  const rec = agents[id];
  if (!rec || rec.revoked || !agentOnline(id)) {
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
    pendingUploads.set(token, { data, filename, id, expiresAt: Date.now() + UPLOAD_TTL_MS });
    const cmdId = crypto.randomBytes(8).toString("hex");
    queueOrder(id, { action: "fileput", path: dest, name: token, cmdId });
    cmdMeta.set(cmdId, { actor: session.username, role: session.role, action: "fileput", id, at: Date.now() });
    addAudit({
      actor: session.username,
      role: session.role,
      ip: cleanIp(req.socket.remoteAddress),
      action: "fileput",
      id,
      detail: `[${cmdId}] ${dest}`,
      result: "envoyé",
    });
    console.log(`Fichier ${filename} (${data.length} octets) proposé pour ${id}`);
    sendJson(res, 200, { ok: true, path: dest, size: data.length });
  });
}

// GET /api/client/download?token=... (agent mTLS)
function handleDownload(req, res, agent, params) {
  const token = cleanText(params.get("token"), "", 64).replace(/[^a-f0-9]/g, "");
  const up = pendingUploads.get(token);
  if (!up || up.expiresAt < Date.now() || up.id !== agent.id) {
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

/* ---- Notes internes ---- */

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

/* ---- Mise a jour signee (paquet DVUP1) ---- */

// Format : [signature RSA 256][ "DVUP1" ][u16 LE len version][version][u16 LE len minVersion][minVersion][exe]
function buildUpdatePackage(exe, version, minVersion) {
  const v = Buffer.from(version, "utf8");
  const mv = Buffer.from(minVersion, "utf8");
  const head = Buffer.alloc(5 + 2 + v.length + 2 + mv.length);
  head.write("DVUP1", 0, "ascii");
  head.writeUInt16LE(v.length, 5);
  v.copy(head, 7);
  head.writeUInt16LE(mv.length, 7 + v.length);
  mv.copy(head, 9 + v.length);
  const payload = Buffer.concat([head, exe]);
  const signature = crypto.sign("sha256", payload, {
    key: updateKey,
    padding: crypto.constants.RSA_PKCS1_PADDING,
  });
  return Buffer.concat([signature, payload]);
}

// GET /api/client/update (agent mTLS)
function handleClientUpdate(req, res, agent) {
  if (!agent.server || !agent.mutex) {
    return sendJson(res, 400, { ok: false, error: "Agent non configuré : renvoyer server et mutex au check-in." });
  }
  const version = settings.agentVersion;
  const minVersion = settings.minVersion;
  if (compareSemver(version, minVersion) < 0) {
    return sendJson(res, 409, { ok: false, error: "Version proposée inférieure à la version minimale imposée." });
  }
  const target = parseServerUrl(agent.server);
  if (target.error) return sendJson(res, 400, { ok: false, error: target.error });
  const gcc = findCompiler();
  if (!gcc) {
    return sendJson(res, 500, { ok: false, error: "Compilateur introuvable. Décompresse w64devkit dans le dossier compiler/." });
  }
  const missing = CLIENT_SOURCES.find((file) => !fs.existsSync(file));
  if (missing) return sendJson(res, 500, { ok: false, error: `Source introuvable : client/${path.basename(missing)}.` });
  if (buildRunning) return sendJson(res, 429, { ok: false, error: "Compilation déjà en cours. Réessaie dans un instant." });
  buildRunning = true;

  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "disviewer-update-"));
  const cfgPath = path.join(dir, "build_config.h");
  const outPath = path.join(dir, "disviewer-agent.exe");
  writeBuildConfig(cfgPath, target.url, agent.mutex, version, minVersion);
  execFile(gcc, compileArgs(cfgPath, outPath), { timeout: BUILD_TIMEOUT_MS, windowsHide: true }, (error, stdout, stderr) => {
    try {
      if (error || !fs.existsSync(outPath)) {
        const detail = String(stderr || stdout || (error && error.message) || "").trim().slice(0, 800);
        addAudit({ actor: "agent", role: "", ip: cleanIp(req.socket.remoteAddress), action: "update", id: agent.id, detail: "échec compilation", result: "échec" });
        sendJson(res, 500, { ok: false, error: "La compilation de la mise à jour a échoué." + (detail ? `\n${detail}` : "") });
        return;
      }
      const exe = fs.readFileSync(outPath);
      const pkg = buildUpdatePackage(exe, version, minVersion);
      addAudit({ actor: "agent", role: "", ip: cleanIp(req.socket.remoteAddress), action: "update", id: agent.id, detail: `version ${version} (min ${minVersion}), paquet signé`, result: "prêt" });
      console.log(`Mise à jour signée pour ${agent.id} : version ${version}`);
      res.writeHead(200, { "Content-Type": "application/octet-stream", "Content-Length": pkg.length, "Cache-Control": "no-store" });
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

function parseServerUrl(raw) {
  const s = typeof raw === "string" ? raw.trim() : "";
  const m = /^https?:\/\/([A-Za-z0-9][A-Za-z0-9.-]*):(\d{1,5})$/.exec(s);
  if (!m) return { error: "Adresse du serveur invalide." };
  return validateTarget(m[1], Number(m[2]));
}

/* ------------------- Authentification console ------------------- */

function loginLocked(ip) {
  const rec = loginFails.get(ip);
  if (!rec) return false;
  if (rec.until && rec.until > Date.now()) return true;
  if (rec.until && rec.until <= Date.now()) loginFails.delete(ip);
  return false;
}

function loginFailed(ip) {
  const rec = loginFails.get(ip) || { count: 0, until: 0 };
  rec.count++;
  if (rec.count >= LOGIN_MAX_FAILS) {
    rec.until = Date.now() + LOGIN_LOCK_MS;
    rec.count = 0;
  }
  loginFails.set(ip, rec);
}

function handleLogin(req, res) {
  const ip = cleanIp(req.socket.remoteAddress);
  if (loginLocked(ip)) {
    return sendJson(res, 429, { ok: false, error: "Trop de tentatives. Réessaie dans une minute." });
  }
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const password = typeof body.password === "string" ? body.password.slice(0, 256) : "";
    const totp = typeof body.totp === "string" ? body.totp.slice(0, 20) : "";
    const requested = typeof body.username === "string" ? body.username.trim().slice(0, 40) : "";
    let username = "";
    let rec = null;
    if (requested) {
      if (Object.prototype.hasOwnProperty.call(users, requested) && passwordMatches(users[requested], password)) {
        username = requested;
        rec = users[requested];
      }
    } else {
      for (const [name, u] of Object.entries(users)) {
        if (passwordMatches(u, password)) {
          username = name;
          rec = u;
          break;
        }
      }
    }
    let ok = false;
    if (rec && password) {
      const secret = decryptTotp(rec.totp, password);
      if (secret && verifyTotp(secret, totp)) ok = true;
    }
    if (!ok) {
      loginFailed(ip);
      addAudit({ actor: username || requested || "inconnu", role: "", ip, action: "login", id: "", detail: "mot de passe ou code TOTP invalide", result: "échec" });
      return sendJson(res, 401, { ok: false, error: "Mot de passe ou code TOTP invalide." });
    }
    loginFails.delete(ip);
    const token = createSession(username, rec.role);
    setSessionCookie(res, token);
    addAudit({ actor: username, role: rec.role, ip, action: "login", id: "", detail: "connexion console", result: "ok" });
    sendJson(res, 200, { ok: true, authenticated: true, username, role: rec.role });
  });
}

function handleLogout(req, res, session) {
  if (session) {
    sessions.delete(session.key);
    auditFromRequest(req, session, "logout", "déconnexion console", "ok");
  }
  clearSessionCookie(res);
  sendJson(res, 200, { ok: true });
}

function handleSessionGet(req, res) {
  const s = currentSession(req);
  if (!s) return sendJson(res, 200, { authenticated: false, role: null, username: null });
  sendJson(res, 200, { authenticated: true, role: s.role, username: s.username });
}

/* ------------------- Utilisateurs (admin) ------------------- */

function handleUsersList(req, res) {
  sendJson(res, 200, {
    ok: true,
    users: Object.entries(users).map(([username, u]) => ({ username, role: u.role, createdAt: u.createdAt || "" })),
  });
}

function handleUsersSave(req, res, session) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const username = typeof body.username === "string" ? body.username.trim() : "";
    if (!/^[A-Za-z0-9._-]{3,32}$/.test(username)) {
      return sendJson(res, 400, { ok: false, error: "Identifiant invalide (3 à 32 caractères : lettres, chiffres, . _ -)." });
    }
    const role = typeof body.role === "string" ? body.role : "";
    if (!ROLES.has(role)) return sendJson(res, 400, { ok: false, error: "Rôle invalide (admin, operator ou reader)." });
    const exists = Object.prototype.hasOwnProperty.call(users, username);
    const password = typeof body.password === "string" ? body.password : "";
    if (!exists && password.length < PASSWORD_MIN) {
      return sendJson(res, 400, { ok: false, error: `Mot de passe : au moins ${PASSWORD_MIN} caractères.` });
    }
    if (exists && password && password.length < PASSWORD_MIN) {
      return sendJson(res, 400, { ok: false, error: `Mot de passe : au moins ${PASSWORD_MIN} caractères.` });
    }
    if (exists && users[username].role === "admin" && role !== "admin") {
      const admins = Object.values(users).filter((u) => u.role === "admin").length;
      if (admins <= 1) return sendJson(res, 400, { ok: false, error: "Impossible de retirer le dernier administrateur." });
    }
    let secret = null;
    let totpCreated = false;
    if (!exists) {
      if (typeof body.totpSecret === "string" && body.totpSecret.trim()) {
        secret = body.totpSecret.toUpperCase().replace(/[^A-Z2-7]/g, "");
        if (secret.length < 16) return sendJson(res, 400, { ok: false, error: "Secret TOTP trop court (base32, 16 caractères minimum)." });
      } else {
        secret = base32Encode(crypto.randomBytes(20));
        totpCreated = true;
      }
      setUser(username, password, role, secret);
    } else {
      if (password) {
        const oldSecret = decryptTotp(users[username].totp, password);
        // L'ancien secret est chiffre avec l'ancien mot de passe : on le rechiffre
        // seulement si body.oldPassword est fourni ou si le mot de passe n'a pas change.
        if (typeof body.oldPassword === "string" && body.oldPassword) {
          const prevSecret = decryptTotp(users[username].totp, body.oldPassword);
          if (!prevSecret) return sendJson(res, 400, { ok: false, error: "Ancien mot de passe incorrect." });
          setUser(username, password, role, prevSecret);
        } else if (oldSecret) {
          setUser(username, password, role, oldSecret);
        } else {
          secret = base32Encode(crypto.randomBytes(20));
          totpCreated = true;
          setUser(username, password, role, secret);
        }
      } else {
        users[username].role = role;
        users[username].updatedAt = new Date().toISOString();
      }
    }
    if (!saveUsers()) return sendJson(res, 500, { ok: false, error: "Enregistrement impossible." });
    auditFromRequest(req, session, "users", `${exists ? "modification" : "création"} ${username} (${role})`, "ok");
    const payload = { ok: true, username, role };
    if (secret && totpCreated) {
      payload.totpSecret = secret;
      payload.otpauthUrl = otpauthUrl(username, secret);
    }
    sendJson(res, 200, payload);
  });
}

function handleUsersDelete(req, res, session) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const username = typeof body.username === "string" ? body.username.trim() : "";
    if (!Object.prototype.hasOwnProperty.call(users, username)) {
      return sendJson(res, 404, { ok: false, error: "Utilisateur introuvable." });
    }
    if (username === session.username) {
      return sendJson(res, 400, { ok: false, error: "Impossible de supprimer son propre compte." });
    }
    const admins = Object.values(users).filter((u) => u.role === "admin").length;
    if (users[username].role === "admin" && admins <= 1) {
      return sendJson(res, 400, { ok: false, error: "Impossible de supprimer le dernier administrateur." });
    }
    delete users[username];
    for (const [key, s] of sessions) {
      if (s.username === username) sessions.delete(key);
    }
    if (!saveUsers()) return sendJson(res, 500, { ok: false, error: "Enregistrement impossible." });
    auditFromRequest(req, session, "users", `suppression ${username}`, "ok");
    sendJson(res, 200, { ok: true });
  });
}

/* ------------------- Reglages serveur (admin) ------------------- */

function handleSettings(req, res, session) {
  if (req.method === "GET") {
    return sendJson(res, 200, { ok: true, settings: { ...settings } });
  }
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const next = { ...settings };
    if (body.consentMode !== undefined) {
      if (!["visible", "silent"].includes(body.consentMode)) {
        return sendJson(res, 400, { ok: false, error: "Politique de consentement invalide (visible ou silent)." });
      }
      if (body.consentMode === "silent" && body.confirmSilent !== true) {
        return sendJson(res, 400, {
          ok: false,
          error: "Le mode silencieux exige une confirmation explicite (confirmSilent: true).",
        });
      }
      next.consentMode = body.consentMode;
    }
    for (const key of ["minVersion", "agentVersion"]) {
      if (body[key] !== undefined) {
        if (!semverParts(body[key])) return sendJson(res, 400, { ok: false, error: `${key} invalide (format x.y.z).` });
        next[key] = String(body[key]).trim();
      }
    }
    if (compareSemver(next.agentVersion, next.minVersion) < 0) {
      return sendJson(res, 400, { ok: false, error: "La version proposée est inférieure à la version minimale." });
    }
    const changed = JSON.stringify(next) !== JSON.stringify(settings);
    settings = next;
    if (!saveSettings()) return sendJson(res, 500, { ok: false, error: "Enregistrement impossible." });
    if (changed) {
      const detail = `consentement=${settings.consentMode}, version=${settings.agentVersion}, min=${settings.minVersion}`;
      auditFromRequest(req, session, "settings", detail, "ok");
      console.log(`Réglages modifiés par ${session.username} : ${detail}`);
    }
    sendJson(res, 200, { ok: true, settings: { ...settings } });
  });
}

function handleRevoke(req, res, session) {
  readJsonBody(req, 4096, (err, body) => {
    if (err) return sendJson(res, 400, { ok: false, error: "Requête invalide." });
    const id = cleanText(body.id, "", 64);
    const rec = agents[id];
    if (!rec) return sendJson(res, 404, { ok: false, error: "Poste introuvable." });
    if (rec.revoked) return sendJson(res, 200, { ok: true, already: true });
    rec.revoked = true;
    rec.revokedAt = new Date().toISOString();
    rec.revokedBy = session.username;
    saveAgents();
    pendingOrders.delete(id);
    agentState.delete(id);
    for (const key of [...reports.keys()]) {
      if (key.startsWith(id + ":")) reports.delete(key);
    }
    addAudit({
      actor: session.username,
      role: session.role,
      ip: cleanIp(req.socket.remoteAddress),
      action: "revoke",
      id,
      detail: `certificat ${rec.serial} révoqué`,
      result: "ok",
    });
    console.log(`Poste révoqué : ${id} (${rec.hostname || rec.name})`);
    broadcastClients();
    sendJson(res, 200, { ok: true });
  });
}

/* ------------------- Routage ------------------- */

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
  if (req.method !== "GET") return methodNotAllowed(res);
  const name = pathname === "/" ? "/index.html" : pathname;
  const filePath = path.normalize(path.join(PUBLIC_DIR, name));
  if (!filePath.startsWith(PUBLIC_DIR + path.sep)) {
    res.writeHead(403, { "Content-Type": "text/plain; charset=utf-8", ...STATIC_SECURITY_HEADERS });
    res.end("Interdit");
    return;
  }
  fs.readFile(filePath, (err, data) => {
    if (err) {
      res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8", ...STATIC_SECURITY_HEADERS });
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

// Adresses autorisees pour la console si CONSOLE_ALLOW est defini (facultatif).
const CONSOLE_ALLOW = new Set(
  String(process.env.CONSOLE_ALLOW || "")
    .split(",")
    .map((s) => s.trim())
    .filter(Boolean)
    .map((s) => cleanIp(s))
);

function browserPostProblem(req, pathname) {
  const ctype = String(req.headers["content-type"] || "").toLowerCase();
  const typeOk =
    ctype.startsWith("application/json") ||
    (pathname === "/api/client/fileput" &&
      (ctype.startsWith("application/octet-stream") || ctype.startsWith("application/json")));
  if (!typeOk) return { status: 415, error: "Content-Type JSON requis." };
  const hostRaw = String(req.headers.host || "").toLowerCase();
  const origin = typeof req.headers.origin === "string" ? req.headers.origin.toLowerCase() : "";
  if (origin && origin !== "https://" + hostRaw) {
    return { status: 403, error: "Origine refusée." };
  }
  return null;
}

const AGENT_ROUTES = new Set(["/api/checkin", "/api/result", "/api/client/download", "/api/client/update"]);
const PUBLIC_ROUTES = new Set(["/api/session", "/api/login", "/api/logout", "/api/enroll"]);

function requiredRole(pathname, method) {
  if (pathname.startsWith("/api/users")) return "admin";
  if (pathname === "/api/revoke" || pathname === "/api/audit/verify") return "admin";
  if (pathname === "/api/settings" && method === "POST") return "admin";
  if (pathname === "/api/command" || pathname === "/api/client/fileput" || pathname === "/api/client/note") {
    return "operator";
  }
  if (pathname === "/api/build" || pathname === "/api/enroll-token") return "operator";
  return "reader";
}

const ROLE_RANK = { reader: 0, operator: 1, admin: 2 };

const server = https.createServer(
  {
    key: tlsKey,
    cert: tlsCert,
    ca: caCertPem,
    requestCert: true,
    rejectUnauthorized: false,
    minVersion: "TLSv1.2",
  },
  (req, res) => {
    let url;
    try {
      if (typeof req.url !== "string" || req.url.startsWith("//")) throw new Error("bad url");
      url = new URL(req.url, "http://localhost");
    } catch {
      res.writeHead(400, { "Content-Type": "text/plain; charset=utf-8" });
      res.end("Requête invalide");
      return;
    }
    const pathname = url.pathname;
    const method = req.method;

    // Accessibilite facultative de la console (la session reste obligatoire).
    if (CONSOLE_ALLOW.size > 0 && pathname.startsWith("/api/") && !AGENT_ROUTES.has(pathname) && pathname !== "/api/enroll") {
      if (!CONSOLE_ALLOW.has(cleanIp(req.socket.remoteAddress))) {
        return sendJson(res, 403, { ok: false, error: "Accès console refusé (CONSOLE_ALLOW)." });
      }
    }

    // ---- Routes publiques de la console ----
    if (pathname === "/api/login") {
      if (method !== "POST") return methodNotAllowed(res);
      const bad = browserPostProblem(req, pathname);
      if (bad) return sendJson(res, bad.status, { ok: false, error: bad.error });
      return handleLogin(req, res);
    }
    if (pathname === "/api/session") {
      if (method !== "GET") return methodNotAllowed(res);
      return handleSessionGet(req, res);
    }
    if (pathname === "/api/logout") {
      if (method !== "POST") return methodNotAllowed(res);
      const bad = browserPostProblem(req, pathname);
      if (bad) return sendJson(res, bad.status, { ok: false, error: bad.error });
      return handleLogout(req, res, currentSession(req));
    }
    if (pathname === "/api/enroll") {
      if (method !== "POST") return methodNotAllowed(res);
      return handleEnroll(req, res);
    }

    // ---- Routes des agents (mTLS) ----
    if (AGENT_ROUTES.has(pathname)) {
      const auth = verifyAgentCert(req);
      if (auth.error) {
        const ip = cleanIp(req.socket.remoteAddress);
        if (auth.status === 403) {
          addAudit({ actor: "agent", role: "", ip, action: "mtls", id: auth.agent ? auth.agent.id : "", detail: "certificat révoqué", result: "refusé" });
        }
        return sendJson(res, auth.status, { ok: false, error: auth.error });
      }
      const agent = auth.agent;
      if (pathname === "/api/checkin") {
        if (method !== "POST") return methodNotAllowed(res);
        return handleCheckin(req, res, agent);
      }
      if (pathname === "/api/result") {
        if (method !== "POST") return methodNotAllowed(res);
        return handleResult(req, res, agent);
      }
      if (pathname === "/api/client/download") {
        if (method !== "GET") return methodNotAllowed(res);
        return handleDownload(req, res, agent, url.searchParams);
      }
      if (pathname === "/api/client/update") {
        if (method !== "GET") return methodNotAllowed(res);
        return handleClientUpdate(req, res, agent);
      }
    }

    // ---- Routes de la console : session obligatoire ----
    if (pathname.startsWith("/api/")) {
      const session = currentSession(req);
      if (!session) return sendJson(res, 401, { ok: false, error: "Authentification requise." });
      if (method === "POST") {
        const bad = browserPostProblem(req, pathname);
        if (bad) return sendJson(res, bad.status, { ok: false, error: bad.error });
      }
      if (pathname === "/api/events") {
        if (method !== "GET") return methodNotAllowed(res);
        return handleDashboardStream(req, res);
      }
      if (pathname === "/api/clients") {
        if (method !== "GET") return methodNotAllowed(res);
        return sendJson(res, 200, { clients: publicClients(), serverTime: new Date().toISOString() });
      }
      if (pathname === "/api/settings") {
        if (method !== "GET" && method !== "POST") return methodNotAllowed(res);
        if (method === "POST" && session.role !== "admin") {
          return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        }
        return handleSettings(req, res, session);
      }
      if (pathname === "/api/users") {
        if (session.role !== "admin") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        if (method === "GET") return handleUsersList(req, res);
        if (method === "POST") return handleUsersSave(req, res, session);
        return methodNotAllowed(res);
      }
      if (pathname === "/api/users/delete") {
        if (session.role !== "admin") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleUsersDelete(req, res, session);
      }
      if (pathname === "/api/revoke") {
        if (session.role !== "admin") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleRevoke(req, res, session);
      }
      if (pathname === "/api/audit/verify") {
        if (session.role !== "admin") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        if (method !== "GET") return methodNotAllowed(res);
        return sendJson(res, 200, verifyAuditChain());
      }
      if (pathname === "/api/enroll-token") {
        if (session.role === "reader") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleEnrollToken(req, res, session);
      }
      if (pathname === "/api/enroll/preprovision") {
        if (session.role !== "admin") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (admin requis)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handlePreprovision(req, res, session);
      }
      if (pathname === "/api/command") {
        if (session.role === "reader") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (lecteur)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleCommand(req, res, session);
      }
      if (pathname === "/api/client/fileput") {
        if (session.role === "reader") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (lecteur)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleFilePut(req, res, session, url.searchParams);
      }
      if (pathname === "/api/client/note") {
        if (method === "GET") return handleNoteGet(req, res, url.searchParams);
        if (method === "POST") {
          if (session.role === "reader") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (lecteur)." });
          return handleNotePost(req, res);
        }
        return methodNotAllowed(res);
      }
      if (pathname === "/api/client/report") {
        if (method !== "GET") return methodNotAllowed(res);
        return handleReportGet(req, res, cleanText(url.searchParams.get("id"), "", 64), url.searchParams.get("kind"));
      }
      if (pathname === "/api/client/audit") {
        if (method !== "GET") return methodNotAllowed(res);
        const id = cleanText(url.searchParams.get("id"), "", 64);
        return sendJson(res, 200, { ok: true, entries: readAuditFor(id) });
      }
      if (pathname === "/api/build") {
        if (session.role === "reader") return sendJson(res, 403, { ok: false, error: "Rôle insuffisant (lecteur)." });
        if (method !== "POST") return methodNotAllowed(res);
        return handleBuild(req, res, session);
      }
      if (pathname === "/api/mutex") {
        if (method !== "GET") return methodNotAllowed(res);
        return sendJson(res, 200, { ok: true, mutex: generateMutex() });
      }
      if (pathname === "/api/security") {
        if (method !== "GET") return methodNotAllowed(res);
        return sendJson(res, 200, { ok: true, tls: true, fingerprint: tlsFingerprint, agentVersion: settings.agentVersion });
      }
      if (["/api/client/stream", "/api/client/status", "/api/client/command", "/api/client/report"].includes(pathname) && method !== "GET") {
        return methodNotAllowed(res);
      }
      // Route API inconnue.
      if (method !== "GET" && method !== "POST") return methodNotAllowed(res);
      return sendJson(res, 404, { ok: false, error: "Route inconnue." });
    }

    // ---- Fichiers statiques (page de connexion comprise) ----
    if (method !== "GET") return methodNotAllowed(res);
    serveStatic(req, res, pathname);
  }
);

// Purge des fichiers en attente d'envoi (toutes les minutes).
setInterval(() => {
  const now = Date.now();
  for (const [token, up] of pendingUploads) {
    if (up.expiresAt < now) pendingUploads.delete(token);
  }
  for (const [token, t] of enrollTokens) {
    if (t.expiresAt < now || t.used) enrollTokens.delete(token);
  }
  for (const [key, s] of sessions) {
    if (s.expiresAt < now) sessions.delete(key);
  }
}, 60 * 1000).unref();

bootstrapUsers();

server.listen(PORT, "0.0.0.0", () => {
  console.log(`DisViewer démarré sur https://0.0.0.0:${PORT}`);
  console.log(`Empreinte TLS (SHA-256) : ${tlsFingerprint}`);
  console.log(`Console : mot de passe + TOTP obligatoires. Politique de consentement : ${settings.consentMode}.`);
  console.log(`Version agent proposée : ${settings.agentVersion} (minimum imposé : ${settings.minVersion}).`);
  if (CONSOLE_ALLOW.size > 0) console.log(`CONSOLE_ALLOW actif : ${[...CONSOLE_ALLOW].join(", ")}`);
  const chain = verifyAuditChain();
  console.log(`Audit : ${chain.entries} entrée(s), chaîne ${chain.valid ? "valide" : "INVALIDE (" + chain.error + ")"}`);
});
