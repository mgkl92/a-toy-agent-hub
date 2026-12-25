import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { decideGate, describeError, isUnauthorized, listGates } from "../api";
import { AlertIcon, ApprovalsIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { StateBadge } from "../components/StateBadge";
import { formatRelativeTime, formatTimestamp, prettyJson, shortId } from "../format";
import { AppLink, sessionPath } from "../router";
import type { Gate, HubNotification } from "../types";

interface ApprovalsPageProps {
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

function GateContext({ gate }: { gate: Gate }) {
  return (
    <div className="flex flex-wrap items-center gap-2 text-[11px] text-slate-400">
      <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono">
        {gate.machine_id}
      </span>
      {gate.task_id > 0 ? (
        <AppLink
          to={`/console/tasks/${gate.task_id}`}
          className="rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-indigo-200 hover:bg-indigo-500/20"
        >
          Task #{gate.task_id}
        </AppLink>
      ) : (
        <span className="rounded-full border border-amber-400/30 bg-amber-500/10 px-2 py-0.5 text-amber-200">
          Managed session
        </span>
      )}
      {gate.session_id ? (
        <AppLink
          to={sessionPath(gate.session_id)}
          className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 hover:bg-slate-800"
          title={gate.session_id}
        >
          Session {shortId(gate.session_id, 24)}
        </AppLink>
      ) : null}
      <span title={formatTimestamp(gate.created_at_ms)}>
        {formatRelativeTime(gate.created_at_ms)}
      </span>
    </div>
  );
}

function ApprovalCard({
  gate,
  onDecided,
  onUnauthorized,
}: {
  gate: Gate;
  onDecided: () => void;
  onUnauthorized: () => void;
}) {
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const decide = async (approve: boolean) => {
    setBusy(true);
    setError(null);
    try {
      await decideGate(gate.id, approve);
      onDecided();
    } catch (decisionError) {
      if (isUnauthorized(decisionError)) {
        onUnauthorized();
        return;
      }
      setError(describeError(decisionError));
    } finally {
      setBusy(false);
    }
  };

  return (
    <div className="rounded-xl border border-amber-400/40 bg-amber-500/10 p-4">
      <div className="flex items-start gap-3">
        <AlertIcon className="mt-0.5 h-4 w-4 shrink-0 text-amber-300" />
        <div className="min-w-0 flex-1">
          <div className="flex flex-wrap items-center gap-2">
            <span className="text-xs font-semibold text-amber-100">Permission required</span>
            <span className="text-[11px] text-amber-300/70">Gate #{gate.id}</span>
          </div>
          <p className="mt-1.5 text-sm leading-relaxed text-amber-50">
            {gate.risk_reason || "The agent is requesting permission for an operation."}
          </p>
          <div className="mt-2">
            <GateContext gate={gate} />
          </div>
          <details className="mt-2.5">
            <summary className="cursor-pointer select-none text-[11px] font-medium text-amber-300/80 hover:text-amber-200">
              View requested operation
            </summary>
            <pre className="console-scrollbar mt-2 max-h-56 overflow-auto rounded-lg border border-amber-400/20 bg-slate-950/60 p-2.5 text-[11px] leading-relaxed text-amber-100/90">
              {prettyJson(gate.operation)}
            </pre>
          </details>
          {error !== null ? <div className="mt-2 text-xs text-rose-200">{error}</div> : null}
          <div className="mt-3 flex items-center gap-2">
            <button
              type="button"
              disabled={busy}
              onClick={() => void decide(true)}
              className="inline-flex items-center gap-1.5 rounded-lg bg-emerald-500 px-3 py-1.5 text-xs font-medium text-slate-950 transition hover:bg-emerald-400 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {busy ? <Spinner className="h-3.5 w-3.5" /> : null}
              Approve
            </button>
            <button
              type="button"
              disabled={busy}
              onClick={() => void decide(false)}
              className="inline-flex items-center gap-1.5 rounded-lg border border-slate-600 bg-slate-900 px-3 py-1.5 text-xs font-medium text-slate-200 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
            >
              Deny
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}

export function ApprovalsPage({
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: ApprovalsPageProps) {
  const [gates, setGates] = useState<Gate[]>([]);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const refreshTimerRef = useRef<number | undefined>(undefined);

  const loadGates = useCallback(async () => {
    try {
      const list = await listGates();
      setGates(list);
      setError(null);
    } catch (loadError) {
      if (isUnauthorized(loadError)) {
        onUnauthorized();
        return;
      }
      setError(describeError(loadError));
    } finally {
      setLoading(false);
    }
  }, [onUnauthorized]);

  const scheduleRefresh = useCallback(() => {
    if (refreshTimerRef.current !== undefined) {
      return;
    }
    refreshTimerRef.current = window.setTimeout(() => {
      refreshTimerRef.current = undefined;
      void loadGates();
    }, 120);
  }, [loadGates]);

  useEffect(() => {
    void loadGates();
  }, [loadGates]);

  useEffect(() => {
    if (reconnectTick > 0) {
      void loadGates();
    }
  }, [reconnectTick, loadGates]);

  useEffect(() => {
    return subscribeNotifications((notification) => {
      if (
        notification.type === "gate" ||
        notification.type === "task" ||
        notification.type === "managed_session"
      ) {
        scheduleRefresh();
      }
    });
  }, [scheduleRefresh, subscribeNotifications]);

  useEffect(() => {
    return () => {
      if (refreshTimerRef.current !== undefined) {
        window.clearTimeout(refreshTimerRef.current);
      }
    };
  }, []);

  const pending = useMemo(
    () =>
      gates
        .filter((gate) => gate.state === "pending")
        .sort((left, right) => left.created_at_ms - right.created_at_ms),
    [gates],
  );
  const resolved = useMemo(
    () =>
      gates
        .filter((gate) => gate.state !== "pending")
        .sort((left, right) => right.created_at_ms - left.created_at_ms)
        .slice(0, 50),
    [gates],
  );

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4 sm:p-6">
      <div className="mx-auto max-w-4xl space-y-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="text-lg font-semibold text-slate-100">Approvals inbox</h1>
            <p className="mt-1 text-xs leading-relaxed text-slate-400">
              Unified permission requests from managed sessions and tasks. Pending gates block the
              agent until approved, denied or expired.
            </p>
          </div>
          <button
            type="button"
            onClick={() => void loadGates()}
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800"
          >
            <RefreshIcon className="h-3.5 w-3.5" />
            Refresh
          </button>
        </div>

        {error !== null ? (
          <div className="flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{error}</span>
          </div>
        ) : null}

        {loading && gates.length === 0 ? (
          <div className="flex items-center justify-center gap-2 py-16 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading approvals…
          </div>
        ) : (
          <>
            <section className="space-y-3">
              <div className="flex items-center justify-between gap-2">
                <h2 className="text-sm font-semibold text-slate-200">Pending approvals</h2>
                <span className="rounded-full border border-amber-400/30 bg-amber-500/10 px-2 py-0.5 text-[11px] text-amber-200">
                  {pending.length}
                </span>
              </div>
              {pending.length === 0 ? (
                <div className="rounded-2xl border border-dashed border-slate-800 p-6 text-center">
                  <ApprovalsIcon className="mx-auto h-6 w-6 text-slate-600" />
                  <p className="mt-2 text-sm font-medium text-slate-300">No pending approvals</p>
                  <p className="mt-1 text-xs text-slate-500">
                    No gates yet. Permission requests from managed sessions, CLI launch tasks and
                    attached integrations appear here.
                  </p>
                </div>
              ) : (
                pending.map((gate) => (
                  <ApprovalCard
                    key={gate.id}
                    gate={gate}
                    onDecided={scheduleRefresh}
                    onUnauthorized={onUnauthorized}
                  />
                ))
              )}
            </section>

            <section className="space-y-2">
              <div className="flex items-center justify-between gap-2">
                <h2 className="text-sm font-semibold text-slate-200">Recent decisions</h2>
                <span className="text-[11px] text-slate-500">{resolved.length} shown</span>
              </div>
              {resolved.length === 0 ? (
                <p className="rounded-xl border border-dashed border-slate-800 p-4 text-xs text-slate-500">
                  No decided approvals yet.
                </p>
              ) : (
                resolved.map((gate) => (
                  <div
                    key={gate.id}
                    className="rounded-xl border border-slate-800 bg-slate-900/40 p-3"
                  >
                    <div className="flex flex-wrap items-center gap-2">
                      <span className="text-xs font-medium text-slate-200">Gate #{gate.id}</span>
                      <StateBadge state={gate.state} />
                      {gate.decided_by ? (
                        <span className="text-[11px] text-slate-500">
                          by {gate.decided_by}
                        </span>
                      ) : null}
                      {gate.decided_at_ms ? (
                        <span className="text-[11px] text-slate-500">
                          {formatTimestamp(gate.decided_at_ms)}
                        </span>
                      ) : null}
                    </div>
                    <p className="mt-1 text-xs text-slate-400">
                      {gate.risk_reason || "Permission request"}
                    </p>
                    <div className="mt-2">
                      <GateContext gate={gate} />
                    </div>
                    <details className="mt-1.5">
                      <summary className="cursor-pointer select-none text-[11px] text-slate-500 hover:text-slate-300">
                        View requested operation
                      </summary>
                      <pre className="console-scrollbar mt-1.5 max-h-40 overflow-auto rounded-lg border border-slate-800 bg-slate-950/60 p-2 text-[11px] text-slate-300">
                        {prettyJson(gate.operation)}
                      </pre>
                    </details>
                  </div>
                ))
              )}
            </section>
          </>
        )}
      </div>
    </div>
  );
}
