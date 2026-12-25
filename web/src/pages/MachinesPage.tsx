import { useState } from "react";
import { describeError, isUnauthorized, revokeMachine } from "../api";
import {
  adapterLabel,
  describeSessionCapabilities,
} from "../capabilities";
import { AlertIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { formatRelativeTime, formatTimestamp } from "../format";
import { AppLink } from "../router";
import type { Machine } from "../types";

function MachineCard({
  machine,
  onRefresh,
  onUnauthorized,
}: {
  machine: Machine;
  onRefresh: () => void;
  onUnauthorized: () => void;
}) {
  const [confirming, setConfirming] = useState(false);
  const [busy, setBusy] = useState(false);
  const [actionError, setActionError] = useState<string | null>(null);

  const revoke = async () => {
    setBusy(true);
    setActionError(null);
    try {
      await revokeMachine(machine.machine_id);
      setConfirming(false);
      onRefresh();
    } catch (revokeError) {
      if (isUnauthorized(revokeError)) {
        onUnauthorized();
        return;
      }
      setActionError(describeError(revokeError));
    } finally {
      setBusy(false);
    }
  };

  return (
    <section className="rounded-2xl border border-slate-800 bg-slate-900/50 p-4">
      <div className="flex flex-wrap items-start justify-between gap-2">
        <div className="min-w-0">
          <h2 className="truncate font-mono text-sm text-slate-100">
            {machine.machine_id}
          </h2>
          <p className="mt-0.5 truncate text-xs text-slate-500">
            {machine.display_name || machine.machine_id}
          </p>
        </div>
        <div className="flex shrink-0 items-center gap-1.5">
          {machine.revoked ? (
            <span className="rounded-full border border-rose-500/30 bg-rose-500/10 px-2 py-0.5 text-[11px] text-rose-300">
              Revoked
            </span>
          ) : null}
          <span
            className={`inline-flex items-center gap-1.5 rounded-full border px-2 py-0.5 text-[11px] ${
              machine.online
                ? "border-emerald-500/30 bg-emerald-500/10 text-emerald-300"
                : "border-slate-700 bg-slate-800/70 text-slate-400"
            }`}
          >
            <span
              className={`h-1.5 w-1.5 rounded-full ${
                machine.online ? "bg-emerald-400" : "bg-slate-500"
              }`}
            />
            {machine.online ? "Online" : "Offline"}
          </span>
        </div>
      </div>

      <dl className="mt-3 grid grid-cols-2 gap-x-4 gap-y-2 text-xs">
        <div>
          <dt className="text-[11px] text-slate-500">Platform</dt>
          <dd className="mt-0.5 text-slate-300">
            {machine.os || "—"} / {machine.arch || "—"}
          </dd>
        </div>
        <div>
          <dt className="text-[11px] text-slate-500">Worker version</dt>
          <dd className="mt-0.5 text-slate-300">{machine.worker_version || "—"}</dd>
        </div>
        <div>
          <dt className="text-[11px] text-slate-500">Last heartbeat</dt>
          <dd className="mt-0.5 text-slate-300" title={formatTimestamp(machine.last_seen_ms)}>
            {formatRelativeTime(machine.last_seen_ms)}
          </dd>
        </div>
        <div>
          <dt className="text-[11px] text-slate-500">Capabilities</dt>
          <dd className="mt-0.5 flex flex-wrap gap-1">
            {machine.capabilities.length > 0
              ? machine.capabilities.map((capability) => (
                  <span
                    key={capability}
                    className="rounded border border-slate-700 bg-slate-800/60 px-1.5 py-0.5 text-[10px] text-slate-400"
                  >
                    {capability}
                  </span>
                ))
              : "—"}
          </dd>
        </div>
      </dl>

      <div className="mt-4 grid gap-4 sm:grid-cols-2">
        <div>
          <h3 className="text-[11px] font-semibold uppercase tracking-wider text-slate-500">
            Repositories
          </h3>
          {machine.repositories.length === 0 ? (
            <p className="mt-2 text-xs text-slate-600">None configured</p>
          ) : (
            <ul className="mt-2 space-y-1.5">
              {machine.repositories.map((repo) => (
                <li
                  key={repo.name}
                  className="rounded-lg border border-slate-800 bg-slate-950/50 px-2.5 py-1.5 text-xs"
                >
                  <div className="font-mono text-slate-300">{repo.name}</div>
                  <div className="mt-0.5 text-[10px] text-slate-500">
                    default base: {repo.default_base_ref || "main"}
                  </div>
                </li>
              ))}
            </ul>
          )}
        </div>
        <div>
          <h3 className="text-[11px] font-semibold uppercase tracking-wider text-slate-500">
            Runtimes
          </h3>
          {machine.runtimes.length === 0 ? (
            <p className="mt-2 text-xs text-slate-600">None configured</p>
          ) : (
            <ul className="mt-2 space-y-1.5">
              {machine.runtimes.map((runtime) => (
                <li
                  key={runtime.name}
                  className="rounded-lg border border-slate-800 bg-slate-950/50 px-2.5 py-1.5 text-xs"
                >
                  <div className="flex items-center justify-between gap-2">
                    <span className="font-mono text-slate-300">{runtime.name}</span>
                    <span
                      className={`rounded-full border px-1.5 py-0.5 text-[10px] ${
                        runtime.available
                          ? "border-emerald-500/30 bg-emerald-500/10 text-emerald-300"
                          : "border-slate-700 bg-slate-800/60 text-slate-500"
                      }`}
                    >
                      {runtime.available ? "available" : "unavailable"}
                    </span>
                  </div>
                  <div className="mt-0.5 text-[10px] text-slate-500">
                    {adapterLabel(runtime.adapter)} · protocol v{runtime.protocol_version}
                    {runtime.agent_name ? ` · ${runtime.agent_name}` : ""}
                    {runtime.agent_version ? ` ${runtime.agent_version}` : ""}
                  </div>
                  <div className="mt-1 flex flex-wrap gap-1">
                    {describeSessionCapabilities(runtime.adapter, runtime.capabilities).map(
                      (label) => (
                        <span
                          key={label}
                          className="rounded border border-slate-700 bg-slate-900 px-1.5 py-0.5 text-[10px] text-slate-500"
                        >
                          {label}
                        </span>
                      ),
                    )}
                  </div>
                </li>
              ))}
            </ul>
          )}
        </div>
      </div>

      {actionError !== null ? (
        <div className="mt-3 flex items-start gap-2 text-xs text-rose-300">
          <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
          <span className="break-words">{actionError}</span>
        </div>
      ) : null}

      <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-slate-800/70 pt-3">
        <AppLink
          to={`/console/activity?${new URLSearchParams({
            machine_id: machine.machine_id,
          }).toString()}`}
          className="text-xs text-indigo-300 transition hover:text-indigo-200"
        >
          View activity
        </AppLink>
        {machine.revoked ? (
          <span className="text-[11px] text-slate-500">Token revoked</span>
        ) : confirming ? (
          <div className="flex flex-wrap items-center gap-2">
            <span className="text-xs text-amber-200">Revoke worker token?</span>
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
              Cancel
            </button>
          </div>
        ) : (
          <button
            type="button"
            onClick={() => setConfirming(true)}
            className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
          >
            Revoke token
          </button>
        )}
      </div>
    </section>
  );
}

export function MachinesPage({
  machines,
  loading,
  error,
  onRefresh,
  onUnauthorized,
}: {
  machines: Machine[];
  loading: boolean;
  error: string | null;
  onRefresh: () => void;
  onUnauthorized: () => void;
}) {
  const sorted = [...machines].sort((left, right) => left.machine_id.localeCompare(right.machine_id));

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="text-lg font-semibold text-slate-100">Machines</h1>
            <p className="mt-1 text-xs text-slate-500">
              Workers advertise repositories and runtime adapters on each hello. Descriptors and
              capabilities refresh when a worker reconnects.
            </p>
          </div>
          <button
            type="button"
            onClick={onRefresh}
            disabled={loading}
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
          >
            {loading ? (
              <Spinner className="h-3.5 w-3.5" />
            ) : (
              <RefreshIcon className="h-3.5 w-3.5" />
            )}
            Refresh
          </button>
        </div>

        {error !== null ? (
          <div className="mt-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="break-words">{error}</span>
          </div>
        ) : null}

        {sorted.length === 0 ? (
          <div className="mt-6 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">No workers connected</p>
            <p className="mt-1 text-xs text-slate-500">
              Start a worker with the hub URL and token to register a machine.
            </p>
          </div>
        ) : (
          <div className="mt-5 grid gap-4 xl:grid-cols-2">
            {sorted.map((machine) => (
              <MachineCard
                key={machine.machine_id}
                machine={machine}
                onRefresh={onRefresh}
                onUnauthorized={onUnauthorized}
              />
            ))}
          </div>
        )}
      </div>
    </div>
  );
}
