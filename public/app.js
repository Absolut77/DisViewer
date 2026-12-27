const STATUS_LABELS = {
  standby: "En attente",
  offline: "Hors ligne",
};
const STATUS_CLASS = {
  standby: "standby",
  offline: "offline",
};

const liveEl = document.getElementById("live");
const liveText = document.getElementById("live-text");
const summaryEl = document.getElementById("summary");
const tableEl = document.getElementById("clients-table");
const tbody = document.getElementById("clients-body");
const emptyEl = document.getElementById("empty");
const cmdEl = document.getElementById("cmd-example");

cmdEl.textContent = `disviewer-client -server ${location.origin}`;

let clients = [];

function setLive(ok, text) {
  liveEl.classList.toggle("on", ok);
  liveText.textContent = text;
}

function formatDuration(seconds) {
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

function buildRow(client, now) {
  const tr = document.createElement("tr");

  const tdClient = document.createElement("td");
  tdClient.append(
    el("strong", client.name || "Client sans nom"),
    el("span", `#${client.id}`, "id")
  );

  const tdStatus = document.createElement("td");
  tdStatus.append(
    el(
      "span",
      STATUS_LABELS[client.status] || client.status,
      `badge ${STATUS_CLASS[client.status] || ""}`
    )
  );

  const tdOs = document.createElement("td");
  tdOs.textContent = client.os && client.os !== "inconnu" ? `${client.os}/${client.arch}` : "—";

  const tdIp = document.createElement("td");
  tdIp.textContent = client.ip || "—";

  const tdSince = document.createElement("td");
  tdSince.textContent = formatConnection(client, now);

  tr.append(tdClient, tdStatus, tdOs, tdIp, tdSince);
  return tr;
}

function render() {
  const now = Date.now();
  const online = clients.filter((c) => c.status !== "offline").length;
  const offline = clients.length - online;

  if (clients.length === 0) {
    summaryEl.textContent = "Aucun client connecté";
  } else {
    const parts = [`${online} client${online > 1 ? "s" : ""} connecté${online > 1 ? "s" : ""}`];
    if (offline > 0) parts.push(`${offline} hors ligne`);
    summaryEl.textContent = parts.join(" · ");
  }

  tableEl.hidden = clients.length === 0;
  emptyEl.hidden = clients.length > 0;

  tbody.replaceChildren();
  for (const client of clients) {
    tbody.append(buildRow(client, now));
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
      render();
    }
  };

  source.onerror = () => setLive(false, "Reconnexion…");
}

connect();
setInterval(render, 1000);
