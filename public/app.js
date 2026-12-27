const STATUS_LABELS = {
  standby: "En attente",
  offline: "Hors ligne",
};
const STATUS_CLASS = {
  standby: "standby",
  offline: "offline",
};
const TAB_TITLES = {
  dashboard: {
    title: "Dashboard",
    sub: "Vue d’ensemble en temps réel",
  },
  clients: {
    title: "Clients",
    sub: "Tous les postes enregistrés sur le serveur",
  },
  builder: {
    title: "Builder",
    sub: "Générer un nouvel exécutable client",
  },
};

const liveEl = document.getElementById("live");
const liveText = document.getElementById("live-text");
const pageTitle = document.getElementById("page-title");
const pageSub = document.getElementById("page-sub");
const navButtons = document.querySelectorAll("#nav button");
const tabs = document.querySelectorAll(".tab");

/* --- Dashboard --- */
const statOnline = document.getElementById("stat-online");
const statOffline = document.getElementById("stat-offline");
const statTotal = document.getElementById("stat-total");
const statPing = document.getElementById("stat-ping");
const dashList = document.getElementById("dash-online");
const dashEmpty = document.getElementById("dash-empty");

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
  if (!TAB_TITLES[name]) name = "dashboard";
  for (const button of navButtons) {
    button.classList.toggle("active", button.dataset.tab === name);
  }
  for (const section of tabs) {
    section.classList.toggle("active", section.id === "tab-" + name);
  }
  pageTitle.textContent = TAB_TITLES[name].title;
  pageSub.textContent = TAB_TITLES[name].sub;
  if (location.hash !== "#" + name) {
    history.replaceState(null, "", "#" + name);
  }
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
  setText(r.status, STATUS_LABELS[client.status] || client.status);
  r.status.className = `badge ${STATUS_CLASS[client.status] || ""}`;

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

function buildDashItem(client, now) {
  const li = document.createElement("li");
  li.append(el("strong", client.name || "Client sans nom"));

  const parts = [];
  if (client.os && client.os !== "inconnu") parts.push(client.os);
  if (typeof client.pingMs === "number") parts.push(`${client.pingMs} ms`);
  const idle = idleText(client, now);
  if (idle !== "—") parts.push(idle);

  li.append(el("span", parts.join(" · ") || "—", "muted"));
  return li;
}

function render() {
  const now = Date.now();
  const onlineClients = clients.filter((c) => c.status !== "offline");
  const offline = clients.length - onlineClients.length;

  /* Dashboard */
  statOnline.textContent = String(onlineClients.length);
  statOffline.textContent = String(offline);
  statTotal.textContent = String(clients.length);

  const pings = onlineClients
    .map((c) => c.pingMs)
    .filter((p) => typeof p === "number");
  statPing.textContent = pings.length
    ? `${Math.round(pings.reduce((a, b) => a + b, 0) / pings.length)} ms`
    : "—";

  dashEmpty.hidden = onlineClients.length > 0;
  dashList.replaceChildren();
  for (const client of onlineClients) {
    dashList.append(buildDashItem(client, now));
  }

  /* Clients */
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

  if (!clientModal.hidden) {
    updateModalSub();
    if (singleId && activePane === "systeme") updateMonitor();
  }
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

connect();
setInterval(render, 1000);
showTab(location.hash.slice(1) || "dashboard");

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
    link.download = "disviewer-client.exe";
    document.body.append(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 10000);
    buildFeedback.textContent = `Client compilé pour http://${host}:${port} (mutex ${mutex}). Téléchargement lancé.`;
  } catch {
    buildFeedback.textContent = "Serveur injoignable.";
  } finally {
    buildBtn.disabled = false;
  }
});

generateMutex();

/* ------------------------------------------------------------------ */
/* Fenêtre client : message, infos, listes, fichiers, écran, terminal  */
/* ------------------------------------------------------------------ */

