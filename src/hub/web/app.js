"use strict";

const state = {
  socket: null,
  reconnectDelayMs: 1000,
  maxActivityItems: 200,
  filters: { q: "", machine_id: "", session_id: "", task_id: "" },
  messageFilters: { state: "", machine: "", session: "", q: "" },
  alertFilters: { state: "", type: "", machine: "", session: "", q: "" },
  tasks: [],
  sessions: [],
  alerts: [],
  messages: [],
  selectedSession: null,
  highlightedTaskId: null,
  highlightedAlertId: null,
  activityRefreshScheduled: false,
  ledgerRefreshScheduled: false,
  alertsRefreshScheduled: false,
  sessionsRefreshScheduled: false,
  sessionEventsRefreshScheduled: false,
  checkpointsRefreshScheduled: false,
  messagesRefreshScheduled: false,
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

function showHandoffStatus(message) {
  const line = el("handoff-status");
  line.textContent = message || "";
  line.hidden = !message;
}

function showMessageStatus(message) {
  const line = el("message-status");
  if (!line) {
    return;
  }
  line.textContent = message || "";
}

function prefillMessageTarget() {
  const selected = state.selectedSession;
  if (!selected) {
    return;
  }
  el("message-target-machine").value = selected.machine_id;
  el("message-target-session").value = selected.session_id;
  showMessageStatus("");
  const body = el("message-body");
  if (typeof body.scrollIntoView === "function") {
    body.scrollIntoView({ block: "nearest" });
  }
  body.focus();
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
  const datalist = el("machine-id-list");
  datalist.replaceChildren();
  for (const machine of machines) {
    const option = document.createElement("option");
    option.value = machine.machine_id;
    datalist.append(option);
  }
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

function appendRelatedAlertButtons(container, alerts, label) {
  if (!alerts.length) {
    return;
  }
  const wrapper = document.createElement("div");
  wrapper.className = "related-alerts";
  const meta = document.createElement("span");
  meta.className = "card-meta";
  meta.textContent = label + " (" + alerts.length + "):";
  wrapper.append(meta);
  for (const alert of alerts) {
    const button = document.createElement("button");
    button.type = "button";
    button.className = "secondary";
    button.textContent =
      "#" + alert.id + " " + alert.type + " [" + alert.state + "]";
    button.title = alert.message || "";
    button.addEventListener("click", () => {
      locateAlert(alert.id);
    });
    wrapper.append(button);
  }
  container.append(wrapper);
}

function appendPullRequest(parent, pr) {
  const meta = document.createElement("div");
  meta.className = "card-meta";
  let text = "PR #" + pr.number + " [" + pr.state + "] ";
  if (pr.merged_at_ms) {
    text += "merged " + formatTime(pr.merged_at_ms) + " · ";
  }
  meta.append(document.createTextNode(text));
  if (/^https?:\/\//.test(pr.url || "")) {
    const link = document.createElement("a");
    link.href = pr.url;
    link.textContent = pr.url;
    link.target = "_blank";
    link.rel = "noopener noreferrer";
    meta.append(link);
  } else {
    meta.append(document.createTextNode(pr.url || "-"));
  }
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
    return null;
  }
  if (response.status === 401) {
    showLogin("Session expired; sign in again.");
    return null;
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
    return null;
  }
  showActionError("");
  const text = await response.text();
  if (!text) {
    return {};
  }
  try {
    return JSON.parse(text);
  } catch (error) {
    console.error(error);
    return {};
  }
}

function showAttachCode(taskId, code) {
  el("attach-code-label").textContent =
    "One-time attach code for task #" + taskId + ":";
  el("attach-code-value").textContent = code;
  el("attach-code-panel").hidden = false;
}

async function requestAttachCode(taskId) {
  const result = await postJson("/api/tasks/" + taskId + "/attach-code");
  if (!result) {
    return null;
  }
  showAttachCode(taskId, result.attach_code);
  showHandoffStatus("Rotated attach code for task #" + taskId + ".");
  return result.attach_code;
}

async function exportCheckpoint(taskId, systemPrompt) {
  const body = {};
  if (systemPrompt) {
    body.system_prompt = systemPrompt;
  }
  const result = await postJson("/api/tasks/" + taskId + "/checkpoint", body);
  if (!result) {
    return null;
  }
  const checkpointId = result.checkpoint ? result.checkpoint.id : "?";
  showHandoffStatus(
    "Exported checkpoint #" + checkpointId + " from task #" + taskId + "."
  );
  await refreshCheckpoints();
  return result;
}

function renderTasks(tasks) {
  renderLedgerList("tasks-panel", tasks, "No tasks yet.", (entry, task) => {
    entry.dataset.taskId = String(task.id);
    if (state.highlightedTaskId === task.id) {
      entry.classList.add("highlighted-task");
    }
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
        " · mode " + (task.execution_mode || "launch") +
        " · owner " + owner + " · branch " + (task.branch || "-")
    );
    appendMeta(
      entry,
      "caps: " +
        ((task.required_capabilities || []).join(", ") || "-") +
        " · scope: " + ((task.path_scope || []).join(", ") || "-")
    );
    if (task.execution_mode === "attach" && task.state === "pending") {
      addAction(entry, "New attach code", "secondary", async () => {
        await requestAttachCode(task.id);
      });
    }
    if (task.pull_request) {
      appendPullRequest(entry, task.pull_request);
      addAction(entry, "Refresh PR", "secondary", async () => {
        if (await postJson(
          "/api/tasks/" + task.id + "/pull-request/refresh"
        )) {
          await refreshLedgerPanels();
        }
      });
    } else if (task.branch) {
      addAction(entry, "Create PR", "secondary", async () => {
        if (await postJson("/api/tasks/" + task.id + "/pull-request")) {
          await refreshLedgerPanels();
        }
      });
    }
    if (task.owner_session) {
      addAction(entry, "Export checkpoint", "secondary", async () => {
        await exportCheckpoint(task.id, "");
      });
    }
    if (!["done", "failed", "cancelled"].includes(task.state)) {
      addAction(entry, "Cancel", "secondary", async () => {
        if (await postJson("/api/tasks/" + task.id + "/cancel")) {
          await refreshLedgerPanels();
        }
      });
    }
    const relatedAlerts = state.alerts.filter(
      (alert) => alert && alert.task_id === task.id
    );
    appendRelatedAlertButtons(entry, relatedAlerts, "Related alerts");
  });
}

