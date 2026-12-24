import { useCallback, useEffect, useMemo, useState } from "react";
import { listAlerts } from "../api";
import { AlertIcon, AlertsIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { StateBadge } from "../components/StateBadge";
import { formatRelativeTime, formatTimestamp, prettyJson, shortId } from "../format";
import { AppLink, useRouter } from "../router";
import type { AlertRecord, HubNotification } from "../types";
import { useLiveList } from "../useLiveList";

interface AlertsPageProps {
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

interface AlertFilters {
  state: string;
  type: string;
  machine: string;
  session: string;
  q: string;
}

const STANDARD_ALERT_TYPES = [
  "session_stuck",
  "heartbeat_lost",
  "lease_conflict",
  "branch_drift",
  "token_budget_exceeded",
];

function initialFilters(search: string): AlertFilters {
  const params = new URLSearchParams(search);
  return {
    state: "",
    type: "",
    machine: params.get("machine_id")?.trim() ?? "",
    session: params.get("session_id")?.trim() ?? "",
    q: "",
  };
}

function matchesAlertFilters(alert: AlertRecord, filters: AlertFilters): boolean {
  if (filters.state && alert.state !== filters.state) {
    return false;
  }
  if (filters.type && alert.type !== filters.type) {
    return false;
  }
  const machine = (alert.machine_id || "").toLowerCase();
  const machineFilter = filters.machine.trim().toLowerCase();
  if (machineFilter && !machine.includes(machineFilter)) {
    return false;
  }
  const session = (alert.session_id || "").toLowerCase();
  const sessionFilter = filters.session.trim().toLowerCase();
  if (sessionFilter && !session.includes(sessionFilter)) {
    return false;
  }
  const query = filters.q.trim().toLowerCase();
  if (query) {
    const details = alert.details === null || alert.details === undefined
      ? ""
      : JSON.stringify(alert.details) || "";
    const haystack = [
      alert.id,
      alert.type,
      alert.state,
      alert.machine_id,
      alert.session_id,
      alert.task_id,
      alert.branch,
      alert.message,
      details,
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

function AlertCard({ alert }: { alert: AlertRecord }) {
  const active = alert.state === "active";
  return (
    <li
      className={`rounded-xl border p-4 ${
        active
          ? "border-rose-500/30 bg-rose-500/5"
          : "border-slate-800 bg-slate-900/50"
      }`}
    >
      <div className="flex flex-wrap items-start justify-between gap-2">
        <div className="flex min-w-0 flex-wrap items-center gap-2">
          <StateBadge state={alert.state} />
          <span className="rounded-full border border-amber-400/30 bg-amber-500/10 px-2 py-0.5 font-mono text-[11px] text-amber-200">
            {alert.type}
          </span>
          <span className="text-[11px] text-slate-500">#{alert.id}</span>
        </div>
        <span
          className="text-[11px] text-slate-500"
          title={formatTimestamp(alert.last_triggered_at_ms)}
        >
          {formatRelativeTime(alert.last_triggered_at_ms)}
        </span>
      </div>

      <p className="mt-2 break-words text-sm leading-relaxed text-slate-200">
        {alert.message || "Alert triggered without a message."}{" "}
        <span className="text-xs text-slate-500">(x{alert.trigger_count})</span>
      </p>

      <div className="mt-2 flex flex-wrap items-center gap-2 text-[11px] text-slate-400">
        {alert.machine_id ? (
          <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono">
            {alert.machine_id}
          </span>
        ) : null}
        {alert.session_id ? (
          <span
            className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono"
            title={alert.session_id}
          >
            {shortId(alert.session_id, 28)}
          </span>
        ) : null}
        {alert.task_id > 0 ? (
          <AppLink
            to={`/console/tasks/${alert.task_id}`}
            className="rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-indigo-200 hover:bg-indigo-500/20"
          >
            Task #{alert.task_id}
          </AppLink>
        ) : null}
        {alert.branch ? (
          <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono">
            {alert.branch}
          </span>
        ) : null}
        <span title={formatTimestamp(alert.first_triggered_at_ms)}>
          first seen {formatRelativeTime(alert.first_triggered_at_ms)}
        </span>
        {alert.resolved_at_ms ? (
          <span title={formatTimestamp(alert.resolved_at_ms)}>
            resolved {formatRelativeTime(alert.resolved_at_ms)}
          </span>
        ) : null}
      </div>

      <details className="mt-2.5">
        <summary className="cursor-pointer select-none text-[11px] font-medium text-slate-500 hover:text-slate-300">
          View alert details
        </summary>
        <pre className="console-scrollbar mt-2 max-h-64 overflow-auto rounded-lg border border-slate-800 bg-slate-950/70 p-2.5 text-[11px] leading-relaxed text-slate-300">
          {prettyJson(alert.details)}
        </pre>
      </details>

      {alert.machine_id && alert.session_id ? (
        <div className="mt-3 flex flex-wrap gap-2">
          <AppLink
            to={`/console/activity?${new URLSearchParams({
              machine_id: alert.machine_id,
              session_id: alert.session_id,
            }).toString()}`}
            className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
          >
            View session
          </AppLink>
          {alert.task_id > 0 ? (
            <AppLink
              to={`/console/tasks/${alert.task_id}`}
              className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
            >
              View task
            </AppLink>
          ) : null}
        </div>
      ) : alert.task_id > 0 ? (
        <div className="mt-3">
          <AppLink
            to={`/console/tasks/${alert.task_id}`}
            className="inline-flex rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
          >
            View task
          </AppLink>
        </div>
      ) : null}
    </li>
  );
}

export function AlertsPage({
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: AlertsPageProps) {
  const { search } = useRouter();
  const [filters, setFilters] = useState<AlertFilters>(() => initialFilters(search));
  const load = useCallback((signal?: AbortSignal) => listAlerts(500, signal), []);
  const { items, loading, error, refresh } = useLiveList<AlertRecord>({
    load,
    notificationTypes: ["alert"],
    subscribeNotifications,
    reconnectTick,
    onUnauthorized,
  });

  useEffect(() => {
    const params = new URLSearchParams(search);
    if (params.has("machine_id") || params.has("session_id")) {
      setFilters((previous) => ({
        ...previous,
        machine: params.get("machine_id")?.trim() ?? "",
        session: params.get("session_id")?.trim() ?? "",
      }));
    }
  }, [search]);

  const alertTypes = useMemo(() => {
    const types = new Set(STANDARD_ALERT_TYPES);
    for (const alert of items) {
      if (alert.type) {
        types.add(alert.type);
      }
    }
    return [...types].sort((left, right) => left.localeCompare(right));
  }, [items]);

  const filtered = useMemo(
    () => items.filter((alert) => matchesAlertFilters(alert, filters)),
    [items, filters],
  );
  const activeCount = items.filter((alert) => alert.state === "active").length;
  const hasFilterInput =
    filters.state !== "" ||
    filters.type !== "" ||
    filters.machine.trim() !== "" ||
    filters.session.trim() !== "" ||
    filters.q.trim() !== "";

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="flex items-center gap-2 text-lg font-semibold text-slate-100">
              <AlertsIcon className="h-5 w-5 text-amber-300" />
              Alerts
            </h1>
            <p className="mt-1 text-xs text-slate-500">
              Inbox for stuck sessions, heartbeat loss, lease conflicts, branch drift, and token
              budget alerts. {items.length} total · {activeCount} active.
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

        <form
          onSubmit={(event) => event.preventDefault()}
          className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-3"
        >
          <div className="grid gap-2 sm:grid-cols-2 xl:grid-cols-5">
            <select
              value={filters.state}
              onChange={(event) => setFilters({ ...filters, state: event.target.value })}
              aria-label="Alert state"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 focus:border-indigo-400/60 focus:outline-none"
            >
              <option value="">All states</option>
              <option value="active">active</option>
              <option value="resolved">resolved</option>
            </select>
            <select
              value={filters.type}
              onChange={(event) => setFilters({ ...filters, type: event.target.value })}
              aria-label="Alert type"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 focus:border-indigo-400/60 focus:outline-none"
            >
              <option value="">All types</option>
              {alertTypes.map((type) => (
                <option key={type} value={type}>
                  {type}
                </option>
              ))}
            </select>
            <input
              type="text"
              value={filters.machine}
              onChange={(event) => setFilters({ ...filters, machine: event.target.value })}
              placeholder="Machine id"
              aria-label="Alert machine id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={filters.session}
              onChange={(event) => setFilters({ ...filters, session: event.target.value })}
              placeholder="Session id"
              aria-label="Alert session id"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <div className="flex items-center gap-2">
              <input
                type="search"
                value={filters.q}
                onChange={(event) => setFilters({ ...filters, q: event.target.value })}
                placeholder="Search alerts"
                aria-label="Search alerts"
                className="min-w-0 flex-1 rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
              />
              <button
                type="button"
                onClick={() =>
                  setFilters({ state: "", type: "", machine: "", session: "", q: "" })
                }
                className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800"
              >
                Clear
              </button>
            </div>
          </div>
        </form>

        {error !== null ? (
          <div className="mt-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{error}</span>
          </div>
        ) : null}

        {loading && items.length === 0 ? (
          <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading alerts…
          </div>
        ) : items.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">No alerts yet.</p>
            <p className="mt-1 text-xs text-slate-500">
              Active and resolved alerts raised by the hub or workers will appear here.
            </p>
          </div>
        ) : filtered.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">
              No alerts match the current filters.
            </p>
            <p className="mt-1 text-xs text-slate-500">
              Adjust the state, type, machine, session, or search text to find matching alerts.
            </p>
          </div>
        ) : (
          <>
            <div className="mt-4 flex items-center justify-between text-[11px] text-slate-500">
              <span>
                Showing {filtered.length} of {items.length}{" "}
                {items.length === 1 ? "alert" : "alerts"}
              </span>
              {hasFilterInput ? <span>Filtered alerts</span> : <span>Live inbox</span>}
            </div>
            <ul className="mt-2 space-y-3">
              {filtered.map((alert) => (
                <AlertCard key={alert.id} alert={alert} />
              ))}
            </ul>
          </>
        )}
      </div>
    </div>
  );
}