const clientMenu = document.getElementById("client-menu");
const clientMenuOpen = document.getElementById("client-menu-open");
const clientModal = document.getElementById("client-modal");
const clientModalTitle = document.getElementById("client-modal-title");
const clientModalSub = document.getElementById("client-modal-sub");
const clientModalX = document.getElementById("client-modal-x");
const clientModalClose = document.getElementById("client-modal-close");
const msgText = document.getElementById("msg-text");
const msgSend = document.getElementById("msg-send");
const msgFeedback = document.getElementById("msg-feedback");
const modalFeedback = document.getElementById("modal-feedback");
const modalTabs = document.getElementById("modal-tabs");
const modalTabButtons = modalTabs.querySelectorAll("button");
const modalPanes = document.querySelectorAll("#client-modal .pane");
const clientReconnect = document.getElementById("client-reconnect");
const clientUpdate = document.getElementById("client-update");
const infoBody = document.getElementById("info-body");
const meterCpu = document.getElementById("meter-cpu");
const meterCpuVal = document.getElementById("meter-cpu-val");
const meterMem = document.getElementById("meter-mem");
const meterMemVal = document.getElementById("meter-mem-val");
const monitorCanvas = document.getElementById("monitor-canvas");
const fbProcs = document.getElementById("fb-procs");
const tbProcs = document.getElementById("tb-procs");
const fbSvc = document.getElementById("fb-svc");
const tbSvc = document.getElementById("tb-svc");
const fbStartup = document.getElementById("fb-startup");
const tbStartup = document.getElementById("tb-startup");
const fbNet = document.getElementById("fb-net");
const tbNet = document.getElementById("tb-net");
const filesPathInput = document.getElementById("files-path");
const filesOpen = document.getElementById("files-open");
const filesUpload = document.getElementById("files-upload");
const filesSend = document.getElementById("files-send");
const fbFiles = document.getElementById("fb-files");
const filesReceived = document.getElementById("files-received");
const tbFiles = document.getElementById("tb-files");
const screenStart = document.getElementById("screen-start");
const screenStop = document.getElementById("screen-stop");
const fbEcran = document.getElementById("fb-ecran");
const screenImg = document.getElementById("screen-img");
const shellCmd = document.getElementById("shell-cmd");
const shellRun = document.getElementById("shell-run");
const fbShell = document.getElementById("fb-shell");
const shellOut = document.getElementById("shell-out");
const noteText = document.getElementById("note-text");
const noteSave = document.getElementById("note-save");
const noteFeedback = document.getElementById("note-feedback");
const auditList = document.getElementById("audit-list");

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
  shell: "Commande",
  screen: "Écran",
  update: "Mise à jour",
  notice: "Réponse du poste",
};

// id -> [{ cpu, mem }] : 60 derniers relevés pour le graphique.
const monitorHistory = new Map();

let activeIds = [];
let singleId = null;
let activePane = "main";
let filesPath = "C:\\";
let currentFiles = [];
let lastFile = null;
let screenOn = false;
const collectTimers = {};

function setFb(node, text, kind) {
  if (!node) return;
  node.textContent = text || "";
  node.className = "modal-feedback" + (kind ? ` ${kind}` : "");
}

function setModalFeedback(text, kind) {
  modalFeedback.textContent = text || "";
  modalFeedback.className = "modal-feedback" + (kind ? ` ${kind}` : "");
}

let menuClientId = null;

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

// Clic droit sur une ligne du tableau : menu « Ouvrir le client ».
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
  if (event.key === "Escape") hideClientMenu();
});
window.addEventListener("resize", hideClientMenu);
window.addEventListener("scroll", hideClientMenu, true);

function setMsgFeedback(text, kind) {
  msgFeedback.textContent = text || "";
  msgFeedback.className = "modal-feedback" + (kind ? ` ${kind}` : "");
}

function showClientModal() {
  msgText.value = "";
  setMsgFeedback("", "");
  msgSend.disabled = false;
  clientModal.hidden = false;
  document.body.classList.add("modal-open");
}

function modalClient() {
  if (singleId == null) return null;
  return clients.find((c) => c.id === singleId) || null;
}

function updateModalSub() {
  const client = modalClient();
  if (!client) {
    if (singleId == null) {
      clientReconnect.disabled = false;
      clientUpdate.disabled = true;
    }
    return;
  }
  const online = client.status !== "offline";
  clientModalSub.textContent = `#${client.id} · ${agentLabel(client)} · ${online ? "En attente" : "Hors ligne"}`;
  clientReconnect.disabled = !online;
  clientUpdate.disabled = !online;
}