function focusTask(taskId) {
  const numericId = Number(taskId);
  const id = Number.isFinite(numericId) ? numericId : taskId;
  state.highlightedTaskId = id;
  renderTasks(state.tasks);
  const target = el("tasks-panel").querySelector(
    '[data-task-id="' + String(id) + '"]'
  );
  if (target && typeof target.scrollIntoView === "function") {
    target.scrollIntoView({ block: "nearest" });
  }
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
  if (state.highlightedAlertId === alert.id) {
    item.classList.add("highlighted-alert");
  }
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
  if (alert.machine_id && alert.session_id) {
    addAction(item, "View session", "secondary", () => {
      selectSession(alert.machine_id, alert.session_id);
      const detail = el("session-detail");
      if (typeof detail.scrollIntoView === "function") {
        detail.scrollIntoView({ block: "nearest" });
      }
    });
  }
  if (alert.task_id) {
    addAction(item, "View task", "secondary", () => {
      focusTask(alert.task_id);
    });
  }
  return item;
}

function locateAlert(alertId) {
  const numericId = Number(alertId);
  state.highlightedAlertId = Number.isFinite(numericId) ? numericId : alertId;
  const list = el("alerts-list");
  for (const item of list.querySelectorAll(".alert-item")) {
    item.classList.remove("highlighted-alert");
  }
  const target = list.querySelector(
    '[data-alert-id="' + String(alertId) + '"]'
  );
  if (!target) {
    return;
  }
  target.classList.add("highlighted-alert");
  if (typeof target.scrollIntoView === "function") {
    target.scrollIntoView({ block: "nearest" });
  }
}

function matchesAlertFilters(alert, filters) {
  if (!alert || typeof alert !== "object") {
    return false;
  }
  if (filters.state && alert.state !== filters.state) {
    return false;
  }
  if (filters.type && alert.type !== filters.type) {
    return false;
  }
  const machine = String(alert.machine_id || "").toLowerCase();
  if (filters.machine && !machine.includes(filters.machine)) {
    return false;
  }
  const session = String(alert.session_id || "").toLowerCase();
  if (filters.session && !session.includes(filters.session)) {
    return false;
  }
  if (filters.q) {
    const details =
      alert.details === null || alert.details === undefined
        ? ""
        : JSON.stringify(alert.details) || "";
    const haystack = [
      alert.id,
      alert.type,
      alert.machine_id,
      alert.session_id,
      alert.task_id,
      alert.branch,
      alert.message,
      details,
    ]
      .map((value) =>
        value === null || value === undefined ? "" : String(value)
      )
      .join("\n")
      .toLowerCase();
    if (!haystack.includes(filters.q)) {
      return false;
    }
  }
  return true;
}

