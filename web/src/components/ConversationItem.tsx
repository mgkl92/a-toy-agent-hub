import type { ReactNode } from "react";
import { isRecord, payloadText, prettyJson } from "../format";
import type { SessionItem } from "../types";
import { ChevronIcon, ToolIcon } from "./Icons";

function stringField(payload: Record<string, unknown>, key: string): string {
  const value = payload[key];
  return typeof value === "string" ? value : "";
}

function displayValue(value: unknown): string {
  if (typeof value === "string") {
    return value;
  }
  return prettyJson(value);
}

function truncateText(text: string, max = 6000): string {
  if (text.length <= max) {
    return text;
  }
  return `${text.slice(0, max)}\n… (truncated in view)`;
}

function extractContentText(content: unknown): string {
  if (typeof content === "string") {
    return content;
  }
  if (Array.isArray(content)) {
    return content
      .map((entry) => extractContentText(entry))
      .filter((part) => part.length > 0)
      .join("\n");
  }
  if (isRecord(content)) {
    if (typeof content.text === "string") {
      return content.text;
    }
    if (content.content !== undefined) {
      return extractContentText(content.content);
    }
  }
  return "";
}

function TinyBadge({
  children,
  tone = "slate",
}: {
  children: ReactNode;
  tone?: "slate" | "amber" | "emerald" | "rose" | "indigo";
}) {
  const classes: Record<string, string> = {
    slate: "border-slate-700 bg-slate-800/80 text-slate-300",
    amber: "border-amber-400/30 bg-amber-500/10 text-amber-200",
    emerald: "border-emerald-400/30 bg-emerald-500/10 text-emerald-300",
    rose: "border-rose-400/30 bg-rose-500/10 text-rose-300",
    indigo: "border-indigo-400/30 bg-indigo-500/10 text-indigo-200",
  };
  return (
    <span className={`inline-flex items-center rounded-full border px-1.5 py-0.5 text-[10px] font-medium ${classes[tone]}`}>
      {children}
    </span>
  );
}

