// The Agent Hub web card for Pi Web (ADR 0008), drawn in a right-panel tab.
// It runs in a sandboxed frame with no network as a self-contained module:
// no imports, erasable TypeScript only, and nothing newer than old Safari
// (16.2) parses. Colors follow the app theme's CSS variables.

type PanelStatusKind = "idle" | "ok" | "error" | "sending";

type PanelStatus = {
  kind?: PanelStatusKind | string;
  text?: string;
};

type RecentMessage = {
  id?: unknown;
  from_machine_id?: unknown;
  from_session_id?: unknown;
  body?: unknown;
  created_at_ms?: unknown;
};

type State = {
  enabled?: boolean;
  ingest_url?: string;
  session_id?: string;
  reason?: string;
  messages?: RecentMessage[];
  status?: PanelStatus;
};

type Card = {
  el: HTMLElement;
  /** The panel state, as the extension's props() returned it. */
  props: State | undefined;
  send(message: unknown): boolean;
  cancel(): boolean;
};

const CSS = `
.agent-hub { box-sizing: border-box; display: flex; flex-direction: column; gap: 12px; width: 100%; max-width: 520px; margin: 0 auto; padding: 16px 4px 12px; color: var(--text); font-size: 13px; }
.agent-hub-head { display: flex; align-items: center; justify-content: space-between; gap: 12px; }
.agent-hub-title { margin: 0; font-size: 15px; font-weight: 600; }
.agent-hub-badge { display: inline-flex; align-items: center; gap: 5px; padding: 2px 8px; border-radius: 999px; background: var(--bg-subtle, var(--bg-hover)); font-size: 11px; color: var(--text-muted); }
.agent-hub-badge .dot { width: 7px; height: 7px; border-radius: 50%; background: var(--text-dim, var(--text-muted)); }
.agent-hub-badge.enabled .dot { background: var(--success, var(--accent)); }
.agent-hub-meta { display: grid; grid-template-columns: auto minmax(0, 1fr); gap: 4px 10px; font-size: 12px; color: var(--text-muted); }
.agent-hub-meta dt { margin: 0; color: var(--text-dim, var(--text-muted)); }
.agent-hub-meta dd { margin: 0; overflow-wrap: anywhere; }
.agent-hub-reason { margin: 0; padding: 8px 10px; border-radius: 8px; background: var(--bg-subtle, var(--bg-hover)); color: var(--warning, var(--text)); overflow-wrap: anywhere; }
.agent-hub-form { display: flex; flex-direction: column; gap: 8px; padding: 10px; border: 1px solid var(--border); border-radius: 10px; background: var(--bg-panel); }
.agent-hub-row { display: flex; gap: 8px; }
.agent-hub-label { display: flex; flex-direction: column; gap: 4px; flex: 1 1 0; min-width: 0; font-size: 11px; color: var(--text-muted); }
.agent-hub-input, .agent-hub-body { box-sizing: border-box; width: 100%; font: inherit; font-size: 13px; padding: 6px 8px; border-radius: 7px; border: 1px solid var(--border); background: var(--bg-input, var(--bg-panel)); color: var(--text); }
.agent-hub-body { min-height: 72px; resize: vertical; }
.agent-hub-input:focus-visible, .agent-hub-body:focus-visible { outline: 2px solid var(--accent); outline-offset: 1px; }
.agent-hub-input:disabled, .agent-hub-body:disabled { opacity: 0.55; cursor: not-allowed; }
.agent-hub-actions { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
.agent-hub-button { font: inherit; font-size: 12px; padding: 5px 12px; border-radius: 8px; border: 1px solid var(--border); background: none; color: var(--text); cursor: pointer; }
.agent-hub-button:hover { background: var(--bg-hover); }
.agent-hub-button:focus-visible { outline: 2px solid var(--accent); outline-offset: 1px; }
.agent-hub-button.primary { background: var(--accent); border-color: var(--accent); color: var(--accent-contrast, #fff); }
.agent-hub-button.primary:hover { background: var(--accent-hover, var(--accent)); }
.agent-hub-button:disabled { opacity: 0.5; cursor: not-allowed; }
.agent-hub-status { margin: 0; font-size: 12px; color: var(--text-muted); overflow-wrap: anywhere; }
.agent-hub-status.ok { color: var(--success, var(--accent)); }
.agent-hub-status.error { color: var(--danger, var(--text)); }
.agent-hub-status.sending { color: var(--text-muted); }
.agent-hub-messages { display: flex; flex-direction: column; gap: 6px; margin: 0; padding: 0; list-style: none; }
.agent-hub-message { padding: 8px 10px; border: 1px solid var(--border); border-radius: 8px; background: var(--bg-panel); }
.agent-hub-message-head { display: flex; justify-content: space-between; gap: 8px; margin-bottom: 4px; font-size: 11px; color: var(--text-muted); }
.agent-hub-message-body { margin: 0; white-space: pre-wrap; overflow-wrap: anywhere; }
.agent-hub-empty { margin: 0; font-size: 12px; color: var(--text-dim, var(--text-muted)); }
@media (prefers-reduced-motion: reduce) { .agent-hub * { transition: none !important; animation: none !important; } }
`;

