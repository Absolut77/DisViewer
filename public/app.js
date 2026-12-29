const STATUS_LABELS = {
  standby: "En attente",
  offline: "Hors ligne",
};
const STATUS_CLASS = {
  standby: "standby",
  offline: "offline",
};
const TAB_TITLES = {
  clients: {
    title: "Clients",
    sub: "Tous les postes enregistrés sur le serveur",
  },
  builder: {
    title: "Builder",
    sub: "Générer un nouvel exécutable client",
  },
  settings: {
    title: "Paramètres",
    sub: "Mot de passe de connexion des clients",
  },
};

const liveEl = document.getElementById("live");
const liveText = document.getElementById("live-text");
const pageTitle = document.getElementById("page-title");
const pageSub = document.getElementById("page-sub");
const navButtons = document.querySelectorAll("#nav button");
const tabs = document.querySelectorAll(".tab");
const clientsCount = document.getElementById("clients-count");

let appStarted = false;
let currentRole = null;
let currentUser = null;

/* --- Clients --- */
const summaryEl = document.getElementById("summary");
const tableEl = document.getElementById("clients-table");
const tbody = document.getElementById("clients-body");
const emptyEl = document.getElementById("empty");
const cmdEl = document.getElementById("cmd-example");
const checkAll = document.getElementById("check-all");
const selectBar = document.getElementById("select-bar");
const selectCount = document.getElementById("select-count");
const selectMessage = document.getElementById("select-message");
const selectClear = document.getElementById("select-clear");

cmdEl.textContent = `disviewer-client -server ${location.origin}`;

let clients = [];
let updatedAt = Date.now();
const selectedIds = new Set();

/* ------------------------------------------------------------------ */
/* Onglets                                                             */
/* ------------------------------------------------------------------ */

function showTab(name) {
  if (!TAB_TITLES[name]) name = "clients";
  for (const button of navButtons) {
    button.classList.toggle("active", button.dataset.tab === name);
  }
  for (const section of tabs) {
    section.classList.toggle("active", section.id === "tab-" + name);
  }
  pageTitle.textContent = TAB_TITLES[name].title;
  pageSub.textContent = TAB_TITLES[name].sub;
  document.body.classList.toggle("clients-tab", name === "clients");
  if (location.hash !== "#" + name) {
    history.replaceState(null, "", "#" + name);
  }
  if (name === "settings") loadSettings();
}

for (const button of navButtons) {
  button.addEventListener("click", () => showTab(button.dataset.tab));
}

/* ------------------------------------------------------------------ */
/* Affichage                                                           */
/* ------------------------------------------------------------------ */

function setLive(ok, text) {
  liveEl.classList.toggle("on", ok);
  liveText.textContent = text;
}

function formatDuration(seconds) {
  seconds = Math.floor(seconds);
  if (seconds < 60) return `${seconds} s`;
  const minutes = Math.floor(seconds / 60);
  if (minutes < 60) return `${minutes} min`;
  const hours = Math.floor(minutes / 60);
  if (hours < 24) return `${hours} h`;
  return `${Math.floor(hours / 24)} j`;
}

function formatConnection(client, now) {
  const connected = client.status !== "offline";
  const iso = connected ? client.connectedAt : client.lastSeen;
  const time = Date.parse(iso);
  if (!time) return "—";
  const seconds = Math.max(0, Math.floor((now - time) / 1000));
  if (connected) return `connecté depuis ${formatDuration(seconds)}`;
  return `déconnecté il y a ${formatDuration(seconds)}`;
}

function el(tag, text, className) {
  const node = document.createElement(tag);
  node.textContent = text;
  if (className) node.className = className;
  return node;
}

function fillGeo(td, client) {
  let label = client.country;
  if (!label) label = client.status === "offline" ? "—" : "Recherche…";
  const key = `${client.countryCode || ""}|${label}`;
  if (td.dataset.geoKey === key) return;
  td.dataset.geoKey = key;

  const wrap = el("span", "", "geo");
  if (client.countryCode) {
    const img = document.createElement("img");
    img.className = "flag";
    img.alt = "";
    img.loading = "lazy";
    img.referrerPolicy = "no-referrer";
    img.src = `https://flagcdn.com/24x18/${encodeURIComponent(client.countryCode.toLowerCase())}.png`;
    img.addEventListener("error", () => img.remove());
    wrap.append(img);
  }
  wrap.append(el("span", label));
  td.replaceChildren(wrap);
}

function agentLabel(client) {
  return client.version ? `agent v${client.version}` : "agent inconnu";
}

function idleText(client, now) {
  if (client.status === "offline") return "—";
  if (typeof client.idleSeconds !== "number" || client.idleSeconds < 0) return "—";
  const idle = client.idleSeconds + (now - updatedAt) / 1000;
  if (idle < 3) return "Actif";
  return `inactif depuis ${formatDuration(idle)}`;
}

function setText(node, text) {
  if (node.textContent !== text) node.textContent = text;
}

function buildRow(client) {
  const tr = document.createElement("tr");
  tr.dataset.id = client.id;

  const tdCheck = document.createElement("td");
  tdCheck.className = "check";
  const check = document.createElement("input");
  check.type = "checkbox";
  check.className = "row-check";
  check.setAttribute("aria-label", "Sélectionner ce client");
  tdCheck.append(check);

  const tdClient = document.createElement("td");
  tdClient.className = "client-cell";
  const name = el("strong", "");
  const idSpan = el("span", "", "id");
  tdClient.append(name, idSpan);

  const tdStatus = document.createElement("td");
  const status = el("span", "", "badge");
  tdStatus.append(status);

  const tdUser = document.createElement("td");
  tdUser.className = "user";

  const tdOs = document.createElement("td");
  const osName = el("span", "");
  const osArch = el("span", "", "sub");
  tdOs.append(osName, osArch);

  const tdGeo = document.createElement("td");
  const tdIp = document.createElement("td");
  const tdPing = document.createElement("td");
  const tdIdle = document.createElement("td");
  const tdCaption = document.createElement("td");
  tdCaption.className = "caption";
  const tdSince = document.createElement("td");

  tr.append(
    tdCheck,
    tdClient,
    tdStatus,
    tdUser,
    tdOs,
    tdGeo,
    tdIp,
    tdPing,
    tdIdle,
    tdCaption,
    tdSince
  );
  // Références gardées : la ligne est mise à jour sur place, sans être recréée
  // (sinon un double-clic ou une case cochée se perdrait entre deux mises à jour).
  tr._refs = {
    name,
    idSpan,
    status,
    user: tdUser,
    osName,
    osArch,
    geo: tdGeo,
    ip: tdIp,
    ping: tdPing,
    idle: tdIdle,
    caption: tdCaption,
    since: tdSince,
    check,
  };
  updateRow(tr, client, Date.now());
  return tr;
}

function updateRow(tr, client, now) {
  const r = tr._refs;
  const online = client.status !== "offline";

  setText(r.name, client.name || "Client sans nom");
  setText(r.idSpan, `#${client.id}`);
  const revoked = !!client.revoked;
  setText(r.status, revoked ? "Révoqué" : STATUS_LABELS[client.status] || client.status);
  r.status.className = `badge ${revoked ? "offline" : STATUS_CLASS[client.status] || ""}`;

  const user = client.user || "—";
  setText(r.user, user);
  if (r.user.title !== user) r.user.title = user;

  const osName = client.os && client.os !== "inconnu" ? client.os : "—";
  setText(r.osName, osName);
  const subParts = [];
  if (client.arch) subParts.push(client.arch);
  subParts.push(agentLabel(client));
  setText(r.osArch, subParts.join(" · "));
  r.osArch.hidden = false;

  fillGeo(r.geo, client);
  setText(r.ip, client.ip || "—");
  setText(r.ping, online && typeof client.pingMs === "number" ? `${client.pingMs} ms` : "—");
  setText(r.idle, idleText(client, now));

  const caption = online ? client.caption || "Inconnu" : "—";
  setText(r.caption, caption);
  if (r.caption.title !== caption) r.caption.title = caption;
  setText(r.since, formatConnection(client, now));

  r.check.checked = selectedIds.has(client.id);
  r.check.disabled = !online;
  tr.classList.toggle("selected", r.check.checked);
}

function updateSelectBar() {
  const onlineClients = clients.filter((c) => c.status !== "offline");
  const selectedOnline = onlineClients.filter((c) => selectedIds.has(c.id)).length;
  const count = selectedIds.size;

  selectCount.textContent =
    count === 0
      ? "Aucun client sélectionné"
      : `${count} client${count > 1 ? "s" : ""} sélectionné${count > 1 ? "s" : ""}`;
  selectMessage.disabled = count === 0;
  selectClear.hidden = count === 0;
  checkAll.disabled = onlineClients.length === 0;
  checkAll.checked = onlineClients.length > 0 && selectedOnline === onlineClients.length;
  checkAll.indeterminate = selectedOnline > 0 && selectedOnline < onlineClients.length;
}

