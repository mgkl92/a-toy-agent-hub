import { useCallback, useMemo, useState } from "react";
import { describeError, isUnauthorized, listLeases, revokeLease } from "../api";
import { AlertIcon, LeasesIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { formatRelativeTime, formatTimestamp, shortId, stateMeta } from "../format";
import { AppLink } from "../router";
import type { HubNotification, Lease } from "../types";
import { useLiveList } from "../useLiveList";

interface LeasesPageProps {
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

function LeaseCard({
  lease,
  onChanged,
  onUnauthorized,
}: {
  lease: Lease;
  onChanged: () => void;
  onUnauthorized: () => void;
}) {
  const [confirming, setConfirming] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const active = lease.state === "active";
  const meta = stateMeta(lease.state);

  const revoke = async () => {
    setBusy(true);
    setError(null);
    try {
      await revokeLease(lease.id);
      setConfirming(false);
      onChanged();
    } catch (revokeError) {
      if (isUnauthorized(revokeError)) {
        onUnauthorized();
        return;
      }
      setError(describeError(revokeError));
    } finally {
      setBusy(false);
    }
  };

  return (
    <li className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
      <div className="flex flex-wrap items-start justify-between gap-2">
        <div className="flex min-w-0 flex-wrap items-center gap-2">
          <span className="font-mono text-xs text-slate-500">#{lease.id}</span>
          <span
            className={`inline-flex items-center gap-1.5 rounded-full border px-2 py-0.5 text-[11px] ${
              active
                ? "border-emerald-500/30 bg-emerald-500/10 text-emerald-300"
                : "border-slate-700 bg-slate-800/70 text-slate-400"
            }`}
          >
            {meta.label}
          </span>
          <span className="break-all font-mono text-xs text-slate-200">
            {lease.holder_machine} → {lease.repo}:{lease.path_glob}
          </span>
        </div>
        <span
          className="text-[11px] text-slate-500"
          title={formatTimestamp(lease.expires_at_ms)}
        >
          expires {formatRelativeTime(lease.expires_at_ms)}
        </span>
      </div>

      <div className="mt-2 flex flex-wrap items-center gap-2 text-[11px] text-slate-400">
        {lease.task_id > 0 ? (
          <AppLink
            to={`/console/tasks/${lease.task_id}`}
            className="rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-indigo-200 hover:bg-indigo-500/20"
          >
            Task #{lease.task_id}
          </AppLink>
        ) : (
          <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5">
            Unbound task
          </span>
        )}
        {lease.holder_session ? (
          <AppLink
            to={`/console/activity?${new URLSearchParams({
              machine_id: lease.holder_machine,
              session_id: lease.holder_session,
            }).toString()}`}
            className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono hover:bg-slate-800"
            title={lease.holder_session}
          >
            Session {shortId(lease.holder_session, 26)}
          </AppLink>
        ) : null}
        <span title={formatTimestamp(lease.granted_at_ms)}>
          granted {formatRelativeTime(lease.granted_at_ms)}
        </span>
      </div>

      {error !== null ? (
        <div className="mt-2 flex items-start gap-2 text-xs text-rose-300">
          <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
          <span className="break-words">{error}</span>
        </div>
      ) : null}

      {active ? (
        <div className="mt-3 flex flex-wrap items-center gap-2">
          {confirming ? (
            <>
              <span className="text-xs text-amber-200">Revoke this active lease?</span>
              <button
                type="button"
                disabled={busy}
                onClick={() => void revoke()}
                className="inline-flex items-center gap-1.5 rounded-lg bg-rose-500 px-3 py-1.5 text-xs font-medium text-white transition hover:bg-rose-400 disabled:opacity-50"
              >
                {busy ? <Spinner className="h-3.5 w-3.5" /> : null}
                Confirm revoke
              </button>
              <button
                type="button"
                disabled={busy}
                onClick={() => setConfirming(false)}
                className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
              >
                Keep lease
              </button>
            </>
          ) : (
            <button
              type="button"
              onClick={() => setConfirming(true)}
              className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
            >
              Revoke
            </button>
          )}
        </div>
      ) : null}
    </li>
  );
}

export function LeasesPage({
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: LeasesPageProps) {
  const load = useCallback((signal?: AbortSignal) => listLeases(signal), []);
  const { items, loading, error, refresh } = useLiveList<Lease>({
    load,
    notificationTypes: ["lease", "task"],
    subscribeNotifications,
    reconnectTick,
    onUnauthorized,
  });
  const [stateFilter, setStateFilter] = useState("");
  const [query, setQuery] = useState("");

  const states = useMemo(() => {
    const values = new Set(["active", "released", "expired", "revoked"]);
    for (const lease of items) {
      if (lease.state) {
        values.add(lease.state);
      }
    }
    return [...values];
  }, [items]);

  const filtered = useMemo(() => {
    const needle = query.trim().toLowerCase();
    return items.filter((lease) => {
      if (stateFilter && lease.state !== stateFilter) {
        return false;
      }
      if (!needle) {
        return true;
      }
      const haystack = [
        lease.id,
        lease.holder_machine,
        lease.holder_session,
        lease.repo,
        lease.path_glob,
        lease.task_id,
        lease.state,
      ]
        .map((value) => String(value ?? ""))
        .join("\n")
        .toLowerCase();
      return haystack.includes(needle);
    });
  }, [items, stateFilter, query]);
  const hasFilters = stateFilter !== "" || query.trim() !== "";

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="flex items-center gap-2 text-lg font-semibold text-slate-100">
              <LeasesIcon className="h-5 w-5 text-indigo-300" />
              Leases
            </h1>
            <p className="mt-1 text-xs text-slate-500">
              Path-scope lease ledger for task ownership. Active leases block conflicting work and
              can be revoked explicitly.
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

        <div className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-3">
          <div className="grid gap-2 sm:grid-cols-3">
            <select
              value={stateFilter}
              onChange={(event) => setStateFilter(event.target.value)}
              aria-label="Lease state"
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
              type="search"
              value={query}
              onChange={(event) => setQuery(event.target.value)}
              placeholder="Search leases"
              aria-label="Search leases"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none sm:col-span-1"
            />
            <div>
              <button
                type="button"
                onClick={() => {
                  setStateFilter("");
                  setQuery("");
                }}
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
            Loading leases…
          </div>
        ) : items.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">No leases yet.</p>
            <p className="mt-1 text-xs text-slate-500">
              Leases are granted when a task claims a repository path scope.
            </p>
          </div>
        ) : filtered.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">
              No leases match the current filters.
            </p>
            <p className="mt-1 text-xs text-slate-500">Adjust the state or search text.</p>
          </div>
        ) : (
          <>
            <div className="mt-4 flex items-center justify-between text-[11px] text-slate-500">
              <span>
                Showing {filtered.length} of {items.length}{" "}
                {items.length === 1 ? "lease" : "leases"}
              </span>
              {hasFilters ? <span>Filtered leases</span> : <span>Live ledger</span>}
            </div>
            <ul className="mt-2 space-y-3">
              {filtered.map((lease) => (
                <LeaseCard
                  key={lease.id}
                  lease={lease}
                  onChanged={() => void refresh(true)}
                  onUnauthorized={onUnauthorized}
                />
              ))}
            </ul>
          </>
        )}
      </div>
    </div>
  );
}
