"use strict";

const vscode = require("vscode");
const {
  DEFAULT_INGEST_URL,
  MAX_MESSAGE_BODY_BYTES,
  MAX_SUMMARY_CHARS,
  ackInboxMessage,
  attachSession,
  fetchInbox,
  isValidMachineId,
  normalizeLoopbackOrigin,
  reportTaskSummary,
  sendAgentMessage,
} = require("./client.js");

const SECRET_TOKEN_KEY = "agentHub.ingestToken";
const WORKSPACE_SESSION_KEY = "agentHub.sessionId";
const DEFAULT_INBOX_POLL_MS = 5000;
const MIN_INBOX_POLL_MS = 250;
const INBOX_PREVIEW_CHARS = 500;

let activeContext = null;
let inboxPollTimer = null;
let statusBarItem = null;

function workspaceLabel() {
  const folders = vscode.workspace.workspaceFolders;
  if (
    Array.isArray(folders) &&
    folders.length > 0 &&
    folders[0] &&
    typeof folders[0].name === "string"
  ) {
    return folders[0].name.trim();
  }
  return "";
}

function defaultSessionId(label) {
  const sanitized = String(label || "")
    .replace(/[^A-Za-z0-9._-]+/g, "-")
    .replace(/^-+|-+$/g, "");
  return sanitized.length > 0 ? `kilocode-${sanitized}` : "kilocode";
}

async function getEffectiveConfig(context) {
  const env = process.env;
  const config = vscode.workspace.getConfiguration("agentHub");
  const envUrl =
    typeof env.AGENT_HUB_INGEST_URL === "string"
      ? env.AGENT_HUB_INGEST_URL.trim()
      : "";
  const configUrl = String(config.get("ingestUrl") || "").trim();
  const configuredUrl =
    envUrl.length > 0
      ? envUrl
      : configUrl.length > 0
        ? configUrl
        : DEFAULT_INGEST_URL;
  const baseUrl = normalizeLoopbackOrigin(configuredUrl);

  let token =
    typeof env.AGENT_HUB_INGEST_TOKEN === "string"
      ? env.AGENT_HUB_INGEST_TOKEN
      : "";
  if (
    token.length === 0 &&
    context &&
    context.secrets &&
    typeof context.secrets.get === "function"
  ) {
    const stored = await context.secrets.get(SECRET_TOKEN_KEY);
    if (typeof stored === "string") {
      token = stored;
    }
  }

  const runtime =
    String(config.get("runtime") || "kilocode").trim() || "kilocode";
  const envLabel =
    typeof env.AGENT_HUB_LABEL === "string"
      ? env.AGENT_HUB_LABEL.trim()
      : "";
  const configLabel = String(config.get("label") || "").trim();
  const label =
    envLabel.length > 0
      ? envLabel
      : configLabel.length > 0
        ? configLabel
        : workspaceLabel();

  const envSession =
    typeof env.AGENT_HUB_SESSION_ID === "string"
      ? env.AGENT_HUB_SESSION_ID.trim()
      : "";
  const configSession = String(config.get("sessionId") || "").trim();
  let storedSession = "";
  if (
    context &&
    context.workspaceState &&
    typeof context.workspaceState.get === "function"
  ) {
    storedSession =
      String((await context.workspaceState.get(WORKSPACE_SESSION_KEY)) || "")
        .trim();
  }
  const sessionId = envSession || configSession || storedSession;

  return {
    configuredUrl,
    baseUrl,
    token,
    runtime,
    label,
    sessionId,
  };
}

function requireReady(config) {
  if (config.baseUrl === null) {
    throw new Error(
      "AGENT_HUB_INGEST_URL must be an http loopback origin (for example http://127.0.0.1:8788)"
    );
  }
  if (config.token.length === 0) {
    throw new Error(
      'ingest token is not set; run "Agent Hub: Set Ingest Token" or set AGENT_HUB_INGEST_TOKEN'
    );
  }
  return config.baseUrl;
}

async function promptForSessionId(context, config, title) {
  const value = await vscode.window.showInputBox({
    title,
    prompt: "Agent Hub session ID for this workspace",
    value: defaultSessionId(config.label),
    ignoreFocusOut: true,
    validateInput(input) {
      const trimmed = String(input || "").trim();
      if (trimmed.length === 0) {
        return "Session ID is required";
      }
      if (trimmed.length > 256) {
        return "Session ID is too long";
      }
      return undefined;
    },
  });
  if (typeof value !== "string") {
    return null;
  }
  const sessionId = value.trim();
  if (sessionId.length === 0) {
    return null;
  }
  if (
    context &&
    context.workspaceState &&
    typeof context.workspaceState.update === "function"
  ) {
    await context.workspaceState.update(WORKSPACE_SESSION_KEY, sessionId);
  }
  return sessionId;
}

