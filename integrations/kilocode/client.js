"use strict";

const http = require("node:http");

const DEFAULT_INGEST_URL = "http://127.0.0.1:8788";
const REQUEST_TIMEOUT_MS = 2000;
const MAX_RESPONSE_BYTES = 256 * 1024;
const MAX_INBOX_RESPONSE_BYTES = 48 * 1024 * 1024;
const MAX_SUMMARY_CHARS = 16384;
const MAX_MESSAGE_BODY_BYTES = 65536;

class AgentHubClientError extends Error {
  constructor(message, options) {
    super(message);
    this.name = "AgentHubClientError";
    const settings = options || {};
    this.status = typeof settings.status === "number" ? settings.status : 0;
    this.code = typeof settings.code === "string" ? settings.code : "";
  }
}

function isLoopbackHostname(host) {
  if (host === "localhost" || host === "[::1]") {
    return true;
  }
  const parts = host.split(".");
  if (parts.length !== 4 || parts[0] !== "127") {
    return false;
  }
  for (const part of parts) {
    if (!/^(0|[1-9][0-9]{0,2})$/.test(part)) {
      return false;
    }
    if (Number(part) > 255) {
      return false;
    }
  }
  return true;
}

function isValidMachineId(value) {
  if (typeof value !== "string" || value.length === 0 || value[0] === ".") {
    return false;
  }
  return /^[A-Za-z0-9._-]+$/.test(value);
}

function normalizeLoopbackOrigin(raw) {
  if (typeof raw !== "string") {
    return null;
  }
  const trimmed = raw.trim();
  if (trimmed.length === 0) {
    return null;
  }
  let parsed;
  try {
    parsed = new URL(trimmed);
  } catch {
    return null;
  }
  if (parsed.protocol !== "http:") {
    return null;
  }
  if (parsed.username !== "" || parsed.password !== "") {
    return null;
  }
  if (parsed.pathname !== "/" && parsed.pathname !== "") {
    return null;
  }
  if (parsed.search !== "" || parsed.hash !== "") {
    return null;
  }
  if (!isLoopbackHostname(parsed.hostname.toLowerCase())) {
    return null;
  }
  return parsed.origin;
}

