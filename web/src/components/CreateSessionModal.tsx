import { useEffect, useMemo, useState, type FormEvent } from "react";
import {
  ApiError,
  createManagedSession,
  describeError,
  isUnauthorized,
} from "../api";
import type {
  CreateManagedSessionRequest,
  Machine,
  ManagedSession,
  RuntimeDescriptor,
} from "../types";
import {
  adapterLabel,
  describeSessionCapabilities,
  resolveRuntimeCapabilities,
} from "../capabilities";
import { AlertIcon, CloseIcon } from "./Icons";
import { Spinner } from "./Spinner";

interface ResumeHistoryTarget {
  sessionId: string;
  title: string;
}

interface CreateSessionModalProps {
  machines: Machine[];
  resumeHistory?: ResumeHistoryTarget;
  initialMachineId?: string;
  onClose: () => void;
  onCreated: (session: ManagedSession) => void;
  onUnauthorized: () => void;
}

function firstSelectableMachine(
  machines: Machine[],
  initialMachineId?: string,
): Machine | null {
  if (initialMachineId) {
    const locked = machines.find((machine) => machine.machine_id === initialMachineId);
    if (locked) {
      return locked;
    }
  }
  return machines.find((machine) => machine.online && !machine.revoked) ?? machines[0] ?? null;
}

function runtimeMatches(runtime: RuntimeDescriptor, resumeMode: boolean): boolean {
  if (!runtime.available) {
    return false;
  }
  if (!resumeMode) {
    return true;
  }
  return resolveRuntimeCapabilities(runtime).resume_history === true;
}

function firstAvailableRuntime(machine: Machine | null, resumeMode: boolean): string {
  return machine?.runtimes.find((runtime) => runtimeMatches(runtime, resumeMode))?.name ?? "";
}

function firstRepo(machine: Machine | null): { name: string; baseRef: string } {
  const repo = machine?.repositories[0];
  return {
    name: repo?.name ?? "",
    baseRef: repo?.default_base_ref || "main",
  };
}