async function resolveSessionId(context, config, title) {
  if (config.sessionId.length > 0) {
    return config.sessionId;
  }
  return promptForSessionId(context, config, title);
}

function isConfigured(config) {
  return (
    config.baseUrl !== null &&
    config.token.length > 0 &&
    config.sessionId.length > 0
  );
}

function truncatePreview(text, limit) {
  if (text.length <= limit) {
    return text;
  }
  return text.slice(0, Math.max(0, limit - 3)) + "...";
}

function formatInboxTime(ms) {
  if (typeof ms !== "number" || !Number.isFinite(ms)) {
    return "";
  }
  const date = new Date(ms);
  if (Number.isNaN(date.getTime())) {
    return "";
  }
  return date.toLocaleTimeString();
}

function inboxPollIntervalMs() {
  const config = vscode.workspace.getConfiguration("agentHub");
  const configured = Number(config.get("inboxPollMs"));
  if (!Number.isFinite(configured) || configured < 0) {
    return DEFAULT_INBOX_POLL_MS;
  }
  if (configured === 0) {
    return 0;
  }
  return Math.max(MIN_INBOX_POLL_MS, Math.floor(configured));
}

function ensureStatusBarItem() {
  if (
    statusBarItem === null &&
    vscode.window &&
    typeof vscode.window.createStatusBarItem === "function"
  ) {
    const alignment =
      vscode.StatusBarAlignment &&
      vscode.StatusBarAlignment.Right !== undefined
        ? vscode.StatusBarAlignment.Right
        : 2;
    statusBarItem = vscode.window.createStatusBarItem(alignment, 100);
    statusBarItem.command = "agentHub.showInbox";
  }
  return statusBarItem;
}

function hideStatusBarItem() {
  const item = ensureStatusBarItem();
  if (item && typeof item.hide === "function") {
    item.hide();
  }
}

function updateStatusBarCount(count) {
  const item = ensureStatusBarItem();
  if (item === null) {
    return;
  }
  item.command = "agentHub.showInbox";
  if (count > 0) {
    item.text = `Agent Hub: ${count} message${count === 1 ? "" : "s"}`;
    item.tooltip = "Agent Hub delivered messages waiting; click to review";
  } else {
    item.text = "Agent Hub: inbox";
    item.tooltip = "Agent Hub inbox is empty";
  }
  if (typeof item.show === "function") {
    item.show();
  }
}

async function refreshInboxStatus(context) {
  const item = ensureStatusBarItem();
  if (item === null) {
    return null;
  }
  try {
    const config = await getEffectiveConfig(context);
    if (!isConfigured(config)) {
      hideStatusBarItem();
      return null;
    }
    const inbox = await fetchInbox({
      baseUrl: config.baseUrl,
      token: config.token,
      sessionId: config.sessionId,
    });
    const messages = Array.isArray(inbox.messages) ? inbox.messages : [];
    updateStatusBarCount(messages.length);
    return inbox;
  } catch (error) {
    const message =
      error && typeof error.message === "string" && error.message.length > 0
        ? error.message
        : "request failed";
    item.command = "agentHub.showInbox";
    item.text = "Agent Hub: offline";
    item.tooltip = `Agent Hub: ${message}`;
    if (typeof item.show === "function") {
      item.show();
    }
    return null;
  }
}

function clearInboxPoll() {
  if (inboxPollTimer !== null) {
    clearTimeout(inboxPollTimer);
    inboxPollTimer = null;
  }
}

function scheduleInboxPoll(context) {
  clearInboxPoll();
  if (activeContext !== context) {
    return;
  }
  const interval = inboxPollIntervalMs();
  if (interval === 0) {
    return;
  }
  inboxPollTimer = setTimeout(async () => {
    inboxPollTimer = null;
    if (activeContext !== context) {
      return;
    }
    await refreshInboxStatus(context);
    if (activeContext === context) {
      scheduleInboxPoll(context);
    }
  }, interval);
  if (typeof inboxPollTimer.unref === "function") {
    inboxPollTimer.unref();
  }
}

async function attachSessionCommand(context) {
  const config = await getEffectiveConfig(context);
  const baseUrl = requireReady(config);
  const sessionId = await resolveSessionId(
    context,
    config,
    "Attach Kilocode session"
  );
  if (sessionId === null) {
    return;
  }
  const attachCode = await vscode.window.showInputBox({
    title: "Attach Kilocode session",
    prompt: "Attach code from the Agent Hub attach task",
    password: true,
    ignoreFocusOut: true,
    validateInput(input) {
      return String(input || "").trim().length === 0
        ? "Attach code is required"
        : undefined;
    },
  });
  if (typeof attachCode !== "string") {
    return;
  }
  const result = await attachSession({
    baseUrl,
    token: config.token,
    attachCode: attachCode.trim(),
    sessionId,
    runtime: config.runtime,
    label: config.label,
  });
  const branch =
    typeof result.branch === "string" && result.branch.length > 0
      ? ` (branch ${result.branch})`
      : "";
  vscode.window.showInformationMessage(
    `Agent Hub: attached session ${sessionId} to task #${result.task_id}${branch}.`
  );
}