function render() {
  const now = Date.now();
  const onlineClients = clients.filter((c) => c.status !== "offline");
  const offline = clients.length - onlineClients.length;

  /* Clients */
  clientsCount.textContent = clients.length ? ` (${clients.length})` : "";
  if (clients.length === 0) {
    summaryEl.textContent = "Aucun client connecté";
  } else {
    const parts = [
      `${onlineClients.length} client${onlineClients.length > 1 ? "s" : ""} connecté${onlineClients.length > 1 ? "s" : ""}`,
    ];
    if (offline > 0) parts.push(`${offline} hors ligne`);
    summaryEl.textContent = parts.join(" · ");
  }

  /* Sélection : on garde seulement les clients présents et connectés. */
  for (const id of [...selectedIds]) {
    const client = clients.find((c) => c.id === id);
    if (!client || client.status === "offline") selectedIds.delete(id);
  }

  selectBar.hidden = clients.length === 0;
  tableEl.hidden = clients.length === 0;
  emptyEl.hidden = clients.length > 0;

  const rows = new Map();
  for (const tr of tbody.children) rows.set(tr.dataset.id, tr);
  const wanted = new Set(clients.map((c) => c.id));
  for (const [id, tr] of rows) {
    if (!wanted.has(id)) tr.remove();
  }
  clients.forEach((client, index) => {
    let tr = rows.get(client.id);
    if (!tr) tr = buildRow(client);
    else updateRow(tr, client, now);
    if (tbody.children[index] !== tr) {
      tbody.insertBefore(tr, tbody.children[index] || null);
    }
  });

  updateSelectBar();

  updateOpenWindows();
}

function connect() {
  const source = new EventSource("/api/events");

  source.onopen = () => setLive(true, "En direct");

  source.onmessage = (event) => {
    let msg;
    try {
      msg = JSON.parse(event.data);
    } catch {
      return;
    }
    if (msg.type === "clients" && Array.isArray(msg.clients)) {
      clients = msg.clients;
      updatedAt = Date.now();
      recordMonitorSamples();
      render();
    } else if (msg.type === "report") {
      onReport(msg);
    }
  };

  source.onerror = () => setLive(false, "Reconnexion…");
}

/* Démarre l'interface après authentification. */
function startApp() {
  if (appStarted) return;
  appStarted = true;
  connect();
  setInterval(render, 1000);
  showTab(location.hash.slice(1) || "clients");
  generateMutex();
  loadSecurity();
}

/* ------------------------------------------------------------------ */
/* Builder                                                             */
/* ------------------------------------------------------------------ */

const buildForm = document.getElementById("build-form");
const buildHost = document.getElementById("build-host");
const buildPort = document.getElementById("build-port");
const buildBtn = document.getElementById("build-btn");
const buildFeedback = document.getElementById("build-feedback");
const buildMutex = document.getElementById("build-mutex");
const mutexBtn = document.getElementById("mutex-btn");

async function generateMutex() {
  mutexBtn.disabled = true;
  try {
    const res = await fetch("/api/mutex", { cache: "no-store" });
    if (!res.ok) throw new Error("http");
    const data = await res.json();
    if (!data || typeof data.mutex !== "string") throw new Error("bad");
    buildMutex.value = data.mutex;
  } catch {
    buildFeedback.textContent = "Impossible de générer le mutex : serveur injoignable.";
  } finally {
    mutexBtn.disabled = false;
  }
}

mutexBtn.addEventListener("click", generateMutex);

buildForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  const host = buildHost.value.trim();
  const port = Number(buildPort.value);
  const mutex = buildMutex.value.trim();

  if (!host) {
    buildFeedback.textContent = "Indique l’adresse du serveur.";
    return;
  }
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    buildFeedback.textContent = "Port invalide (1 à 65535).";
    return;
  }
  if (!/^[A-Za-z0-9_-]{3,64}$/.test(mutex)) {
    buildFeedback.textContent = "Mutex invalide : clique sur « Générer ».";
    return;
  }

  buildBtn.disabled = true;
  buildFeedback.textContent = "Compilation en cours…";
  try {
    const res = await fetch("/api/build", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ host, port, mutex }),
    });

    if (!res.ok) {
      let message = "La compilation a échoué.";
      try {
        const data = await res.json();
        if (data && data.error) message = data.error;
      } catch {
        /* réponse illisible */
      }
      buildFeedback.textContent = message;
      return;
    }

    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = "disviewer-agent.exe";
    document.body.append(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 10000);
    buildFeedback.textContent = `Agent compilé pour https://${host}:${port} (TLS épinglé, mTLS, enrôlement par jeton). Téléchargement lancé.`;
  } catch {
    buildFeedback.textContent = "Serveur injoignable.";
  } finally {
    buildBtn.disabled = false;
  }
});

const buildSecurity = document.getElementById("build-security");

async function loadSecurity() {
  try {
    const res = await fetch("/api/security", { cache: "no-store" });
    if (!res.ok) return;
    const data = await res.json();
    if (data && data.fingerprint && buildSecurity) {
      buildSecurity.textContent =
        "Sécurité : HTTPS (TLS), certificat serveur épinglé (SHA-256 " +
        data.fingerprint.slice(0, 16) +
        "…), certificat client mTLS délivré à l’enrôlement, version agent " +
        (data.agentVersion || "") + ".";
    }
  } catch {
    /* info indisponible */
  }
}

/* ------------------------------------------------------------------ */
/* Fenêtres client flottantes, barre des tâches, message groupé        */
/* ------------------------------------------------------------------ */

const clientMenu = document.getElementById("client-menu");
const clientMenuOpen = document.getElementById("client-menu-open");
const winLayer = document.getElementById("win-layer");
const winTemplate = document.getElementById("client-window-template");
const taskbar = document.getElementById("taskbar");
const taskbarItems = document.getElementById("taskbar-items");
const taskbarCloseAll = document.getElementById("taskbar-close-all");
const groupModal = document.getElementById("group-modal");
const groupTitle = document.getElementById("group-title");
const groupSub = document.getElementById("group-sub");
const groupX = document.getElementById("group-x");
const groupClose = document.getElementById("group-close");
const groupText = document.getElementById("group-text");
const groupSend = document.getElementById("group-send");
const groupReconnect = document.getElementById("group-reconnect");
const groupFeedback = document.getElementById("group-feedback");

const INFO_LABELS = {
  build: "Version de Windows (build)",
  cpu: "Processeur",
  cores: "Cœurs logiques",
  memtot: "Mémoire vive (Mo)",
  ip: "Adresse IP locale",
  mac: "Adresse MAC",
  uptime: "Démarré depuis",
  screen: "Résolution",
  domain: "Domaine / groupe",
  disk: "Disque",
};
const AUDIT_LABELS = {
  message: "Message",
  "collect.info": "Infos système",
  "collect.procs": "Processus",
  "collect.svc": "Services",
  "collect.startup": "Démarrage",
  "collect.net": "Réseau",
  "collect.files": "Dossier",
  reconnect: "Reconnexion",
  fileget: "Lecture fichier",
  fileput: "Envoi fichier",
  filedel: "Suppression fichier",
  kill: "Arrêt processus",
  svc: "Service",
  startupdel: "Démarrage retiré",
  shell: "Commande",
  screen: "Écran",
  update: "Mise à jour",
  notice: "Réponse du poste",
};

const ROLE_NAMES = [
  "title", "sub", "reconnect", "update", "revoke", "minimize", "maximize", "close", "close2", "footer",
  "msg-text", "msg-send", "msg-feedback", "info-body",
  "meter-cpu", "meter-cpu-val", "meter-mem", "meter-mem-val", "monitor-canvas",
  "fbProcs", "tbProcs", "fbSvc", "tbSvc", "fbStartup", "tbStartup", "fbNet", "tbNet",
  "files-path", "files-open", "files-upload", "files-send", "fbFiles", "files-received", "tbFiles",
  "screen-start", "screen-stop", "fbEcran", "screen-img",
  "shell-cmd", "shell-run", "fbShell", "shell-out",
  "note-text", "note-save", "noteFeedback", "audit-list",
];

// id client -> fenêtre ouverte
const openWindows = new Map();
const monitorHistory = new Map();
let focusWinId = null;
let zTop = 40;
let cascade = 0;
let groupIds = [];
let menuClientId = null;

/* ---- Menu contextuel ---- */

function hideClientMenu() {
  clientMenu.hidden = true;
  menuClientId = null;
}

function showClientMenu(x, y, id) {
  menuClientId = id;
  clientMenu.hidden = false;
  const rect = clientMenu.getBoundingClientRect();
  const left = Math.max(8, Math.min(x, window.innerWidth - rect.width - 8));
  const top = Math.max(8, Math.min(y, window.innerHeight - rect.height - 8));
  clientMenu.style.left = `${left}px`;
  clientMenu.style.top = `${top}px`;
}

