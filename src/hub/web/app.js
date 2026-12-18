"use strict";

const state = {
  socket: null,
  reconnectDelayMs: 1000,
  maxActivityItems: 200,
  filters: { q: "", machine_id: "", session_id: "", task_id: "" },
  activityRefreshScheduled: false,
  ledgerRefreshScheduled: false,
  alertsRefreshScheduled: false,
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
  showActionError("");
}

function showActionError(message) {
  const banner = el("action-error");
  banner.textContent = message || "";
  banner.hidden = !message;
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

function appendMeta(parent, text) {
  const meta = document.createElement("div");
  meta.className = "card-meta";
  meta.textContent = text;
  parent.append(meta);
}

function renderLedgerList(panelId, items, emptyText, buildItem) {
  const panel = el(panelId);
  panel.replaceChildren();
  if (!items.length) {
    panel.textContent = emptyText;
    panel.className = "placeholder";
    return;
  }
  panel.className = "";
  const list = document.createElement("ul");
  list.className = "card-list";
  for (const item of items) {
    const entry = document.createElement("li");
    buildItem(entry, item);
    list.append(entry);
  }
  panel.append(list);
}

function addAction(entry, label, className, handler) {
  let actions = entry.querySelector(".card-actions");
  if (!actions) {
    actions = document.createElement("div");
    actions.className = "card-actions";
    entry.append(actions);
  }
  const button = document.createElement("button");
  button.type = "button";
  button.textContent = label;
  if (className) {
    button.className = className;
  }
  button.addEventListener("click", () => {
    Promise.resolve(handler()).catch((error) => console.error(error));
  });
  actions.append(button);
}

async function postJson(path, body) {
  const options = { method: "POST" };
  if (body !== null && body !== undefined) {
    options.headers = { "Content-Type": "application/json" };
    options.body = JSON.stringify(body);
  }
  let response;
  try {
    response = await api(path, options);
  } catch (error) {
    showActionError("Request failed: " + error.message);
    return false;
  }
  if (response.status === 401) {
    showLogin("Session expired; sign in again.");
    return false;
  }
  if (!response.ok) {
    let message = "request failed (" + response.status + ")";
    try {
      const payload = await response.json();
      if (payload && payload.message) {
        message = payload.message;
      } else if (payload && payload.error) {
        message = payload.error;
      }
    } catch (error) {
      console.error(error);
    }
    showActionError(message);
    console.error("action failed: " + path + ": " + message);
    return false;
  }
  showActionError("");
  return true;
}

function renderTasks(tasks) {
  renderLedgerList("tasks-panel", tasks, "No tasks yet.", (entry, task) => {
    const title = document.createElement("div");
    title.className = "card-title";
    title.textContent =
      "#" + task.id + " " + task.title + " [" + task.state + "]";
    entry.append(title);
    const owner = task.owner_machine
      ? task.owner_machine +
        (task.owner_session ? "/" + task.owner_session : "")
      : "-";
    appendMeta(
      entry,
      "repo " + task.repo + " @ " + task.base_ref +
        " · owner " + owner + " · branch " + (task.branch || "-")
    );
    appendMeta(
      entry,
      "caps: " +
        ((task.required_capabilities || []).join(", ") || "-") +
        " · scope: " + ((task.path_scope || []).join(", ") || "-")
    );
    if (!["done", "failed", "cancelled"].includes(task.state)) {
      addAction(entry, "Cancel", "secondary", async () => {
        if (await postJson("/api/tasks/" + task.id + "/cancel")) {
          await refreshLedgerPanels();
        }
      });
    }
  });
}

function renderLeases(leases) {
  renderLedgerList("leases-panel", leases, "No leases yet.", (entry, lease) => {
    const title = document.createElement("div");
    title.className = "card-title";
    title.textContent =
      "#" + lease.id + " " + lease.holder_machine + " -> " +
      lease.repo + ":" + lease.path_glob + " [" + lease.state + "]";
    entry.append(title);
    appendMeta(
      entry,
      "task #" + lease.task_id +
        (lease.holder_session ? " / " + lease.holder_session : "") +
        " · expires " + formatTime(lease.expires_at_ms)
    );
    if (lease.state === "active") {
      addAction(entry, "Revoke", "secondary", async () => {
        if (await postJson("/api/leases/" + lease.id + "/revoke")) {
          await refreshLedgerPanels();
        }
      });
    }
  });
}

function renderGates(gates) {
  renderLedgerList("gates-panel", gates, "No gates yet.", (entry, gate) => {
    const title = document.createElement("div");
    title.className = "card-title";
    title.textContent =
      "#" + gate.id + " " + gate.risk_reason + " [" + gate.state + "]";
    entry.append(title);
    appendMeta(
      entry,
      "task #" + gate.task_id + " · " + gate.machine_id + "/" +
        (gate.session_id || "-") +
        (gate.decided_by ? " · decided by " + gate.decided_by : "")
    );
    const operation = document.createElement("pre");
    operation.className = "code";
    operation.textContent = JSON.stringify(gate.operation, null, 2);
    entry.append(operation);
    if (gate.state === "pending") {
      addAction(entry, "Approve", "approve", async () => {
        if (await postJson("/api/gates/" + gate.id + "/approve")) {
          await refreshLedgerPanels();
        }
      });
      addAction(entry, "Deny", "deny", async () => {
        if (await postJson("/api/gates/" + gate.id + "/deny")) {
          await refreshLedgerPanels();
        }
      });
    }
  });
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

function makeAlertItem(alert) {
  const item = document.createElement("li");
  item.dataset.alertId = String(alert.id);
  item.className = "alert-item alert-" + alert.state;
  const meta = document.createElement("span");
  meta.className = "meta";
  const target = [alert.machine_id, alert.session_id]
    .filter(Boolean)
    .join("/");
  meta.textContent =
    "[" + alert.state + "] " + alert.type + " #" + alert.id +
    (target ? " " + target : "") +
    (alert.task_id ? " task#" + alert.task_id : "") +
    (alert.branch ? " " + alert.branch : "") + " ";
  const body = document.createElement("span");
  body.textContent =
    alert.message + " (x" + alert.trigger_count + ") " +
    describePayload(alert.details);
  item.append(meta, body);
  return item;
}

function renderAlerts(alerts) {
  const list = el("alerts-list");
  list.replaceChildren();
  if (!alerts.length) {
    const placeholder = document.createElement("li");
    placeholder.className = "placeholder";
    placeholder.textContent = "No alerts yet.";
    list.append(placeholder);
    return;
  }
  for (const alert of alerts) {
    list.append(makeAlertItem(alert));
  }
}

async function refreshAlerts() {
  const alerts = await fetchJson("/api/alerts");
  if (alerts) {
    renderAlerts(alerts);
  }
  return alerts;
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

async function refreshLedgerPanels() {
  const [tasks, leases, gates] = await Promise.all([
    fetchJson("/api/tasks"),
    fetchJson("/api/leases"),
    fetchJson("/api/gates"),
  ]);
  if (tasks) {
    renderTasks(tasks);
  }
  if (leases) {
    renderLeases(leases);
  }
  if (gates) {
    renderGates(gates);
  }
}

async function refreshAll() {
  const [machines, events, alerts] = await Promise.all([
    fetchJson("/api/machines"),
    fetchJson(activityUrl()),
    fetchJson("/api/alerts"),
  ]);
  if (!machines) {
    return;
  }
  renderMachines(machines);
  renderActivity(events || []);
  renderAlerts(alerts || []);
  await refreshLedgerPanels();
}

function scheduleAlertsRefresh() {
  if (state.alertsRefreshScheduled) {
    return;
  }
  state.alertsRefreshScheduled = true;
  window.setTimeout(() => {
    state.alertsRefreshScheduled = false;
    refreshAlerts().catch((error) => console.error(error));
  }, 100);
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

function scheduleLedgerRefresh() {
  if (state.ledgerRefreshScheduled) {
    return;
  }
  state.ledgerRefreshScheduled = true;
  window.setTimeout(() => {
    state.ledgerRefreshScheduled = false;
    refreshLedgerPanels().catch((error) => console.error(error));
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
  } else if (
    message.type === "task" ||
    message.type === "lease" ||
    message.type === "gate"
  ) {
    scheduleLedgerRefresh();
  } else if (message.type === "alert") {
    scheduleAlertsRefresh();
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

function parseCommaList(text) {
  return text
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean);
}

async function handleCreateTask(event) {
  event.preventDefault();
  const task = {
    title: el("task-title").value.trim(),
    goal: el("task-goal").value.trim(),
    repo: el("task-repo").value.trim(),
    base_ref: el("task-base-ref").value.trim(),
    required_capabilities: parseCommaList(el("task-capabilities").value),
    path_scope: parseCommaList(el("task-scope").value),
  };
  if (await postJson("/api/tasks", task)) {
    el("create-task-form").reset();
    await refreshLedgerPanels();
  }
}

async function boot() {
  el("login-form").addEventListener("submit", handleSubmitLogin);
  el("activity-filter-form").addEventListener(
    "submit",
    handleActivityFilterSubmit
  );
  el("create-task-form").addEventListener("submit", handleCreateTask);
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