export function CreateSessionModal({
  machines,
  resumeHistory,
  initialMachineId,
  onClose,
  onCreated,
  onUnauthorized,
}: CreateSessionModalProps) {
  const resumeMode = resumeHistory !== undefined;
  const initialMachine = useMemo(
    () => firstSelectableMachine(machines, initialMachineId),
    [initialMachineId, machines],
  );
  const [machineId, setMachineId] = useState(initialMachine?.machine_id ?? "");
  const [workspaceKind, setWorkspaceKind] = useState<"git" | "scratch">(() =>
    initialMachine && initialMachine.repositories.length > 0 ? "git" : "scratch",
  );
  const [runtimeName, setRuntimeName] = useState(() =>
    firstAvailableRuntime(initialMachine, resumeMode),
  );
  const [repoName, setRepoName] = useState(() => firstRepo(initialMachine).name);
  const [baseRef, setBaseRef] = useState(() => firstRepo(initialMachine).baseRef);
  const [submitting, setSubmitting] = useState(false);
  const [error, setError] = useState<string | null>(null);

  useEffect(() => {
    const handleKeyDown = (event: KeyboardEvent) => {
      if (event.key === "Escape" && !submitting) {
        onClose();
      }
    };
    window.addEventListener("keydown", handleKeyDown);
    return () => window.removeEventListener("keydown", handleKeyDown);
  }, [onClose, submitting]);

  const selectedMachine = machines.find((machine) => machine.machine_id === machineId) ?? null;
  const availableRuntimes =
    selectedMachine?.runtimes.filter((runtime) => runtimeMatches(runtime, resumeMode)) ?? [];
  const repositories = selectedMachine?.repositories ?? [];

  const handleMachineChange = (nextMachineId: string) => {
    if (resumeMode) {
      return;
    }
    const nextMachine = machines.find((machine) => machine.machine_id === nextMachineId) ?? null;
    setMachineId(nextMachineId);
    setRuntimeName(firstAvailableRuntime(nextMachine, resumeMode));
    const repo = firstRepo(nextMachine);
    setRepoName(repo.name);
    setBaseRef(repo.baseRef);
    setError(null);
  };

  const handleRepoChange = (nextRepoName: string) => {
    setRepoName(nextRepoName);
    const repo = repositories.find((candidate) => candidate.name === nextRepoName);
    if (repo) {
      setBaseRef(repo.default_base_ref || "main");
    }
  };

  const machineReady =
    selectedMachine !== null && selectedMachine.online && !selectedMachine.revoked;
  const canSubmit =
    machineReady &&
    runtimeName.length > 0 &&
    (workspaceKind === "scratch" ||
      (repoName.length > 0 && baseRef.trim().length > 0)) &&
    !submitting;

  const handleSubmit = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    if (!canSubmit) {
      return;
    }
    const request: CreateManagedSessionRequest = {
      machine_id: machineId,
      runtime: runtimeName,
      workspace_kind: workspaceKind,
    };
    if (workspaceKind === "git") {
      request.repo = repoName;
      request.base_ref = baseRef.trim();
    }
    if (resumeHistory) {
      request.resume_history_session_id = resumeHistory.sessionId;
    }
    setSubmitting(true);
    setError(null);
    try {
      const response = await createManagedSession(request);
      onCreated(response.session);
    } catch (submitError) {
      if (isUnauthorized(submitError)) {
        onUnauthorized();
        return;
      }
      if (submitError instanceof ApiError) {
        switch (submitError.code) {
          case "machine_offline":
            setError("The selected machine is offline. Start its worker and try again.");
            break;
          case "capability_not_supported":
            setError(
              resumeMode
                ? "The selected runtime does not support resuming Pi sessions with ACP session/load."
                : "The selected runtime does not support this action.",
            );
            break;
          case "history_session_active":
            setError(
              "This Pi session is still active or attached to another managed session. Close the Pi Web session before resuming it in the hub.",
            );
            break;
          case "history_not_found":
            setError("The worker could not find this Pi session in its Pi session store.");
            break;
          case "history_unavailable":
            setError(
              "The worker could not load the Pi session right now. Check the worker logs and try again.",
            );
            break;
          default:
            setError(describeError(submitError));
        }
      } else {
        setError(describeError(submitError));
      }
    } finally {
      setSubmitting(false);
    }
  };

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-slate-950/75 p-4 backdrop-blur-sm"
      onMouseDown={(event) => {
        if (event.target === event.currentTarget && !submitting) {
          onClose();
        }
      }}
    >
      <div
        role="dialog"
        aria-modal="true"
        aria-labelledby="new-session-title"
        className="console-scrollbar max-h-[90vh] w-full max-w-lg overflow-y-auto rounded-2xl border border-slate-700/80 bg-slate-900 p-5 shadow-2xl shadow-black/60"
      >
        <div className="mb-4 flex items-start justify-between gap-3">
          <div>
            <h2 id="new-session-title" className="text-base font-semibold text-slate-100">
              {resumeMode ? "Resume Pi session in Hub" : "New managed session"}
            </h2>
            <p className="mt-1 text-xs text-slate-400">
              {resumeMode && resumeHistory
                ? `The worker loads ${resumeHistory.title || resumeHistory.sessionId} with ACP session/load and resumes it in a new managed workspace.`
                : "The hub provisions an isolated runtime session on the selected worker using the adapter capabilities advertised in its hello frame."}
            </p>
          </div>
          <button
            type="button"
            onClick={onClose}
            disabled={submitting}
            className="rounded-lg p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200 disabled:opacity-50"
            aria-label="Close dialog"
          >
            <CloseIcon className="h-4 w-4" />
          </button>
        </div>

        {machines.length === 0 ? (
          <div className="rounded-xl border border-amber-500/30 bg-amber-500/10 p-4 text-sm text-amber-200">
            No machines are registered yet. Connect a worker before creating a session.
          </div>
        ) : (
          <form onSubmit={handleSubmit} className="space-y-4">
            {resumeMode ? (
              <div className="rounded-lg border border-amber-500/30 bg-amber-500/10 px-3 py-2 text-[11px] leading-relaxed text-amber-100">
                Resuming reuses the existing Pi session transcript and appends new turns to it.
                Stop any Pi Web process using this session first; active observed or managed
                sessions are rejected by the hub.
              </div>
            ) : null}
            <div>
              <label htmlFor="session-machine" className="mb-1.5 block text-xs font-medium text-slate-300">
                Machine
              </label>
              <select
                id="session-machine"
                value={machineId}
                onChange={(event) => handleMachineChange(event.target.value)}
                disabled={submitting || resumeMode}
                className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none focus:border-indigo-400"
              >
                {machines.map((machine) => (
                  <option key={machine.machine_id} value={machine.machine_id}>
                    {machine.machine_id}
                    {machine.revoked ? " (revoked)" : machine.online ? " (online)" : " (offline)"}
                  </option>
                ))}
              </select>
              {selectedMachine !== null && !machineReady ? (
                <p className="mt-1.5 flex items-start gap-1.5 text-xs text-amber-300">
                  <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
                  {selectedMachine.revoked
                    ? "This machine's token is revoked."
                    : "This machine is offline. Start its worker before creating a session."}
                </p>
              ) : null}
            </div>

            <div>
              <label htmlFor="session-runtime" className="mb-1.5 block text-xs font-medium text-slate-300">
                Runtime
              </label>
              {availableRuntimes.length > 0 ? (
                <>
                  <select
                    id="session-runtime"
                    value={runtimeName}
                    onChange={(event) => setRuntimeName(event.target.value)}
                    disabled={submitting}
                    className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none focus:border-indigo-400"
                  >
                    {availableRuntimes.map((runtime) => (
                      <option key={runtime.name} value={runtime.name}>
                        {runtime.name} · {adapterLabel(runtime.adapter)}
                        {runtime.agent_name ? ` · ${runtime.agent_name}` : ""}
                        {runtime.agent_version ? ` ${runtime.agent_version}` : ""}
                      </option>
                    ))}
                  </select>
                  <p className="mt-1.5 text-[11px] text-slate-500">
                    Protocol v{availableRuntimes.find((runtime) => runtime.name === runtimeName)?.protocol_version ?? 1} ·{" "}
                    {adapterLabel(availableRuntimes.find((runtime) => runtime.name === runtimeName)?.adapter)} · runs locally on the worker.
                  </p>
                  {(() => {
                    const selectedRuntime = availableRuntimes.find((runtime) => runtime.name === runtimeName);
                    if (!selectedRuntime) return null;
                    const labels = describeSessionCapabilities(
                      selectedRuntime.adapter,
                      selectedRuntime.capabilities,
                    );
                    return (
                      <div className="mt-2 flex flex-wrap gap-1.5">
                        {labels.map((label) => (
                          <span
                            key={label}
                            className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 text-[10px] text-slate-400"
                          >
                            {label}
                          </span>
                        ))}
                      </div>
                    );
                  })()}
                </>
              ) : (
                <div className="rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-xs text-slate-400">
                  {selectedMachine === null
                    ? "Select a machine."
                    : resumeMode
                      ? "No runtime on this worker advertises Pi history resume."
                      : "No available runtime is advertised by this worker."}
                </div>
              )}
            </div>

            <fieldset>
              <legend className="mb-1.5 text-xs font-medium text-slate-300">Workspace</legend>
              <div className="grid gap-2 sm:grid-cols-2">
                <label
                  className={`cursor-pointer rounded-lg border p-3 transition ${
                    workspaceKind === "git"
                      ? "border-indigo-400/60 bg-indigo-500/10"
                      : "border-slate-700 bg-slate-950 hover:border-slate-600"
                  }`}
                >
                  <input
                    type="radio"
                    name="workspace-kind"
                    className="sr-only"
                    checked={workspaceKind === "git"}
                    onChange={() => setWorkspaceKind("git")}
                    disabled={submitting}
                  />
                  <div className="text-sm font-medium text-slate-100">Git worktree</div>
                  <div className="mt-1 text-[11px] leading-relaxed text-slate-400">
                    Isolated branch from a base ref. Recommended for repository work.
                  </div>
                </label>
                <label
                  className={`cursor-pointer rounded-lg border p-3 transition ${
                    workspaceKind === "scratch"
                      ? "border-indigo-400/60 bg-indigo-500/10"
                      : "border-slate-700 bg-slate-950 hover:border-slate-600"
                  }`}
                >
                  <input
                    type="radio"
                    name="workspace-kind"
                    className="sr-only"
                    checked={workspaceKind === "scratch"}
                    onChange={() => setWorkspaceKind("scratch")}
                    disabled={submitting}
                  />
                  <div className="text-sm font-medium text-slate-100">Scratch</div>
                  <div className="mt-1 text-[11px] leading-relaxed text-slate-400">
                    Empty directory without a repository. Not a security sandbox.
                  </div>
                </label>
              </div>
            </fieldset>

            {workspaceKind === "git" ? (
              <div className="grid gap-3 sm:grid-cols-2">
                <div>
                  <label htmlFor="session-repo" className="mb-1.5 block text-xs font-medium text-slate-300">
                    Repository
                  </label>
                  {repositories.length > 0 ? (
                    <select
                      id="session-repo"
                      value={repoName}
                      onChange={(event) => handleRepoChange(event.target.value)}
                      disabled={submitting}
                      className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none focus:border-indigo-400"
                    >
                      {repositories.map((repo) => (
                        <option key={repo.name} value={repo.name}>
                          {repo.name}
                        </option>
                      ))}
                    </select>
                  ) : (
                    <div className="rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-xs text-slate-400">
                      No repositories configured. Choose Scratch instead.
                    </div>
                  )}
                </div>
                <div>
                  <label htmlFor="session-base-ref" className="mb-1.5 block text-xs font-medium text-slate-300">
                    Base ref
                  </label>
                  <input
                    id="session-base-ref"
                    type="text"
                    value={baseRef}
                    onChange={(event) => setBaseRef(event.target.value)}
                    disabled={submitting || repositories.length === 0}
                    placeholder="main"
                    className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none focus:border-indigo-400 disabled:opacity-50"
                  />
                </div>
              </div>
            ) : null}

            {error !== null ? (
              <div className="rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                {error}
              </div>
            ) : null}

            <div className="flex items-center justify-end gap-2 pt-1">
              <button
                type="button"
                onClick={onClose}
                disabled={submitting}
                className="rounded-lg border border-slate-700 px-3 py-2 text-sm text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
              >
                Cancel
              </button>
              <button
                type="submit"
                disabled={!canSubmit}
                className="inline-flex items-center gap-2 rounded-lg bg-indigo-500 px-4 py-2 text-sm font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:opacity-50"
              >
                {submitting ? <Spinner className="h-4 w-4" /> : null}
                {resumeMode ? "Resume session" : "Create session"}
              </button>
            </div>
          </form>
        )}
      </div>
    </div>
  );
}
