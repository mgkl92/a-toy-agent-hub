"use strict";

const state = {
  socket: null,
  reconnectDelayMs: 1000,
  maxActivityItems: 200,
  filters: { q: "", machine_id: "", session_id: "", task_id: "" },
  activityRefreshScheduled: false,
};

function el(id) {
  return document.getElementById(id);
}

function setConnectionStatus(text, kind) {
  const pill = el("connection");
  pill.textContent = text;
  pill.className = "pill" + (kind ? " " + kind : "");
}

function showLogin(message) {
  el("login-panel").hidden = false;
  el("dashboard").hidden = true;
  el("login-error").textContent = message || "";
}

function showDashboard() {
  el("login-panel").hidden = true;
  el("dashboard").hidden = false;
}

async function api(path, options = {}) {
  return fetch(path, { credentials: "same-origin", ...options });
}

async function fetchJson(path) {
  const response = await api(path);
  if (response.status === 401) {
    showLogin("");
    return null;
  }
  if (!response.ok) {
    throw new Error("request failed: " + path + " (" + response.status + ")");
  }
  return response.json();
}

function textCell(value) {
  const td = document.createElement("td");
  td.textContent = value === null || value === undefined ? "" : String(value);
  return td;
}

function formatTime(ms) {
  if (ms === null || ms === undefined) {
    return "-";
  }
  return new Date(ms).toLocaleTimeString();
}

function renderMachines(machines) {
  const body = el("machines-body");
  body.replaceChildren();
  if (!machines.length) {
    const row = document.createElement("tr");
    const cell = textCell("No machines connected yet.");
    cell.colSpan = 6;
    cell.className = "placeholder";
    row.append(cell);
    body.append(row);
    return;
  }
  for (const machine of machines) {
    const row = document.createElement("tr");
    const stateText = machine.revoked
      ? "revoked"
      : machine.online
        ? "online"
        : "offline";
    const actionCell = document.createElement("td");
    if (machine.revoked) {
      actionCell.textContent = "token revoked";
    } else {
      const button = document.createElement("button");
      button.type = "button";
      button.textContent = "Revoke";
      button.addEventListener("click", () => {
        revokeMachine(machine.machine_id);
      });
      actionCell.append(button);
    }
    row.append(
      textCell(machine.machine_id),
      textCell([machine.os, machine.arch].filter(Boolean).join(" / ")),
      textCell((machine.capabilities || []).join(", ")),
      textCell(formatTime(machine.last_seen_ms)),
      textCell(stateText),
      actionCell
    );
    body.append(row);
  }
}

async function revokeMachine(machineId) {
  try {
    const response = await api(
      "/api/machines/" + encodeURIComponent(machineId) + "/revoke",
      { method: "POST" }
    );
    if (!response.ok) {
      console.error("revoke failed: " + response.status);
      return;
    }
    await refreshMachines();
  } catch (error) {
    console.error(error);
  }
}

function describePayload(payload) {
  if (payload === null || payload === undefined) {
    return "";
  }
  const text = JSON.stringify(payload);
  return text.length > 160 ? text.slice(0, 157) + "..." : text;
}

function makeActivityItem(event) {
  const item = document.createElement("li");
  item.dataset.eventId = String(event.id);
  const meta = document.createElement("span");
  meta.className = "meta";
  meta.textContent =
    "[" + formatTime(event.received_at_ms) + "] " +
    event.machine_id + "/" + event.session_id +
    " #" + event.seq + " " + event.event_type + " ";
  const body = document.createElement("span");
  body.textContent = describePayload(event.payload);
  item.append(meta, body);
  return item;
}

function renderActivity(events) {
  const list = el("activity-list");
  list.replaceChildren();
  for (const event of events) {
    list.append(makeActivityItem(event));
  }
}

function prependActivityEvent(event) {
  const list = el("activity-list");
  if (list.querySelector('[data-event-id="' + String(event.id) + '"]')) {
    return;
  }
  list.prepend(makeActivityItem(event));
  while (list.children.length > state.maxActivityItems) {
    list.removeChild(list.lastChild);
  }
}

function renderSimplePanel(panelId, items, describe, emptyText) {
  const panel = el(panelId);
  panel.replaceChildren();
  if (!items.length) {
    panel.textContent = emptyText;
    panel.className = "placeholder";
    return;
  }
  panel.className = "";
  const list = document.createElement("ul");
  list.className = "feed";
  for (const item of items) {
    const entry = document.createElement("li");
    entry.textContent = describe(item);
    list.append(entry);
  }
  panel.append(list);
}

function hasActiveFilters() {
  const filters = state.filters;
  return Boolean(
    filters.q || filters.machine_id || filters.session_id || filters.task_id
  );
}

