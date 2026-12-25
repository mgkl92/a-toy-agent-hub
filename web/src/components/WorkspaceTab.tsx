import { useState } from "react";
import {
  describeError,
  isUnauthorized,
  removeManagedWorkspace,
} from "../api";
import {
  formatDuration,
  formatTimestamp,
  shortId,
  workspaceLabel,
} from "../format";
import { adapterLabel, resolveSessionCapabilities } from "../capabilities";
import { AlertIcon } from "./Icons";
import { Spinner } from "./Spinner";
import type { SessionDetail } from "../types";

interface WorkspaceTabProps {
  detail: SessionDetail;
  onUnauthorized: () => void;
  onWorkspaceRemoved: () => void;
}

const ACTIVE_SESSION_STATES = new Set([
  "provisioning",
  "idle",
  "running",
  "waiting_gate",
]);

export function WorkspaceTab({
  detail,
  onUnauthorized,
  onWorkspaceRemoved,
}: WorkspaceTabProps) {
  const { workspace, turns } = detail;
  const [removing, setRemoving] = useState(false);
  const [removeError, setRemoveError] = useState<string | null>(null);
  const [removeMessage, setRemoveMessage] = useState<string | null>(null);

  const capabilities = resolveSessionCapabilities(detail.adapter, detail.capabilities);
  const activeSession = ACTIVE_SESSION_STATES.has(detail.state);
  const refusalReason = !capabilities.workspace_remove
    ? "This session adapter does not support workspace removal."
    : activeSession
      ? "Close the active session before removing its workspace."
      : workspace.state !== "ready"
        ? `Workspace is ${workspace.state}; removal is unavailable.`
        : null;
  const canRemove =
    capabilities.workspace_remove && refusalReason === null && !removing;

  const handleRemove = async () => {
    if (!canRemove) {
      return;
    }
    const confirmed = window.confirm(
      workspace.kind === "git"
        ? "Remove this Git worktree from the worker? Uncommitted changes block removal; committed branches are retained."
        : "Permanently delete this scratch workspace directory from the worker? This cannot be undone.",
    );
    if (!confirmed) {
      return;
    }
    setRemoving(true);
    setRemoveError(null);
    setRemoveMessage(null);
    try {
      const result = await removeManagedWorkspace(detail.session_id);
      setRemoveMessage(`Workspace ${result.workspace.state}.`);
      onWorkspaceRemoved();
    } catch (error) {
      if (isUnauthorized(error)) {
        onUnauthorized();
        return;
      }
      setRemoveError(describeError(error));
    } finally {
      setRemoving(false);
    }
  };

  return (
    <div className="mx-auto max-w-3xl space-y-4">
      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
        <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">Session</h3>
        <dl className="mt-3 grid gap-x-4 gap-y-2 text-xs sm:grid-cols-2">
          <InfoRow label="Session ID" value={detail.session_id} mono />
          <InfoRow label="State" value={detail.state} />
          <InfoRow label="Machine" value={detail.machine_id} mono />
          <InfoRow label="Runtime" value={`${detail.runtime} · protocol v${detail.runtime_protocol_version}`} />
          <InfoRow label="Adapter" value={adapterLabel(detail.adapter)} />
          <InfoRow
            label="Agent"
            value={
              detail.agent_name
                ? `${detail.agent_name}${detail.agent_version ? ` ${detail.agent_version}` : ""}`
                : "—"
            }
          />
          <InfoRow label="Active turn" value={detail.active_turn_id || "—"} mono />
          <InfoRow label="Created" value={formatTimestamp(detail.created_at_ms)} />
          <InfoRow label="Updated" value={formatTimestamp(detail.updated_at_ms)} />
          <InfoRow label="Closed" value={formatTimestamp(detail.closed_at_ms)} />
          <InfoRow label="Last item seq" value={String(detail.last_item_seq)} />
          {detail.error_code || detail.error_message ? (
            <div className="sm:col-span-2">
              <dt className="text-[11px] text-slate-500">Last error</dt>
              <dd className="mt-0.5 break-words text-rose-300">
                {detail.error_code ? `${detail.error_code}: ` : ""}
                {detail.error_message || "—"}
              </dd>
            </div>
          ) : null}
        </dl>
      </section>

      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
        <div className="flex items-center justify-between gap-2">
          <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">Workspace</h3>
          <span className="rounded-full border border-slate-700 bg-slate-800/60 px-2 py-0.5 text-[10px] text-slate-400">
            {workspace.kind}
          </span>
        </div>
        <div className="mt-3 rounded-lg border border-slate-800 bg-slate-950/60 px-3 py-2 text-xs text-slate-300">
          {workspaceLabel(workspace)}
        </div>
        <dl className="mt-3 grid gap-x-4 gap-y-2 text-xs sm:grid-cols-2">
          <InfoRow label="Workspace ID" value={String(workspace.id)} mono />
          <InfoRow label="Kind" value={workspace.kind} />
          <InfoRow label="Repository" value={workspace.repo || "—"} mono />
          <InfoRow label="Branch" value={workspace.branch || "—"} mono />
          <InfoRow label="Base ref" value={workspace.base_ref || "—"} mono />
          <InfoRow label="Head commit" value={workspace.head_commit || "—"} mono />
          <InfoRow label="Workspace state" value={workspace.state} />
          <InfoRow label="Created" value={formatTimestamp(workspace.created_at_ms)} />
        </dl>
        {workspace.kind === "scratch" ? (
          <p className="mt-3 rounded-lg border border-amber-500/25 bg-amber-500/10 px-3 py-2 text-[11px] leading-relaxed text-amber-200/90">
            Scratch workspaces have no repository and are not a security sandbox. Changes stay in
            the worker directory until cleaned up manually.
          </p>
        ) : (
          <p className="mt-3 text-[11px] leading-relaxed text-slate-500">
            Each managed session uses an isolated Git worktree on branch{" "}
            <span className="font-mono text-slate-400">{workspace.branch || "—"}</span>. The hub
            stores only workspace metadata, never absolute worker paths.
          </p>
        )}

        {capabilities.workspace_remove ? (
        <div className="mt-4 rounded-xl border border-rose-500/25 bg-rose-500/5 p-3">
          <div className="flex flex-wrap items-center justify-between gap-2">
            <div>
              <h4 className="text-xs font-semibold text-rose-200">Remove workspace</h4>
              <p className="mt-0.5 text-[11px] leading-relaxed text-slate-500">
                Explicit cleanup on the worker. Closing a session keeps the worktree and branch;
                removal is refused for active sessions or uncommitted changes.
              </p>
            </div>
            <button
              type="button"
              disabled={!canRemove}
              onClick={() => void handleRemove()}
              className="inline-flex shrink-0 items-center gap-1.5 rounded-lg border border-rose-500/40 bg-rose-500/10 px-3 py-1.5 text-xs font-medium text-rose-200 transition hover:bg-rose-500/20 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {removing ? <Spinner className="h-3.5 w-3.5" /> : null}
              {removing ? "Removing workspace…" : "Remove workspace…"}
            </button>
          </div>
          {refusalReason !== null ? (
            <p className="mt-2 text-[11px] text-amber-200/90">{refusalReason}</p>
          ) : (
            <p className="mt-2 text-[11px] text-slate-500">
              The worker re-checks git status before removing; dirty workspaces are refused with
              workspace_busy.
            </p>
          )}
          {removeError !== null ? (
            <div className="mt-2 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="min-w-0 break-words">{removeError}</span>
            </div>
          ) : null}
          {removeMessage !== null ? (
            <p className="mt-2 rounded-lg border border-emerald-500/30 bg-emerald-500/10 px-3 py-2 text-xs text-emerald-200">
              {removeMessage}
            </p>
          ) : null}
        </div>
        ) : (
          <p className="mt-4 rounded-lg border border-slate-800 bg-slate-950/50 px-3 py-2 text-[11px] text-slate-500">
            Workspace removal is not supported by this session adapter.
          </p>
        )}
      </section>

      <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
        <h3 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
          Turns ({turns.length})
        </h3>
        {turns.length === 0 ? (
          <p className="mt-3 text-xs text-slate-500">No turns have run in this session yet.</p>
        ) : (
          <div className="mt-3 space-y-2">
            {turns.map((turn) => (
              <div key={turn.turn_id} className="rounded-lg border border-slate-800 bg-slate-950/50 p-3">
                <div className="flex flex-wrap items-center gap-2">
                  <span className="font-mono text-[11px] text-slate-400">
                    #{turn.seq} · {shortId(turn.turn_id, 20)}
                  </span>
                  <span className="rounded-full border border-slate-700 bg-slate-800/80 px-1.5 py-0.5 text-[10px] text-slate-300">
                    {turn.state}
                  </span>
                  {turn.stop_reason ? (
                    <span className="text-[11px] text-slate-500">{turn.stop_reason}</span>
                  ) : null}
                </div>
                <div className="mt-1.5 flex flex-wrap gap-x-4 gap-y-1 text-[11px] text-slate-500">
                  <span>Started {formatTimestamp(turn.started_at_ms)}</span>
                  <span>Completed {formatTimestamp(turn.completed_at_ms)}</span>
                  <span>Duration {formatDuration(turn.started_at_ms, turn.completed_at_ms)}</span>
                </div>
                {turn.error_code || turn.error_message ? (
                  <div className="mt-1.5 break-words text-[11px] text-rose-300">
                    {turn.error_code ? `${turn.error_code}: ` : ""}
                    {turn.error_message}
                  </div>
                ) : null}
              </div>
            ))}
          </div>
        )}
      </section>
    </div>
  );
}

function InfoRow({
  label,
  value,
  mono = false,
}: {
  label: string;
  value: string;
  mono?: boolean;
}) {
  return (
    <div className="min-w-0">
      <dt className="text-[11px] text-slate-500">{label}</dt>
      <dd
        className={`mt-0.5 break-words text-slate-200 ${mono ? "font-mono text-[11px]" : ""}`}
        title={value}
      >
        {value}
      </dd>
    </div>
  );
}