function applyAlertFilters() {
  state.alertFilters = {
    state: el("alert-filter-state").value,
    type: el("alert-filter-type").value,
    machine: el("alert-filter-machine").value.trim().toLowerCase(),
    session: el("alert-filter-session").value.trim().toLowerCase(),
    q: el("alert-filter-q").value.trim().toLowerCase(),
  };
  renderAlerts(state.alerts);
}

function clearAlertFilters() {
  el("alert-filter-state").value = "";
  el("alert-filter-type").value = "";
  el("alert-filter-machine").value = "";
  el("alert-filter-session").value = "";
  el("alert-filter-q").value = "";
  applyAlertFilters();
}

function renderAlerts(alerts) {
  state.alerts = Array.isArray(alerts) ? alerts : [];
  const filtered = state.alerts.filter((alert) =>
    matchesAlertFilters(alert, state.alertFilters)
  );
  const list = el("alerts-list");
  list.replaceChildren();
  if (!state.alerts.length) {
    const placeholder = document.createElement("li");
    placeholder.className = "placeholder";
    placeholder.textContent = "No alerts yet.";
    list.append(placeholder);
    return;
  }
  if (!filtered.length) {
    const placeholder = document.createElement("li");
    placeholder.className = "placeholder";
    placeholder.textContent = "No alerts match the current filters.";
    list.append(placeholder);
    return;
  }
  for (const alert of filtered) {
    list.append(makeAlertItem(alert));
  }
}

