import { useEffect, useState } from "react";
import {
  describeError,
  getWorkspaceGitDiff,
  getWorkspaceGitStatus,
  isUnauthorized,
} from "../api";
import { resolveSessionCapabilities } from "../capabilities";
import { AlertIcon, RefreshIcon } from "./Icons";
import { Spinner } from "./Spinner";
import type { SessionDetail, WorkspaceGitDiff, WorkspaceGitStatus } from "../types";

interface WorkspaceDiffTabProps {
  detail: SessionDetail;
  onUnauthorized: () => void;
}

function statusTone(state: string): string {
  switch (state) {
    case "untracked":
      return "border-amber-500/30 bg-amber-500/10 text-amber-200";
    case "deleted":
    case "conflicted":
      return "border-rose-500/30 bg-rose-500/10 text-rose-200";
    case "added":
      return "border-emerald-500/30 bg-emerald-500/10 text-emerald-200";
    case "renamed":
    case "copied":
      return "border-sky-500/30 bg-sky-500/10 text-sky-200";
    default:
      return "border-indigo-400/30 bg-indigo-500/10 text-indigo-200";
  }
}

export function WorkspaceDiffTab({ detail, onUnauthorized }: WorkspaceDiffTabProps) {
  const [status, setStatus] = useState<WorkspaceGitStatus | null>(null);
  const [diff, setDiff] = useState<WorkspaceGitDiff | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [reload, setReload] = useState(0);

  const workspace = detail.workspace;
  const isGit = workspace.kind === "git";
  const workspaceReady = workspace.state === "ready";
  const capabilities = resolveSessionCapabilities(detail.adapter, detail.capabilities);
  const supported = capabilities.workspace_git;

  useEffect(() => {
    setStatus(null);
    setDiff(null);
    setError(null);
  }, [detail.session_id, workspace.state]);

  useEffect(() => {
    if (!supported || !isGit || !workspaceReady) {
      setStatus(null);
      setDiff(null);
      setLoading(false);
      setError(null);
      return;
    }
    const controller = new AbortController();
    let cancelled = false;
    setLoading(true);
    setError(null);
    void Promise.all([
      getWorkspaceGitStatus(detail.session_id, "", controller.signal),
      getWorkspaceGitDiff(detail.session_id, "", controller.signal),
    ])
      .then(([nextStatus, nextDiff]) => {
        if (cancelled) {
          return;
        }
        setStatus(nextStatus);
        setDiff(nextDiff);
      })
      .catch((caught: unknown) => {
        if (cancelled || (caught instanceof DOMException && caught.name === "AbortError")) {
          return;
        }
        if (isUnauthorized(caught)) {
          onUnauthorized();
          return;
        }
        setError(describeError(caught));
      })
      .finally(() => {
        if (!cancelled) {
          setLoading(false);
        }
      });
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [detail.session_id, isGit, supported, workspaceReady, reload, onUnauthorized]);

  if (!supported) {
    return (
      <div className="flex h-full items-center justify-center rounded-xl border border-dashed border-slate-800 p-6 text-center">
        <div>
          <AlertIcon className="mx-auto h-6 w-6 text-slate-600" />
          <p className="mt-2 text-sm font-medium text-slate-300">Workspace diff</p>
          <p className="mt-1 max-w-sm text-xs leading-relaxed text-slate-500">
            Workspace git status and diff are not supported by this session adapter.
          </p>
        </div>
      </div>
    );
  }

  return (
    <div className="mx-auto flex h-full min-h-0 max-w-5xl flex-col">
      <div className="mb-3 flex shrink-0 flex-wrap items-center justify-between gap-2">
        <div>
          <h3 className="text-sm font-semibold text-slate-100">Workspace diff</h3>
          <p className="mt-0.5 text-[11px] text-slate-500">
            Git status and tracked changes against HEAD for this session workspace.
          </p>
        </div>
        <button
          type="button"
          disabled={!supported || !isGit || !workspaceReady || loading}
          onClick={() => setReload((value) => value + 1)}
          className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
        >
          <RefreshIcon className="h-3.5 w-3.5" />
          Refresh diff
        </button>
      </div>

      {!workspaceReady ? (
        <div className="flex flex-1 flex-col items-center justify-center rounded-xl border border-dashed border-slate-800 p-6 text-center">
          <AlertIcon className="h-6 w-6 text-slate-600" />
          <p className="mt-2 text-sm font-medium text-slate-300">
            Workspace is {workspace.state}
          </p>
          <p className="mt-1 max-w-sm text-xs leading-relaxed text-slate-500">
            {workspace.state === "removed"
              ? "This workspace has been removed from the worker, so status and diff are unavailable."
              : "Status and diff can be loaded once the workspace is ready on the worker."}
          </p>
        </div>
      ) : !isGit ? (
        <div className="flex flex-1 flex-col items-center justify-center rounded-xl border border-dashed border-slate-800 p-6 text-center">
          <AlertIcon className="h-6 w-6 text-amber-400/70" />
          <p className="mt-2 text-sm font-medium text-slate-300">
            Scratch workspace has no Git repository
          </p>
          <p className="mt-1 max-w-sm text-xs leading-relaxed text-slate-500">
            Git status and diff are only available for Git workspace sessions. Use the Files tab
            to browse the scratch directory.
          </p>
        </div>
      ) : loading && status === null && diff === null ? (
        <div className="flex flex-1 items-center justify-center gap-2 text-xs text-slate-500">
          <Spinner className="h-4 w-4" />
          Loading git status and diff…
        </div>
      ) : error !== null && status === null ? (
        <div className="flex flex-1 flex-col items-center justify-center rounded-xl border border-rose-500/30 bg-rose-500/5 p-6 text-center">
          <AlertIcon className="h-6 w-6 text-rose-400" />
          <p className="mt-2 text-sm font-medium text-slate-200">Could not load diff</p>
          <p className="mt-1 max-w-md break-words text-xs text-slate-400">{error}</p>
          <button
            type="button"
            onClick={() => setReload((value) => value + 1)}
            className="mt-3 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 hover:bg-slate-800"
          >
            Retry
          </button>
        </div>
      ) : status !== null && diff !== null ? (
        <div className="space-y-3">
          {error !== null ? (
            <div className="flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="min-w-0 break-words">{error}</span>
            </div>
          ) : null}

          <section className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <h4 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                Git status ({status.entries.length})
              </h4>
              <span
                className={`rounded-full border px-2 py-0.5 text-[10px] ${
                  status.clean
                    ? "border-emerald-500/30 bg-emerald-500/10 text-emerald-300"
                    : "border-amber-500/30 bg-amber-500/10 text-amber-200"
                }`}
              >
                {status.clean ? "Clean" : "Changes present"}
              </span>
            </div>
            {status.truncated ? (
              <p className="mt-2 rounded-lg border border-amber-500/25 bg-amber-500/10 px-3 py-2 text-[11px] text-amber-200">
                Git status output was truncated by the worker output limit.
              </p>
            ) : null}
            {status.entries.length === 0 ? (
              <p className="mt-3 text-xs text-slate-500">
                No modified, staged, or untracked files in this workspace.
              </p>
            ) : (
              <ul className="console-scrollbar mt-3 max-h-64 space-y-1 overflow-y-auto">
                {status.entries.map((entry) => (
                  <li
                    key={`${entry.state}:${entry.path}`}
                    className="flex items-center gap-2 rounded-lg border border-slate-800 bg-slate-950/50 px-2.5 py-1.5 text-xs"
                  >
                    <span
                      className={`shrink-0 rounded border px-1.5 py-0.5 text-[10px] ${statusTone(entry.state)}`}
                    >
                      {entry.state}
                    </span>
                    <span className="min-w-0 flex-1 truncate font-mono text-slate-300" title={entry.path}>
                      {entry.original_path
                        ? `${entry.original_path} → ${entry.path}`
                        : entry.path}
                    </span>
                    {entry.index_status || entry.worktree_status ? (
                      <span className="shrink-0 font-mono text-[10px] text-slate-500">
                        {entry.index_status || " "}
                        {entry.worktree_status || " "}
                      </span>
                    ) : null}
                  </li>
                ))}
              </ul>
            )}
          </section>

          {diff.untracked.length > 0 ? (
            <section className="rounded-xl border border-amber-500/25 bg-amber-500/10 p-4">
              <h4 className="text-xs font-semibold uppercase tracking-wider text-amber-200">
                Untracked files ({diff.untracked.length})
              </h4>
              <p className="mt-1.5 text-[11px] leading-relaxed text-amber-100/70">
                Untracked files are not included in the unified diff. Stage or add them in the
                workspace before review if you need a patch.
              </p>
              <ul className="console-scrollbar mt-2 max-h-40 space-y-1 overflow-y-auto font-mono text-[11px] text-amber-100/90">
                {diff.untracked.map((path) => (
                  <li key={path} className="truncate" title={path}>
                    {path}
                  </li>
                ))}
              </ul>
            </section>
          ) : null}

          <section className="rounded-xl border border-slate-800 bg-slate-900/50">
            <div className="flex flex-wrap items-center justify-between gap-2 border-b border-slate-800 px-4 py-3">
              <h4 className="text-xs font-semibold uppercase tracking-wider text-slate-400">
                Tracked diff against HEAD
              </h4>
              <span className="text-[10px] text-slate-500">
                {diff.has_changes ? "Changes present" : "No tracked changes"} · max{" "}
                {diff.max_bytes.toLocaleString()} bytes
              </span>
            </div>
            {diff.truncated ? (
              <p className="mx-4 mt-3 rounded-lg border border-amber-500/25 bg-amber-500/10 px-3 py-2 text-[11px] text-amber-200">
                Diff output was truncated at the worker output limit; only the beginning is shown.
              </p>
            ) : null}
            {diff.diff.length > 0 ? (
              <pre className="console-scrollbar max-h-[32rem] overflow-auto whitespace-pre p-4 font-mono text-[11px] leading-relaxed text-slate-200">
                {diff.diff}
              </pre>
            ) : diff.untracked.length > 0 ? (
              <p className="px-4 py-6 text-center text-xs text-slate-500">
                No tracked differences against HEAD. See untracked files above.
              </p>
            ) : (
              <p className="px-4 py-6 text-center text-xs text-slate-500">
                No changes against HEAD. The working tree is clean.
              </p>
            )}
          </section>
        </div>
      ) : null}
    </div>
  );
}