function activityUrl() {
  const params = new URLSearchParams();
  params.set("limit", String(state.maxActivityItems));
  for (const key of ["q", "machine_id", "session_id", "task_id"]) {
    if (state.filters[key]) {
      params.set(key, state.filters[key]);
    }
  }
  return "/api/events?" + params.toString();
}

async function refreshActivity() {
  const events = await fetchJson(activityUrl());
  if (events) {
    renderActivity(events);
  }
  return events;
}

async function refreshMachines() {
  const machines = await fetchJson("/api/machines");
  if (machines) {
    renderMachines(machines);
  }
}

async function refreshAll() {
  const [machines, events, tasks, leases, gates] = await Promise.all([
    fetchJson("/api/machines"),
    fetchJson(activityUrl()),
    fetchJson("/api/tasks"),
    fetchJson("/api/leases"),
    fetchJson("/api/gates"),
  ]);
  if (!machines) {
    return;
  }
  renderMachines(machines);
  renderActivity(events || []);
  renderSimplePanel(
    "tasks-panel",
    tasks || [],
    (task) => "#" + task.id + " " + task.title + " [" + task.state + "]",
    "No tasks yet."
  );
  renderSimplePanel(
    "leases-panel",
    leases || [],
    (lease) =>
      lease.holder_machine + " -> " + lease.repo + ":" + lease.path_glob +
      " (expires " + formatTime(lease.expires_at_ms) + ")",
    "No leases yet."
  );
  renderSimplePanel(
    "gates-panel",
    gates || [],
    (gate) =>
      "#" + gate.id + " " + gate.risk_reason + " [" + gate.state + "] " +
      gate.machine_id + "/" + gate.session_id,
    "No gates yet."
  );
}

function scheduleActivityRefresh() {
  if (state.activityRefreshScheduled) {
    return;
  }
  state.activityRefreshScheduled = true;
  window.setTimeout(() => {
    state.activityRefreshScheduled = false;
    refreshActivity().catch((error) => console.error(error));
  }, 100);
}

function handleNotification(message) {
  if (!message || typeof message !== "object") {
    return;
  }
  if (message.type === "machine") {
    refreshMachines();
  } else if (message.type === "event") {
    if (hasActiveFilters()) {
      scheduleActivityRefresh();
    } else {
      prependActivityEvent(message);
    }
  }
}

function connectWebSocket() {
  if (state.socket &&
      (state.socket.readyState === WebSocket.OPEN ||
       state.socket.readyState === WebSocket.CONNECTING)) {
    return;
  }
  const scheme = window.location.protocol === "https:" ? "wss:" : "ws:";
  const socket = new WebSocket(scheme + "//" + window.location.host + "/ws/ui");
  state.socket = socket;
  setConnectionStatus("connecting", "warn");

  socket.onopen = () => {
    state.reconnectDelayMs = 1000;
    setConnectionStatus("live", "ok");
    refreshAll().catch((error) => console.error(error));
  };
  socket.onmessage = (message) => {
    try {
      handleNotification(JSON.parse(message.data));
    } catch (error) {
      console.error(error);
    }
  };
  socket.onclose = () => {
    state.socket = null;
    setConnectionStatus("disconnected", "error");
    if (el("dashboard").hidden) {
      return;
    }
    const delay = state.reconnectDelayMs;
    state.reconnectDelayMs = Math.min(state.reconnectDelayMs * 2, 15000);
    window.setTimeout(() => {
      if (!el("dashboard").hidden) {
        connectWebSocket();
      }
    }, delay);
  };
  socket.onerror = () => {
    socket.close();
  };
}

async function handleSubmitLogin(event) {
  event.preventDefault();
  const token = el("token-input").value;
  const response = await api("/api/login", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ token }),
  });
  if (!response.ok) {
    showLogin("Login failed: " + response.status);
    return;
  }
  el("token-input").value = "";
  showDashboard();
  await refreshAll();
  connectWebSocket();
}

function handleActivityFilterSubmit(event) {
  event.preventDefault();
  state.filters = {
    q: el("filter-q").value.trim(),
    machine_id: el("filter-machine").value.trim(),
    session_id: el("filter-session").value.trim(),
    task_id: el("filter-task").value.trim(),
  };
  refreshActivity().catch((error) => console.error(error));
}

async function boot() {
  el("login-form").addEventListener("submit", handleSubmitLogin);
  el("activity-filter-form").addEventListener(
    "submit",
    handleActivityFilterSubmit
  );
  try {
    const machines = await fetchJson("/api/machines");
    if (!machines) {
      return;
    }
    showDashboard();
    await refreshAll();
    connectWebSocket();
  } catch (error) {
    showLogin("Failed to reach hub: " + error.message);
  }
}

boot();