function requestJson(options) {
  const settings = options || {};
  const origin = normalizeLoopbackOrigin(settings.baseUrl);
  if (origin === null) {
    return Promise.reject(
      new AgentHubClientError("ingest URL must be an http loopback origin")
    );
  }
  const token =
    typeof settings.token === "string" ? settings.token : "";
  if (token.length === 0 || /[\r\n]/.test(token)) {
    return Promise.reject(
      new AgentHubClientError("ingest token is missing or invalid")
    );
  }
  const method = typeof settings.method === "string" ? settings.method : "POST";
  const requestPath =
    typeof settings.path === "string" ? settings.path : "/";
  if (!requestPath.startsWith("/")) {
    return Promise.reject(new AgentHubClientError("invalid request path"));
  }
  const timeoutMs =
    typeof settings.timeoutMs === "number" && settings.timeoutMs > 0
      ? settings.timeoutMs
      : REQUEST_TIMEOUT_MS;
  const maxResponseBytes =
    typeof settings.maxResponseBytes === "number" &&
    settings.maxResponseBytes > 0
      ? settings.maxResponseBytes
      : MAX_RESPONSE_BYTES;
  const parsedOrigin = new URL(origin);
  const hostname =
    parsedOrigin.hostname.startsWith("[") &&
    parsedOrigin.hostname.endsWith("]")
      ? parsedOrigin.hostname.slice(1, -1)
      : parsedOrigin.hostname;
  const payload =
    settings.body === undefined ? null : JSON.stringify(settings.body);
  const headers = {
    Accept: "application/json",
    Authorization: `Bearer ${token}`,
    Connection: "close",
  };
  if (payload !== null) {
    headers["Content-Type"] = "application/json";
    headers["Content-Length"] = String(Buffer.byteLength(payload, "utf8"));
  }

  return new Promise((resolve, reject) => {
    let settled = false;
    function finishResolve(value) {
      if (!settled) {
        settled = true;
        resolve(value);
      }
    }
    function finishReject(error) {
      if (!settled) {
        settled = true;
        reject(error);
      }
    }
    let request;
    try {
      request = http.request(
        {
          hostname,
          port: parsedOrigin.port
            ? Number(parsedOrigin.port)
            : 80,
          path: requestPath,
          method,
          headers,
        },
        (response) => {
          const chunks = [];
          let total = 0;
          response.on("data", (chunk) => {
            total += chunk.length;
            if (total <= maxResponseBytes) {
              chunks.push(chunk);
            }
          });
          response.on("error", (error) => {
            finishReject(
              new AgentHubClientError(
                error && error.message ? error.message : "response failed"
              )
            );
          });
          response.on("end", () => {
            if (total > maxResponseBytes) {
              finishReject(
                new AgentHubClientError("worker response is too large")
              );
              return;
            }
            const text = Buffer.concat(chunks).toString("utf8");
            let body = null;
            try {
              const parsed = JSON.parse(text);
              if (
                parsed &&
                typeof parsed === "object" &&
                !Array.isArray(parsed)
              ) {
                body = parsed;
              }
            } catch {
              body = null;
            }
            const status =
              typeof response.statusCode === "number"
                ? response.statusCode
                : 0;
            if (status >= 200 && status < 300) {
              finishResolve({ status, body });
              return;
            }
            const code =
              body && typeof body.error === "string" ? body.error : "";
            const message =
              body && typeof body.message === "string" && body.message.length > 0
                ? body.message
                : code.length > 0
                  ? code
                  : `HTTP ${status}`;
            finishReject(
              new AgentHubClientError(message, { status, code })
            );
          });
        }
      );
    } catch (error) {
      finishReject(
        new AgentHubClientError(
          error && error.message ? error.message : "request failed"
        )
      );
      return;
    }
    request.setTimeout(timeoutMs, () => {
      request.destroy(new AgentHubClientError("request timed out"));
    });
    request.on("error", (error) => {
      if (error instanceof AgentHubClientError) {
        finishReject(error);
      } else {
        finishReject(
          new AgentHubClientError(
            error && error.message ? error.message : "request failed"
          )
        );
      }
    });
    if (payload !== null) {
      request.write(payload);
    }
    request.end();
  });
}

function requireOkBody(response, what) {
  if (
    !response ||
    !response.body ||
    typeof response.body !== "object" ||
    response.body.ok !== true
  ) {
    throw new AgentHubClientError(
      `worker returned an invalid ${what || "request"} response`
    );
  }
  return response.body;
}

async function attachSession(options) {
  const settings = options || {};
  const attachCode =
    typeof settings.attachCode === "string" ? settings.attachCode.trim() : "";
  if (attachCode.length === 0) {
    throw new AgentHubClientError("attach code is required");
  }
  const sessionId =
    typeof settings.sessionId === "string" ? settings.sessionId.trim() : "";
  if (sessionId.length === 0) {
    throw new AgentHubClientError("session ID is required");
  }
  const body = {
    attach_code: attachCode,
    session_id: sessionId,
  };
  if (typeof settings.runtime === "string" && settings.runtime.trim().length > 0) {
    body.runtime = settings.runtime.trim();
  }
  if (typeof settings.label === "string" && settings.label.trim().length > 0) {
    body.label = settings.label.trim();
  }
  const response = await requestJson({
    baseUrl: settings.baseUrl,
    token: settings.token,
    method: "POST",
    path: "/attach",
    body,
    timeoutMs: settings.timeoutMs,
  });
  return requireOkBody(response, "attach");
}