async function refreshAlerts() {
  const alerts = await fetchJson("/api/alerts");
  if (alerts) {
    renderAlerts(alerts);
    renderSessionDetailAlerts();
    renderTasks(state.tasks);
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

function taskForSession(session) {
  return (
    state.tasks.find(
      (task) =>
        task.owner_machine === session.machine_id &&
        task.owner_session === session.session_id
    ) || null
  );
}

function renderSessionTargetOptions() {
  const list = el("session-id-list");
  if (!list) {
    return;
  }
  list.replaceChildren();
  const seen = new Set();
  for (const session of state.sessions) {
    if (!session || !session.session_id || seen.has(session.session_id)) {
      continue;
    }
    seen.add(session.session_id);
    const option = document.createElement("option");
    option.value = session.session_id;
    option.label = session.machine_id || "";
    list.append(option);
  }
}

function renderSessions() {
  renderSessionTargetOptions();
  const panel = el("sessions-panel");
  panel.replaceChildren();
  if (!state.sessions.length) {
    panel.textContent = "No sessions yet.";
    panel.className = "placeholder";
    return;
  }
  panel.className = "";
  const table = document.createElement("table");
  const head = document.createElement("thead");
  const headRow = document.createElement("tr");
  for (const label of [
    "Session",
    "Machine",
    "Runtime / label",
    "State",
    "Last event",
    "Task",
    "",
  ]) {
    const th = document.createElement("th");
    th.textContent = label;
    headRow.append(th);
  }
  head.append(headRow);
  table.append(head);
  const body = document.createElement("tbody");
  for (const session of state.sessions) {
    const task = taskForSession(session);
    const selected =
      state.selectedSession !== null &&
      state.selectedSession.machine_id === session.machine_id &&
      state.selectedSession.session_id === session.session_id;
    const row = document.createElement("tr");
    if (selected) {
      row.className = "selected-session";
    }
    const runtimeLabel = [session.runtime, session.label]
      .filter(Boolean)
      .join(" / ");
    const actionCell = document.createElement("td");
    const button = document.createElement("button");
    button.type = "button";
    button.className = "secondary";
    button.textContent = selected ? "Viewing" : "Browse";
    button.addEventListener("click", () => {
      selectSession(session.machine_id, session.session_id);
    });
    actionCell.append(button);
    row.append(
      textCell(session.session_id),
      textCell(session.machine_id),
      textCell(runtimeLabel || "-"),
      textCell(session.state || "active"),
      textCell(formatTime(session.last_event_ms)),
      textCell(task ? "#" + task.id + " [" + task.state + "]" : "-"),
      actionCell
    );
    body.append(row);
  }
  table.append(body);
  panel.append(table);
}

function renderSessionEvents(events) {
  const list = el("session-events-list");
  list.replaceChildren();
  if (!events.length) {
    const item = document.createElement("li");
    item.className = "placeholder";
    item.textContent = "No events for this session.";
    list.append(item);
    return;
  }
  const ordered = events.slice().sort((left, right) => {
    const leftSeq = Number(left && left.seq) || 0;
    const rightSeq = Number(right && right.seq) || 0;
    return leftSeq - rightSeq;
  });
  for (const event of ordered) {
    list.append(makeActivityItem(event));
  }
}

function renderSessionDetailAlerts() {
  const container = el("session-detail-alerts");
  if (!container) {
    return;
  }
  container.replaceChildren();
  const selected = state.selectedSession;
  if (!selected) {
    return;
  }
  const related = state.alerts.filter(
    (alert) =>
      alert &&
      alert.machine_id === selected.machine_id &&
      alert.session_id === selected.session_id
  );
  if (!related.length) {
    const none = document.createElement("div");
    none.className = "card-meta";
    none.textContent = "Related alerts: none";
    container.append(none);
    return;
  }
  appendRelatedAlertButtons(container, related, "Related alerts");
}

function renderSessionDetail() {
  const detail = el("session-detail");
  const selected = state.selectedSession;
  if (!selected) {
    detail.hidden = true;
    el("session-events-list").replaceChildren();
    renderSessionDetailAlerts();
    return;
  }
  detail.hidden = false;
  const session = state.sessions.find(
    (item) =>
      item.machine_id === selected.machine_id &&
      item.session_id === selected.session_id
  );
  el("session-detail-title").textContent =
    selected.machine_id + "/" + selected.session_id;
  const metaParts = [];
  if (session) {
    metaParts.push("state " + (session.state || "active"));
    if (session.runtime) {
      metaParts.push("runtime " + session.runtime);
    }
    if (session.label) {
      metaParts.push("label " + session.label);
    }
    if (session.working_dir) {
      metaParts.push("working dir " + session.working_dir);
    }
    metaParts.push("last event " + formatTime(session.last_event_ms));
    metaParts.push("acked seq " + session.acked_seq);
  } else {
    metaParts.push("not present in the current session snapshot");
  }
  el("session-detail-meta").textContent = metaParts.join(" · ");
  renderSessionDetailAlerts();
  const controls = el("session-task-controls");
  controls.replaceChildren();
  const task = session ? taskForSession(session) : null;
  if (!task) {
    const message = document.createElement("div");
    message.className = "card-meta";
    message.textContent = "No task is bound to this session.";
    controls.append(message);
    return;
  }
  const taskInfo = document.createElement("div");
  taskInfo.className = "card-meta";
  taskInfo.textContent =
    "Task #" + task.id + " " + task.title + " [" + task.state + "]" +
    " · mode " + (task.execution_mode || "launch") +
    " · branch " + (task.branch || "-") +
    (task.pull_request
      ? " · PR #" + task.pull_request.number +
        " [" + task.pull_request.state + "]"
      : "");
  controls.append(taskInfo);
  const form = document.createElement("form");
  form.className = "filters session-handoff-form";
  const promptInput = document.createElement("input");
  promptInput.type = "text";
  promptInput.placeholder = "Optional system prompt for checkpoint";
  promptInput.setAttribute("aria-label", "Checkpoint system prompt");
  const button = document.createElement("button");
  button.type = "submit";
  button.textContent = "Export checkpoint";
  form.addEventListener("submit", (event) => {
    event.preventDefault();
    exportCheckpoint(task.id, promptInput.value.trim()).catch((error) =>
      console.error(error)
    );
  });
  form.append(promptInput, button);
  controls.append(form);
}

async function refreshSessions() {
  const sessions = await fetchJson("/api/sessions");
  if (sessions) {
    state.sessions = sessions;
    renderSessions();
    renderSessionDetail();
  }
  return sessions;
}

async function refreshSessionEvents() {
  const selected = state.selectedSession;
  if (!selected) {
    renderSessionEvents([]);
    return;
  }
  const params = new URLSearchParams();
  params.set("limit", String(state.maxActivityItems));
  params.set("machine_id", selected.machine_id);
  params.set("session_id", selected.session_id);
  if (state.filters.q) {
    params.set("q", state.filters.q);
  }
  const events = await fetchJson("/api/events?" + params.toString());
  if (
    events &&
    state.selectedSession !== null &&
    state.selectedSession.machine_id === selected.machine_id &&
    state.selectedSession.session_id === selected.session_id
  ) {
    renderSessionEvents(events);
  }
}

function selectSession(machineId, sessionId) {
  state.selectedSession = { machine_id: machineId, session_id: sessionId };
  el("session-events-list").replaceChildren();
  renderSessions();
  renderSessionDetail();
  refreshSessionEvents().catch((error) => console.error(error));
}

function renderCheckpoints(checkpoints) {
  const panel = el("checkpoints-panel");
  panel.replaceChildren();
  if (!checkpoints.length) {
    panel.textContent = "No checkpoints yet.";
    panel.className = "placeholder";
    return;
  }
  panel.className = "";
  const list = document.createElement("ul");
  list.className = "card-list";
  for (const checkpoint of checkpoints) {
    const entry = document.createElement("li");
    entry.dataset.checkpointId = String(checkpoint.id);
    const title = document.createElement("div");
    title.className = "card-title";
    title.textContent =
      "#" + checkpoint.id + " task #" + checkpoint.task_id +
      " from " + checkpoint.source_machine;
    entry.append(title);
    appendMeta(
      entry,
      "created " + formatTime(checkpoint.created_at_ms) +
        " · dropped fields: " +
        (checkpoint.dropped_fields_note || "none")
    );
    const details = document.createElement("details");
    details.className = "checkpoint-payload";
    const summary = document.createElement("summary");
    summary.textContent = "Neutral payload";
    const payload = document.createElement("pre");
    payload.className = "code";
    payload.textContent = JSON.stringify(checkpoint.payload, null, 2);
    details.append(summary, payload);
    entry.append(details);
    const importRow = document.createElement("div");
    importRow.className = "checkpoint-import";
    const target = document.createElement("input");
    target.type = "text";
    target.placeholder = "Destination machine id";
    target.setAttribute("list", "machine-id-list");
    target.setAttribute(
      "aria-label",
      "Destination machine id for checkpoint " + checkpoint.id
    );
    const button = document.createElement("button");
    button.type = "button";
    button.textContent = "Import";
    button.addEventListener("click", () => {
      importCheckpoint(checkpoint.id, target.value.trim()).catch((error) =>
        console.error(error)
      );
    });
    importRow.append(target, button);
    entry.append(importRow);
    list.append(entry);
  }
  panel.append(list);
}

async function refreshCheckpoints() {
  const checkpoints = await fetchJson("/api/checkpoints");
  if (checkpoints) {
    renderCheckpoints(checkpoints);
  }
  return checkpoints;
}

function matchesMessageFilters(message, filters) {
  if (!message || typeof message !== "object") {
    return false;
  }
  if (filters.state && message.state !== filters.state) {
    return false;
  }
  const fromMachine = String(message.from_machine_id || "").toLowerCase();
  const toMachine = String(message.to_machine_id || "").toLowerCase();
  if (
    filters.machine &&
    !fromMachine.includes(filters.machine) &&
    !toMachine.includes(filters.machine)
  ) {
    return false;
  }
  const fromSession = String(message.from_session_id || "").toLowerCase();
  const toSession = String(message.to_session_id || "").toLowerCase();
  if (
    filters.session &&
    !fromSession.includes(filters.session) &&
    !toSession.includes(filters.session)
  ) {
    return false;
  }
  if (filters.q) {
    const haystack = [
      message.id,
      message.from_machine_id,
      message.from_session_id,
      message.to_machine_id,
      message.to_session_id,
      message.body,
    ]
      .map((value) =>
        value === null || value === undefined ? "" : String(value)
      )
      .join("\n")
      .toLowerCase();
    if (!haystack.includes(filters.q)) {
      return false;
    }
  }
  return true;
}

function renderMessages(messages) {
  state.messages = Array.isArray(messages) ? messages : [];
  const filtered = state.messages.filter((message) =>
    matchesMessageFilters(message, state.messageFilters)
  );
  const emptyText =
    state.messages.length > 0 && filtered.length === 0
      ? "No agent messages match the current filters."
      : "No agent messages yet.";
  renderLedgerList(
    "messages-panel",
    filtered,
    emptyText,
    (entry, message) => {
      const title = document.createElement("div");
      title.className = "card-title";
      title.textContent =
        "#" + message.id + " " + message.from_machine_id + "/" +
        message.from_session_id + " -> " + message.to_machine_id + "/" +
        message.to_session_id;
      entry.append(title);
      appendMeta(
        entry,
        message.state + " · created " + formatTime(message.created_at_ms) +
          (message.delivered_at_ms
            ? " · delivered " + formatTime(message.delivered_at_ms)
            : "") +
          (message.consumed_at_ms
            ? " · consumed " + formatTime(message.consumed_at_ms)
            : "")
      );
      const body = document.createElement("div");
      body.className = "message-body";
      body.textContent = message.body;
      entry.append(body);
    }
  );
}

function applyMessageFilters() {
  state.messageFilters = {
    state: el("message-filter-state").value,
    machine: el("message-filter-machine").value.trim().toLowerCase(),
    session: el("message-filter-session").value.trim().toLowerCase(),
    q: el("message-filter-q").value.trim().toLowerCase(),
  };
  renderMessages(state.messages);
}

function clearMessageFilters() {
  el("message-filter-state").value = "";
  el("message-filter-machine").value = "";
  el("message-filter-session").value = "";
  el("message-filter-q").value = "";
  applyMessageFilters();
}

async function refreshMessages() {
  const messages = await fetchJson("/api/messages");
  if (messages) {
    renderMessages(messages);
  }
  return messages;
}

async function importCheckpoint(checkpointId, machineId) {
  if (!machineId) {
    showActionError("Destination machine id is required");
    return;
  }
  const result = await postJson(
    "/api/checkpoints/" + checkpointId + "/import",
    { machine_id: machineId }
  );
  if (!result) {
    return;
  }
  showHandoffStatus(
    "Imported checkpoint #" + checkpointId + " on " + machineId +
      " as session " + result.session_id + "."
  );
  state.selectedSession = {
    machine_id: machineId,
    session_id: result.session_id,
  };
  await Promise.all([
    refreshCheckpoints(),
    refreshSessions(),
    refreshActivity(),
  ]);
  await refreshSessionEvents();
}

async function refreshLedgerPanels() {
  const [tasks, leases, gates] = await Promise.all([
    fetchJson("/api/tasks"),
    fetchJson("/api/leases"),
    fetchJson("/api/gates"),
  ]);
  if (tasks) {
    state.tasks = tasks;
    renderTasks(tasks);
  }
  if (leases) {
    renderLeases(leases);
  }
  if (gates) {
    renderGates(gates);
  }
  renderSessions();
  renderSessionDetail();
}

async function refreshAll() {
  const [machines, sessions, events, alerts, messages] = await Promise.all([
    fetchJson("/api/machines"),
    fetchJson("/api/sessions"),
    fetchJson(activityUrl()),
    fetchJson("/api/alerts"),
    fetchJson("/api/messages"),
  ]);
  if (!machines) {
    return;
  }
  renderMachines(machines);
  if (sessions) {
    state.sessions = sessions;
  }
  renderActivity(events || []);
  renderAlerts(alerts || []);
  renderMessages(messages || []);
  await refreshLedgerPanels();
  await refreshCheckpoints();
  await refreshSessionEvents();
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

function scheduleSessionsRefresh() {
  if (state.sessionsRefreshScheduled) {
    return;
  }
  state.sessionsRefreshScheduled = true;
  window.setTimeout(() => {
    state.sessionsRefreshScheduled = false;
    refreshSessions().catch((error) => console.error(error));
  }, 100);
}

function scheduleSessionEventsRefresh() {
  if (state.sessionEventsRefreshScheduled) {
    return;
  }
  state.sessionEventsRefreshScheduled = true;
  window.setTimeout(() => {
    state.sessionEventsRefreshScheduled = false;
    refreshSessionEvents().catch((error) => console.error(error));
  }, 100);
}

function scheduleCheckpointsRefresh() {
  if (state.checkpointsRefreshScheduled) {
    return;
  }
  state.checkpointsRefreshScheduled = true;
  window.setTimeout(() => {
    state.checkpointsRefreshScheduled = false;
    refreshCheckpoints().catch((error) => console.error(error));
  }, 100);
}

function scheduleMessagesRefresh() {
  if (state.messagesRefreshScheduled) {
    return;
  }
  state.messagesRefreshScheduled = true;
  window.setTimeout(() => {
    state.messagesRefreshScheduled = false;
    refreshMessages().catch((error) => console.error(error));
  }, 100);
}

function handleNotification(message) {
  if (!message || typeof message !== "object") {
    return;
  }
  if (message.type === "machine") {
    refreshMachines().catch((error) => console.error(error));
  } else if (message.type === "event") {
    scheduleSessionsRefresh();
    const selected = state.selectedSession;
    if (
      selected !== null &&
      message.machine_id === selected.machine_id &&
      message.session_id === selected.session_id
    ) {
      scheduleSessionEventsRefresh();
    }
    if (hasActiveFilters()) {
      scheduleActivityRefresh();
    } else {
      prependActivityEvent(message);
    }
  } else if (message.type === "task") {
    scheduleLedgerRefresh();
    scheduleSessionsRefresh();
  } else if (message.type === "lease" || message.type === "gate") {
    scheduleLedgerRefresh();
  } else if (message.type === "checkpoint") {
    scheduleCheckpointsRefresh();
  } else if (message.type === "alert") {
    scheduleAlertsRefresh();
  } else if (message.type === "agent_message") {
    scheduleMessagesRefresh();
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
  if (state.selectedSession !== null) {
    refreshSessionEvents().catch((error) => console.error(error));
  }
}

function parseCommaList(text) {
  return text
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean);
}

async function handleSendOperatorMessage(event) {
  event.preventDefault();
  showMessageStatus("");
  const targetMachine = el("message-target-machine").value.trim();
  const targetSession = el("message-target-session").value.trim();
  const body = el("message-body").value;
  if (!targetMachine || !targetSession || !body.trim()) {
    showActionError(
      "Target machine, target session and message body are required"
    );
    return;
  }
  const result = await postJson("/api/messages", {
    target_machine_id: targetMachine,
    target_session_id: targetSession,
    body: body,
  });
  if (!result) {
    return;
  }
  const message = result.message || {};
  el("message-body").value = "";
  showMessageStatus(
    "Queued message #" + message.id + " to " + targetMachine + "/" +
      targetSession + "."
  );
  await Promise.all([refreshMessages(), refreshSessions()]);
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
    execution_mode: el("task-mode").value,
  };
  const result = await postJson("/api/tasks", task);
  if (result) {
    el("create-task-form").reset();
    if (result.attach_code) {
      showAttachCode(result.task.id, result.attach_code);
      showHandoffStatus(
        "Created attach task #" + result.task.id +
          ". Give the one-time attach code to the local runtime."
      );
    }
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
  el("message-send-form").addEventListener("submit", (event) => {
    handleSendOperatorMessage(event).catch((error) => console.error(error));
  });
  el("message-filter-form").addEventListener("submit", (event) => {
    event.preventDefault();
    applyMessageFilters();
  });
  for (const id of [
    "message-filter-state",
    "message-filter-machine",
    "message-filter-session",
    "message-filter-q",
  ]) {
    el(id).addEventListener("input", applyMessageFilters);
    el(id).addEventListener("change", applyMessageFilters);
  }
  el("message-filter-clear").addEventListener("click", clearMessageFilters);
  el("alert-filter-form").addEventListener("submit", (event) => {
    event.preventDefault();
    applyAlertFilters();
  });
  for (const id of [
    "alert-filter-state",
    "alert-filter-type",
    "alert-filter-machine",
    "alert-filter-session",
    "alert-filter-q",
  ]) {
    el(id).addEventListener("input", applyAlertFilters);
    el(id).addEventListener("change", applyAlertFilters);
  }
  el("alert-filter-clear").addEventListener("click", clearAlertFilters);
  el("session-detail-message").addEventListener(
    "click",
    prefillMessageTarget
  );
  el("session-detail-close").addEventListener("click", () => {
    state.selectedSession = null;
    renderSessions();
    renderSessionDetail();
  });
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
