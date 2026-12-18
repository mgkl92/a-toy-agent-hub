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
 */

import type { ExtensionAPI, ExtensionContext } from "@earendil-works/pi-coding-agent";

const DEFAULT_INGEST_URL = "http://127.0.0.1:8788";
const MAX_QUEUE_EVENTS = 128;
const REQUEST_TIMEOUT_MS = 2000;
const SHUTDOWN_FLUSH_MS = 1500;
const RETRY_INITIAL_MS = 250;
const RETRY_MAX_MS = 5000;

const MAX_ARG_STRING_CHARS = 1024;
const MAX_ARG_DEPTH = 4;
const MAX_ARG_ARRAY_ITEMS = 16;
const MAX_ARG_OBJECT_KEYS = 32;
const MAX_TOOL_ARGUMENTS_CHARS = 8192;
const MAX_TOOL_RESULT_CHARS = 8192;

type JsonRecord = Record<string, unknown>;
type DeliveryOutcome = "ok" | "drop" | "retry";
type UsageKind = "assistant" | "tool_result" | "compaction";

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

export default function agentHubExtension(pi: ExtensionAPI): void {
  let initialized = false;
  let disabledNotified = false;
  let sessionId = "";
  let shipper: EventShipper | null = null;

  function initialize(ctx: ExtensionContext): boolean {
    if (initialized) {
      return shipper !== null;
    }
    initialized = true;
    const token = process.env.AGENT_HUB_INGEST_TOKEN ?? "";
    const rawUrl = (process.env.AGENT_HUB_INGEST_URL ?? "").trim();
    const baseUrl = normalizeIngestUrl(
      rawUrl.length > 0 ? rawUrl : DEFAULT_INGEST_URL
    );
    const override = (process.env.AGENT_HUB_SESSION_ID ?? "").trim();
    const resolvedSessionId =
      override.length > 0 ? override : ctx.sessionManager.getSessionId();
    if (
      token.length === 0 ||
      baseUrl === null ||
      resolvedSessionId.length === 0 ||
      typeof fetch !== "function"
    ) {
      if (!disabledNotified) {
        disabledNotified = true;
        const message =
          token.length === 0
            ? "agent-hub: AGENT_HUB_INGEST_TOKEN is not set; pi session events are not reported"
            : baseUrl === null
              ? "agent-hub: AGENT_HUB_INGEST_URL must be an http loopback origin"
              : "agent-hub: event reporting is unavailable; pi session events are not reported";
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

  function resetSession(): void {
    initialized = false;
    sessionId = "";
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
}
