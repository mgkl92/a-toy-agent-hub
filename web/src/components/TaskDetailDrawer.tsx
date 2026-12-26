import { useCallback, useEffect, useState } from "react";
import {
  cancelTask,
  createPullRequest,
  describeError,
  exportTaskCheckpoint,
  getTaskDetail,
  isUnauthorized,
  refreshPullRequest,
  rotateAttachCode,
} from "../api";
import {
  adapterLabel,
  resolveSessionCapabilities,
  resolveTaskDetailCapabilities,
  taskAdapterLabel,
} from "../capabilities";
import { AppLink, sessionPath } from "../router";
import {
  formatRelativeTime,
  formatTimestamp,
  prettyJson,
  shortId,
  workspaceLabel,
} from "../format";
import type { Gate, TaskDetail } from "../types";
import { GatePrompt } from "./GatePrompt";
import {
  AlertIcon,
  CloseIcon,
  ExternalIcon,
  RefreshIcon,
} from "./Icons";
import { Spinner } from "./Spinner";
import { StateBadge } from "./StateBadge";

interface TaskDetailDrawerProps {
  taskId: number;
  refreshTick: number;
  onClose: () => void;
  onChanged: () => void;
  onUnauthorized: () => void;
}

function InfoRow({ label, value, mono = false }: { label: string; value: string; mono?: boolean }) {
  return (
    <div className="min-w-0">
      <dt className="text-[11px] text-slate-500">{label}</dt>
      <dd className={`mt-0.5 break-words text-xs text-slate-200 ${mono ? "font-mono" : ""}`}>
        {value}
      </dd>
    </div>
  );
}

function executionModeLabel(mode: string): string {
  if (mode === "managed") {
    return "Managed session";
  }
  if (mode === "attach") {
    return "External attach";
  }
  if (!mode || mode === "launch") {
    return "CLI launch";
  }
  return mode;
}

function GateRow({ gate }: { gate: Gate }) {
  return (
    <div className="rounded-lg border border-slate-800 bg-slate-950/60 px-3 py-2 text-xs">
      <div className="flex flex-wrap items-center gap-2">
        <span className="text-slate-300">Gate #{gate.id}</span>
        <StateBadge state={gate.state} />
        <span className="text-[11px] text-slate-500">
          {gate.task_id > 0 ? `Task #${gate.task_id}` : "Session gate"}
        </span>
        {gate.decided_by ? (
          <span className="text-[11px] text-slate-500">decided by {gate.decided_by}</span>
        ) : null}
      </div>
      <p className="mt-1 text-slate-300">{gate.risk_reason || "Permission request"}</p>
      <details className="mt-1.5">
        <summary className="cursor-pointer select-none text-[11px] text-slate-500 hover:text-slate-300">
          View requested operation
        </summary>
        <pre className="console-scrollbar mt-1.5 max-h-40 overflow-auto rounded border border-slate-800 bg-slate-900 p-2 text-[11px] text-slate-300">
          {prettyJson(gate.operation)}
        </pre>
      </details>
    </div>
  );
}