/* Fenêtre d'un seul client (double-clic ou clic droit). */
function openClientModal(id) {
  const client = clients.find((c) => c.id === id);
  if (!client) return;
  activeIds = [id];
  singleId = id;
  clientModalTitle.textContent = client.name || "Client sans nom";
  modalTabs.hidden = false;
  for (const key of Object.keys(collectTimers)) clearTimeout(collectTimers[key]);
  filesPath = "C:\\";
  filesPathInput.value = filesPath;
  currentFiles = [];
  lastFile = null;
  screenOn = false;
  screenImg.hidden = true;
  screenImg.removeAttribute("src");
  shellOut.textContent = "";
  noteText.value = "";
  for (const node of [fbProcs, fbSvc, fbStartup, fbNet, fbFiles, fbEcran, fbShell, noteFeedback]) {
    setFb(node, "", "");
  }
  for (const box of [tbProcs, tbSvc, tbStartup, tbNet, tbFiles, infoBody]) box.replaceChildren();
  filesReceived.hidden = true;
  filesReceived.replaceChildren();
  setModalFeedback("", "");
  updateModalSub();
  showClientModal();
  setPane("main");
  loadNote();
  loadAudit();
}

/* Fenêtre pour tous les clients cochés : message groupé et reconnexion. */
function openGroupModal() {
  const targets = clients.filter((c) => c.status !== "offline" && selectedIds.has(c.id));
  if (targets.length === 0) return;
  if (targets.length === 1) {
    openClientModal(targets[0].id);
    return;
  }
  activeIds = targets.map((c) => c.id);
  singleId = null;
  modalTabs.hidden = true;
  clientModalTitle.textContent = `${targets.length} clients sélectionnés`;
  clientModalSub.textContent = targets.map((c) => c.name || "Client sans nom").join(" · ");
  clientReconnect.disabled = false;
  clientUpdate.disabled = true;
  setModalFeedback("", "");
  showClientModal();
  setPane("main");
}

function closeClientModal() {
  if (screenOn && singleId) sendOrder({ action: "screen", state: "stop" }, null, "");
  screenOn = false;
  clientModal.hidden = true;
  document.body.classList.remove("modal-open");
  activeIds = [];
  singleId = null;
  setModalFeedback("", "");
}

clientMenuOpen.addEventListener("click", () => {
  const id = menuClientId;
  hideClientMenu();
  if (id) openClientModal(id);
});

clientModalX.addEventListener("click", closeClientModal);
clientModalClose.addEventListener("click", closeClientModal);

/* --------------------------- Ordres ------------------------------- */

async function sendOrder(body, fb, pendingText) {
  const ids = activeIds.slice();
  if (ids.length === 0) return null;
  if (fb) setFb(fb, pendingText || "Demande envoyée…", "");
  try {
    const res = await fetch("/api/client/command", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ids, ...body }),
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
    loadAudit();
    return data;
  } catch {
    if (fb) setFb(fb, "Serveur injoignable.", "err");
    return null;
  }
}

async function sendMessageToClient() {
  const ids = activeIds.slice();
  if (ids.length === 0) return;
  const text = msgText.value.trim();
  if (!text) {
    setMsgFeedback("Écris un message.", "err");
    msgText.focus();
    return;
  }
  msgSend.disabled = true;
  setMsgFeedback("Envoi…", "");
  try {
    const res = await fetch("/api/client/command", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ids, action: "message", text }),
    });
    let data = null;
    try {
      data = await res.json();
    } catch {
      /* réponse illisible */
    }
    if (!res.ok || !data || !data.ok) {
      setMsgFeedback((data && data.error) || "Envoi impossible.", "err");
      return;
    }
    const sent = Array.isArray(data.sent) ? data.sent.length : ids.length;
    const offline = Array.isArray(data.offline) ? data.offline.length : 0;
    let feedback = sent > 1 ? `Message envoyé à ${sent} clients.` : "Message envoyé.";
    if (offline > 0) {
      feedback += ` ${offline} client${offline > 1 ? "s" : ""} hors ligne, non prévenu${offline > 1 ? "s" : ""}.`;
    }
    setMsgFeedback(feedback, sent > 0 ? "ok" : "err");
    msgText.value = "";
    loadAudit();
  } catch {
    setMsgFeedback("Serveur injoignable.", "err");
  } finally {
    msgSend.disabled = false;
  }
}

