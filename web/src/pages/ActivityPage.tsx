import { useCallback, useEffect, useMemo, useRef, useState, type FormEvent } from "react";
import { describeError, isUnauthorized, listEvents, listObservedSessions } from "../api";
import {
  adapterLabel,
  describeSessionCapabilities,
  resolveSessionCapabilities,
} from "../capabilities";
import { ActivityIcon, AlertIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { formatRelativeTime, formatTimestamp, isRecord, payloadText, prettyJson, shortId } from "../format";
import { AppLink, useRouter } from "../router";
import type { EventRecord, HubNotification, ObservedSession } from "../types";

interface ActivityPageProps {
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

interface EventFilters {
  q: string;
  machine_id: string;
  session_id: string;
  task_id: string;
}

const MAX_EVENTS = 200;

function parseFilters(search: string): EventFilters {
  const params = new URLSearchParams(search);
  return {
    q: params.get("q")?.trim() ?? "",
    machine_id: params.get("machine_id")?.trim() ?? "",
    session_id: params.get("session_id")?.trim() ?? "",
    task_id: params.get("task_id")?.trim() ?? "",
  };
}

function activityUrl(filters: EventFilters): string {
  const params = new URLSearchParams();
  if (filters.q) {
    params.set("q", filters.q);
  }
  if (filters.machine_id) {
    params.set("machine_id", filters.machine_id);
  }
  if (filters.session_id) {
    params.set("session_id", filters.session_id);
  }
  if (filters.task_id) {
    params.set("task_id", filters.task_id);
  }
  const query = params.toString();
  return query.length > 0 ? `/console/activity?${query}` : "/console/activity";
}

function hasActiveFilters(filters: EventFilters): boolean {
  return Boolean(filters.q || filters.machine_id || filters.session_id || filters.task_id);
}

function EventCard({ event }: { event: EventRecord }) {
  const payload = isRecord(event.payload) ? event.payload : {};
  const text = payloadText(payload);
  const summary = text || Object.keys(payload).length > 0 ? (text || JSON.stringify(payload)) : "{}";

  return (
    <li className="rounded-xl border border-slate-800 bg-slate-900/50 p-3">
      <div className="flex flex-wrap items-center gap-2 text-[11px] text-slate-400">
        <span className="rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 font-mono text-indigo-200">
          {event.event_type || "event"}
        </span>
        <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono">
          {event.machine_id || "—"}
        </span>
        <span
          className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono"
          title={event.session_id}
        >
          {shortId(event.session_id || "—", 28)}
        </span>
        <span className="font-mono text-slate-500">#{event.seq}</span>
        <span className="ml-auto" title={formatTimestamp(event.received_at_ms)}>
          {formatRelativeTime(event.received_at_ms)}
        </span>
      </div>
      <p className="mt-2 line-clamp-3 whitespace-pre-wrap break-words text-xs leading-relaxed text-slate-300">
        {summary}
      </p>
      <details className="mt-2">
        <summary className="cursor-pointer select-none text-[11px] font-medium text-slate-500 hover:text-slate-300">
          View payload
        </summary>
        <pre className="console-scrollbar mt-2 max-h-72 overflow-auto rounded-lg border border-slate-800 bg-slate-950/70 p-2.5 text-[11px] leading-relaxed text-slate-300">
          {prettyJson(event.payload)}
        </pre>
      </details>
    </li>
  );
}

export function ActivityPage({
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: ActivityPageProps) {
  const { search, navigate } = useRouter();
  const filters = useMemo(() => parseFilters(search), [search]);
  const [draft, setDraft] = useState<EventFilters>(() => parseFilters(search));
  const [formError, setFormError] = useState<string | null>(null);
  const [events, setEvents] = useState<EventRecord[]>([]);
  const [observed, setObserved] = useState<ObservedSession[]>([]);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const sequenceRef = useRef(0);
  const controllerRef = useRef<AbortController | null>(null);

  useEffect(() => {
    setDraft(parseFilters(search));
  }, [search]);

  const loadEvents = useCallback(
    async (silent = false) => {
      controllerRef.current?.abort();
      const controller = new AbortController();
      controllerRef.current = controller;
      const sequence = ++sequenceRef.current;
      if (!silent) {
        setLoading(true);
      }
      try {
        const list = await listEvents({ ...filters, limit: MAX_EVENTS }, controller.signal);
        if (controller.signal.aborted || sequence !== sequenceRef.current) {
          return;
        }
        setEvents(list);
        setError(null);
      } catch (loadError) {
        if (controller.signal.aborted || sequence !== sequenceRef.current) {
          return;
        }
        if (isUnauthorized(loadError)) {
          onUnauthorized();
          return;
        }
        setError(describeError(loadError));
      } finally {
        if (sequence === sequenceRef.current && !silent) {
          setLoading(false);
        }
      }
    },
    [filters, onUnauthorized],
  );

  useEffect(() => {
    void loadEvents();
    return () => {
      controllerRef.current?.abort();
      sequenceRef.current += 1;
    };
  }, [loadEvents]);

  useEffect(() => {
    const controller = new AbortController();
    listObservedSessions(controller.signal)
      .then((list) => {
        if (!controller.signal.aborted) {
          setObserved(list);
        }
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

  useEffect(() => {
    if (reconnectTick === 0) {
      return;
    }
    void loadEvents(true);
  }, [reconnectTick, loadEvents]);

  useEffect(() => {
    let timer: number | undefined;
    const unsubscribe = subscribeNotifications((notification) => {
      if (notification.type !== "event") {
        return;
      }
      if (
        !hasActiveFilters(filters) &&
        typeof notification.id === "number" &&
        typeof notification.machine_id === "string" &&
        typeof notification.session_id === "string" &&
        typeof notification.seq === "number" &&
        typeof notification.event_type === "string" &&
        typeof notification.received_at_ms === "number"
      ) {
        const payload = isRecord(notification.payload) ? notification.payload : {};
        const record: EventRecord = {
          id: notification.id,
          machine_id: notification.machine_id,
          session_id: notification.session_id,
          seq: notification.seq,
          event_type: notification.event_type,
          payload,
          received_at_ms: notification.received_at_ms,
        };
        setEvents((previous) => {
          if (previous.some((event) => event.id === record.id)) {
            return previous;
          }
          return [record, ...previous].slice(0, MAX_EVENTS);
        });
        return;
      }
      if (timer !== undefined) {
        window.clearTimeout(timer);
      }
      timer = window.setTimeout(() => {
        timer = undefined;
        void loadEvents(true);
      }, 150);
    });
    return () => {
      unsubscribe();
      if (timer !== undefined) {
        window.clearTimeout(timer);
      }
    };
  }, [subscribeNotifications, filters, loadEvents]);

  const applyFilters = (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    const next: EventFilters = {
      q: draft.q.trim(),
      machine_id: draft.machine_id.trim(),
      session_id: draft.session_id.trim(),
      task_id: draft.task_id.trim(),
    };
    if (next.task_id && !/^[1-9]\d*$/.test(next.task_id)) {
      setFormError("Task id must be a positive integer.");
      return;
    }
    setFormError(null);
    navigate(activityUrl(next), { replace: true });
  };

  const clearFilters = () => {
    setFormError(null);
    const empty: EventFilters = { q: "", machine_id: "", session_id: "", task_id: "" };
    setDraft(empty);
    navigate("/console/activity", { replace: true });
  };

  const clearSession = () => {
    navigate(
      activityUrl({ ...filters, machine_id: "", session_id: "" }),
      { replace: true },
    );
  };

  const selectedObserved =
    filters.machine_id && filters.session_id
      ? observed.find(
          (session) =>
            session.machine_id === filters.machine_id &&
            session.session_id === filters.session_id,
        ) ?? null
      : null;
  const selectedObservedCapabilities =
    selectedObserved !== null
      ? resolveSessionCapabilities(selectedObserved.adapter, selectedObserved.capabilities)
      : null;
  const activeFilters = hasActiveFilters(filters);

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="flex items-center gap-2 text-lg font-semibold text-slate-100">
              <ActivityIcon className="h-5 w-5 text-indigo-300" />
              Activity
            </h1>
            <p className="mt-1 text-xs text-slate-500">
              Audit and activity search across telemetry events from observed/attached sessions and
              hub audit sources. Select a session in Observed sessions or filter by machine and
              session for a live session view.
            </p>
          </div>
          <button
            type="button"
            onClick={() => void loadEvents()}
            disabled={loading}
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
          >
            {loading ? <Spinner className="h-3.5 w-3.5" /> : <RefreshIcon className="h-3.5 w-3.5" />}
            Refresh
          </button>
        </div>

        <form
          onSubmit={applyFilters}
          className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-3"
        >
          <div className="grid gap-2 sm:grid-cols-2 xl:grid-cols-5">
            <input
              type="search"
              value={draft.q}
              onChange={(event) => setDraft({ ...draft, q: event.target.value })}
              placeholder="Search text"
              aria-label="Search text"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={draft.machine_id}
              onChange={(event) => setDraft({ ...draft, machine_id: event.target.value })}
              placeholder="Machine id"
              aria-label="Machine id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={draft.session_id}
              onChange={(event) => setDraft({ ...draft, session_id: event.target.value })}
              placeholder="Session id"
              aria-label="Session id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="number"
              min={1}
              value={draft.task_id}
              onChange={(event) => setDraft({ ...draft, task_id: event.target.value })}
              placeholder="Task id"
              aria-label="Task id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <div className="flex items-center gap-2">
              <button
                type="submit"
                className="rounded-lg bg-indigo-500 px-3 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400"
              >
                Filter
              </button>
              <button
                type="button"
                onClick={clearFilters}
                className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800"
              >
                Clear
              </button>
            </div>
          </div>
          {formError !== null ? (
            <p className="mt-2 text-xs text-rose-300">{formError}</p>
          ) : null}
        </form>

        {filters.machine_id || filters.session_id ? (
          <section className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-4">
            <div className="flex flex-wrap items-start justify-between gap-3">
              <div className="min-w-0">
                <h2 className="text-sm font-semibold text-slate-200">Session detail</h2>
                <p className="mt-1 break-all font-mono text-xs text-slate-400">
                  {filters.machine_id || "—"}/{filters.session_id || "—"}
                </p>
              </div>
              <div className="flex flex-wrap items-center gap-2">
                {filters.machine_id && filters.session_id ? (
                  <>
                    {selectedObservedCapabilities?.inbox_messages === true ? (
                      <AppLink
                        to={`/console/messages?${new URLSearchParams({
                          target_machine_id: filters.machine_id,
                          target_session_id: filters.session_id,
                        }).toString()}`}
                        className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                      >
                        Message
                      </AppLink>
                    ) : null}
                    <AppLink
                      to={`/console/alerts?${new URLSearchParams({
                        machine_id: filters.machine_id,
                        session_id: filters.session_id,
                      }).toString()}`}
                      className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                    >
                      Alerts
                    </AppLink>
                  </>
                ) : null}
                <button
                  type="button"
                  onClick={clearSession}
                  className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800"
                >
                  Clear session
                </button>
              </div>
            </div>
            {selectedObserved ? (
              <dl className="mt-3 grid gap-x-4 gap-y-2 text-xs sm:grid-cols-2 lg:grid-cols-4">
                <div>
                  <dt className="text-[11px] text-slate-500">State</dt>
                  <dd className="mt-0.5 text-slate-300">{selectedObserved.state || "observed"}</dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Runtime</dt>
                  <dd className="mt-0.5 text-slate-300">{selectedObserved.runtime || "—"}</dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Adapter</dt>
                  <dd className="mt-0.5 text-slate-300">
                    {adapterLabel(selectedObserved.adapter)}
                  </dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Label</dt>
                  <dd className="mt-0.5 truncate text-slate-300">{selectedObserved.label || "—"}</dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Last event</dt>
                  <dd
                    className="mt-0.5 text-slate-300"
                    title={formatTimestamp(selectedObserved.last_event_ms)}
                  >
                    {selectedObserved.last_event_ms
                      ? formatRelativeTime(selectedObserved.last_event_ms)
                      : "—"}
                  </dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Acked seq</dt>
                  <dd className="mt-0.5 font-mono text-slate-300">{selectedObserved.acked_seq}</dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Capabilities</dt>
                  <dd className="mt-0.5 text-slate-300">
                    {describeSessionCapabilities(
                      selectedObserved.adapter,
                      selectedObserved.capabilities,
                    ).join(", ") || "—"}
                  </dd>
                </div>
                <div>
                  <dt className="text-[11px] text-slate-500">Control</dt>
                  <dd className="mt-0.5 text-slate-400">read-only telemetry</dd>
                </div>
                <div className="sm:col-span-2 lg:col-span-4">
                  <dt className="text-[11px] text-slate-500">Working dir</dt>
                  <dd className="mt-0.5 break-all font-mono text-[11px] text-slate-300">
                    {selectedObserved.working_dir || "—"}
                  </dd>
                </div>
              </dl>
            ) : (
              <p className="mt-3 text-xs text-slate-500">
                No matching observed session in the current snapshot.
              </p>
            )}
          </section>
        ) : null}

        {error !== null ? (
          <div className="mt-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{error}</span>
          </div>
        ) : null}

        {loading && events.length === 0 ? (
          <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading activity…
          </div>
        ) : events.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">
              {activeFilters ? "No events match the current filters." : "No events recorded yet."}
            </p>
            <p className="mt-1 text-xs text-slate-500">
              {activeFilters
                ? "Adjust the search or clear filters to inspect all telemetry events."
                : "Observed/attached sessions and hub audit actions will appear here as events arrive."}
            </p>
          </div>
        ) : (
          <>
            <div className="mt-4 flex items-center justify-between text-[11px] text-slate-500">
              <span>
                Showing {events.length} {events.length === 1 ? "event" : "events"}
              </span>
              {activeFilters ? <span>Filtered activity</span> : <span>Live tail</span>}
            </div>
            <ul className="mt-2 space-y-2">
              {events.map((event) => (
                <EventCard key={event.id} event={event} />
              ))}
            </ul>
          </>
        )}
      </div>
    </div>
  );
}
