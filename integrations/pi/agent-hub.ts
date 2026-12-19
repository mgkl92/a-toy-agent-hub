/**
 * Agent Hub Pi extension.
 *
 * Posts pi session lifecycle, tool execution and usage events to the worker's
 * authenticated loopback event ingestion endpoint. The local pi JSONL
 * transcript remains the runtime's own backup and is never read or modified.
 *
 * Configuration is read when a session starts:
 *   AGENT_HUB_INGEST_URL    Optional http loopback origin. Defaults to
 *                           http://127.0.0.1:8788.
 *   AGENT_HUB_INGEST_TOKEN  Required bearer token matching the worker's
 *                           --ingest-token value. When unset, reporting is
 *                           disabled and the agent runs normally.
 *   AGENT_HUB_SESSION_ID    Optional session id override. Workers set this
 *                           for launch-mode task runtimes so pi events attach
 *                           to the task's owning session; otherwise the local
 *                           pi session id is used.
 *
 * Delivery is asynchronous and best-effort: events enter a bounded in-memory
 * queue drained by one serialized fetch loop, so handlers never block the
 * agent loop. Only clearly pre-delivery failures and explicit 5xx/408/429
 * responses retry, with capped exponential backoff, so an ambiguous failed
 * response cannot duplicate an already accepted event under a new sequence
 * number. A short bounded flush runs during session_shutdown. The bearer token
 * is only sent in the Authorization header to a validated loopback URL and is
 * never logged.
 *
 * While a session is active, the extension also polls the worker loopback
 * inbox for delivered-but-unconsumed agent messages addressed to this session.
 * Each new message is injected as an "agent-hub-message" custom message via
 * pi.sendMessage (displayed, participating in LLM context, delivered as steer
 * with triggerTurn) and acknowledged through POST /inbox/ack only after
 * injection succeeds. Acknowledges are retried for already injected messages
 * without injecting them twice. Inbox failures are best-effort and never block
 * the agent loop.
 */

import type { ExtensionAPI, ExtensionContext } from "@earendil-works/pi-coding-agent";

const DEFAULT_INGEST_URL = "http://127.0.0.1:8788";
const MAX_QUEUE_EVENTS = 128;
const REQUEST_TIMEOUT_MS = 2000;
const SHUTDOWN_FLUSH_MS = 1500;
const RETRY_INITIAL_MS = 250;
const RETRY_MAX_MS = 5000;
const INBOX_POLL_INTERVAL_MS = 500;
const INBOX_REQUEST_TIMEOUT_MS = 2000;
const MAX_TRACKED_MESSAGE_IDS = 512;
const AGENT_MESSAGE_CUSTOM_TYPE = "agent-hub-message";
const PANEL_RECENT_MESSAGE_LIMIT = 20;
const PANEL_MESSAGE_BODY_CHARS = 500;
const PANEL_REQUEST_TIMEOUT_MS = 2000;
const MAX_OUTGOING_MESSAGE_CHARS = 65536;

const MAX_ARG_STRING_CHARS = 1024;
const MAX_ARG_DEPTH = 4;
const MAX_ARG_ARRAY_ITEMS = 16;
const MAX_ARG_OBJECT_KEYS = 32;
const MAX_TOOL_ARGUMENTS_CHARS = 8192;
const MAX_TOOL_RESULT_CHARS = 8192;

type JsonRecord = Record<string, unknown>;
type DeliveryOutcome = "ok" | "drop" | "retry";
type UsageKind = "assistant" | "tool_result" | "compaction";
type PanelStatusKind = "idle" | "ok" | "error" | "sending";

interface PanelStatus {
  kind: PanelStatusKind;
  text: string;
}

interface PanelState {
  enabled: boolean;
  ingest_url: string;
  session_id: string;
  reason: string;
  messages: JsonRecord[];
  status: { kind: PanelStatusKind; text: string };
}

interface QueuedEvent {
  session_id: string;
  event_type: string;
  payload: JsonRecord;
}

function asRecord(value: unknown): JsonRecord | null {
  if (value === null || typeof value !== "object" || Array.isArray(value)) {
    return null;
  }
  return value as JsonRecord;
}

function truncateText(text: string, limit: number): string {
  if (text.length <= limit) {
    return text;
  }
  const suffix = "...[truncated]";
  if (limit <= suffix.length) {
    return text.slice(0, limit);
  }
  return text.slice(0, limit - suffix.length) + suffix;
}

function addStringField(
  target: JsonRecord,
  key: string,
  value: unknown
): void {
  if (typeof value === "string" && value.length > 0) {
    target[key] = value;
  }
}