msgSend.addEventListener("click", sendMessageToClient);

/* --------------------------- Onglets ------------------------------ */

function setPane(name) {
  if (!singleId && name !== "main") name = "main";
  activePane = name;
  for (const button of modalTabButtons) {
    button.classList.toggle("active", button.dataset.pane === name);
  }
  for (const pane of modalPanes) {
    pane.classList.toggle("active", pane.id === "pane-" + name);
  }
  refreshPane(name);
}

function refreshPane(name) {
  if (!singleId) return;
  if (name === "systeme") {
    loadInfo();
    updateMonitor();
  } else if (name === "processus") {
    loadProcs();
    requestCollect("procs", fbProcs);
  } else if (name === "services") {
    loadSvc();
    requestCollect("svc", fbSvc);
  } else if (name === "demarrage") {
    loadStartup();
    requestCollect("startup", fbStartup);
  } else if (name === "reseau") {
    loadNet();
    requestCollect("net", fbNet);
  } else if (name === "fichiers") {
    loadFiles();
    openFolder();
  }
  else if (name === "terminal") loadShell();
  else if (name === "notes") loadNote();
  else if (name === "journal") loadAudit();
}

for (const button of modalTabButtons) {
  button.addEventListener("click", () => setPane(button.dataset.pane));
}

/* ------------------------ Rapports du client ---------------------- */

function reportUrl(kind) {
  return `/api/client/report?id=${encodeURIComponent(singleId)}&kind=${encodeURIComponent(kind)}`;
}

async function fetchReport(kind) {
  if (!singleId) return null;
  try {
    const res = await fetch(reportUrl(kind), { cache: "no-store" });
    if (!res.ok) return null;
    return await res.text();
  } catch {
    return null;
  }
}

function requestCollect(kind, fb, extra) {
  if (!singleId) return;
  sendOrder({ action: "collect", kind, ...(extra || {}) }, fb, "Demande envoyée. Réponse dans quelques secondes…").then(
    (data) => {
      if (!data) return;
      clearTimeout(collectTimers[kind]);
      collectTimers[kind] = setTimeout(() => {
        if (singleId) setFb(fb, "Pas de réponse du client (hors ligne ?).", "err");
      }, 12000);
    }
  );
}

for (const button of document.querySelectorAll("#client-modal [data-collect]")) {
  button.addEventListener("click", () => {
    requestCollect(button.dataset.collect, document.getElementById(button.dataset.fb));
  });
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

async function loadInfo() {
  const text = await fetchReport("info");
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
  infoBody.replaceChildren();
  if (!rows.length) {
    const tr = document.createElement("tr");
    tr.className = "empty";
    const td = document.createElement("td");
    td.colSpan = 2;
    td.textContent = "Aucune information reçue pour l’instant.";
    tr.append(td);
    infoBody.append(tr);
    return;
  }
  for (const [label, value] of rows) {
    const tr = document.createElement("tr");
    tr.append(el("td", label), el("td", value));
    infoBody.append(tr);
  }
}

function updateMonitor() {
  const client = modalClient();
  if (!client) return;
  const cpu = typeof client.cpuPercent === "number" ? client.cpuPercent : null;
  const memPct =
    typeof client.memUsedMb === "number" && client.memTotalMb > 0
      ? Math.round((client.memUsedMb / client.memTotalMb) * 100)
      : null;
  meterCpu.style.width = `${cpu == null ? 0 : Math.max(0, Math.min(100, cpu))}%`;
  meterCpuVal.textContent = cpu == null ? "—" : `${cpu} %`;
  meterMem.style.width = `${memPct == null ? 0 : memPct}%`;
  meterMemVal.textContent =
    memPct == null ? "—" : `${client.memUsedMb} / ${client.memTotalMb} Mo (${memPct} %)`;
  drawMonitor();
}

function drawMonitor() {
  if (!monitorCanvas || !monitorCanvas.getContext) return;
  const ctx = monitorCanvas.getContext("2d");
  if (!ctx) return;
  const w = monitorCanvas.width;
  const h = monitorCanvas.height;
  ctx.clearRect(0, 0, w, h);
  ctx.strokeStyle = "rgba(255,255,255,0.07)";
  ctx.lineWidth = 1;
  for (let i = 1; i < 4; i++) {
    const y = Math.round((h * i) / 4) + 0.5;
    ctx.beginPath();
    ctx.moveTo(0, y);
    ctx.lineTo(w, y);
    ctx.stroke();
  }
  const history = monitorHistory.get(singleId) || [];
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
  plot("cpu", "#6b9dff");
  plot("mem", "#3ad29f");
}

/* ---- Listes en lecture seule ---- */

async function loadProcs() {
  const text = await fetchReport("procs");
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const i = line.indexOf("\t");
      if (i <= 0) continue;
      rows.push([line.slice(0, i), line.slice(i + 1)]);
    }
  }
  rows.sort((a, b) => a[1].localeCompare(b[1]) || Number(a[0]) - Number(b[0]));
  fillRows(tbProcs, rows, 2, "Aucune donnée reçue pour l’instant.");
}