async function reportTaskSummaryCommand(context) {
  const config = await getEffectiveConfig(context);
  const baseUrl = requireReady(config);
  const sessionId = await resolveSessionId(
    context,
    config,
    "Report Kilocode task summary"
  );
  if (sessionId === null) {
    return;
  }
  const summary = await vscode.window.showInputBox({
    title: "Report Kilocode task summary",
    prompt: "Task summary to report to the Agent Hub worker",
    placeHolder: "What changed, and what is next?",
    ignoreFocusOut: true,
    validateInput(input) {
      const trimmed = String(input || "").trim();
      if (trimmed.length === 0) {
        return "Summary is required";
      }
      if (trimmed.length > MAX_SUMMARY_CHARS) {
        return `Summary is too long (max ${MAX_SUMMARY_CHARS} characters)`;
      }
      return undefined;
    },
  });
  if (typeof summary !== "string") {
    return;
  }
  const result = await reportTaskSummary({
    baseUrl,
    token: config.token,
    sessionId,
    summary: summary.trim(),
    runtime: config.runtime,
    label: config.label,
  });
  vscode.window.showInformationMessage(
    `Agent Hub: reported task summary for session ${sessionId} (seq ${result.seq}).`
  );
}

async function sendMessageCommand(context) {
  const config = await getEffectiveConfig(context);
  const baseUrl = requireReady(config);
  const sessionId = await resolveSessionId(
    context,
    config,
    "Send agent message"
  );
  if (sessionId === null) {
    return;
  }
  const targetMachineId = await vscode.window.showInputBox({
    title: "Send agent message",
    prompt: "Target machine ID",
    ignoreFocusOut: true,
    validateInput(input) {
      const trimmed = String(input || "").trim();
      if (trimmed.length === 0) {
        return "Target machine ID is required";
      }
      if (!isValidMachineId(trimmed)) {
        return "Machine ID may only contain letters, digits, '.', '_' and '-' and must not start with '.'";
      }
      return undefined;
    },
  });
  if (typeof targetMachineId !== "string") {
    return;
  }
  const targetSessionId = await vscode.window.showInputBox({
    title: "Send agent message",
    prompt: "Target session ID",
    ignoreFocusOut: true,
    validateInput(input) {
      return String(input || "").trim().length === 0
        ? "Target session ID is required"
        : undefined;
    },
  });
  if (typeof targetSessionId !== "string") {
    return;
  }
  const messageBody = await vscode.window.showInputBox({
    title: "Send agent message",
    prompt: "Message body for the target session",
    placeHolder: "What should the target session know?",
    ignoreFocusOut: true,
    validateInput(input) {
      const text = String(input || "");
      if (text.trim().length === 0) {
        return "Message body is required";
      }
      if (Buffer.byteLength(text, "utf8") > MAX_MESSAGE_BODY_BYTES) {
        return `Message body is too long (max ${MAX_MESSAGE_BODY_BYTES} bytes)`;
      }
      return undefined;
    },
  });
  if (typeof messageBody !== "string") {
    return;
  }
  const trimmedMachineId = targetMachineId.trim();
  const trimmedSessionId = targetSessionId.trim();
  const result = await sendAgentMessage({
    baseUrl,
    token: config.token,
    sessionId,
    targetMachineId: trimmedMachineId,
    targetSessionId: trimmedSessionId,
    body: messageBody,
  });
  const messageId =
    result.message && typeof result.message.id === "number"
      ? result.message.id
      : null;
  vscode.window.showInformationMessage(
    messageId !== null
      ? `Agent Hub: queued message #${messageId} to ${trimmedMachineId}/${trimmedSessionId}.`
      : `Agent Hub: queued message to ${trimmedMachineId}/${trimmedSessionId}.`
  );
}

