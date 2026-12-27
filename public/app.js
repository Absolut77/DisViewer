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
      render();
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
/* Clic droit sur un client : menu + fenetre du client                 */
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

let activeIds = [];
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
  msgText.focus();
}

/* Fenêtre d'un seul client (double-clic ou clic droit). */
function openClientModal(id) {
  const client = clients.find((c) => c.id === id);
  if (!client) return;
  activeIds = [id];
  clientModalTitle.textContent = client.name || "Client sans nom";
  const online = client.status !== "offline";
  clientModalSub.textContent = `#${client.id} · ${agentLabel(client)} · ${online ? "En attente" : "Hors ligne"}`;
  showClientModal();
}

/* Fenêtre pour tous les clients cochés. */
function openGroupModal() {
  const targets = clients.filter((c) => c.status !== "offline" && selectedIds.has(c.id));
  if (targets.length === 0) return;
  if (targets.length === 1) {
    openClientModal(targets[0].id);
    return;
  }
  activeIds = targets.map((c) => c.id);
  clientModalTitle.textContent = `${targets.length} clients sélectionnés`;
  clientModalSub.textContent = targets
    .map((c) => c.name || "Client sans nom")
    .join(" · ");
  showClientModal();
}

function closeClientModal() {
  clientModal.hidden = true;
  document.body.classList.remove("modal-open");
  activeIds = [];
}

clientMenuOpen.addEventListener("click", () => {
  const id = menuClientId;
  hideClientMenu();
  if (id) openClientModal(id);
});

clientModalX.addEventListener("click", closeClientModal);
clientModalClose.addEventListener("click", closeClientModal);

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
  } catch {
    setMsgFeedback("Serveur injoignable.", "err");
  } finally {
    msgSend.disabled = false;
  }
}

msgSend.addEventListener("click", sendMessageToClient);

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