async function loadSvc() {
  const text = await fetchReport("svc");
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 3) continue;
      const wrap = document.createElement("div");
      wrap.append(el("span", p[1]));
      wrap.append(el("span", p[2], "sub"));
      rows.push([p[0], wrap]);
    }
  }
  rows.sort((a, b) => a[1].textContent.localeCompare(b[1].textContent));
  fillRows(tbSvc, rows, 2, "Aucune donnée reçue pour l’instant.");
}

async function loadStartup() {
  const text = await fetchReport("startup");
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 3) continue;
      rows.push([p[0], p[1], p[2]]);
    }
  }
  fillRows(tbStartup, rows, 3, "Aucun programme trouvé ou aucune donnée reçue.");
}

async function loadNet() {
  const text = await fetchReport("net");
  const rows = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p.length < 6) continue;
      rows.push([p[0], p[1], p[2], p[3], p[4], p[5]]);
    }
  }
  fillRows(tbNet, rows, 6, "Aucune connexion ou aucune donnée reçue.");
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

function openFolder() {
  requestCollect("files", fbFiles, { path: filesPath });
}

async function loadFiles() {
  const text = await fetchReport("files");
  currentFiles = [];
  if (text) {
    for (const line of text.split("\n")) {
      const p = line.split("\t");
      if (p[0] === "D" && p[1]) currentFiles.push({ type: "d", name: p[1] });
      else if (p[0] === "F" && p[1]) {
        currentFiles.push({ type: "f", name: p[1], size: Number(p[2]) || 0, date: p[3] || "" });
      } else if (p[0] === "E") currentFiles.push({ type: "e", text: p.slice(1).join("\t") || "Dossier illisible." });
    }
  }
  renderFiles();
}

function renderFiles() {
  const rows = [];
  const root = /^[A-Za-z]:\\?$/.test(filesPath);
  if (!root && filesPath) {
    const up = document.createElement("button");
    up.type = "button";
    up.className = "link-btn";
    up.textContent = ".. (dossier parent)";
    up.addEventListener("click", () => {
      filesPath = parentPath(filesPath);
      filesPathInput.value = filesPath;
      openFolder();
    });
    rows.push([up, "", "", ""]);
  }
  for (const entry of currentFiles) {
    if (entry.type === "e") {
      rows.push([entry.text, "", "", ""]);
      continue;
    }
    if (entry.type === "d") {
      const link = document.createElement("button");
      link.type = "button";
      link.className = "link-btn";
      link.textContent = entry.name;
      link.addEventListener("click", () => {
        filesPath = joinPath(filesPath, entry.name);
        filesPathInput.value = filesPath;
        openFolder();
      });
      rows.push([link, "Dossier", "", ""]);
    } else {
      const dl = document.createElement("button");
      dl.type = "button";
      dl.className = "mini-btn";
      dl.textContent = "Télécharger";
      dl.addEventListener("click", () => {
        sendOrder(
          { action: "fileget", path: joinPath(filesPath, entry.name) },
          fbFiles,
          "Téléchargement demandé. La personne au poste doit accepter…"
        );
      });
      rows.push([entry.name, formatSize(entry.size), entry.date || "—", dl]);
    }
  }
  fillRows(tbFiles, rows, 4, "Dossier vide ou aucune donnée reçue.");
  renderReceived();
}

