"use strict";

const vscode = require("vscode");
const {
  DEFAULT_INGEST_URL,
  MAX_SUMMARY_CHARS,
  attachSession,
  normalizeLoopbackOrigin,
  reportTaskSummary,
} = require("./client.js");

const SECRET_TOKEN_KEY = "agentHub.ingestToken";
const WORKSPACE_SESSION_KEY = "agentHub.sessionId";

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
      "agentHub.setIngestToken",
      runCommand(context, setIngestTokenCommand)
    ),
  ];
  if (context && Array.isArray(context.subscriptions)) {
    context.subscriptions.push(...subscriptions);
  }
}

function deactivate() {}

module.exports = {
  activate,
  deactivate,
};