tbody.addEventListener("contextmenu", (event) => {
  const row = event.target.closest("tr[data-id]");
  if (!row) return;
  event.preventDefault();
  showClientMenu(event.clientX, event.clientY, row.dataset.id);
});

window.addEventListener("click", (event) => {
  if (!clientMenu.hidden && !clientMenu.contains(event.target)) hideClientMenu();
});
window.addEventListener("keydown", (event) => {
  if (event.key === "Escape") {
    hideClientMenu();
    if (!groupModal.hidden) hideGroupModal();
  }
});
window.addEventListener("resize", () => {
  hideClientMenu();
  clampWindows();
});
window.addEventListener("scroll", hideClientMenu, true);

clientMenuOpen.addEventListener("click", () => {
  const id = menuClientId;
  hideClientMenu();
  if (id) openClientWindow(id);
});

/* ---- Petits utilitaires ---- */

function setFb(node, text, kind) {
  if (!node) return;
  node.textContent = text || "";
  node.className = "modal-feedback" + (kind ? ` ${kind}` : "");
}

function setModalFeedback(win, text, kind) {
  setFb(win.refs.footer, text, kind);
}

function setMsgFeedback(win, text, kind) {
  setFb(win.refs["msg-feedback"], text, kind);
}

function winClient(win) {
  return clients.find((c) => c.id === win.id) || null;
}

/* ---- Gestion des fenêtres ---- */

function collectRefs(root) {
  const refs = {};
  for (const role of ROLE_NAMES) {
    refs[role] = root.querySelector(`[data-role="${role}"]`);
  }
  refs.tabButtons = root.querySelectorAll('[data-role="tree"] button');
  refs.panes = root.querySelectorAll(".pane[data-pane]");
  return refs;
}

function openClientWindow(id) {
  const existing = openWindows.get(id);
  if (existing) {
    focusWindow(existing);
    return existing;
  }
  const client = clients.find((c) => c.id === id);
  if (!client) return null;

  const el = winTemplate.content.firstElementChild.cloneNode(true);
  const win = {
    id,
    el,
    refs: collectRefs(el),
    pane: "main",
    filesPath: "C:\\",
    currentFiles: [],
    lastFile: null,
    screenOn: false,
    minimized: false,
    timers: {},
    taskEl: null,
    taskName: null,
  };
  openWindows.set(id, win);
  winLayer.append(el);

  /* Taille et position : en cascade, comme des fenêtres Windows. */
  const width = Math.max(380, Math.min(720, window.innerWidth - 24));
  const height = Math.max(360, Math.min(600, window.innerHeight - 150));
  const offset = (cascade++ % 7) * 26;
  el.style.width = `${width}px`;
  el.style.height = `${height}px`;
  el.style.left = `${Math.max(8, Math.min(40 + offset, window.innerWidth - width - 8))}px`;
  el.style.top = `${Math.max(8, Math.min(56 + offset, window.innerHeight - height - 64))}px`;
  el.style.zIndex = String(++zTop);

  win.refs.title.textContent = windowTitle(client);
  win.refs["files-path"].value = win.filesPath;

  bindWindow(win);
  addTaskItem(win);
  updateWindowHeader(win);
  focusWindow(win);
  setWindowPane(win, "main");
  loadNote(win);
  loadAudit(win);
  return win;
}

function addTaskItem(win) {
  const task = document.createElement("div");
  task.className = "task-item";
  const main = document.createElement("button");
  main.type = "button";
  main.className = "task-main";
  const dot = document.createElement("span");
  dot.className = "dot";
  const name = document.createElement("span");
  name.className = "task-name";
  name.textContent = win.refs.title.textContent;
  main.append(dot, name);
  const close = document.createElement("button");
  close.type = "button";
  close.className = "task-close";
  close.textContent = "×";
  close.setAttribute("aria-label", "Fermer la fenêtre");
  close.addEventListener("click", (event) => {
    event.stopPropagation();
    closeWindow(win);
  });
  main.addEventListener("click", () => {
    updateTaskbar();
    if (focusWinId === win.id && !win.minimized) minimizeWindow(win);
    else focusWindow(win);
  });
  task.append(main, close);
  win.taskEl = task;
  win.taskName = name;
  taskbarItems.append(task);
  updateTaskbar();
}

function focusWindow(win) {
  if (!openWindows.has(win.id)) return;
  if (win.minimized) {
    win.minimized = false;
    win.el.hidden = false;
  }
  focusWinId = win.id;
  win.el.style.zIndex = String(++zTop);
  updateTaskbar();
}

function minimizeWindow(win) {
  win.minimized = true;
  win.el.hidden = true;
  if (focusWinId === win.id) focusWinId = null;
  updateTaskbar();
}

function closeWindow(win) {
  if (win.screenOn) sendOrder(win, { action: "screen", state: "stop" }, null, "");
  for (const key of Object.keys(win.timers)) clearTimeout(win.timers[key]);
  win.el.remove();
  if (win.taskEl) win.taskEl.remove();
  openWindows.delete(win.id);
  if (focusWinId === win.id) {
    focusWinId = null;
    const next = [...openWindows.values()].find((w) => !w.minimized);
    if (next) focusWindow(next);
  }
  updateTaskbar();
}

function updateTaskbar() {
  const count = openWindows.size;
  taskbar.hidden = count === 0;
  document.body.classList.toggle("has-windows", count > 0);
  const focused = focusWinId ? openWindows.get(focusWinId) : null;
  for (const win of openWindows.values()) {
    if (!win.taskEl) continue;
    const isActive = !!focused && focused.id === win.id && !win.minimized;
    win.el.classList.toggle("active-win", isActive);
    win.taskEl.classList.toggle("active", isActive);
    win.taskEl.classList.toggle("minimized", !!win.minimized);
    const client = winClient(win);
    win.taskEl.classList.toggle("offline", !client || client.status === "offline");
    win.taskName.textContent = (client && client.name) || win.id;
  }
}

function clampWindows() {
  for (const win of openWindows.values()) {
    if (win.minimized || win.el.hidden) continue;
    const barH = taskbar.hidden ? 0 : taskbar.offsetHeight;
    const rect = win.el.getBoundingClientRect();
    let left = rect.left;
    let top = rect.top;
    if (left > window.innerWidth - 120) left = Math.max(0, window.innerWidth - 120);
    if (top > window.innerHeight - barH - 48) top = Math.max(0, window.innerHeight - barH - 48);
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    win.el.style.left = `${left}px`;
    win.el.style.top = `${top}px`;
  }
}

function windowTitle(client) {
  const name = client.name || "Client sans nom";
  const user = client.user || "—";
  return `Control : [${name} / ${user}], Socket : [${client.id}].`;
}

function updateWindowHeader(win) {
  const client = winClient(win);
  const r = win.refs;
  if (!client) {
    r.sub.textContent = `#${win.id} · retiré de la liste`;
    r.reconnect.disabled = true;
    r.update.disabled = true;
    if (r.revoke) r.revoke.disabled = true;
    updateTaskbar();
    return;
  }
  r.title.textContent = windowTitle(client);
  const online = client.status !== "offline";
  r.sub.textContent = `${agentLabel(client)} · ${client.revoked ? "Révoqué" : online ? "En attente" : "Hors ligne"}`;
  r.reconnect.disabled = !online;
  r.update.disabled = !online;
  if (r.revoke) r.revoke.disabled = !online || !!client.revoked || currentRole !== "admin";
  updateTaskbar();
}

/* Appelé à chaque mise à jour de la liste des clients. */
function updateOpenWindows() {
  for (const win of openWindows.values()) {
    updateWindowHeader(win);
    if (win.pane === "systeme" && !win.minimized) updateMonitor(win);
  }
  if (!groupModal.hidden) {
    const targets = clients.filter((c) => c.status !== "offline" && groupIds.includes(c.id));
    groupSend.disabled = targets.length === 0;
    groupReconnect.disabled = targets.length === 0;
    if (targets.length === 0) groupSub.textContent = "Tous ces clients sont hors ligne.";
  }
}

taskbarCloseAll.addEventListener("click", () => {
  for (const win of [...openWindows.values()]) closeWindow(win);
});

/* ---- Liaisons d'une fenêtre ---- */