function node<K extends keyof HTMLElementTagNameMap>(
  tag: K,
  className?: string,
  text?: string
): HTMLElementTagNameMap[K] {
  const element = document.createElement(tag);
  if (className) element.className = className;
  if (text !== undefined) element.textContent = text;
  return element;
}

export default function agentHubCard(initial: Card) {
  let card = initial;
  const style = node("style");
  style.textContent = CSS;
  document.head.appendChild(style);

  const root = node("div", "agent-hub");
  const head = node("div", "agent-hub-head");
  const title = node("h1", "agent-hub-title", "Agent Hub");
  const badge = node("span", "agent-hub-badge");
  const badgeDot = node("span", "dot");
  const badgeText = node("span", undefined, "Disabled");
  badge.append(badgeDot, badgeText);
  head.append(title, badge);

  const meta = node("dl", "agent-hub-meta");
  const urlLabel = node("dt", undefined, "Worker");
  const urlValue = node("dd", undefined, "-");
  const sessionLabel = node("dt", undefined, "Session");
  const sessionValue = node("dd", undefined, "-");
  meta.append(urlLabel, urlValue, sessionLabel, sessionValue);

  const reasonLine = node("p", "agent-hub-reason");
  reasonLine.hidden = true;

  const form = node("form", "agent-hub-form");
  const targetRow = node("div", "agent-hub-row");
  const machineLabel = node("label", "agent-hub-label", "Target machine");
  const machineInput = node("input", "agent-hub-input");
  machineInput.type = "text";
  machineInput.placeholder = "machine id";
  machineInput.autocomplete = "off";
  machineInput.spellcheck = false;
  machineLabel.append(machineInput);
  const sessionLabelInput = node("label", "agent-hub-label", "Target session");
  const sessionInput = node("input", "agent-hub-input");
  sessionInput.type = "text";
  sessionInput.placeholder = "session id";
  sessionInput.autocomplete = "off";
  sessionInput.spellcheck = false;
  sessionLabelInput.append(sessionInput);
  targetRow.append(machineLabel, sessionLabelInput);

  const bodyLabel = node("label", "agent-hub-label", "Message");
  const bodyInput = node("textarea", "agent-hub-body");
  bodyInput.placeholder = "Message body for the target session";
  bodyInput.rows = 3;
  bodyLabel.append(bodyInput);

  const actions = node("div", "agent-hub-actions");
  const sendButton = node("button", "agent-hub-button primary", "Send message");
  sendButton.type = "submit";
  sendButton.disabled = true;
  const closeButton = node("button", "agent-hub-button", "Close");
  closeButton.type = "button";
  actions.append(sendButton, closeButton);
  form.append(targetRow, bodyLabel, actions);
  form.addEventListener("submit", (event) => {
    event.preventDefault();
    if (sendButton.disabled) return;
    card.send({
      type: "send",
      target_machine_id: machineInput.value.trim(),
      target_session_id: sessionInput.value.trim(),
      body: bodyInput.value,
    });
  });
  closeButton.addEventListener("click", () => {
    card.cancel();
  });

  const statusLine = node("p", "agent-hub-status");
  statusLine.setAttribute("role", "status");
  statusLine.setAttribute("aria-live", "polite");

  const messagesTitle = node("div", "agent-hub-title", "Recent messages");
  const messageList = node("ul", "agent-hub-messages");
  const emptyLine = node("p", "agent-hub-empty", "No messages received in this session yet.");

  root.append(
    head,
    meta,
    reasonLine,
    form,
    statusLine,
    messagesTitle,
    messageList,
    emptyLine
  );
  card.el.appendChild(root);

  function formatTime(value: unknown): string {
    if (typeof value !== "number" || !Number.isFinite(value)) return "";
    const date = new Date(value);
    if (Number.isNaN(date.getTime())) return "";
    return date.toLocaleTimeString();
  }

  function draw(state: State | undefined) {
    if (!state || typeof state !== "object") return;
    const enabled = state.enabled === true;
    const reason = typeof state.reason === "string" ? state.reason : "";
    const status =
      state.status && typeof state.status === "object" ? state.status : {};
    const kind =
      typeof status.kind === "string" ? status.kind : "idle";
    const statusText = typeof status.text === "string" ? status.text : "";
    const sending = kind === "sending";
    const locked = !enabled || sending;

    badge.className = enabled ? "agent-hub-badge enabled" : "agent-hub-badge";
    badgeText.textContent = enabled ? "Enabled" : "Disabled";
    urlValue.textContent =
      typeof state.ingest_url === "string" && state.ingest_url.length > 0
        ? state.ingest_url
        : "-";
    sessionValue.textContent =
      typeof state.session_id === "string" && state.session_id.length > 0
        ? state.session_id
        : "-";
    reasonLine.hidden = enabled || reason.length === 0;
    reasonLine.textContent = reason;
    statusLine.className = "agent-hub-status " + kind;
    statusLine.textContent =
      statusText.length > 0
        ? statusText
        : enabled
          ? "Ready."
          : reason.length > 0
            ? reason
            : "Agent Hub is not configured.";
    machineInput.disabled = locked;
    sessionInput.disabled = locked;
    bodyInput.disabled = locked;
    sendButton.disabled = locked;

    while (messageList.firstChild) {
      messageList.removeChild(messageList.firstChild);
    }
    const messages = Array.isArray(state.messages) ? state.messages : [];
    emptyLine.hidden = messages.length > 0;
    for (const raw of messages) {
      const message =
        raw && typeof raw === "object" ? (raw as RecentMessage) : {};
      const item = node("li", "agent-hub-message");
      const messageHead = node("div", "agent-hub-message-head");
      const id = typeof message.id === "number" ? message.id : "?";
      const fromMachine =
        typeof message.from_machine_id === "string"
          ? message.from_machine_id
          : "?";
      const fromSession =
        typeof message.from_session_id === "string"
          ? message.from_session_id
          : "?";
      const time = formatTime(message.created_at_ms);
      const source = node(
        "span",
        undefined,
        `#${id} from ${fromMachine}/${fromSession}`
      );
      const when = node("span", undefined, time);
      messageHead.append(source, when);
      const messageBody = node(
        "p",
        "agent-hub-message-body",
        typeof message.body === "string" ? message.body : ""
      );
      item.append(messageHead, messageBody);
      messageList.appendChild(item);
    }
  }

  draw(card.props);

  return {
    update(next: Card) {
      card = next;
      draw(next.props);
    },
    dispose() {
      style.remove();
    },
  };
}