async function showInboxCommand(context) {
  const config = await getEffectiveConfig(context);
  const baseUrl = requireReady(config);
  const sessionId = await resolveSessionId(context, config, "Agent Hub inbox");
  if (sessionId === null) {
    return;
  }
  const inbox = await fetchInbox({
    baseUrl,
    token: config.token,
    sessionId,
  });
  const messages = Array.isArray(inbox.messages) ? inbox.messages : [];
  updateStatusBarCount(messages.length);
  if (messages.length === 0) {
    vscode.window.showInformationMessage(
      `Agent Hub: no delivered messages for session ${sessionId}.`
    );
    return;
  }
  const items = messages.map((message) => {
    const id =
      message && Number.isInteger(message.id) && message.id > 0
        ? message.id
        : 0;
    const fromMachine =
      message && typeof message.from_machine_id === "string"
        ? message.from_machine_id
        : "unknown";
    const fromSession =
      message && typeof message.from_session_id === "string"
        ? message.from_session_id
        : "unknown";
    const body = message && typeof message.body === "string" ? message.body : "";
    const created = formatInboxTime(message && message.created_at_ms);
    return {
      label: `#${id} ${fromMachine}/${fromSession}`,
      description: created,
      detail: truncatePreview(body, INBOX_PREVIEW_CHARS),
      messageId: id,
      messageBody: body,
    };
  });
  const selected = await vscode.window.showQuickPick(items, {
    title: "Agent Hub inbox",
    placeHolder: "Select a message to copy and mark consumed",
    ignoreFocusOut: true,
    matchOnDetail: true,
  });
  if (!selected) {
    return;
  }
  if (!Number.isInteger(selected.messageId) || selected.messageId <= 0) {
    throw new Error("message ID is invalid");
  }
  if (
    !vscode.env ||
    !vscode.env.clipboard ||
    typeof vscode.env.clipboard.writeText !== "function"
  ) {
    throw new Error("VS Code clipboard is unavailable");
  }
  await vscode.env.clipboard.writeText(selected.messageBody);
  await ackInboxMessage({
    baseUrl,
    token: config.token,
    sessionId,
    messageId: selected.messageId,
  });
  vscode.window.showInformationMessage(
    `Agent Hub: copied message #${selected.messageId} and marked it consumed.`
  );
  await refreshInboxStatus(context);
}

async function setIngestTokenCommand(context) {
  const token = await vscode.window.showInputBox({
    title: "Agent Hub ingest token",
    prompt:
      "Stored in VS Code SecretStorage for this profile; leave empty to clear",
    password: true,
    ignoreFocusOut: true,
  });
  if (typeof token !== "string") {
    return;
  }
  const trimmed = token.trim();
  if (trimmed.length === 0) {
    if (
      context &&
      context.secrets &&
      typeof context.secrets.delete === "function"
    ) {
      await context.secrets.delete(SECRET_TOKEN_KEY);
    }
    vscode.window.showInformationMessage("Agent Hub: cleared ingest token.");
    await refreshInboxStatus(context);
    return;
  }
  if (
    !context ||
    !context.secrets ||
    typeof context.secrets.store !== "function"
  ) {
    throw new Error("VS Code SecretStorage is unavailable");
  }
  await context.secrets.store(SECRET_TOKEN_KEY, trimmed);
  vscode.window.showInformationMessage("Agent Hub: ingest token saved.");
  await refreshInboxStatus(context);
}

function runCommand(context, action) {
  return async () => {
    try {
      await action(context);
    } catch (error) {
      const message =
        error && typeof error.message === "string" && error.message.length > 0
          ? error.message
          : "request failed";
      vscode.window.showErrorMessage(`Agent Hub: ${message}`);
    }
  };
}

function activate(context) {
  clearInboxPoll();
  activeContext = context || null;
  ensureStatusBarItem();
  const subscriptions = [
    vscode.commands.registerCommand(
      "agentHub.attachSession",
      runCommand(context, attachSessionCommand)
    ),
    vscode.commands.registerCommand(
      "agentHub.reportTaskSummary",
      runCommand(context, reportTaskSummaryCommand)
    ),
    vscode.commands.registerCommand(
      "agentHub.sendMessage",
      runCommand(context, sendMessageCommand)
    ),
    vscode.commands.registerCommand(
      "agentHub.showInbox",
      runCommand(context, showInboxCommand)
    ),
    vscode.commands.registerCommand(
      "agentHub.setIngestToken",
      runCommand(context, setIngestTokenCommand)
    ),
  ];
  if (context && Array.isArray(context.subscriptions)) {
    context.subscriptions.push(...subscriptions);
  }
  if (
    vscode.workspace &&
    typeof vscode.workspace.onDidChangeConfiguration === "function"
  ) {
    const listener = vscode.workspace.onDidChangeConfiguration((event) => {
      if (
        !event ||
        typeof event.affectsConfiguration !== "function" ||
        event.affectsConfiguration("agentHub")
      ) {
        scheduleInboxPoll(context);
        void refreshInboxStatus(context);
      }
    });
    if (listener && context && Array.isArray(context.subscriptions)) {
      context.subscriptions.push(listener);
    }
  }
  void refreshInboxStatus(context);
  scheduleInboxPoll(context);
}

function deactivate() {
  activeContext = null;
  clearInboxPoll();
  if (statusBarItem !== null) {
    if (typeof statusBarItem.dispose === "function") {
      statusBarItem.dispose();
    }
    statusBarItem = null;
  }
}

module.exports = {
  activate,
  deactivate,
};