function bindWindow(win) {
  const r = win.refs;

  for (const button of r.tabButtons) {
    button.addEventListener("click", () => setWindowPane(win, button.dataset.pane));
  }
  for (const button of win.el.querySelectorAll("[data-collect]")) {
    button.addEventListener("click", () => requestCollect(win, button.dataset.collect, r[button.dataset.fb]));
  }

  r["msg-send"].addEventListener("click", () => sendWindowMessage(win));
  r["msg-text"].addEventListener("keydown", (event) => {
    if (event.key === "Enter" && (event.ctrlKey || event.metaKey)) {
      event.preventDefault();
      sendWindowMessage(win);
    }
  });
  r.reconnect.addEventListener("click", () => {
    sendOrder(win, { action: "reconnect" }, null, "").then((data) => {
      if (data) setModalFeedback(win, "Demande de reconnexion envoyée.", "ok");
    });
  });
  r.update.addEventListener("click", () => {
    const ok = window.confirm(
      "Mettre à jour le client ?\n\nLa mise à jour est signée et vérifiée (version minimale imposée). Le service est remplacé puis redémarré ; l’ancienne version est restaurée si le nouveau service ne démarre pas."
    );
    if (!ok) return;
    sendOrder(win, { action: "update" }, null, "").then((data) => {
      if (data) setModalFeedback(win, "Demande de mise à jour envoyée (exécutée au prochain check-in).", "ok");
    });
  });
  if (r.revoke) {
    r.revoke.hidden = currentRole !== "admin";
    r.revoke.addEventListener("click", async () => {
      if (!window.confirm("Révoquer ce poste ?\n\nSon certificat client sera refusé définitivement. Le poste devra être ré-enrôlé.")) return;
      try {
        const res = await fetch("/api/revoke", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ id: win.id }),
        });
        const data = await res.json().catch(() => null);
        if (!res.ok || !data || !data.ok) {
          setModalFeedback(win, (data && data.error) || "Révocation impossible.", "err");
          return;
        }
        setModalFeedback(win, "Poste révoqué : son certificat est refusé.", "ok");
      } catch {
        setModalFeedback(win, "Serveur injoignable.", "err");
      }
    });
  }
  r.close.addEventListener("click", () => closeWindow(win));
  r.close2.addEventListener("click", () => closeWindow(win));
  r.minimize.addEventListener("click", () => minimizeWindow(win));
  r.maximize.addEventListener("click", () => win.el.classList.toggle("max"));

  r["files-open"].addEventListener("click", () => {
    win.filesPath = r["files-path"].value.trim() || "C:\\";
    r["files-path"].value = win.filesPath;
    openFolder(win);
  });
  r["files-path"].addEventListener("keydown", (event) => {
    if (event.key === "Enter") {
      event.preventDefault();
      r["files-open"].click();
    }
  });
  r["files-send"].addEventListener("click", () => sendFileToClient(win));

  r["screen-start"].addEventListener("click", () => {
    win.screenOn = true;
    sendOrder(win, { action: "screen", state: "start" }, r.fbEcran, "Demande envoyée. La personne au poste doit accepter…");
  });
  r["screen-stop"].addEventListener("click", () => {
    win.screenOn = false;
    sendOrder(win, { action: "screen", state: "stop" }, r.fbEcran, "Arrêt demandé…");
  });

  r["shell-run"].addEventListener("click", () => runShell(win));
  r["shell-cmd"].addEventListener("keydown", (event) => {
    if (event.key === "Enter") {
      event.preventDefault();
      runShell(win);
    }
  });

  r["note-save"].addEventListener("click", () => saveNote(win));

  /* Un clic dans la fenêtre la met au premier plan. */
  win.el.addEventListener("pointerdown", () => {
    if (focusWinId !== win.id) focusWindow(win);
  });

  /* Déplacer la fenêtre par son en-tête. */
  const head = win.el.querySelector(".win-head");
  head.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 || event.target.closest("button")) return;
    focusWindow(win);
    if (win.el.classList.contains("max")) return;
    const rect = win.el.getBoundingClientRect();
    const dx = event.clientX - rect.left;
    const dy = event.clientY - rect.top;
    try {
      head.setPointerCapture(event.pointerId);
    } catch {
      /* pointeur déjà relâché */
    }
    const move = (ev) => {
      const barH = taskbar.hidden ? 0 : taskbar.offsetHeight;
      const maxLeft = Math.max(0, window.innerWidth - 120);
      const maxTop = Math.max(0, window.innerHeight - barH - 48);
      const left = Math.max(0, Math.min(maxLeft, ev.clientX - dx));
      const top = Math.max(0, Math.min(maxTop, ev.clientY - dy));
      win.el.style.left = `${left}px`;
      win.el.style.top = `${top}px`;
    };
    const up = () => {
      head.removeEventListener("pointermove", move);
      head.removeEventListener("pointerup", up);
      head.removeEventListener("pointercancel", up);
    };
    head.addEventListener("pointermove", move);
    head.addEventListener("pointerup", up);
    head.addEventListener("pointercancel", up);
  });
  /* Double-clic sur l'en-tête : agrandir / restaurer. */
  head.addEventListener("dblclick", (event) => {
    if (event.target.closest("button")) return;
    win.el.classList.toggle("max");
  });
}

/* ---- Ordres et rapports ---- */

async function sendOrder(win, body, fb, pendingText) {
  if (!openWindows.has(win.id)) return null;
  if (fb) setFb(fb, pendingText || "Demande envoyée…", "");
  try {
    const res = await fetch("/api/command", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ids: [win.id], ...body }),
    });
    let data = null;
    try {
      data = await res.json();
    } catch {
      /* réponse illisible */
    }
    if (!res.ok || !data || !data.ok) {
      if (fb) setFb(fb, (data && data.error) || "Envoi impossible.", "err");
      return null;
    }
    if (Array.isArray(data.sent) && data.sent.length === 0) {
      if (fb) setFb(fb, "Client hors ligne.", "err");
      return null;
    }
    loadAudit(win);
    return data;
  } catch {
    if (fb) setFb(fb, "Serveur injoignable.", "err");
    return null;
  }
}

async function sendWindowMessage(win) {
  const r = win.refs;
  const text = r["msg-text"].value.trim();
  if (!text) {
    setMsgFeedback(win, "Écris un message.", "err");
    r["msg-text"].focus();
    return;
  }
  r["msg-send"].disabled = true;
  setMsgFeedback(win, "Envoi…", "");
  try {
    const res = await fetch("/api/command", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ids: [win.id], action: "message", text }),
    });
    let data = null;
    try {
      data = await res.json();
    } catch {
      /* réponse illisible */
    }
    if (!res.ok || !data || !data.ok) {
      setMsgFeedback(win, (data && data.error) || "Envoi impossible.", "err");
      return;
    }
    if (Array.isArray(data.sent) && data.sent.length === 0) {
      setMsgFeedback(win, "Client hors ligne.", "err");
      return;
    }
    setMsgFeedback(win, "Message envoyé.", "ok");
    r["msg-text"].value = "";
    loadAudit(win);
  } catch {
    setMsgFeedback(win, "Serveur injoignable.", "err");
  } finally {
    if (openWindows.has(win.id)) r["msg-send"].disabled = false;
  }
}

function setWindowPane(win, name) {
  win.pane = name;
  for (const button of win.refs.tabButtons) {
    button.classList.toggle("active", button.dataset.pane === name);
  }
  for (const pane of win.refs.panes) {
    pane.classList.toggle("active", pane.dataset.pane === name);
  }
  refreshPane(win, name);
}

function refreshPane(win, name) {
  if (name === "systeme") {
    loadInfo(win);
    updateMonitor(win);
  } else if (name === "processus") {
    loadProcs(win);
    requestCollect(win, "procs", win.refs.fbProcs);
  } else if (name === "services") {
    loadSvc(win);
    requestCollect(win, "svc", win.refs.fbSvc);
  } else if (name === "demarrage") {
    loadStartup(win);
    requestCollect(win, "startup", win.refs.fbStartup);
  } else if (name === "reseau") {
    loadNet(win);
    requestCollect(win, "net", win.refs.fbNet);
  } else if (name === "fichiers") {
    loadFiles(win);
    openFolder(win);
  } else if (name === "terminal") loadShell(win);
  else if (name === "notes") loadNote(win);
  else if (name === "journal") loadAudit(win);
}

function reportUrl(win, kind) {
  return `/api/client/report?id=${encodeURIComponent(win.id)}&kind=${encodeURIComponent(kind)}`;
}

async function fetchReport(win, kind) {
  try {
    const res = await fetch(reportUrl(win, kind), { cache: "no-store" });
    if (!res.ok) return null;
    return await res.text();
  } catch {
    return null;
  }
}

function requestCollect(win, kind, fb, extra) {
  sendOrder(win, { action: "collect", kind, ...(extra || {}) }, fb, "Demande envoyée. Réponse dans quelques secondes…").then(
    (data) => {
      if (!data) return;
      clearTimeout(win.timers[kind]);
      win.timers[kind] = setTimeout(() => {
        if (openWindows.has(win.id)) setFb(fb, "Pas de réponse du client (hors ligne ?).", "err");
      }, 12000);
    }
  );
}

function fillRows(tbody, rows, colCount, emptyText) {
  tbody.replaceChildren();
  if (!rows.length) {
    const tr = document.createElement("tr");
    tr.className = "empty-row";
    const td = document.createElement("td");
    td.colSpan = colCount;
    td.textContent = emptyText;
    tr.append(td);
    tbody.append(tr);
    return;
  }
  for (const cells of rows) {
    const tr = document.createElement("tr");
    for (const cell of cells) {
      const td = document.createElement("td");
      if (cell instanceof Node) td.append(cell);
      else td.textContent = cell;
      tr.append(td);
    }
    tbody.append(tr);
  }
}

