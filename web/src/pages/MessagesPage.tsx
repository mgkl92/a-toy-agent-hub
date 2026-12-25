import { useCallback, useEffect, useMemo, useRef, useState, type FormEvent } from "react";
import {
  describeError,
  isUnauthorized,
  listAgentMessages,
  listObservedSessions,
  sendOperatorMessage,
} from "../api";
import { resolveSessionCapabilities } from "../capabilities";
import { AlertIcon, MessagesIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { StateBadge } from "../components/StateBadge";
import { formatRelativeTime, formatTimestamp, shortId } from "../format";
import { AppLink, useRouter } from "../router";
import type { AgentMessage, HubNotification, Machine, ObservedSession } from "../types";
import { useLiveList } from "../useLiveList";

interface MessagesPageProps {
  machines: Machine[];
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

interface MessageFilters {
  state: string;
  machine: string;
  session: string;
  q: string;
}

function initialTarget(search: string): { machine: string; session: string } {
  const params = new URLSearchParams(search);
  return {
    machine: params.get("target_machine_id")?.trim() ?? params.get("machine_id")?.trim() ?? "",
    session: params.get("target_session_id")?.trim() ?? params.get("session_id")?.trim() ?? "",
  };
}

function matchesMessageFilters(message: AgentMessage, filters: MessageFilters): boolean {
  if (filters.state && message.state !== filters.state) {
    return false;
  }
  const fromMachine = (message.from_machine_id || "").toLowerCase();
  const toMachine = (message.to_machine_id || "").toLowerCase();
  const machineFilter = filters.machine.trim().toLowerCase();
  if (machineFilter && !fromMachine.includes(machineFilter) && !toMachine.includes(machineFilter)) {
    return false;
  }
  const fromSession = (message.from_session_id || "").toLowerCase();
  const toSession = (message.to_session_id || "").toLowerCase();
  const sessionFilter = filters.session.trim().toLowerCase();
  if (sessionFilter && !fromSession.includes(sessionFilter) && !toSession.includes(sessionFilter)) {
    return false;
  }
  const query = filters.q.trim().toLowerCase();
  if (query) {
    const haystack = [
      message.id,
      message.from_machine_id,
      message.from_session_id,
      message.to_machine_id,
      message.to_session_id,
      message.state,
      message.body,
    ]
      .map((value) => (value === null || value === undefined ? "" : String(value)))
      .join("\n")
      .toLowerCase();
    if (!haystack.includes(query)) {
      return false;
    }
  }
  return true;
}

export function MessagesPage({
  machines,
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: MessagesPageProps) {
  const { search } = useRouter();
  const initial = useMemo(() => initialTarget(search), [search]);
  const [targetMachine, setTargetMachine] = useState(initial.machine);
  const [targetSession, setTargetSession] = useState(initial.session);
  const [body, setBody] = useState("");
  const [sending, setSending] = useState(false);
  const [sendError, setSendError] = useState<string | null>(null);
  const [status, setStatus] = useState<string | null>(null);
  const [observed, setObserved] = useState<ObservedSession[]>([]);
  const [filters, setFilters] = useState<MessageFilters>({
    state: "",
    machine: "",
    session: "",
    q: "",
  });
  const bodyRef = useRef<HTMLTextAreaElement | null>(null);

  const load = useCallback((signal?: AbortSignal) => listAgentMessages(signal), []);
  const { items, loading, error, refresh } = useLiveList<AgentMessage>({
    load,
    notificationTypes: ["agent_message"],
    subscribeNotifications,
    reconnectTick,
    onUnauthorized,
  });

  useEffect(() => {
    const next = initialTarget(search);
    if (next.machine || next.session) {
      setTargetMachine(next.machine);
      setTargetSession(next.session);
      bodyRef.current?.focus();
    }
  }, [search]);

  useEffect(() => {
    const controller = new AbortController();
    listObservedSessions(controller.signal)
      .then((observedList) => {
        if (controller.signal.aborted) {
          return;
        }
        setObserved(observedList);
      })
      .catch((loadError: unknown) => {
        if (controller.signal.aborted) {
          return;
        }
        if (isUnauthorized(loadError)) {
          onUnauthorized();
        }
      });
    return () => controller.abort();
  }, [onUnauthorized, reconnectTick]);

  const machineOptions = useMemo(() => {
    const values = new Set<string>();
    for (const machine of machines) {
      values.add(machine.machine_id);
    }
    for (const session of observed) {
      values.add(session.machine_id);
    }
    for (const message of items) {
      if (message.from_machine_id) {
        values.add(message.from_machine_id);
      }
      if (message.to_machine_id) {
        values.add(message.to_machine_id);
      }
    }
    return [...values].sort((left, right) => left.localeCompare(right));
  }, [machines, observed, items]);

  const sessionOptions = useMemo(() => {
    const values = new Map<string, string>();
    for (const session of observed) {
      const capabilities = resolveSessionCapabilities(
        session.adapter,
        session.capabilities,
      );
      if (capabilities.inbox_messages) {
        values.set(session.session_id, session.machine_id);
      }
    }
    for (const message of items) {
      if (message.to_session_id && !values.has(message.to_session_id)) {
        values.set(message.to_session_id, message.to_machine_id);
      }
      if (message.from_session_id && !values.has(message.from_session_id)) {
        values.set(message.from_session_id, message.from_machine_id);
      }
    }
    return [...values.entries()];
  }, [observed, items]);

  const states = useMemo(() => {
    const values = new Set(["queued", "delivered", "consumed"]);
    for (const message of items) {
      if (message.state) {
        values.add(message.state);
      }
    }
    return [...values];
  }, [items]);

  const filtered = useMemo(
    () => items.filter((message) => matchesMessageFilters(message, filters)),
    [items, filters],
  );
  const hasFilters =
    filters.state !== "" ||
    filters.machine.trim() !== "" ||
    filters.session.trim() !== "" ||
    filters.q.trim() !== "";

  const handleSend = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    const machine = targetMachine.trim();
    const session = targetSession.trim();
    if (!machine || !session || !body.trim()) {
      setSendError("Target machine, target session and message body are required");
      return;
    }
    setSending(true);
    setSendError(null);
    setStatus(null);
    try {
      const result = await sendOperatorMessage({
        target_machine_id: machine,
        target_session_id: session,
        body,
      });
      setBody("");
      setStatus(`Queued message #${result.message.id} to ${machine}/${session}.`);
      await refresh(true);
    } catch (sendFailure) {
      if (isUnauthorized(sendFailure)) {
        onUnauthorized();
        return;
      }
      setSendError(describeError(sendFailure));
    } finally {
      setSending(false);
    }
  };

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="flex items-center gap-2 text-lg font-semibold text-slate-100">
              <MessagesIcon className="h-5 w-5 text-indigo-300" />
              Agent messages
            </h1>
            <p className="mt-1 text-xs text-slate-500">
              Send operator messages to an agent session and track delivery and consumption.
            </p>
          </div>
          <button
            type="button"
            onClick={() => void refresh()}
            disabled={loading}
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
          >
            {loading ? <Spinner className="h-3.5 w-3.5" /> : <RefreshIcon className="h-3.5 w-3.5" />}
            Refresh
          </button>
        </div>

        <datalist id="message-machine-list">
          {machineOptions.map((machineId) => (
            <option key={machineId} value={machineId} />
          ))}
        </datalist>
        <datalist id="message-session-list">
          {sessionOptions.map(([sessionId, machineId]) => (
            <option key={sessionId} value={sessionId} label={machineId} />
          ))}
        </datalist>

        <form
          onSubmit={(event) => void handleSend(event)}
          className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-4"
        >
          <h2 className="text-sm font-semibold text-slate-200">Operator message</h2>
          <div className="mt-3 grid gap-2 sm:grid-cols-2">
            <input
              type="text"
              value={targetMachine}
              onChange={(event) => setTargetMachine(event.target.value)}
              list="message-machine-list"
              placeholder="Target machine id"
              aria-label="Target machine id"
              required
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={targetSession}
              onChange={(event) => setTargetSession(event.target.value)}
              list="message-session-list"
              placeholder="Target session id"
              aria-label="Target session id"
              required
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
          </div>
          <textarea
            ref={bodyRef}
            rows={3}
            value={body}
            onChange={(event) => setBody(event.target.value)}
            placeholder="Message body"
            aria-label="Message body"
            required
            className="mt-2 w-full rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-2 text-xs leading-relaxed text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
          />
          {sendError !== null ? (
            <div className="mt-2 flex items-start gap-2 text-xs text-rose-300">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="break-words">{sendError}</span>
            </div>
          ) : null}
          {status !== null ? (
            <div className="mt-2 rounded-lg border border-emerald-500/30 bg-emerald-500/10 px-3 py-2 text-xs text-emerald-200">
              {status}
            </div>
          ) : null}
          <div className="mt-3">
            <button
              type="submit"
              disabled={sending}
              className="inline-flex items-center gap-1.5 rounded-lg bg-indigo-500 px-3 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {sending ? <Spinner className="h-3.5 w-3.5" /> : null}
              Send message
            </button>
          </div>
        </form>

        <div className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-3">
          <div className="grid gap-2 sm:grid-cols-2 xl:grid-cols-4">
            <select
              value={filters.state}
              onChange={(event) => setFilters({ ...filters, state: event.target.value })}
              aria-label="Message state"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 focus:border-indigo-400/60 focus:outline-none"
            >
              <option value="">All states</option>
              {states.map((state) => (
                <option key={state} value={state}>
                  {state}
                </option>
              ))}
            </select>
            <input
              type="text"
              value={filters.machine}
              onChange={(event) => setFilters({ ...filters, machine: event.target.value })}
              placeholder="Machine id"
              aria-label="Message machine id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={filters.session}
              onChange={(event) => setFilters({ ...filters, session: event.target.value })}
              placeholder="Session id"
              aria-label="Message session id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <div className="flex items-center gap-2">
              <input
                type="search"
                value={filters.q}
                onChange={(event) => setFilters({ ...filters, q: event.target.value })}
                placeholder="Search messages"
                aria-label="Search messages"
                className="min-w-0 flex-1 rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
              />
              <button
                type="button"
                onClick={() => setFilters({ state: "", machine: "", session: "", q: "" })}
                className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800"
              >
                Clear
              </button>
            </div>
          </div>
        </div>

        {error !== null ? (
          <div className="mt-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{error}</span>
          </div>
        ) : null}

        {loading && items.length === 0 ? (
          <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading agent messages…
          </div>
        ) : items.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">No agent messages yet.</p>
            <p className="mt-1 text-xs text-slate-500">
              Operator messages and agent-to-agent messages will appear here.
            </p>
          </div>
        ) : filtered.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">
              No agent messages match the current filters.
            </p>
            <p className="mt-1 text-xs text-slate-500">
              Adjust the state, machine, session, or search text.
            </p>
          </div>
        ) : (
          <>
            <div className="mt-4 flex items-center justify-between text-[11px] text-slate-500">
              <span>
                Showing {filtered.length} of {items.length}{" "}
                {items.length === 1 ? "message" : "messages"}
              </span>
              {hasFilters ? <span>Filtered messages</span> : <span>Live outbox</span>}
            </div>
            <ul className="mt-2 space-y-3">
              {filtered.map((message) => {
                const targetObserved = observed.find(
                  (session) =>
                    session.machine_id === message.to_machine_id &&
                    session.session_id === message.to_session_id,
                );
                const targetCapabilities =
                  targetObserved !== undefined
                    ? resolveSessionCapabilities(
                        targetObserved.adapter,
                        targetObserved.capabilities,
                      )
                    : null;
                return (
                  <li
                    key={message.id}
                    className="rounded-xl border border-slate-800 bg-slate-900/50 p-4"
                  >
                    <div className="flex flex-wrap items-start justify-between gap-2">
                      <div className="flex min-w-0 flex-wrap items-center gap-2">
                        <span className="font-mono text-xs text-slate-500">#{message.id}</span>
                        <StateBadge state={message.state} />
                        <span className="break-all font-mono text-xs text-slate-200">
                          {message.from_machine_id}/
                          <span title={message.from_session_id}>
                            {shortId(message.from_session_id || "—", 22)}
                          </span>{" "}
                          → {message.to_machine_id}/
                          <span title={message.to_session_id}>
                            {shortId(message.to_session_id || "—", 22)}
                          </span>
                        </span>
                      </div>
                      <span
                        className="text-[11px] text-slate-500"
                        title={formatTimestamp(message.created_at_ms)}
                      >
                        {formatRelativeTime(message.created_at_ms)}
                      </span>
                    </div>
                    <div className="mt-1.5 flex flex-wrap gap-x-3 gap-y-1 text-[11px] text-slate-500">
                      <span title={formatTimestamp(message.created_at_ms)}>
                        created {formatTimestamp(message.created_at_ms)}
                      </span>
                      <span
                        title={
                          message.delivered_at_ms
                            ? formatTimestamp(message.delivered_at_ms)
                            : undefined
                        }
                      >
                        delivered{" "}
                        {message.delivered_at_ms
                          ? formatRelativeTime(message.delivered_at_ms)
                          : "—"}
                      </span>
                      <span
                        title={
                          message.consumed_at_ms
                            ? formatTimestamp(message.consumed_at_ms)
                            : undefined
                        }
                      >
                        consumed{" "}
                        {message.consumed_at_ms
                          ? formatRelativeTime(message.consumed_at_ms)
                          : "—"}
                      </span>
                    </div>
                    <p className="mt-2 whitespace-pre-wrap break-words rounded-lg border border-slate-800 bg-slate-950/60 p-2.5 text-xs leading-relaxed text-slate-200">
                      {message.body}
                    </p>
                    {targetCapabilities?.view_events === true ? (
                      <div className="mt-2">
                        <AppLink
                          to={`/console/activity?${new URLSearchParams({
                            machine_id: message.to_machine_id,
                            session_id: message.to_session_id,
                          }).toString()}`}
                          className="text-[11px] text-indigo-300 hover:text-indigo-200"
                        >
                          View target session
                        </AppLink>
                      </div>
                    ) : null}
                  </li>
                );
              })}
            </ul>
          </>
        )}
      </div>
    </div>
  );
}