export function TaskDetailDrawer({
  taskId,
  refreshTick,
  onClose,
  onChanged,
  onUnauthorized,
}: TaskDetailDrawerProps) {
  const [detail, setDetail] = useState<TaskDetail | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [localTick, setLocalTick] = useState(0);
  const [cancelling, setCancelling] = useState(false);
  const [confirmCancel, setConfirmCancel] = useState(false);
  const [actionError, setActionError] = useState<string | null>(null);
  const [actionNotice, setActionNotice] = useState<string | null>(null);
  const [busyAction, setBusyAction] = useState<string | null>(null);
  const [attachCode, setAttachCode] = useState<string | null>(null);
  const [checkpointPrompt, setCheckpointPrompt] = useState("");

  const load = useCallback(async () => {
    try {
      const next = await getTaskDetail(taskId);
      setDetail(next);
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
  }, [taskId, onUnauthorized]);

  useEffect(() => {
    setLoading(true);
    setDetail(null);
    setError(null);
    setActionError(null);
    setActionNotice(null);
    setBusyAction(null);
    setAttachCode(null);
    setCheckpointPrompt("");
    setConfirmCancel(false);
    setLocalTick(0);
  }, [taskId]);

  useEffect(() => {
    void load();
  }, [load, refreshTick, localTick]);

  useEffect(() => {
    const handleKeyDown = (event: KeyboardEvent) => {
      if (event.key === "Escape" && !cancelling) {
        onClose();
      }
    };
    window.addEventListener("keydown", handleKeyDown);
    return () => window.removeEventListener("keydown", handleKeyDown);
  }, [cancelling, onClose]);

  const handleCancel = async () => {
    setCancelling(true);
    setActionError(null);
    try {
      await cancelTask(taskId);
      setConfirmCancel(false);
      setLocalTick((value) => value + 1);
      onChanged();
    } catch (cancelError) {
      if (isUnauthorized(cancelError)) {
        onUnauthorized();
        return;
      }
      setActionError(describeError(cancelError));
    } finally {
      setCancelling(false);
    }
  };

  const runAction = async (key: string, action: () => Promise<string>) => {
    setBusyAction(key);
    setActionError(null);
    setActionNotice(null);
    try {
      const notice = await action();
      setActionNotice(notice);
      setLocalTick((value) => value + 1);
      onChanged();
    } catch (actionFailure) {
      if (isUnauthorized(actionFailure)) {
        onUnauthorized();
        return;
      }
      setActionError(describeError(actionFailure));
    } finally {
      setBusyAction(null);
    }
  };

  const handleRotateAttach = () => {
    void runAction("attach", async () => {
      const result = await rotateAttachCode(taskId);
      setAttachCode(result.attach_code);
      return `Rotated attach code for task #${taskId}.`;
    });
  };

  const handleCreatePr = () => {
    void runAction("pr", async () => {
      await createPullRequest(taskId);
      return `Pull request created for task #${taskId}.`;
    });
  };

  const handleRefreshPr = () => {
    void runAction("pr", async () => {
      await refreshPullRequest(taskId);
      return `Refreshed pull request for task #${taskId}.`;
    });
  };

  const handleExportCheckpoint = () => {
    void runAction("checkpoint", async () => {
      const result = await exportTaskCheckpoint(taskId, checkpointPrompt);
      setCheckpointPrompt("");
      return `Exported checkpoint #${result.checkpoint.id} from task #${taskId}.`;
    });
  };

  const pendingGates = detail?.gates.filter((gate) => gate.state === "pending") ?? [];
  const decidedGates = detail?.gates.filter((gate) => gate.state !== "pending") ?? [];
  const capabilities = detail !== null ? resolveTaskDetailCapabilities(detail) : null;
  const session = detail?.session ?? null;
  const sessionCapabilities =
    session !== null
      ? resolveSessionCapabilities(session.adapter, session.capabilities)
      : null;

  return (
    <div
      className="fixed inset-0 z-40 bg-slate-950/60 backdrop-blur-[1px]"
      onMouseDown={(event) => {
        if (event.target === event.currentTarget && !cancelling) {
          onClose();
        }
      }}
    >
      <aside
        role="dialog"
        aria-modal="true"
        aria-labelledby="task-detail-title"
        className="fixed inset-y-0 right-0 flex w-full max-w-xl flex-col border-l border-slate-800 bg-slate-950 shadow-2xl shadow-black/70"
      >
        <div className="flex h-14 shrink-0 items-center justify-between gap-3 border-b border-slate-800/80 px-4">
          <div className="min-w-0">
            <h2 id="task-detail-title" className="truncate text-sm font-semibold text-slate-100">
              {detail ? detail.title : `Task #${taskId}`}
            </h2>
            <p className="text-[11px] text-slate-500">Task #{taskId}</p>
          </div>
          <div className="flex items-center gap-1.5">
            <button
              type="button"
              onClick={() => setLocalTick((value) => value + 1)}
              className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
              title="Refresh task detail"
              aria-label="Refresh task detail"
            >
              <RefreshIcon className="h-4 w-4" />
            </button>
            <button
              type="button"
              onClick={onClose}
              disabled={cancelling}
              className="rounded-lg p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200 disabled:opacity-50"
              aria-label="Close task detail"
            >
              <CloseIcon className="h-4 w-4" />
            </button>
          </div>
        </div>

        <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4 sm:p-5">
          {loading && detail === null ? (
            <div className="flex items-center justify-center gap-2 py-16 text-xs text-slate-500">
              <Spinner className="h-4 w-4" />
              Loading task detail…
            </div>
          ) : error !== null && detail === null ? (
            <div className="flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="min-w-0 break-words">{error}</span>
            </div>
          ) : detail !== null ? (
            <div className="space-y-5">
              {error !== null ? (
                <div className="rounded-lg border border-amber-500/30 bg-amber-500/10 px-3 py-2 text-xs text-amber-200">
                  Refresh failed: {error}
                </div>
              ) : null}

              <div className="flex flex-wrap items-center gap-2">
                <StateBadge state={detail.state} />
                <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 text-[11px] text-slate-300">
                  {executionModeLabel(detail.execution_mode)}
                </span>
                <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 text-[11px] text-slate-400">
                  {taskAdapterLabel(detail)}
                </span>
                {detail.pull_request ? (
                  <a
                    href={detail.pull_request.url}
                    target="_blank"
                    rel="noreferrer"
                    className="inline-flex items-center gap-1 rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-[11px] text-indigo-200 hover:bg-indigo-500/20"
                  >
                    PR #{detail.pull_request.number}
                    <ExternalIcon className="h-3 w-3" />
                  </a>
                ) : null}
                {capabilities?.can_cancel === true ? (
                  <div className="ml-auto flex items-center gap-2">
                    {confirmCancel ? (
                      <>
                        <button
                          type="button"
                          onClick={() => setConfirmCancel(false)}
                          disabled={cancelling}
                          className="rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
                        >
                          Keep task
                        </button>
                        <button
                          type="button"
                          onClick={() => void handleCancel()}
                          disabled={cancelling}
                          className="inline-flex items-center gap-1.5 rounded-lg border border-rose-500/40 bg-rose-500/15 px-2.5 py-1.5 text-xs font-medium text-rose-200 transition hover:bg-rose-500/25 disabled:opacity-50"
                        >
                          {cancelling ? <Spinner className="h-3.5 w-3.5" /> : null}
                          Confirm cancel
                        </button>
                      </>
                    ) : (
                      <button
                        type="button"
                        onClick={() => setConfirmCancel(true)}
                        className="rounded-lg border border-rose-500/30 bg-rose-500/10 px-2.5 py-1.5 text-xs font-medium text-rose-200 transition hover:bg-rose-500/20"
                      >
                        Cancel task
                      </button>
                    )}
                  </div>
                ) : null}
              </div>
              {actionError !== null ? (
                <div className="rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                  {actionError}
                </div>
              ) : null}

              <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
                <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">Goal</h3>
                <p className="mt-2 whitespace-pre-wrap break-words text-sm leading-relaxed text-slate-200">
                  {detail.goal}
                </p>
              </section>

              <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
                <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                  Task actions
                </h3>
                <div className="mt-3 flex flex-wrap items-center gap-2">
                  {capabilities?.attach_code === true ? (
                    <button
                      type="button"
                      disabled={busyAction !== null}
                      onClick={handleRotateAttach}
                      className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800 disabled:opacity-50"
                    >
                      {busyAction === "attach" ? <Spinner className="h-3.5 w-3.5" /> : null}
                      New attach code
                    </button>
                  ) : null}
                  {capabilities?.can_refresh_pr === true ? (
                    <button
                      type="button"
                      disabled={busyAction !== null}
                      onClick={handleRefreshPr}
                      className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800 disabled:opacity-50"
                    >
                      {busyAction === "pr" ? <Spinner className="h-3.5 w-3.5" /> : null}
                      Refresh PR
                    </button>
                  ) : capabilities?.can_create_pr === true ? (
                    <button
                      type="button"
                      disabled={busyAction !== null}
                      onClick={handleCreatePr}
                      className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800 disabled:opacity-50"
                    >
                      {busyAction === "pr" ? <Spinner className="h-3.5 w-3.5" /> : null}
                      Create PR
                    </button>
                  ) : null}
                  {capabilities?.can_export_checkpoint === true ? (
                    <div className="flex w-full flex-wrap items-center gap-2">
                      <input
                        type="text"
                        value={checkpointPrompt}
                        onChange={(event) => setCheckpointPrompt(event.target.value)}
                        placeholder="Optional system prompt for checkpoint"
                        aria-label="Checkpoint system prompt"
                        className="min-w-0 flex-1 rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none sm:max-w-xs"
                      />
                      <button
                        type="button"
                        disabled={busyAction !== null}
                        onClick={handleExportCheckpoint}
                        className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800 disabled:opacity-50"
                      >
                        {busyAction === "checkpoint" ? (
                          <Spinner className="h-3.5 w-3.5" />
                        ) : null}
                        Export checkpoint
                      </button>
                    </div>
                  ) : null}
                </div>
                {attachCode !== null ? (
                  <div className="mt-3 rounded-lg border border-indigo-400/30 bg-indigo-500/10 px-3 py-2">
                    <div className="text-[11px] text-indigo-200">
                      One-time attach code for task #{detail.id}:
                    </div>
                    <code className="mt-1 block break-all font-mono text-xs text-indigo-100">
                      {attachCode}
                    </code>
                  </div>
                ) : null}
                {actionNotice !== null ? (
                  <div className="mt-3 rounded-lg border border-emerald-500/30 bg-emerald-500/10 px-3 py-2 text-xs text-emerald-200">
                    <span>{actionNotice}</span>
                    {actionNotice.startsWith("Exported checkpoint") ? (
                      <AppLink
                        to="/console/checkpoints"
                        className="ml-2 text-emerald-100 underline decoration-emerald-300/50 underline-offset-2 hover:text-white"
                      >
                        View checkpoints
                      </AppLink>
                    ) : null}
                  </div>
                ) : null}
              </section>

              <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
                <div className="flex items-center justify-between gap-2">
                  <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                    Linked session
                  </h3>
                  {session !== null ? <StateBadge state={session.state} /> : null}
                </div>
                {session !== null ? (
                  <>
                    <p className="mt-2 text-xs text-slate-400">
                      {session.agent_name
                        ? `${session.agent_name}${session.agent_version ? ` ${session.agent_version}` : ""}`
                        : session.runtime}{" "}
                      · {session.machine_id} · {adapterLabel(session.adapter)}
                    </p>
                    {session.workspace ? (
                      <div className="mt-2 rounded-lg border border-slate-800 bg-slate-950/60 px-3 py-2 text-xs text-slate-300">
                        {workspaceLabel(session.workspace)}
                      </div>
                    ) : null}
                    {session.error_code || session.error_message ? (
                      <div className="mt-2 rounded-lg border border-rose-500/25 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                        {session.error_code ? `${session.error_code}: ` : ""}
                        {session.error_message || "Session error"}
                      </div>
                    ) : null}
                    <div className="mt-3 flex flex-wrap gap-2">
                      <AppLink
                        to={sessionPath(session.session_id)}
                        className="rounded-lg bg-indigo-500 px-2.5 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400"
                      >
                        Open session
                      </AppLink>
                      {capabilities?.workspace_files === true ||
                      capabilities?.workspace_git === true ||
                      capabilities?.workspace_remove === true ? (
                        <AppLink
                          to={`${sessionPath(session.session_id)}?tab=workspace`}
                          className="rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                        >
                          Workspace
                        </AppLink>
                      ) : null}
                      {capabilities?.workspace_files === true ? (
                        <AppLink
                          to={`${sessionPath(session.session_id)}?tab=files`}
                          className="rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                        >
                          Files
                        </AppLink>
                      ) : null}
                      {capabilities?.workspace_git === true ? (
                        <AppLink
                          to={`${sessionPath(session.session_id)}?tab=diff`}
                          className="rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                        >
                          Diff
                        </AppLink>
                      ) : null}
                      {sessionCapabilities?.streaming_items === true ? (
                        <AppLink
                          to={`${sessionPath(session.session_id)}?tab=conversation`}
                          className="rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                        >
                          Conversation
                        </AppLink>
                      ) : null}
                    </div>
                  </>
                ) : (
                  <p className="mt-2 text-xs leading-relaxed text-slate-400">
                    {detail.owner_session
                      ? `Linked to session ${shortId(detail.owner_session, 32)} (${executionModeLabel(detail.execution_mode)}).`
                      : detail.execution_mode === "attach"
                        ? "This external/attach task binds an external runtime session through an attach code. It is not linked to a managed session."
                        : "This CLI launch task is not linked to a managed session. It uses the worker task queue and runtime command path."}
                  </p>
                )}
              </section>

              <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
                <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">Details</h3>
                <dl className="mt-3 grid gap-x-4 gap-y-3 text-xs sm:grid-cols-2">
                  <InfoRow label="Task ID" value={String(detail.id)} mono />
                  <InfoRow label="Execution mode" value={detail.execution_mode} mono />
                  <InfoRow label="Adapter" value={taskAdapterLabel(detail)} mono />
                  <InfoRow label="Repository" value={detail.repo || "—"} mono />
                  <InfoRow label="Base ref" value={detail.base_ref || "—"} mono />
                  <InfoRow label="Branch" value={detail.branch || "—"} mono />
                  <InfoRow label="Owner machine" value={detail.owner_machine || "—"} mono />
                  <InfoRow
                    label="Owner session"
                    value={detail.owner_session || "—"}
                    mono
                  />
                  <InfoRow label="Created" value={formatTimestamp(detail.created_at_ms)} />
                  <InfoRow label="Updated" value={formatTimestamp(detail.updated_at_ms)} />
                </dl>
              </section>

              <section className="space-y-2">
                <div className="flex items-center justify-between gap-2">
                  <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                    Approvals
                  </h3>
                  <span className="text-[11px] text-slate-500">
                    {pendingGates.length} pending · {detail.gates.length} total
                  </span>
                </div>
                {pendingGates.length === 0 && decidedGates.length === 0 ? (
                  <p className="rounded-xl border border-dashed border-slate-800 p-3 text-xs text-slate-500">
                    No approvals requested by this task.
                  </p>
                ) : null}
                {pendingGates.map((gate) => (
                  <GatePrompt
                    key={gate.id}
                    gate={gate}
                    onDecided={() => {
                      setLocalTick((value) => value + 1);
                      onChanged();
                    }}
                    onUnauthorized={onUnauthorized}
                  />
                ))}
                {decidedGates.map((gate) => (
                  <GateRow key={gate.id} gate={gate} />
                ))}
              </section>

              <section className="space-y-2">
                <div className="flex items-center justify-between gap-2">
                  <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                    Alerts
                  </h3>
                  <span className="text-[11px] text-slate-500">{detail.alerts.length}</span>
                </div>
                {detail.alerts.length === 0 ? (
                  <p className="rounded-xl border border-dashed border-slate-800 p-3 text-xs text-slate-500">
                    No alerts for this task.
                  </p>
                ) : (
                  detail.alerts.map((alert) => (
                    <div
                      key={alert.id}
                      className={`rounded-lg border px-3 py-2 text-xs ${
                        alert.state === "active"
                          ? "border-rose-500/30 bg-rose-500/10 text-rose-100"
                          : "border-slate-800 bg-slate-900/50 text-slate-300"
                      }`}
                    >
                      <div className="flex flex-wrap items-center gap-2">
                        <span className="font-medium">{alert.type}</span>
                        <StateBadge state={alert.state} />
                        <span className="text-[11px] text-slate-500">
                          {formatRelativeTime(alert.last_triggered_at_ms)}
                        </span>
                      </div>
                      <p className="mt-1 break-words">{alert.message}</p>
                    </div>
                  ))
                )}
              </section>
            </div>
          ) : null}
        </div>
      </aside>
    </div>
  );
}