function renderReceived() {
  filesReceived.replaceChildren();
  filesReceived.hidden = !lastFile;
  if (!lastFile) return;
  const link = document.createElement("a");
  link.href = `${reportUrl("file")}&t=${Date.now()}`;
  link.download = lastFile.name;
  link.textContent = lastFile.name;
  filesReceived.append("Fichier reçu : ", link, ` (${formatSize(lastFile.size)})`);
}

filesOpen.addEventListener("click", () => {
  if (!singleId) return;
  filesPath = filesPathInput.value.trim() || "C:\\";
  filesPathInput.value = filesPath;
  openFolder();
});

filesPathInput.addEventListener("keydown", (event) => {
  if (event.key === "Enter") {
    event.preventDefault();
    filesOpen.click();
  }
});

filesSend.addEventListener("click", async () => {
  if (!singleId) return;
  const file = filesUpload.files && filesUpload.files[0];
  if (!file) {
    setFb(fbFiles, "Choisis un fichier à envoyer.", "err");
    return;
  }
  if (file.size > 3 * 1024 * 1024) {
    setFb(fbFiles, "Fichier trop grand (max 3 Mo).", "err");
    return;
  }
  setFb(fbFiles, "Envoi du fichier au serveur…", "");
  try {
    const res = await fetch(
      `/api/client/fileput?id=${encodeURIComponent(singleId)}&dir=${encodeURIComponent(filesPath)}&name=${encodeURIComponent(file.name)}`,
      {
        method: "POST",
        headers: { "Content-Type": "application/octet-stream" },
        body: file,
      }
    );
    const data = await res.json().catch(() => null);
    if (!res.ok || !data || !data.ok) {
      setFb(fbFiles, (data && data.error) || "Envoi impossible.", "err");
      return;
    }
    filesUpload.value = "";
    setFb(fbFiles, `Fichier proposé : ${data.path}. La personne au poste doit accepter.`, "ok");
    loadAudit();
  } catch {
    setFb(fbFiles, "Serveur injoignable.", "err");
  }
});

/* ---- Écran (image seule, avec accord au poste) ---- */

function updateScreenImage() {
  if (!singleId) return;
  screenImg.src = `${reportUrl("screen")}&t=${Date.now()}`;
  screenImg.hidden = false;
  setFb(fbEcran, "Image reçue. Mise à jour automatique (1 image par seconde).", "ok");
}

screenStart.addEventListener("click", () => {
  if (!singleId) return;
  screenOn = true;
  sendOrder({ action: "screen", state: "start" }, fbEcran, "Demande envoyée. La personne au poste doit accepter…");
});

screenStop.addEventListener("click", () => {
  if (!singleId) return;
  screenOn = false;
  sendOrder({ action: "screen", state: "stop" }, fbEcran, "Arrêt demandé…");
});

/* ---- Terminal (commandes avec accord au poste) ---- */

async function loadShell() {
  const text = await fetchReport("shell");
  shellOut.textContent = text || "";
}

function runShell() {
  if (!singleId) return;
  const cmd = shellCmd.value.trim();
  if (!cmd) {
    setFb(fbShell, "Écris une commande.", "err");
    shellCmd.focus();
    return;
  }
  sendOrder({ action: "shell", text: cmd }, fbShell, "Commande envoyée. La personne au poste doit accepter…");
}

shellRun.addEventListener("click", runShell);
shellCmd.addEventListener("keydown", (event) => {
  if (event.key === "Enter") {
    event.preventDefault();
    runShell();
  }
});

/* ---- Notes internes ---- */

async function loadNote() {
  if (!singleId) return;
  try {
    const res = await fetch(`/api/client/note?id=${encodeURIComponent(singleId)}`, { cache: "no-store" });
    const data = await res.json();
    if (singleId && data && typeof data.note === "string") noteText.value = data.note;
  } catch {
    /* note indisponible */
  }
}

noteSave.addEventListener("click", async () => {
  if (!singleId) return;
  setFb(noteFeedback, "Enregistrement…", "");
  try {
    const res = await fetch("/api/client/note", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ id: singleId, text: noteText.value }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok || !data || !data.ok) {
      setFb(noteFeedback, (data && data.error) || "Enregistrement impossible.", "err");
      return;
    }
    setFb(noteFeedback, "Note enregistrée.", "ok");
  } catch {
    setFb(noteFeedback, "Serveur injoignable.", "err");
  }
});