function addNumberField(
  target: JsonRecord,
  key: string,
  value: unknown
): void {
  if (typeof value === "number" && Number.isFinite(value)) {
    target[key] = value;
  }
}

function normalizeIngestUrl(raw: string): string | null {
  let parsed: URL;
  try {
    parsed = new URL(raw);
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

function isLoopbackHostname(host: string): boolean {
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

function isPreDeliveryFailure(error: unknown): boolean {
  const record = asRecord(error);
  if (record === null) {
    return false;
  }
  const cause = asRecord(record.cause);
  const code =
    cause !== null && typeof cause.code === "string"
      ? cause.code
      : typeof record.code === "string"
        ? record.code
        : "";
  return (
    code === "ECONNREFUSED" ||
    code === "ENOTFOUND" ||
    code === "EHOSTUNREACH" ||
    code === "ENETUNREACH" ||
    code === "EADDRNOTAVAIL" ||
    code === "ERR_CONNECTION_REFUSED"
  );
}

function sanitizeValue(
  value: unknown,
  depth: number,
  seen: WeakSet<object>
): unknown {
  if (value === null) {
    return null;
  }
  if (typeof value === "string") {
    return truncateText(value, MAX_ARG_STRING_CHARS);
  }
  if (typeof value === "number") {
    return Number.isFinite(value) ? value : null;
  }
  if (typeof value === "boolean") {
    return value;
  }
  if (typeof value === "bigint") {
    return value.toString();
  }
  if (typeof value !== "object") {
    return null;
  }
  if (depth >= MAX_ARG_DEPTH) {
    return "[max depth]";
  }
  if (seen.has(value)) {
    return "[circular]";
  }
  seen.add(value);
  try {
    if (Array.isArray(value)) {
      const result: unknown[] = [];
      const count = Math.min(value.length, MAX_ARG_ARRAY_ITEMS);
      for (let i = 0; i < count; i++) {
        result.push(sanitizeValue(value[i], depth + 1, seen));
      }
      if (value.length > count) {
        result.push(`[${value.length - count} more items]`);
      }
      return result;
    }
    const entries = Object.entries(value);
    const result: JsonRecord = Object.create(null);
    const count = Math.min(entries.length, MAX_ARG_OBJECT_KEYS);
    for (let i = 0; i < count; i++) {
      const [key, item] = entries[i];
      result[truncateText(key, 128)] = sanitizeValue(
        item,
        depth + 1,
        seen
      );
    }
    if (entries.length > count) {
      result["..."] = `${entries.length - count} more keys`;
    }
    return result;
  } finally {
    seen.delete(value);
  }
}

function safeSerialize(value: unknown): string {
  try {
    return JSON.stringify(value) ?? "";
  } catch {
    return "[unserializable]";
  }
}

function sanitizeToolArguments(args: unknown): unknown {
  const sanitized = sanitizeValue(args, 0, new WeakSet<object>());
  const serialized = safeSerialize(sanitized);
  if (serialized.length <= MAX_TOOL_ARGUMENTS_CHARS) {
    return sanitized;
  }
  return truncateText(serialized, MAX_TOOL_ARGUMENTS_CHARS);
}

function extractText(value: unknown): string {
  if (typeof value === "string") {
    return value;
  }
  if (Array.isArray(value)) {
    const parts: string[] = [];
    for (const block of value) {
      if (typeof block === "string") {
        parts.push(block);
        continue;
      }
      const record = asRecord(block);
      if (record === null) {
        continue;
      }
      const type = record.type;
      if (type === "image") {
        parts.push("[image]");
        continue;
      }
      if (type === "thinking") {
        continue;
      }
      if (typeof record.text === "string") {
        parts.push(record.text);
        continue;
      }
      if (record.content !== undefined) {
        const nested = extractText(record.content);
        if (nested.length > 0) {
          parts.push(nested);
        }
      }
    }
    return parts.join("\n");
  }
  const record = asRecord(value);
  if (record === null) {
    return "";
  }
  if (record.content !== undefined) {
    return extractText(record.content);
  }
  if (typeof record.text === "string") {
    return record.text;
  }
  return "";
}

function buildUsagePayload(
  ctx: ExtensionContext,
  kind: UsageKind,
  usageValue: unknown,
  message: JsonRecord | null
): JsonRecord | null {
  const usage = asRecord(usageValue);
  if (usage === null) {
    return null;
  }
  const payload: JsonRecord = { runtime: "pi", kind };
  if (message !== null) {
    if (kind === "assistant") {
      addStringField(payload, "provider", message.provider);
      addStringField(payload, "model", message.model);
      addStringField(payload, "stop_reason", message.stopReason);
    } else if (kind === "tool_result") {
      addStringField(payload, "tool", message.toolName);
    }
  } else if (kind === "compaction" && ctx.model) {
    addStringField(payload, "provider", ctx.model.provider);
    addStringField(payload, "model", ctx.model.id);
  }
  addNumberField(payload, "input_tokens", usage.input);
  addNumberField(payload, "output_tokens", usage.output);
  addNumberField(payload, "cache_read_tokens", usage.cacheRead);
  addNumberField(payload, "cache_write_tokens", usage.cacheWrite);
  addNumberField(payload, "reasoning_tokens", usage.reasoning);
  addNumberField(payload, "total_tokens", usage.totalTokens);
  const cost = asRecord(usage.cost);
  if (cost !== null) {
    addNumberField(payload, "cost_total", cost.total);
  }
  let contextUsage: unknown = undefined;
  try {
    contextUsage = ctx.getContextUsage();
  } catch {
    contextUsage = undefined;
  }
  const contextRecord = asRecord(contextUsage);
  if (contextRecord !== null) {
    addNumberField(payload, "context_tokens", contextRecord.tokens);
    addNumberField(payload, "context_window", contextRecord.contextWindow);
    addNumberField(payload, "context_percent", contextRecord.percent);
  }
  return payload;
}

function sleep(milliseconds: number): Promise<void> {
  return new Promise((resolve) => {
    setTimeout(resolve, milliseconds);
  });
}

class EventShipper {
  private readonly eventsUrl_: string;
  private readonly token_: string;
  private queue_: QueuedEvent[] = [];
  private pumping_ = false;
  private disposed_ = false;
  private retryTimer_: ReturnType<typeof setTimeout> | null = null;
  private backoffMs_ = RETRY_INITIAL_MS;
  private activeController_: AbortController | null = null;
  private overflowReported_ = false;
  private permanentFailureReported_ = false;

  constructor(baseUrl: string, token: string) {
    this.eventsUrl_ = baseUrl + "/events";
    this.token_ = token;
  }

  enqueue(
    sessionId: string,
    eventType: string,
    payload: JsonRecord
  ): void {
    if (this.disposed_) {
      return;
    }
    if (this.queue_.length >= MAX_QUEUE_EVENTS) {
      this.queue_.shift();
      if (!this.overflowReported_) {
        this.overflowReported_ = true;
        console.error(
          "agent-hub: event queue full; dropping oldest queued events"
        );
      }
    }
    this.queue_.push({
      session_id: sessionId,
      event_type: eventType,
      payload,
    });
    this.kick();
  }

  async flush(timeoutMs: number): Promise<void> {
    if (this.disposed_) {
      return;
    }
    const deadline = Date.now() + timeoutMs;
    this.backoffMs_ = RETRY_INITIAL_MS;
    while (Date.now() < deadline) {
      if (this.queue_.length === 0 && !this.pumping_) {
        return;
      }
      if (!this.pumping_) {
        if (this.retryTimer_ !== null) {
          clearTimeout(this.retryTimer_);
          this.retryTimer_ = null;
        }
        this.kick();
      }
      await sleep(50);
    }
  }

  dispose(): void {
    this.disposed_ = true;
    if (this.retryTimer_ !== null) {
      clearTimeout(this.retryTimer_);
      this.retryTimer_ = null;
    }
    if (this.activeController_ !== null) {
      this.activeController_.abort();
      this.activeController_ = null;
    }
    this.queue_ = [];
  }

  private kick(): void {
    if (this.disposed_ || this.pumping_ || this.retryTimer_ !== null) {
      return;
    }
    void this.pump();
  }

  private scheduleRetry(): void {
    if (this.disposed_ || this.retryTimer_ !== null) {
      return;
    }
    const delay = this.backoffMs_;
    this.backoffMs_ = Math.min(this.backoffMs_ * 2, RETRY_MAX_MS);
    const timer = setTimeout(() => {
      this.retryTimer_ = null;
      this.kick();
    }, delay);
    const maybeUnref = timer as unknown as { unref?: () => void };
    if (typeof maybeUnref.unref === "function") {
      maybeUnref.unref();
    }
    this.retryTimer_ = timer;
  }

  private async pump(): Promise<void> {
    if (this.pumping_) {
      return;
    }
    this.pumping_ = true;
    let retry = false;
    try {
      while (!this.disposed_ && this.queue_.length > 0) {
        const event = this.queue_.shift();
        if (event === undefined) {
          break;
        }
        const outcome = await this.send(event);
        if (outcome === "retry") {
          this.queue_.unshift(event);
          retry = true;
          break;
        }
        this.backoffMs_ = RETRY_INITIAL_MS;
        if (this.queue_.length < MAX_QUEUE_EVENTS / 2) {
          this.overflowReported_ = false;
        }
      }
    } finally {
      this.pumping_ = false;
      if (retry) {
        this.scheduleRetry();
      }
    }
  }

  private async send(event: QueuedEvent): Promise<DeliveryOutcome> {
    const controller = new AbortController();
    this.activeController_ = controller;
    const timeout = setTimeout(() => controller.abort(), REQUEST_TIMEOUT_MS);
    const maybeUnref = timeout as unknown as { unref?: () => void };
    if (typeof maybeUnref.unref === "function") {
      maybeUnref.unref();
    }
    try {
      const response = await fetch(this.eventsUrl_, {
        method: "POST",
        headers: {
          Authorization: `Bearer ${this.token_}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify(event),
        signal: controller.signal,
      });
      await response.arrayBuffer();
      if (response.ok) {
        return "ok";
      }
      if (
        response.status >= 500 ||
        response.status === 408 ||
        response.status === 429
      ) {
        return "retry";
      }
      this.reportPermanentFailure(
        `agent-hub: event ingest rejected ${event.event_type}: HTTP ${response.status}`
      );
      return "drop";
    } catch (error) {
      if (this.disposed_) {
        return "drop";
      }
      if (isPreDeliveryFailure(error)) {
        return "retry";
      }
      this.reportPermanentFailure(
        `agent-hub: event ingest failed for ${event.event_type}; dropping event`
      );
      return "drop";
    } finally {
      clearTimeout(timeout);
      if (this.activeController_ === controller) {
        this.activeController_ = null;
      }
    }
  }

  private reportPermanentFailure(message: string): void {
    if (this.permanentFailureReported_) {
      return;
    }
    this.permanentFailureReported_ = true;
    console.error(message);
  }
}

function fitTerminalLine(text: string, width: number): string {
  const limit = Number.isFinite(width) && width > 0 ? Math.floor(width) : 80;
  if (text.length <= limit) {
    return text;
  }
  if (limit <= 1) {
    return text.slice(0, limit);
  }
  return text.slice(0, limit - 1) + "...";
}

class TerminalAgentHubPanel {
  private readonly getState_: () => PanelState;
  private readonly onClose_: () => void;

  constructor(
    _theme: unknown,
    getState: () => PanelState,
    onClose: () => void
  ) {
    this.getState_ = getState;
    this.onClose_ = onClose;
  }

  handleInput(data: string): void {
    if (data === "q" || data === "\x1b") {
      this.onClose_();
    }
  }

  render(width: number): string[] {
    const state = this.getState_();
    const lines: string[] = [
      "Agent Hub",
      "status: " + (state.enabled ? "enabled" : "disabled"),
    ];
    if (!state.enabled && state.reason.length > 0) {
      lines.push(state.reason);
    }
    lines.push("url: " + (state.ingest_url || "-"));
    lines.push("session: " + (state.session_id || "-"));
    if (state.status.text.length > 0) {
      lines.push("panel: " + state.status.text);
    }
    lines.push("recent messages:");
    if (state.messages.length === 0) {
      lines.push("  (none)");
    } else {
      for (const message of state.messages) {
        const id = typeof message.id === "number" ? message.id : "?";
        const fromMachine =
          typeof message.from_machine_id === "string"
            ? message.from_machine_id
            : "?";
        const fromSession =
          typeof message.from_session_id === "string"
            ? message.from_session_id
            : "?";
        const body = typeof message.body === "string" ? message.body : "";
        lines.push(`  #${id} ${fromMachine}/${fromSession}: ${body}`);
      }
    }
    lines.push(
      "Use /agent-hub in Pi Web for the interactive send panel. Press q or Esc to close."
    );
    return lines.map((line) => fitTerminalLine(line, width));
  }

  invalidate(): void {}
}

function formatAgentMessageContent(message: JsonRecord): string {
  const id = typeof message.id === "number" ? message.id : "?";
  const fromMachine =
    typeof message.from_machine_id === "string"
      ? message.from_machine_id
      : "unknown";
  const fromSession =
    typeof message.from_session_id === "string"
      ? message.from_session_id
      : "unknown";
  const body = typeof message.body === "string" ? message.body : "";
  return `[agent-hub message #${id} from ${fromMachine}/${fromSession}]\n${body}`;
}

class InboxConsumer {
  private readonly pi_: ExtensionAPI;
  private readonly inboxUrl_: string;
  private readonly ackUrl_: string;
  private readonly token_: string;
  private readonly sessionId_: string;
  private readonly onInjected_: ((message: JsonRecord) => void) | undefined;
  private timer_: ReturnType<typeof setInterval> | null = null;
  private disposed_ = false;
  private polling_ = false;
  private injectedIds_ = new Set<number>();
  private failureReported_ = false;
  private injectionFailureReported_ = false;

  constructor(
    pi: ExtensionAPI,
    baseUrl: string,
    token: string,
    sessionId: string,
    onInjected?: (message: JsonRecord) => void
  ) {
    this.pi_ = pi;
    this.inboxUrl_ =
      baseUrl + "/inbox?session_id=" + encodeURIComponent(sessionId);
    this.ackUrl_ = baseUrl + "/inbox/ack";
    this.token_ = token;
    this.sessionId_ = sessionId;
    this.onInjected_ = onInjected;
  }

  start(): void {
    if (this.disposed_ || this.timer_ !== null) {
      return;
    }
    void this.poll();
    const timer = setInterval(() => {
      void this.poll();
    }, INBOX_POLL_INTERVAL_MS);
    const maybeUnref = timer as unknown as { unref?: () => void };
    if (typeof maybeUnref.unref === "function") {
      maybeUnref.unref();
    }
    this.timer_ = timer;
  }

  dispose(): void {
    this.disposed_ = true;
    if (this.timer_ !== null) {
      clearInterval(this.timer_);
      this.timer_ = null;
    }
    this.injectedIds_.clear();
  }

  private async fetchWithTimeout(
    url: string,
    init: RequestInit
  ): Promise<Response> {
    const controller = new AbortController();
    const timeout = setTimeout(
      () => controller.abort(),
      INBOX_REQUEST_TIMEOUT_MS
    );
    const maybeUnref = timeout as unknown as { unref?: () => void };
    if (typeof maybeUnref.unref === "function") {
      maybeUnref.unref();
    }
    try {
      return await fetch(url, { ...init, signal: controller.signal });
    } finally {
      clearTimeout(timeout);
    }
  }

  private reportFailure(message: string): void {
    if (this.failureReported_) {
      return;
    }
    this.failureReported_ = true;
    console.error(message);
  }

  private async poll(): Promise<void> {
    if (this.disposed_ || this.polling_) {
      return;
    }
    this.polling_ = true;
    try {
      const response = await this.fetchWithTimeout(this.inboxUrl_, {
        headers: { Authorization: `Bearer ${this.token_}` },
      });
      const text = await response.text();
      if (this.disposed_) {
        return;
      }
      if (!response.ok) {
        if (
          response.status >= 400 &&
          response.status < 500 &&
          response.status !== 408 &&
          response.status !== 429
        ) {
          this.reportFailure(
            `agent-hub: inbox fetch rejected: HTTP ${response.status}`
          );
        }
        return;
      }
      this.failureReported_ = false;
      let payload: unknown;
      try {
        payload = JSON.parse(text);
      } catch {
        return;
      }
      const record = asRecord(payload);
      const messages = record?.messages;
      if (!Array.isArray(messages)) {
        return;
      }
      for (const raw of messages) {
        if (this.disposed_) {
          return;
        }
        const message = asRecord(raw);
        if (
          message === null ||
          typeof message.id !== "number" ||
          !Number.isInteger(message.id) ||
          message.id <= 0 ||
          typeof message.body !== "string"
        ) {
          continue;
        }
        await this.handleMessage(message, message.id);
      }
    } catch {
      // Network and timeout failures retry on the next poll.
    } finally {
      this.polling_ = false;
    }
  }

  private async handleMessage(
    message: JsonRecord,
    messageId: number
  ): Promise<void> {
    if (!this.injectedIds_.has(messageId)) {
      try {
        const details: JsonRecord = { message_id: messageId };
        addStringField(details, "from_machine_id", message.from_machine_id);
        addStringField(details, "from_session_id", message.from_session_id);
        addNumberField(details, "created_at_ms", message.created_at_ms);
        this.pi_.sendMessage(
          {
            customType: AGENT_MESSAGE_CUSTOM_TYPE,
            content: formatAgentMessageContent(message),
            display: true,
            details,
          },
          { deliverAs: "steer", triggerTurn: true }
        );
      } catch {
        if (!this.injectionFailureReported_) {
          this.injectionFailureReported_ = true;
          console.error(
            "agent-hub: failed to inject agent message into pi session"
          );
        }
        return;
      }
      this.injectionFailureReported_ = false;
      this.injectedIds_.add(messageId);
      this.onInjected_?.(message);
      if (this.injectedIds_.size > MAX_TRACKED_MESSAGE_IDS) {
        const oldest = this.injectedIds_.values().next().value;
        if (oldest !== undefined) {
          this.injectedIds_.delete(oldest);
        }
      }
    }
    await this.ackMessage(messageId);
  }

  private async ackMessage(messageId: number): Promise<void> {
    try {
      const response = await this.fetchWithTimeout(this.ackUrl_, {
        method: "POST",
        headers: {
          Authorization: `Bearer ${this.token_}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          session_id: this.sessionId_,
          message_id: messageId,
        }),
      });
      await response.text();
      if (this.disposed_) {
        return;
      }
      if (response.ok) {
        this.injectedIds_.delete(messageId);
        return;
      }
      if (
        response.status >= 400 &&
        response.status < 500 &&
        response.status !== 408 &&
        response.status !== 429
      ) {
        this.reportFailure(
          `agent-hub: inbox ack rejected: HTTP ${response.status}`
        );
      }
    } catch {
      // Retry acknowledgement on the next poll without re-injecting.
    }
  }
}

export default function agentHubExtension(pi: ExtensionAPI): void {
  let initialized = false;
  let disabledNotified = false;
  let sessionId = "";
  let shipper: EventShipper | null = null;
  let inbox: InboxConsumer | null = null;
  let activeBaseUrl = "";
  let activeConfiguredUrl = "";
  let activeToken = "";
  let activeSessionId = "";
  let disabledReason = "";
  let recentMessages: JsonRecord[] = [];
  let panelStatus: PanelStatus = { kind: "idle", text: "" };
  let panelRedraw: (() => void) | null = null;

  function recordInboundMessage(message: JsonRecord): void {
    const id = typeof message.id === "number" ? message.id : 0;
    if (id <= 0) {
      return;
    }
    for (const existing of recentMessages) {
      if (existing.id === id) {
        return;
      }
    }
    const entry: JsonRecord = {
      id,
      body: truncateText(
        typeof message.body === "string" ? message.body : "",
        PANEL_MESSAGE_BODY_CHARS
      ),
    };
    addStringField(entry, "from_machine_id", message.from_machine_id);
    addStringField(entry, "from_session_id", message.from_session_id);
    addNumberField(entry, "created_at_ms", message.created_at_ms);
    recentMessages.unshift(entry);
    while (recentMessages.length > PANEL_RECENT_MESSAGE_LIMIT) {
      recentMessages.pop();
    }
    panelRedraw?.();
  }

  function currentPanelState(): PanelState {
    return {
      enabled:
        activeBaseUrl.length > 0 &&
        activeToken.length > 0 &&
        activeSessionId.length > 0 &&
        typeof fetch === "function",
      ingest_url:
        activeBaseUrl.length > 0 ? activeBaseUrl : activeConfiguredUrl,
      session_id: activeSessionId,
      reason: disabledReason,
      messages: recentMessages.slice(0, PANEL_RECENT_MESSAGE_LIMIT),
      status: { kind: panelStatus.kind, text: panelStatus.text },
    };
  }

  function setPanelStatus(kind: PanelStatusKind, text: string): void {
    panelStatus = { kind, text };
    if (panelRedraw !== null) {
      panelRedraw();
    }
  }

  async function handlePanelMessage(message: unknown): Promise<void> {
    const record = asRecord(message);
    if (record === null || record.type !== "send") {
      return;
    }
    if (
      activeBaseUrl.length === 0 ||
      activeToken.length === 0 ||
      activeSessionId.length === 0 ||
      typeof fetch !== "function"
    ) {
      setPanelStatus(
        "error",
        disabledReason.length > 0 ? disabledReason : "agent-hub is not configured"
      );
      return;
    }
    const targetMachineId =
      typeof record.target_machine_id === "string"
        ? record.target_machine_id.trim()
        : "";
    const targetSessionId =
      typeof record.target_session_id === "string"
        ? record.target_session_id.trim()
        : "";
    const body = typeof record.body === "string" ? record.body : "";
    if (
      targetMachineId.length === 0 ||
      targetSessionId.length === 0 ||
      body.trim().length === 0
    ) {
      setPanelStatus(
        "error",
        "Target machine, target session and message body are required."
      );
      return;
    }
    if (body.length > MAX_OUTGOING_MESSAGE_CHARS) {
      setPanelStatus("error", "Message body is too long.");
      return;
    }
    setPanelStatus(
      "sending",
      `Sending to ${targetMachineId}/${targetSessionId}...`
    );
    const controller = new AbortController();
    const timeout = setTimeout(
      () => controller.abort(),
      PANEL_REQUEST_TIMEOUT_MS
    );
    const maybeUnref = timeout as unknown as { unref?: () => void };
    if (typeof maybeUnref.unref === "function") {
      maybeUnref.unref();
    }
    try {
      const response = await fetch(activeBaseUrl + "/messages", {
        method: "POST",
        headers: {
          Authorization: `Bearer ${activeToken}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          session_id: activeSessionId,
          target_machine_id: targetMachineId,
          target_session_id: targetSessionId,
          body,
        }),
        signal: controller.signal,
      });
      const text = await response.text();
      let payload: JsonRecord | null = null;
      try {
        payload = asRecord(JSON.parse(text));
      } catch {
        payload = null;
      }
      if (response.ok) {
        const queued =
          payload !== null ? asRecord(payload.message) : null;
        const queuedId =
          queued !== null && typeof queued.id === "number" ? queued.id : null;
        setPanelStatus(
          "ok",
          queuedId !== null
            ? `Message queued (#${queuedId}).`
            : "Message queued."
        );
      } else {
        const code =
          payload !== null && typeof payload.code === "string"
            ? payload.code
            : payload !== null && typeof payload.error === "string"
              ? payload.error
              : "";
        const messageText =
          payload !== null && typeof payload.message === "string"
            ? payload.message
            : "";
        let detail = `HTTP ${response.status}`;
        if (messageText.length > 0 && code.length > 0) {
          detail = `${messageText} (${code})`;
        } else if (messageText.length > 0) {
          detail = messageText;
        } else if (code.length > 0) {
          detail = code;
        }
        setPanelStatus("error", `Send failed: ${detail}`);
      }
    } catch {
      setPanelStatus(
        "error",
        controller.signal.aborted
          ? "Send failed: request timed out"
          : "Send failed: request failed"
      );
    } finally {
      clearTimeout(timeout);
    }
  }

  function initialize(ctx: ExtensionContext): boolean {
    if (initialized) {
      return shipper !== null;
    }
    initialized = true;
    const token = process.env.AGENT_HUB_INGEST_TOKEN ?? "";
    const rawUrl = (process.env.AGENT_HUB_INGEST_URL ?? "").trim();
    const configuredUrl =
      rawUrl.length > 0 ? rawUrl : DEFAULT_INGEST_URL;
    const baseUrl = normalizeIngestUrl(configuredUrl);
    const override = (process.env.AGENT_HUB_SESSION_ID ?? "").trim();
    const resolvedSessionId =
      override.length > 0 ? override : ctx.sessionManager.getSessionId();
    activeConfiguredUrl = configuredUrl;
    activeBaseUrl = baseUrl ?? "";
    activeToken = token;
    activeSessionId = resolvedSessionId;
    disabledReason = "";
    if (
      token.length === 0 ||
      baseUrl === null ||
      resolvedSessionId.length === 0 ||
      typeof fetch !== "function"
    ) {
      const message =
        token.length === 0
          ? "agent-hub: AGENT_HUB_INGEST_TOKEN is not set; pi session events are not reported"
          : baseUrl === null
            ? "agent-hub: AGENT_HUB_INGEST_URL must be an http loopback origin"
            : "agent-hub: event reporting is unavailable; pi session events are not reported";
      disabledReason = message;
      if (!disabledNotified) {
        disabledNotified = true;
        if (ctx.hasUI) {
          ctx.ui.notify(message, "warning");
        } else {
          console.error(message);
        }
      }
      return false;
    }
    sessionId = resolvedSessionId;
    shipper = new EventShipper(baseUrl, token);
    if (inbox === null) {
      inbox = new InboxConsumer(
        pi,
        baseUrl,
        token,
        resolvedSessionId,
        recordInboundMessage
      );
      inbox.start();
    }
    return true;
  }

  function report(
    ctx: ExtensionContext,
    eventType: string,
    payload: JsonRecord
  ): void {
    if (!initialize(ctx) || shipper === null) {
      return;
    }
    shipper.enqueue(sessionId, eventType, payload);
  }

  function reportUsage(
    ctx: ExtensionContext,
    kind: UsageKind,
    usage: unknown,
    message: JsonRecord | null
  ): void {
    const payload = buildUsagePayload(ctx, kind, usage, message);
    if (payload !== null) {
      report(ctx, "usage", payload);
    }
  }

  function stopInbox(): void {
    if (inbox !== null) {
      inbox.dispose();
      inbox = null;
    }
  }

  function resetSession(): void {
    stopInbox();
    initialized = false;
    sessionId = "";
    activeBaseUrl = "";
    activeConfiguredUrl = "";
    activeToken = "";
    activeSessionId = "";
    disabledReason = "";
    recentMessages = [];
    panelStatus = { kind: "idle", text: "" };
    panelRedraw = null;
  }

  pi.on("session_start", (event, ctx) => {
    if (!initialize(ctx)) {
      return;
    }
    const payload: JsonRecord = {
      runtime: "pi",
      reason: event.reason,
      local_session_id: ctx.sessionManager.getSessionId(),
    };
    addStringField(payload, "label", ctx.sessionManager.getSessionName());
    if (ctx.model) {
      addStringField(payload, "provider", ctx.model.provider);
      addStringField(payload, "model", ctx.model.id);
    }
    report(ctx, "session_start", payload);
  });

  pi.on("session_info_changed", (event, ctx) => {
    const payload: JsonRecord = {
      runtime: "pi",
      label: typeof event.name === "string" ? event.name : "",
    };
    report(ctx, "session_info_changed", payload);
  });

  pi.on("session_compact", (event, ctx) => {
    const payload: JsonRecord = {
      runtime: "pi",
      reason: event.reason,
      will_retry: Boolean(event.willRetry),
      from_extension: Boolean(event.fromExtension),
    };
    const compaction = asRecord(event.compactionEntry);
    if (compaction !== null) {
      addNumberField(payload, "tokens_before", compaction.tokensBefore);
    }
    report(ctx, "session_compact", payload);
    if (compaction !== null && compaction.usage !== undefined) {
      reportUsage(ctx, "compaction", compaction.usage, null);
    }
  });

  pi.on("agent_start", (_event, ctx) => {
    report(ctx, "agent_start", {});
  });

  pi.on("agent_settled", (event, ctx) => {
    report(ctx, "agent_settled", { aborted: Boolean(event.aborted) });
  });

  pi.on("tool_execution_start", (event, ctx) => {
    report(ctx, "tool_call", {
      tool: String(event.toolName),
      arguments: sanitizeToolArguments(event.args),
    });
  });

  pi.on("tool_execution_end", (event, ctx) => {
    const payload: JsonRecord = {
      tool: String(event.toolName),
      content: truncateText(
        extractText(event.result),
        MAX_TOOL_RESULT_CHARS
      ),
      is_error: Boolean(event.isError),
    };
    addNumberField(payload, "duration_ms", event.durationMs);
    report(ctx, "tool_result", payload);
  });

  pi.on("message_end", (event, ctx) => {
    const message = asRecord(event.message);
    if (message === null) {
      return;
    }
    if (message.role === "assistant") {
      reportUsage(ctx, "assistant", message.usage, message);
      return;
    }
    if (message.role === "toolResult") {
      reportUsage(ctx, "tool_result", message.usage, message);
    }
  });

  pi.on("session_shutdown", async (event, ctx) => {
    stopInbox();
    if (shipper === null) {
      resetSession();
      return;
    }
    report(ctx, "session_shutdown", { runtime: "pi", reason: event.reason });
    const current = shipper;
    await current.flush(SHUTDOWN_FLUSH_MS);
    current.dispose();
    shipper = null;
    resetSession();
  });

  if (typeof pi.registerCommand === "function") {
    pi.registerCommand("agent-hub", {
      description:
        "Open the Agent Hub session panel (interactive message card in Pi Web)",
      handler: async (_args: string, ctx: ExtensionContext) => {
        initialize(ctx);
        if (!ctx.hasUI || ctx.mode !== "tui") {
          if (ctx.hasUI) {
            ctx.ui.notify(
              "Agent Hub panel needs an interactive session.",
              "warning"
            );
          }
          return;
        }
        if (panelRedraw !== null) {
          ctx.ui.notify("Agent Hub panel is already open.", "info");
          return;
        }
        panelStatus = { kind: "idle", text: "" };
        await ctx.ui.custom<void>((tui, theme, _keybindings, done) => {
          panelRedraw = () => tui.requestRender();
          if (pi.events && typeof pi.events.emit === "function") {
            pi.events.emit("pi-web/v1/claim-ui", {
              entry: "./web/agent-hub-card.ts",
              placement: "panel",
              props: currentPanelState,
              onMessage: (message: unknown) => {
                void handlePanelMessage(message);
              },
            });
          }
          return new TerminalAgentHubPanel(theme, currentPanelState, () =>
            done()
          );
        });
        panelRedraw = null;
      },
    });
  }
}