function MessageItem({
  item,
  role,
}: {
  item: SessionItem;
  role: "user" | "agent";
}) {
  const text = payloadText(item.payload) || prettyJson(item.payload);
  const isUser = role === "user";
  return (
    <div className={`flex flex-col ${isUser ? "items-end" : "items-start"}`}>
      <div className="mb-1 flex items-center gap-2 text-[11px] text-slate-500">
        <span>{isUser ? "You" : "Agent"}</span>
        {!item.completed ? <TinyBadge tone="indigo">streaming</TinyBadge> : null}
        {item.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        <span className="font-mono text-slate-600">#{item.item_seq}</span>
      </div>
      <div
        className={`max-w-[88%] whitespace-pre-wrap break-words rounded-2xl px-3.5 py-2.5 text-sm leading-relaxed ${
          isUser
            ? "rounded-br-md border border-indigo-400/25 bg-indigo-500/15 text-indigo-50"
            : "rounded-bl-md border border-slate-700/70 bg-slate-900 text-slate-100"
        }`}
      >
        {text}
      </div>
    </div>
  );
}

function ThoughtItem({ item }: { item: SessionItem }) {
  const text = payloadText(item.payload) || prettyJson(item.payload);
  return (
    <details className="group rounded-xl border border-slate-800 bg-slate-900/50">
      <summary className="flex cursor-pointer list-none items-center gap-2 px-3 py-2 text-xs text-slate-400 hover:text-slate-200 [&::-webkit-details-marker]:hidden">
        <ChevronIcon className="h-3.5 w-3.5 transition group-open:rotate-90" />
        <span className="font-medium">Reasoning</span>
        {!item.completed ? <TinyBadge tone="indigo">thinking</TinyBadge> : null}
        {item.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        <span className="ml-auto font-mono text-[10px] text-slate-600">#{item.item_seq}</span>
      </summary>
      <div className="whitespace-pre-wrap break-words border-t border-slate-800 px-3 py-2.5 text-xs leading-relaxed text-slate-400">
        {text}
      </div>
    </details>
  );
}

function ToolCallItem({ item }: { item: SessionItem }) {
  const { payload } = item;
  const title = stringField(payload, "title") || stringField(payload, "toolCallId") || "Tool call";
  const toolCallId = stringField(payload, "toolCallId");
  const kind = stringField(payload, "kind");
  const status = stringField(payload, "status") || (item.completed ? "completed" : "in_progress");
  const tone =
    status === "completed"
      ? "emerald"
      : status === "failed"
        ? "rose"
        : status === "pending"
          ? "slate"
          : "amber";
  const input = payload.rawInput;
  const output = payload.rawOutput;
  const content = payload.content;
  const contentText = extractContentText(content);
  const hasDetails = input !== undefined || output !== undefined || content !== undefined;

  return (
    <div className="rounded-xl border border-slate-800 bg-slate-900/60">
      <div className="flex flex-wrap items-center gap-2 px-3 py-2">
        <ToolIcon className="h-3.5 w-3.5 shrink-0 text-slate-400" />
        <span className="text-xs font-medium text-slate-200">{title}</span>
        {kind ? <TinyBadge>{kind}</TinyBadge> : null}
        <TinyBadge tone={tone}>{status.replace(/_/g, " ")}</TinyBadge>
        {item.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        {toolCallId ? (
          <span className="ml-auto font-mono text-[10px] text-slate-600">{toolCallId}</span>
        ) : null}
      </div>
      {contentText.length > 0 ? (
        <pre className="console-scrollbar mx-3 mb-2 max-h-64 overflow-auto whitespace-pre-wrap break-words rounded-lg border border-slate-800 bg-slate-950/70 p-2.5 text-[11px] leading-relaxed text-slate-300">
          {truncateText(contentText)}
        </pre>
      ) : null}
      {hasDetails ? (
        <details className="border-t border-slate-800/70">
          <summary className="cursor-pointer select-none px-3 py-1.5 text-[11px] text-slate-500 hover:text-slate-300">
            Tool details
          </summary>
          <div className="space-y-2 px-3 pb-3">
            {input !== undefined ? (
              <div>
                <div className="mb-1 text-[10px] uppercase tracking-wider text-slate-500">Input</div>
                <pre className="console-scrollbar max-h-48 overflow-auto whitespace-pre-wrap break-words rounded-lg border border-slate-800 bg-slate-950/70 p-2 text-[11px] text-slate-300">
                  {truncateText(displayValue(input))}
                </pre>
              </div>
            ) : null}
            {output !== undefined ? (
              <div>
                <div className="mb-1 text-[10px] uppercase tracking-wider text-slate-500">Output</div>
                <pre className="console-scrollbar max-h-48 overflow-auto whitespace-pre-wrap break-words rounded-lg border border-slate-800 bg-slate-950/70 p-2 text-[11px] text-slate-300">
                  {truncateText(displayValue(output))}
                </pre>
              </div>
            ) : null}
            {content !== undefined && contentText.length === 0 ? (
              <div>
                <div className="mb-1 text-[10px] uppercase tracking-wider text-slate-500">Content</div>
                <pre className="console-scrollbar max-h-48 overflow-auto whitespace-pre-wrap break-words rounded-lg border border-slate-800 bg-slate-950/70 p-2 text-[11px] text-slate-300">
                  {truncateText(prettyJson(content))}
                </pre>
              </div>
            ) : null}
          </div>
        </details>
      ) : null}
    </div>
  );
}

function UsageItem({ item }: { item: SessionItem }) {
  const { payload } = item;
  const used = payload.used;
  const size = payload.size;
  const cost = payload.cost;
  const parts: string[] = [];
  if (typeof used === "number") {
    parts.push(typeof size === "number" ? `${used} / ${size} tokens` : `${used} tokens`);
  }
  if (cost !== undefined && cost !== null) {
    if (isRecord(cost) && typeof cost.amount === "number") {
      const currency = typeof cost.currency === "string" ? ` ${cost.currency}` : "";
      parts.push(`cost ${cost.amount}${currency}`);
    } else {
      parts.push(`cost ${displayValue(cost)}`);
    }
  }
  const fallback = parts.length > 0 ? parts.join(" · ") : prettyJson(payload);
  return (
    <div className="flex justify-center">
      <div className="rounded-full border border-slate-800 bg-slate-900/60 px-3 py-1 text-[11px] text-slate-500">
        Usage · {fallback}
      </div>
    </div>
  );
}

function TurnEndItem({ item }: { item: SessionItem }) {
  const stopReason = stringField(item.payload, "stop_reason") || "completed";
  const errorCode = stringField(item.payload, "error_code");
  const errorMessage = stringField(item.payload, "error_message");
  return (
    <div className="flex items-center gap-3 py-1">
      <div className="h-px flex-1 bg-slate-800" />
      <div className="flex flex-wrap items-center justify-center gap-1.5 text-[11px] text-slate-500">
        <span>Turn ended · {stopReason.replace(/_/g, " ")}</span>
        {errorCode ? <TinyBadge tone="rose">{errorCode}</TinyBadge> : null}
        {errorMessage ? <span className="text-rose-300/80">{errorMessage}</span> : null}
      </div>
      <div className="h-px flex-1 bg-slate-800" />
    </div>
  );
}

function ErrorItem({ item }: { item: SessionItem }) {
  const code = stringField(item.payload, "code") || "error";
  const message = stringField(item.payload, "message") || prettyJson(item.payload);
  return (
    <div className="rounded-xl border border-rose-500/30 bg-rose-500/10 px-3.5 py-2.5">
      <div className="text-xs font-semibold text-rose-200">{code}</div>
      <div className="mt-1 whitespace-pre-wrap break-words text-xs text-rose-100/85">{message}</div>
    </div>
  );
}

function NoticeItem({ item }: { item: SessionItem }) {
  const text = payloadText(item.payload);
  const startup = item.payload.startup === true;
  const body = text.length > 0 ? text : prettyJson(item.payload);
  return (
    <div className="rounded-xl border border-slate-800 bg-slate-900/40 px-3.5 py-2.5">
      <div className="mb-1 flex items-center gap-2 text-[11px] text-slate-500">
        <span>{startup ? "Runtime startup" : "Runtime notice"}</span>
        {!item.completed ? <TinyBadge tone="indigo">streaming</TinyBadge> : null}
        {item.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
      </div>
      <div className="whitespace-pre-wrap break-words text-xs leading-relaxed text-slate-300">
        {body}
      </div>
    </div>
  );
}

function GenericItem({ item }: { item: SessionItem }) {
  return (
    <details className="rounded-xl border border-slate-800 bg-slate-900/50">
      <summary className="flex cursor-pointer list-none items-center gap-2 px-3 py-2 text-xs text-slate-300 [&::-webkit-details-marker]:hidden">
        <ChevronIcon className="h-3.5 w-3.5 text-slate-500 transition group-open:rotate-90" />
        <span className="font-medium">{item.kind}</span>
        {item.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        <span className="ml-auto font-mono text-[10px] text-slate-600">#{item.item_seq}</span>
      </summary>
      <pre className="console-scrollbar max-h-64 overflow-auto whitespace-pre-wrap break-words border-t border-slate-800 px-3 py-2.5 text-[11px] text-slate-400">
        {prettyJson(item.payload)}
      </pre>
    </details>
  );
}

export function ConversationItem({ item }: { item: SessionItem }) {
  switch (item.kind) {
    case "user_message":
      return <MessageItem item={item} role="user" />;
    case "agent_message":
      return <MessageItem item={item} role="agent" />;
    case "agent_thought":
      return <ThoughtItem item={item} />;
    case "tool_call":
      return <ToolCallItem item={item} />;
    case "usage":
      return <UsageItem item={item} />;
    case "turn_end":
      return <TurnEndItem item={item} />;
    case "error":
      return <ErrorItem item={item} />;
    case "runtime_notice":
      return <NoticeItem item={item} />;
    default:
      return <GenericItem item={item} />;
  }
}