async function reportTaskSummary(options) {
  const settings = options || {};
  const sessionId =
    typeof settings.sessionId === "string" ? settings.sessionId.trim() : "";
  if (sessionId.length === 0) {
    throw new AgentHubClientError("session ID is required");
  }
  const summary =
    typeof settings.summary === "string" ? settings.summary.trim() : "";
  if (summary.length === 0) {
    throw new AgentHubClientError("summary is required");
  }
  if (summary.length > MAX_SUMMARY_CHARS) {
    throw new AgentHubClientError(
      `summary is too long (max ${MAX_SUMMARY_CHARS} characters)`
    );
  }
  const runtime =
    typeof settings.runtime === "string" && settings.runtime.trim().length > 0
      ? settings.runtime.trim()
      : "kilocode";
  const payload = {
    runtime,
    summary,
  };
  if (typeof settings.label === "string" && settings.label.trim().length > 0) {
    payload.label = settings.label.trim();
  }
  const response = await requestJson({
    baseUrl: settings.baseUrl,
    token: settings.token,
    method: "POST",
    path: "/events",
    body: {
      session_id: sessionId,
      event_type: "task_summary",
      payload,
    },
    timeoutMs: settings.timeoutMs,
  });
  return requireOkBody(response, "event");
}

async function sendAgentMessage(options) {
  const settings = options || {};
  const sessionId =
    typeof settings.sessionId === "string" ? settings.sessionId.trim() : "";
  if (sessionId.length === 0) {
    throw new AgentHubClientError("session ID is required");
  }
  const targetMachineId =
    typeof settings.targetMachineId === "string"
      ? settings.targetMachineId.trim()
      : "";
  if (!isValidMachineId(targetMachineId)) {
    throw new AgentHubClientError("target machine ID is invalid");
  }
  const targetSessionId =
    typeof settings.targetSessionId === "string"
      ? settings.targetSessionId.trim()
      : "";
  if (targetSessionId.length === 0) {
    throw new AgentHubClientError("target session ID is required");
  }
  const body = typeof settings.body === "string" ? settings.body : "";
  if (body.length === 0) {
    throw new AgentHubClientError("message body is required");
  }
  if (Buffer.byteLength(body, "utf8") > MAX_MESSAGE_BODY_BYTES) {
    throw new AgentHubClientError(
      `message body is too long (max ${MAX_MESSAGE_BODY_BYTES} bytes)`
    );
  }
  const response = await requestJson({
    baseUrl: settings.baseUrl,
    token: settings.token,
    method: "POST",
    path: "/messages",
    body: {
      session_id: sessionId,
      target_machine_id: targetMachineId,
      target_session_id: targetSessionId,
      body,
    },
    timeoutMs: settings.timeoutMs,
  });
  return requireOkBody(response, "message");
}

async function fetchInbox(options) {
  const settings = options || {};
  const sessionId =
    typeof settings.sessionId === "string" ? settings.sessionId.trim() : "";
  if (sessionId.length === 0) {
    throw new AgentHubClientError("session ID is required");
  }
  const response = await requestJson({
    baseUrl: settings.baseUrl,
    token: settings.token,
    method: "GET",
    path: "/inbox?session_id=" + encodeURIComponent(sessionId),
    timeoutMs: settings.timeoutMs,
    maxResponseBytes: MAX_INBOX_RESPONSE_BYTES,
  });
  const body = requireOkBody(response, "inbox");
  if (!Array.isArray(body.messages)) {
    throw new AgentHubClientError(
      "worker returned an invalid inbox response"
    );
  }
  return body;
}

async function ackInboxMessage(options) {
  const settings = options || {};
  const sessionId =
    typeof settings.sessionId === "string" ? settings.sessionId.trim() : "";
  if (sessionId.length === 0) {
    throw new AgentHubClientError("session ID is required");
  }
  const messageId = settings.messageId;
  if (!Number.isInteger(messageId) || messageId <= 0) {
    throw new AgentHubClientError("message ID must be a positive integer");
  }
  const response = await requestJson({
    baseUrl: settings.baseUrl,
    token: settings.token,
    method: "POST",
    path: "/inbox/ack",
    body: {
      session_id: sessionId,
      message_id: messageId,
    },
    timeoutMs: settings.timeoutMs,
  });
  return requireOkBody(response, "inbox ack");
}

module.exports = {
  AgentHubClientError,
  DEFAULT_INGEST_URL,
  MAX_MESSAGE_BODY_BYTES,
  MAX_SUMMARY_CHARS,
  ackInboxMessage,
  attachSession,
  fetchInbox,
  isLoopbackHostname,
  isValidMachineId,
  normalizeLoopbackOrigin,
  reportTaskSummary,
  requestJson,
  sendAgentMessage,
};