/* ---- Journal des actions du client ---- */

async function loadAudit() {
  if (!singleId) return;
  try {
    const res = await fetch(`/api/client/audit?id=${encodeURIComponent(singleId)}`, { cache: "no-store" });
    const data = await res.json();
    const entries = data && Array.isArray(data.entries) ? data.entries : [];
    auditList.replaceChildren();
    if (!entries.length) {
      const li = document.createElement("li");
      li.textContent = "Aucune action pour ce client.";
      auditList.append(li);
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
      auditList.append(li);
    }
  } catch {
    auditList.replaceChildren();
    const li = document.createElement("li");
    li.textContent = "Journal indisponible.";
    auditList.append(li);
  }
}

/* ---- Réactions aux messages du serveur ---- */

function onReport(msg) {
  if (!singleId || msg.id !== singleId || activeIds.length !== 1) return;
  clearTimeout(collectTimers[msg.kind]);
  if (msg.kind === "file") {
    lastFile = { name: msg.name || "fichier", size: msg.size || 0 };
    if (activePane === "fichiers") renderReceived();
    setFb(fbFiles, `Fichier reçu : ${lastFile.name} (${formatSize(lastFile.size)}).`, "ok");
  } else if (msg.kind === "notice") {
    handleNotice();
  } else if (msg.kind === "screen") {
    if (activePane === "ecran" && screenOn) updateScreenImage();
  } else if (msg.kind === "shell") {
    if (activePane === "terminal") {
      loadShell();
      setFb(fbShell, "Commande terminée.", "ok");
    }
  } else if (msg.kind === "info") {
    if (activePane === "systeme") loadInfo();
  } else if (msg.kind === "procs") {
    if (activePane === "processus") {
      loadProcs();
      setFb(fbProcs, "", "");
    }
  } else if (msg.kind === "svc") {
    if (activePane === "services") {
      loadSvc();
      setFb(fbSvc, "", "");
    }
  } else if (msg.kind === "startup") {
    if (activePane === "demarrage") {
      loadStartup();
      setFb(fbStartup, "", "");
    }
  } else if (msg.kind === "net") {
    if (activePane === "reseau") {
      loadNet();
      setFb(fbNet, "", "");
    }
  } else if (msg.kind === "files") {
    if (activePane === "fichiers") {
      loadFiles();
      setFb(fbFiles, "", "");
    }
  }
  if (msg.kind !== "screen" && msg.kind !== "notice") loadAudit();
}

async function handleNotice() {
  const text = await fetchReport("notice");
  if (!text) return;
  const bad = /refus|arrêt|impossible|invalide|incomplète|illisible|trop grand/i.test(text);
  setModalFeedback(text, bad ? "err" : "ok");
  loadAudit();
  if (/écran/i.test(text) && /refus|arrêt/i.test(text)) {
    screenOn = false;
    setFb(fbEcran, text, "err");
    screenImg.hidden = true;
  }
  if (/commande/i.test(text)) {
    if (bad) setFb(fbShell, text, "err");
    if (activePane === "terminal") loadShell();
  }
  if (/fichier|lecture|écriture/i.test(text) && bad) setFb(fbFiles, text, "err");
}

/* ---- Boutons d'en-tête ---- */

clientReconnect.addEventListener("click", () => {
  sendOrder({ action: "reconnect" }, null, "").then((data) => {
    if (data) setModalFeedback("Demande de reconnexion envoyée.", "ok");
  });
});

clientUpdate.addEventListener("click", () => {
  if (!singleId) return;
  const ok = window.confirm(
    "Mettre à jour le client ?\n\nLa mise à jour est signée et vérifiée. La personne au poste devra accepter ; le client redémarre ensuite."
  );
  if (!ok) return;
  sendOrder({ action: "update" }, null, "").then((data) => {
    if (data) {
      setModalFeedback("Demande de mise à jour envoyée. La personne au poste doit accepter.", "ok");
    }
  });
});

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

// Double-clic sur une ligne : ouvre la fenêtre de ce client.
tbody.addEventListener("dblclick", (event) => {
  if (event.target.closest(".check")) return;
  const row = event.target.closest("tr[data-id]");
  if (row) openClientModal(row.dataset.id);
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