/* ---- Système : infos + moniteur CPU / RAM ---- */

function recordMonitorSamples() {
  for (const client of clients) {
    if (client.status === "offline") continue;
    if (typeof client.cpuPercent !== "number" || client.cpuPercent < 0) continue;
    const history = monitorHistory.get(client.id) || [];
    const memPct =
      typeof client.memUsedMb === "number" && client.memTotalMb > 0
        ? Math.min(100, (client.memUsedMb / client.memTotalMb) * 100)
        : 0;
    history.push({ cpu: client.cpuPercent, mem: memPct });
    if (history.length > 60) history.shift();
    monitorHistory.set(client.id, history);
  }
}

async function loadInfo(win) {
  const text = await fetchReport(win, "info");
  if (!openWindows.has(win.id)) return;
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const i = line.indexOf("\t");
      if (i <= 0) continue;
      const key = line.slice(0, i);
      const value = line.slice(i + 1);
      let show = value;
      if (key === "uptime" && /^\d+$/.test(value)) show = formatDuration(Number(value));
      rows.push([INFO_LABELS[key] || key, show]);
    }
  }
  const body = win.refs["info-body"];
  body.replaceChildren();
  if (!rows.length) {
    const tr = document.createElement("tr");
    tr.className = "empty";
    const td = document.createElement("td");
    td.colSpan = 2;
    td.textContent = "Aucune information reçue pour l’instant.";
    tr.append(td);
    body.append(tr);
    return;
  }
  for (const [label, value] of rows) {
    const tr = document.createElement("tr");
    tr.append(el("td", label), el("td", value));
    body.append(tr);
  }
}

function updateMonitor(win) {
  const client = winClient(win);
  if (!client) return;
  const r = win.refs;
  const cpu = typeof client.cpuPercent === "number" ? client.cpuPercent : null;
  const memPct =
    typeof client.memUsedMb === "number" && client.memTotalMb > 0
      ? Math.round((client.memUsedMb / client.memTotalMb) * 100)
      : null;
  r["meter-cpu"].style.width = `${cpu == null ? 0 : Math.max(0, Math.min(100, cpu))}%`;
  r["meter-cpu-val"].textContent = cpu == null ? "—" : `${cpu} %`;
  r["meter-mem"].style.width = `${memPct == null ? 0 : memPct}%`;
  r["meter-mem-val"].textContent =
    memPct == null ? "—" : `${client.memUsedMb} / ${client.memTotalMb} Mo (${memPct} %)`;
  drawMonitor(win);
}

function drawMonitor(win) {
  const canvas = win.refs["monitor-canvas"];
  if (!canvas || !canvas.getContext) return;
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  const w = canvas.width;
  const h = canvas.height;
  ctx.clearRect(0, 0, w, h);
  ctx.strokeStyle = "rgba(0,0,0,0.12)";
  ctx.lineWidth = 1;
  for (let i = 1; i < 4; i++) {
    const y = Math.round((h * i) / 4) + 0.5;
    ctx.beginPath();
    ctx.moveTo(0, y);
    ctx.lineTo(w, y);
    ctx.stroke();
  }
  const history = monitorHistory.get(win.id) || [];
  if (history.length < 2) return;
  const plot = (key, color) => {
    ctx.strokeStyle = color;
    ctx.lineWidth = 2;
    ctx.beginPath();
    history.forEach((point, i) => {
      const x = (i / 59) * (w - 2) + 1;
      const y = h - 2 - (Math.max(0, Math.min(100, point[key])) / 100) * (h - 4);
      if (i === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    });
    ctx.stroke();
  };
  plot("cpu", "#2f6fb5");
  plot("mem", "#2e9e5b");
}

/* ---- Listes en lecture seule ---- */

async function loadProcs(win) {
  const text = await fetchReport(win, "procs");
  if (!openWindows.has(win.id)) return;
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const i = line.indexOf("\t");
      if (i <= 0) continue;
      rows.push([line.slice(0, i), line.slice(i + 1)]);
    }
  }
  rows.sort((a, b) => a[1].localeCompare(b[1]) || Number(a[0]) - Number(b[0]));
  const out = rows.map(([pid, procName]) => {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "mini-btn danger";
    btn.textContent = "Terminer";
    btn.addEventListener("click", () => {
      if (!window.confirm(`Terminer le processus « ${procName} » (PID ${pid}) ?`)) return;
      sendOrder(win, { action: "kill", pid: Number(pid) }, win.refs.fbProcs, "Demande envoyée…");
    });
    return [pid, procName, btn];
  });
  fillRows(win.refs.tbProcs, out, 3, "Aucune donnée reçue pour l’instant.");
}

async function loadSvc(win) {
  const text = await fetchReport(win, "svc");
  if (!openWindows.has(win.id)) return;
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 3) continue;
      const wrap = document.createElement("div");
      wrap.append(el("span", p[1]));
      wrap.append(el("span", p[2], "sub"));
      rows.push({ state: p[0], display: p[1], name: p[2], wrap });
    }
  }
  rows.sort((a, b) => a.display.localeCompare(b.display));
  const out = rows.map((row) => {
    const btn = document.createElement("button");
    btn.type = "button";
    const running = row.state === "En cours";
    const stopped = row.state === "Arrêté";
    btn.textContent = running ? "Arrêter" : stopped ? "Démarrer" : "—";
    if (running || stopped) {
      btn.className = running ? "mini-btn danger" : "mini-btn";
      const op = running ? "stop" : "start";
      btn.addEventListener("click", () => {
        if (!window.confirm(`${running ? "Arrêter" : "Démarrer"} le service « ${row.display} » ?`)) return;
        sendOrder(win, { action: "svc", name: row.name, op }, win.refs.fbSvc, "Demande envoyée…");
      });
    } else {
      btn.className = "mini-btn";
      btn.disabled = true;
    }
    return [row.state, row.wrap, btn];
  });
  fillRows(win.refs.tbSvc, out, 3, "Aucune donnée reçue pour l’instant.");
}

async function loadStartup(win) {
  const text = await fetchReport(win, "startup");
  if (!openWindows.has(win.id)) return;
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 3) continue;
      rows.push([p[0], p[1], p[2]]);
    }
  }
  const out = rows.map(([scope, name, command]) => {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "mini-btn danger";
    btn.textContent = "Supprimer";
    btn.addEventListener("click", () => {
      if (!window.confirm(`Supprimer l’entrée de démarrage « ${name} » ?`)) return;
      sendOrder(win, { action: "startupdel", scope, name, path: command }, win.refs.fbStartup, "Demande envoyée…");
    });
    return [scope, name, command, btn];
  });
  fillRows(win.refs.tbStartup, out, 4, "Aucun programme trouvé ou aucune donnée reçue.");
}

async function loadNet(win) {
  const text = await fetchReport(win, "net");
  if (!openWindows.has(win.id)) return;
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 6) continue;
      rows.push([p[0], p[1], p[2], p[3], p[4], p[5]]);
    }
  }
  fillRows(win.refs.tbNet, rows, 6, "Aucune connexion ou aucune donnée reçue.");
}

/* ---- Fichiers (lecture et écriture avec accord au poste) ---- */

function formatSize(bytes) {
  bytes = Number(bytes) || 0;
  if (bytes < 1024) return `${bytes} o`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} Ko`;
  return `${(bytes / (1024 * 1024)).toFixed(1)} Mo`;
}

function joinPath(dir, name) {
  return /[\\/]$/.test(dir) ? dir + name : `${dir}\\${name}`;
}

function parentPath(dir) {
  const clean = dir.replace(/[\\/]+$/, "");
  if (/^[A-Za-z]:$/.test(clean)) return `${clean}\\`;
  const i = Math.max(clean.lastIndexOf("\\"), clean.lastIndexOf("/"));
  if (i < 0) return clean;
  if (i === 2 && clean[1] === ":") return clean.slice(0, 3);
  return clean.slice(0, i);
}

function openFolder(win) {
  requestCollect(win, "files", win.refs.fbFiles, { path: win.filesPath });
}

async function loadFiles(win) {
  const text = await fetchReport(win, "files");
  if (!openWindows.has(win.id)) return;
  win.currentFiles = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p[0] === "D" && p[1]) win.currentFiles.push({ type: "d", name: p[1] });
      else if (p[0] === "F" && p[1]) {
        win.currentFiles.push({ type: "f", name: p[1], size: Number(p[2]) || 0, date: p[3] || "" });
      } else if (p[0] === "E") {
        win.currentFiles.push({ type: "e", text: p.slice(1).join("\t") || "Dossier illisible." });
      }
    }
  }
  renderFiles(win);
}

function renderFiles(win) {
  const r = win.refs;
  const rows = [];
  const root = /^[A-Za-z]:\\?$/.test(win.filesPath);
  const delButton = (fullPath, label) => {
    const b = document.createElement("button");
    b.type = "button";
    b.className = "mini-btn danger";
    b.textContent = "Supprimer";
    b.addEventListener("click", () => {
      if (!window.confirm(`Supprimer « ${label} » ?`)) return;
      sendOrder(win, { action: "filedel", path: fullPath }, r.fbFiles, "Demande envoyée…");
    });
    return b;
  };
  if (!root && win.filesPath) {
    const up = document.createElement("button");
    up.type = "button";
    up.className = "link-btn";
    up.textContent = ".. (dossier parent)";
    up.addEventListener("click", () => {
      win.filesPath = parentPath(win.filesPath);
      r["files-path"].value = win.filesPath;
      openFolder(win);
    });
    rows.push([up, "", "", ""]);
  }
  for (const entry of win.currentFiles) {
    if (entry.type === "e") {
      rows.push([entry.text, "", "", ""]);
      continue;
    }
    const fullPath = joinPath(win.filesPath, entry.name);
    if (entry.type === "d") {
      const link = document.createElement("button");
      link.type = "button";
      link.className = "link-btn";
      link.textContent = entry.name;
      link.addEventListener("click", () => {
        win.filesPath = fullPath;
        r["files-path"].value = win.filesPath;
        openFolder(win);
      });
      rows.push([link, "Dossier", "", delButton(fullPath, entry.name)]);
    } else {
      const dl = document.createElement("button");
      dl.type = "button";
      dl.className = "mini-btn";
      dl.textContent = "Télécharger";
      dl.addEventListener("click", () => {
        sendOrder(
          win,
          { action: "fileget", path: fullPath },
          r.fbFiles,
          "Téléchargement demandé. La personne au poste doit accepter…"
        );
      });
      const actions = document.createElement("span");
      actions.className = "file-actions";
      actions.append(dl, delButton(fullPath, entry.name));
      rows.push([entry.name, formatSize(entry.size), entry.date || "—", actions]);
    }
  }
  fillRows(r.tbFiles, rows, 4, "Dossier vide ou aucune donnée reçue.");
  renderReceived(win);
}

function renderReceived(win) {
  const box = win.refs["files-received"];
  box.replaceChildren();
  box.hidden = !win.lastFile;
  if (!win.lastFile) return;
  const link = document.createElement("a");
  link.href = `${reportUrl(win, "file")}&t=${Date.now()}`;
  link.download = win.lastFile.name;
  link.textContent = win.lastFile.name;
  box.append("Fichier reçu : ", link, ` (${formatSize(win.lastFile.size)})`);
}

async function sendFileToClient(win) {
  const r = win.refs;
  const input = r["files-upload"];
  const file = input.files && input.files[0];
  if (!file) {
    setFb(r.fbFiles, "Choisis un fichier à envoyer.", "err");
    return;
  }
  if (file.size > 3 * 1024 * 1024) {
    setFb(r.fbFiles, "Fichier trop grand (max 3 Mo).", "err");
    return;
  }
  setFb(r.fbFiles, "Envoi du fichier au serveur…", "");
  try {
    const res = await fetch(
      `/api/client/fileput?id=${encodeURIComponent(win.id)}&dir=${encodeURIComponent(win.filesPath)}&name=${encodeURIComponent(file.name)}`,
      {
        method: "POST",
        headers: { "Content-Type": "application/octet-stream" },
        body: file,
      }
    );
    const data = await res.json().catch(() => null);
    if (!openWindows.has(win.id)) return;
    if (!res.ok || !data || !data.ok) {
      setFb(r.fbFiles, (data && data.error) || "Envoi impossible.", "err");
      return;
    }
    input.value = "";
    setFb(r.fbFiles, `Fichier proposé : ${data.path}. La personne au poste doit accepter.`, "ok");
    loadAudit(win);
  } catch {
    if (openWindows.has(win.id)) setFb(r.fbFiles, "Serveur injoignable.", "err");
  }
}

/* ---- Écran (image seule, avec accord au poste) ---- */

function updateScreenImage(win) {
  const img = win.refs["screen-img"];
  img.src = `${reportUrl(win, "screen")}&t=${Date.now()}`;
  img.hidden = false;
  setFb(win.refs.fbEcran, "Image reçue. Mise à jour automatique (1 image par seconde).", "ok");
}

/* ---- Terminal (commandes avec accord au poste) ---- */

async function loadShell(win) {
  const text = await fetchReport(win, "shell");
  if (!openWindows.has(win.id)) return;
  win.refs["shell-out"].textContent = text || "";
}

function runShell(win) {
  const r = win.refs;
  const cmd = r["shell-cmd"].value.trim();
  if (!cmd) {
    setFb(r.fbShell, "Écris une commande.", "err");
    r["shell-cmd"].focus();
    return;
  }
  sendOrder(win, { action: "shell", text: cmd }, r.fbShell, "Commande envoyée. La personne au poste doit accepter…");
}

/* ---- Notes internes ---- */

async function loadNote(win) {
  try {
    const res = await fetch(`/api/client/note?id=${encodeURIComponent(win.id)}`, { cache: "no-store" });
    const data = await res.json();
    if (openWindows.has(win.id) && data && typeof data.note === "string") {
      win.refs["note-text"].value = data.note;
    }
  } catch {
    /* note indisponible */
  }
}

async function saveNote(win) {
  const r = win.refs;
  setFb(r.noteFeedback, "Enregistrement…", "");
  try {
    const res = await fetch("/api/client/note", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ id: win.id, text: r["note-text"].value }),
    });
    const data = await res.json().catch(() => null);
    if (!openWindows.has(win.id)) return;
    if (!res.ok || !data || !data.ok) {
      setFb(r.noteFeedback, (data && data.error) || "Enregistrement impossible.", "err");
      return;
    }
    setFb(r.noteFeedback, "Note enregistrée.", "ok");
  } catch {
    if (openWindows.has(win.id)) setFb(r.noteFeedback, "Serveur injoignable.", "err");
  }
}

/* ---- Journal des actions du client ---- */

async function loadAudit(win) {
  const list = win.refs["audit-list"];
  try {
    const res = await fetch(`/api/client/audit?id=${encodeURIComponent(win.id)}`, { cache: "no-store" });
    const data = await res.json();
    if (!openWindows.has(win.id)) return;
    const entries = data && Array.isArray(data.entries) ? data.entries : [];
    list.replaceChildren();
    if (!entries.length) {
      const li = document.createElement("li");
      li.textContent = "Aucune action pour ce client.";
      list.append(li);
      return;
    }
    for (const entry of entries) {
      const li = document.createElement("li");
      const time = document.createElement("time");
      const date = new Date(entry.time);
      time.textContent = Number.isNaN(date.getTime())
        ? entry.time
        : date.toLocaleString("fr-FR", {
            day: "2-digit",
            month: "2-digit",
            hour: "2-digit",
            minute: "2-digit",
            second: "2-digit",
          });
      const box = document.createElement("div");
      box.append(el("strong", AUDIT_LABELS[entry.action] || entry.action));
      if (entry.detail) box.append(el("span", ` — ${entry.detail}`, "detail"));
      if (entry.result) box.append(el("span", entry.result, "res"));
      li.append(time, box);
      list.append(li);
    }
  } catch {
    if (!openWindows.has(win.id)) return;
    list.replaceChildren();
    const li = document.createElement("li");
    li.textContent = "Journal indisponible.";
    list.append(li);
  }
}

/* ---- Réactions aux messages du serveur ---- */

function onReport(msg) {
  const win = openWindows.get(msg.id);
  if (!win) return;
  clearTimeout(win.timers[msg.kind]);
  if (msg.kind === "file") {
    win.lastFile = { name: msg.name || "fichier", size: msg.size || 0 };
    renderReceived(win);
    setFb(win.refs.fbFiles, `Fichier reçu : ${win.lastFile.name} (${formatSize(win.lastFile.size)}).`, "ok");
    if (win.pane !== "fichiers") {
      setModalFeedback(win, `Fichier reçu : ${win.lastFile.name}.`, "ok");
    }
  } else if (msg.kind === "notice") {
    handleNotice(win);
  } else if (msg.kind === "screen") {
    if (win.screenOn) updateScreenImage(win);
  } else if (msg.kind === "shell") {
    if (win.pane === "terminal") {
      loadShell(win);
      setFb(win.refs.fbShell, "Commande terminée.", "ok");
    }
  } else if (msg.kind === "info") {
    if (win.pane === "systeme") loadInfo(win);
  } else if (msg.kind === "procs") {
    if (win.pane === "processus") {
      loadProcs(win);
      setFb(win.refs.fbProcs, "", "");
    }
  } else if (msg.kind === "svc") {
    if (win.pane === "services") {
      loadSvc(win);
      setFb(win.refs.fbSvc, "", "");
    }
  } else if (msg.kind === "startup") {
    if (win.pane === "demarrage") {
      loadStartup(win);
      setFb(win.refs.fbStartup, "", "");
    }
  } else if (msg.kind === "net") {
    if (win.pane === "reseau") {
      loadNet(win);
      setFb(win.refs.fbNet, "", "");
    }
  } else if (msg.kind === "files") {
    if (win.pane === "fichiers") {
      loadFiles(win);
      setFb(win.refs.fbFiles, "", "");
    }
  }
  if (msg.kind !== "screen" && msg.kind !== "notice") loadAudit(win);
}

async function handleNotice(win) {
  const text = await fetchReport(win, "notice");
  if (!text || !openWindows.has(win.id)) return;
  const r = win.refs;
  const bad = /refus|arrêt|impossible|invalide|incomplète|illisible|trop grand/i.test(text);
  setModalFeedback(win, text, bad ? "err" : "ok");
  loadAudit(win);
  if (/écran/i.test(text) && /refus|arrêt/i.test(text)) {
    win.screenOn = false;
    setFb(r.fbEcran, text, "err");
    r["screen-img"].hidden = true;
  }
  if (/commande/i.test(text)) {
    if (bad) setFb(r.fbShell, text, "err");
    if (win.pane === "terminal") loadShell(win);
  }
  if (/fichier|dossier|lecture|écriture/i.test(text)) {
    clearTimeout(win.timers.files);
    if (bad) setFb(r.fbFiles, text, "err");
  }
  if (bad) {
    if (win.pane === "processus") setFb(r.fbProcs, text, "err");
    else if (win.pane === "services") setFb(r.fbSvc, text, "err");
    else if (win.pane === "demarrage") setFb(r.fbStartup, text, "err");
  }
  if (win.pane === "processus" && /processus/i.test(text)) {
    requestCollect(win, "procs", r.fbProcs);
  } else if (win.pane === "services" && /service/i.test(text)) {
    requestCollect(win, "svc", r.fbSvc);
  } else if (win.pane === "demarrage" && /démarrage/i.test(text)) {
    requestCollect(win, "startup", r.fbStartup);
  } else if (win.pane === "fichiers" && /fichier|dossier/i.test(text) && /supprim/i.test(text) && !bad) {
    openFolder(win);
  }
}

/* ---- Fenêtre pour plusieurs clients cochés ---- */

function hideGroupModal() {
  groupModal.hidden = true;
  document.body.classList.remove("modal-open");
  groupIds = [];
}

function openGroupModal() {
  const targets = clients.filter((c) => c.status !== "offline" && selectedIds.has(c.id));
  if (targets.length === 0) return;
  if (targets.length === 1) {
    openClientWindow(targets[0].id);
    return;
  }
  groupIds = targets.map((c) => c.id);
  groupTitle.textContent = `${targets.length} clients sélectionnés`;
  groupSub.textContent = targets.map((c) => c.name || "Client sans nom").join(" · ");
  groupText.value = "";
  groupSend.disabled = false;
  groupReconnect.disabled = false;
  groupFeedback.textContent = "";
  groupFeedback.className = "modal-feedback";
  groupModal.hidden = false;
  document.body.classList.add("modal-open");
  groupText.focus();
}

async function postGroup(body, onOk) {
  try {
    const res = await fetch("/api/command", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ids: groupIds, ...body }),
    });
    let data = null;
    try {
      data = await res.json();
    } catch {
      /* réponse illisible */
    }
    if (!res.ok || !data || !data.ok) {
      groupFeedback.textContent = (data && data.error) || "Envoi impossible.";
      groupFeedback.className = "modal-feedback err";
      return;
    }
    const sent = Array.isArray(data.sent) ? data.sent.length : groupIds.length;
    const offline = Array.isArray(data.offline) ? data.offline.length : 0;
    onOk(sent, offline);
  } catch {
    groupFeedback.textContent = "Serveur injoignable.";
    groupFeedback.className = "modal-feedback err";
  }
}

groupSend.addEventListener("click", async () => {
  const text = groupText.value.trim();
  if (!text) {
    groupFeedback.textContent = "Écris un message.";
    groupFeedback.className = "modal-feedback err";
    groupText.focus();
    return;
  }
  groupSend.disabled = true;
  await postGroup({ action: "message", text }, (sent, offline) => {
    let feedback = sent > 1 ? `Message envoyé à ${sent} clients.` : "Message envoyé.";
    if (offline > 0) {
      feedback += ` ${offline} client${offline > 1 ? "s" : ""} hors ligne, non prévenu${offline > 1 ? "s" : ""}.`;
    }
    groupFeedback.textContent = feedback;
    groupFeedback.className = "modal-feedback" + (sent > 0 ? " ok" : " err");
    if (sent > 0) groupText.value = "";
  });
  groupSend.disabled = false;
});

groupReconnect.addEventListener("click", async () => {
  groupReconnect.disabled = true;
  await postGroup({ action: "reconnect" }, (sent, offline) => {
    let feedback = sent > 1 ? `Reconnexion demandée à ${sent} clients.` : "Reconnexion demandée.";
    if (offline > 0) feedback += ` ${offline} hors ligne.`;
    groupFeedback.textContent = feedback;
    groupFeedback.className = "modal-feedback ok";
  });
  groupReconnect.disabled = false;
});

groupX.addEventListener("click", hideGroupModal);
groupClose.addEventListener("click", hideGroupModal);

/* ------------------------------------------------------------------ */
/* Sélection multiple et double-clic dans la liste des clients         */
/* ------------------------------------------------------------------ */

tbody.addEventListener("change", (event) => {
  const box = event.target.closest(".row-check");
  const row = box && box.closest("tr[data-id]");
  if (!row) return;
  if (box.checked) selectedIds.add(row.dataset.id);
  else selectedIds.delete(row.dataset.id);
  row.classList.toggle("selected", box.checked);
  updateSelectBar();
});

// Double-clic sur une ligne : ouvre la fenêtre flottante de ce client.
tbody.addEventListener("dblclick", (event) => {
  if (event.target.closest(".check")) return;
  const row = event.target.closest("tr[data-id]");
  if (row) openClientWindow(row.dataset.id);
});

checkAll.addEventListener("change", () => {
  for (const client of clients) {
    if (client.status === "offline") continue;
    if (checkAll.checked) selectedIds.add(client.id);
    else selectedIds.delete(client.id);
  }
  render();
});

selectMessage.addEventListener("click", openGroupModal);

selectClear.addEventListener("click", () => {
  selectedIds.clear();
  render();
});

/* ------------------------------------------------------------------ */
/* Paramètres : politique, enrôlement, utilisateurs, audit             */
/* ------------------------------------------------------------------ */

const policyForm = document.getElementById("policy-form");
const policyConsent = document.getElementById("policy-consent");
const policySilentRow = document.getElementById("policy-silent-row");
const policySilentConfirm = document.getElementById("policy-silent-confirm");
const policyMin = document.getElementById("policy-min");
const policyVersion = document.getElementById("policy-version");
const policyBtn = document.getElementById("policy-btn");
const policyFeedback = document.getElementById("policy-feedback");
const enrollTokenBtn = document.getElementById("enroll-token-btn");
const enrollTokenOut = document.getElementById("enroll-token-out");
const userForm = document.getElementById("user-form");
const userName = document.getElementById("user-name");
const userPassword = document.getElementById("user-password");
const userRole = document.getElementById("user-role");
const userBtn = document.getElementById("user-btn");
const userFeedback = document.getElementById("user-feedback");
const userSecretEl = document.getElementById("user-secret");
const usersList = document.getElementById("users-list");
const auditVerifyBtn = document.getElementById("audit-verify-btn");
const auditVerifyOut = document.getElementById("audit-verify-out");

function setFeedback(node, text, isError) {
  if (!node) return;
  node.textContent = text;
  node.classList.toggle("err", !!isError);
}

function updateSilentRow() {
  if (policySilentRow) policySilentRow.hidden = policyConsent.value !== "silent";
}

if (policyConsent) policyConsent.addEventListener("change", updateSilentRow);

async function loadSettings() {
  if (!policyForm) return;
  try {
    const res = await fetch("/api/settings", { cache: "no-store" });
    const data = await res.json().catch(() => null);
    if (res.ok && data && data.ok && data.settings) {
      policyConsent.value = data.settings.consentMode;
      policyMin.value = data.settings.minVersion;
      policyVersion.value = data.settings.agentVersion;
      policySilentConfirm.checked = false;
      updateSilentRow();
      setFeedback(policyFeedback, "", false);
    }
  } catch {
    /* serveur injoignable */
  }
  if (currentRole === "admin") loadUsers();
}

if (policyForm) {
  policyForm.addEventListener("submit", async (event) => {
    event.preventDefault();
    const consentMode = policyConsent.value;
    if (consentMode === "silent" && !policySilentConfirm.checked) {
      setFeedback(policyFeedback, "Coche la confirmation pour activer le mode silencieux.", true);
      return;
    }
    policyBtn.disabled = true;
    setFeedback(policyFeedback, "Enregistrement…", false);
    try {
      const body = {
        consentMode,
        minVersion: policyMin.value.trim(),
        agentVersion: policyVersion.value.trim(),
      };
      if (consentMode === "silent") body.confirmSilent = true;
      const res = await fetch("/api/settings", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
      });
      const data = await res.json().catch(() => null);
      if (!res.ok || !data || !data.ok) {
        setFeedback(policyFeedback, (data && data.error) || "Enregistrement impossible.", true);
        return;
      }
      setFeedback(
        policyFeedback,
        `Politique enregistrée : consentement ${data.settings.consentMode}, version minimale ${data.settings.minVersion}, version proposée ${data.settings.agentVersion}.`,
        false
      );
      policySilentConfirm.checked = false;
      updateSilentRow();
    } catch {
      setFeedback(policyFeedback, "Serveur injoignable.", true);
    } finally {
      policyBtn.disabled = false;
    }
  });
}

if (enrollTokenBtn) {
  enrollTokenBtn.addEventListener("click", async () => {
    enrollTokenBtn.disabled = true;
    setFeedback(enrollTokenOut, "Génération…", false);
    try {
      const res = await fetch("/api/enroll-token", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: "{}",
      });
      const data = await res.json().catch(() => null);
      if (!res.ok || !data || !data.ok) {
        setFeedback(enrollTokenOut, (data && data.error) || "Génération impossible.", true);
        return;
      }
      enrollTokenOut.textContent = `Jeton : ${data.token} — valable jusqu’à ${new Date(data.expiresAt).toLocaleTimeString("fr-FR")} (usage unique).`;
      enrollTokenOut.classList.remove("err");
    } catch {
      setFeedback(enrollTokenOut, "Serveur injoignable.", true);
    } finally {
      enrollTokenBtn.disabled = false;
    }
  });
}

async function loadUsers() {
  if (!usersList) return;
  try {
    const res = await fetch("/api/users", { cache: "no-store" });
    const data = await res.json().catch(() => null);
    if (!res.ok || !data || !data.ok) return;
    usersList.replaceChildren();
    for (const u of data.users) {
      const li = document.createElement("li");
      const box = document.createElement("div");
      box.append(el("strong", u.username), el("span", ` — ${u.role}`, "detail"));
      const del = el("button", "Supprimer", "ghost-btn");
      del.type = "button";
      if (u.username === currentUser) del.disabled = true;
      del.addEventListener("click", async () => {
        if (!window.confirm(`Supprimer le compte ${u.username} ?`)) return;
        try {
          const r = await fetch("/api/users/delete", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ username: u.username }),
          });
          const d = await r.json().catch(() => null);
          if (!r.ok || !d || !d.ok) {
            setFeedback(userFeedback, (d && d.error) || "Suppression impossible.", true);
            return;
          }
          setFeedback(userFeedback, `Compte ${u.username} supprimé.`, false);
          loadUsers();
        } catch {
          setFeedback(userFeedback, "Serveur injoignable.", true);
        }
      });
      li.append(box, del);
      usersList.append(li);
    }
  } catch {
    /* liste indisponible */
  }
}

if (userForm) {
  userForm.addEventListener("submit", async (event) => {
    event.preventDefault();
    const username = userName.value.trim();
    const password = userPassword.value;
    const role = userRole.value;
    if (!/^[A-Za-z0-9._-]{3,32}$/.test(username)) {
      setFeedback(userFeedback, "Identifiant invalide (3 à 32 caractères : lettres, chiffres, . _ -).", true);
      return;
    }
    if (!password) {
      setFeedback(userFeedback, "Mot de passe requis pour créer un compte ou le modifier (10 caractères min.).", true);
      return;
    }
    if (password.length < 10) {
      setFeedback(userFeedback, "Mot de passe : au moins 10 caractères.", true);
      return;
    }
    userBtn.disabled = true;
    setFeedback(userFeedback, "Enregistrement…", false);
    try {
      const res = await fetch("/api/users", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ username, role, password }),
      });
      const data = await res.json().catch(() => null);
      if (!res.ok || !data || !data.ok) {
        setFeedback(userFeedback, (data && data.error) || "Enregistrement impossible.", true);
        return;
      }
      userPassword.value = "";
      if (data.totpSecret) {
        userSecretEl.hidden = false;
        userSecretEl.textContent = `Secret TOTP de ${username} (affiché une seule fois) : ${data.totpSecret} — URI : ${data.otpauthUrl}`;
        setFeedback(userFeedback, `Compte ${username} (${role}) créé avec un nouveau secret TOTP.`, false);
      } else {
        setFeedback(userFeedback, `Compte ${username} (${role}) mis à jour.`, false);
      }
      loadUsers();
    } catch {
      setFeedback(userFeedback, "Serveur injoignable.", true);
    } finally {
      userBtn.disabled = false;
    }
  });
}

if (auditVerifyBtn) {
  auditVerifyBtn.addEventListener("click", async () => {
    auditVerifyBtn.disabled = true;
    setFeedback(auditVerifyOut, "Vérification…", false);
    try {
      const res = await fetch("/api/audit/verify", { cache: "no-store" });
      const data = await res.json().catch(() => null);
      if (!res.ok || !data) {
        setFeedback(auditVerifyOut, "Vérification impossible.", true);
        return;
      }
      setFeedback(
        auditVerifyOut,
        data.valid
          ? `Chaîne d’audit valide : ${data.entries} entrée(s), dernier hash ${String(data.lastHash).slice(0, 16)}…`
          : `Chaîne d’audit invalide : ${data.error || "erreur"}`,
        !data.valid
      );
    } catch {
      setFeedback(auditVerifyOut, "Serveur injoignable.", true);
    } finally {
      auditVerifyBtn.disabled = false;
    }
  });
}

/* ------------------------------------------------------------------ */
/* Connexion, session et rôles                                         */
/* ------------------------------------------------------------------ */

const loginScreen = document.getElementById("login-screen");
const loginForm = document.getElementById("login-form");
const loginUsername = document.getElementById("login-username");
const loginPassword = document.getElementById("login-password");
const loginTotp = document.getElementById("login-totp");
const loginBtn = document.getElementById("login-btn");
const loginFeedback = document.getElementById("login-feedback");
const logoutBtn = document.getElementById("logout-btn");
const userLabel = document.getElementById("user-label");
const desktopEl = document.querySelector(".desktop");

const ROLE_FR = { admin: "admin", operator: "opérateur", reader: "lecteur" };

function applyRole() {
  document.body.classList.toggle("role-reader", currentRole === "reader");
  const builderNav = document.querySelector('#nav button[data-tab="builder"]');
  if (builderNav) builderNav.hidden = currentRole === "reader";
  for (const id of ["policy-form", "user-form", "enroll-token-btn", "audit-verify-btn"]) {
    const node = document.getElementById(id);
    if (node) node.hidden = currentRole === "reader";
  }
  if (userLabel) userLabel.textContent = currentUser ? `${currentUser} (${ROLE_FR[currentRole] || currentRole})` : "";
}

function showLogin() {
  if (loginScreen) loginScreen.hidden = false;
  if (desktopEl) desktopEl.hidden = true;
  if (loginPassword) loginPassword.focus();
}

function onAuthenticated() {
  if (loginScreen) loginScreen.hidden = true;
  if (desktopEl) desktopEl.hidden = false;
  applyRole();
  startApp();
}

if (loginForm) {
  loginForm.addEventListener("submit", async (event) => {
    event.preventDefault();
    const body = { password: loginPassword.value, totp: loginTotp.value.trim() };
    if (loginUsername.value.trim()) body.username = loginUsername.value.trim();
    loginBtn.disabled = true;
    setFeedback(loginFeedback, "Vérification…", false);
    try {
      const res = await fetch("/api/login", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
      });
      const data = await res.json().catch(() => null);
      if (!res.ok || !data || !data.ok) {
        setFeedback(loginFeedback, (data && data.error) || "Connexion impossible.", true);
        loginTotp.value = "";
        return;
      }
      window.location.reload();
    } catch {
      setFeedback(loginFeedback, "Serveur injoignable.", true);
    } finally {
      loginBtn.disabled = false;
    }
  });
}

if (logoutBtn) {
  logoutBtn.addEventListener("click", async () => {
    try {
      await fetch("/api/logout", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: "{}",
      });
    } catch {
      /* ignore */
    }
    window.location.reload();
  });
}

async function initSession() {
  try {
    const res = await fetch("/api/session", { cache: "no-store" });
    const data = await res.json();
    if (data && data.authenticated) {
      currentRole = data.role;
      currentUser = data.username;
      onAuthenticated();
      return;
    }
  } catch {
    /* serveur injoignable */
  }
  showLogin();
}

initSession();
