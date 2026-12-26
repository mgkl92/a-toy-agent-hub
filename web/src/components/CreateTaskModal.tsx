import { useEffect, useMemo, useState, type FormEvent } from "react";
import {
  ApiError,
  createTask,
  describeError,
  isUnauthorized,
} from "../api";
import {
  adapterLabel,
  describeSessionCapabilities,
  resolveRuntimeCapabilities,
} from "../capabilities";
import type { CreateTaskRequest, Machine } from "../types";
import { AlertIcon, CloseIcon } from "./Icons";
import { Spinner } from "./Spinner";

interface CreateTaskModalProps {
  machines: Machine[];
  onClose: () => void;
  onCreated: (taskId: number) => void;
  onUnauthorized: () => void;
}

type TaskExecutionMode = "managed" | "launch" | "attach";

function firstSelectableMachine(machines: Machine[]): Machine | null {
  const online = machines.find((machine) => machine.online && !machine.revoked);
  return online ?? machines[0] ?? null;
}

function firstPromptRuntime(machine: Machine | null): string {
  if (!machine) {
    return "";
  }
  return (
    machine.runtimes.find(
      (runtime) => runtime.available && resolveRuntimeCapabilities(runtime).can_prompt,
    )?.name ?? ""
  );
}

function firstRepo(machine: Machine | null): { name: string; baseRef: string } {
  const repo = machine?.repositories[0];
  return {
    name: repo?.name ?? "",
    baseRef: repo?.default_base_ref || "main",
  };
}

export function CreateTaskModal({
  machines,
  onClose,
  onCreated,
  onUnauthorized,
}: CreateTaskModalProps) {
  const initialMachine = useMemo(() => firstSelectableMachine(machines), [machines]);
  const [mode, setMode] = useState<TaskExecutionMode>("managed");
  const [title, setTitle] = useState("");
  const [goal, setGoal] = useState("");
  const [machineId, setMachineId] = useState(initialMachine?.machine_id ?? "");
  const [runtimeName, setRuntimeName] = useState(() => firstPromptRuntime(initialMachine));
  const [repoName, setRepoName] = useState(() => firstRepo(initialMachine).name);
  const [baseRef, setBaseRef] = useState(() => firstRepo(initialMachine).baseRef);
  const [submitting, setSubmitting] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [createdAttach, setCreatedAttach] = useState<{
    taskId: number;
    attachCode: string;
  } | null>(null);

  useEffect(() => {
    const handleKeyDown = (event: KeyboardEvent) => {
      if (event.key === "Escape" && !submitting && createdAttach === null) {
        onClose();
      }
    };
    window.addEventListener("keydown", handleKeyDown);
    return () => window.removeEventListener("keydown", handleKeyDown);
  }, [createdAttach, onClose, submitting]);

  const selectedMachine = machines.find((machine) => machine.machine_id === machineId) ?? null;
  const availableRuntimes = selectedMachine?.runtimes.filter((runtime) => runtime.available) ?? [];
  const promptRuntimes = availableRuntimes.filter(
    (runtime) => resolveRuntimeCapabilities(runtime).can_prompt,
  );
  const repositories = selectedMachine?.repositories ?? [];
  const machineReady =
    selectedMachine !== null && selectedMachine.online && !selectedMachine.revoked;

  const handleMachineChange = (nextMachineId: string) => {
    const nextMachine = machines.find((machine) => machine.machine_id === nextMachineId) ?? null;
    setMachineId(nextMachineId);
    setRuntimeName(firstPromptRuntime(nextMachine));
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

  const canSubmit =
    title.trim().length > 0 &&
    goal.trim().length > 0 &&
    repoName.trim().length > 0 &&
    baseRef.trim().length > 0 &&
    (mode !== "managed" || (machineReady && runtimeName.length > 0)) &&
    createdAttach === null &&
    !submitting;

  const handleSubmit = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    if (!canSubmit) {
      return;
    }
    const request: CreateTaskRequest = {
      title: title.trim(),
      goal: goal.trim(),
      repo: repoName.trim(),
      base_ref: baseRef.trim(),
      execution_mode: mode,
      required_capabilities: [],
      path_scope: ["**"],
    };
    if (mode === "managed") {
      request.machine_id = machineId;
      request.runtime = runtimeName;
    }
    setSubmitting(true);
    setError(null);
    try {
      const response = await createTask(request);
      if (mode === "attach" && response.attach_code) {
        setCreatedAttach({
          taskId: response.task.id,
          attachCode: response.attach_code,
        });
        return;
      }
      onCreated(response.task.id);
    } catch (submitError) {
      if (isUnauthorized(submitError)) {
        onUnauthorized();
        return;
      }
      if (submitError instanceof ApiError && submitError.code === "machine_offline") {
        setError("The selected machine is offline. Start its worker and try again.");
      } else if (submitError instanceof ApiError && submitError.code === "runtime_unavailable") {
        setError("The selected runtime is not available on this worker.");
      } else if (submitError instanceof ApiError && submitError.code === "repository_unavailable") {
        setError("The selected repository is not advertised by this worker.");
      } else if (submitError instanceof ApiError && submitError.code === "capability_not_supported") {
        setError("The selected runtime adapter does not support prompts from the hub.");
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
        if (event.target === event.currentTarget && !submitting && createdAttach === null) {
          onClose();
        }
      }}
    >
      <div
        role="dialog"
        aria-modal="true"
        aria-labelledby="new-task-title"
        className="console-scrollbar max-h-[90vh] w-full max-w-lg overflow-y-auto rounded-2xl border border-slate-700/80 bg-slate-900 p-5 shadow-2xl shadow-black/60"
      >
        <div className="mb-4 flex items-start justify-between gap-3">
          <div>
            <h2 id="new-task-title" className="text-base font-semibold text-slate-100">
              New task
            </h2>
            <p className="mt-1 text-xs text-slate-400">
              Choose a linked managed session, CLI launch, or external attach task.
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

        {createdAttach !== null ? (
          <div className="space-y-4">
            <div className="rounded-xl border border-indigo-400/30 bg-indigo-500/10 p-4">
              <h3 className="text-sm font-semibold text-slate-100">
                Attach task #{createdAttach.taskId} created
              </h3>
              <p className="mt-1 text-xs leading-relaxed text-slate-400">
                Give this one-time attach code to the external runtime adapter. It is shown only
                once; rotate it from the task drawer if needed.
              </p>
              <code className="mt-3 block break-all rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-sm text-indigo-100">
                {createdAttach.attachCode}
              </code>
            </div>
            <div className="flex items-center justify-end gap-2">
              <button
                type="button"
                onClick={onClose}
                className="rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-800"
              >
                Close
              </button>
              <button
                type="button"
                onClick={() => onCreated(createdAttach.taskId)}
                className="rounded-lg bg-indigo-500 px-3.5 py-2 text-xs font-medium text-white transition hover:bg-indigo-400"
              >
                Open task
              </button>
            </div>
          </div>
        ) : (
        <form onSubmit={handleSubmit} className="space-y-4">
          <fieldset>
            <legend className="mb-1.5 text-xs font-medium text-slate-300">Execution</legend>
            <div className="grid gap-2 sm:grid-cols-3">
              <label
                className={`cursor-pointer rounded-lg border p-3 transition ${
                  mode === "managed"
                    ? "border-indigo-400/60 bg-indigo-500/10"
                    : "border-slate-700 bg-slate-950 hover:border-slate-600"
                }`}
              >
                <input
                  type="radio"
                  name="task-execution-mode"
                  className="sr-only"
                  checked={mode === "managed"}
                  onChange={() => setMode("managed")}
                  disabled={submitting}
                />
                <div className="text-sm font-medium text-slate-100">Managed session</div>
                <div className="mt-1 text-[11px] leading-relaxed text-slate-400">
                  Recommended. Creates a session, conversation stream, worktree and gates.
                </div>
              </label>
              <label
                className={`cursor-pointer rounded-lg border p-3 transition ${
                  mode === "launch"
                    ? "border-indigo-400/60 bg-indigo-500/10"
                    : "border-slate-700 bg-slate-950 hover:border-slate-600"
                }`}
              >
                <input
                  type="radio"
                  name="task-execution-mode"
                  className="sr-only"
                  checked={mode === "launch"}
                  onChange={() => setMode("launch")}
                  disabled={submitting}
                />
                <div className="text-sm font-medium text-slate-100">CLI launch</div>
                <div className="mt-1 text-[11px] leading-relaxed text-slate-400">
                  Runs the worker's configured runtime command through the task queue. No linked
                  managed session or conversation items.
                </div>
              </label>
              <label
                className={`cursor-pointer rounded-lg border p-3 transition ${
                  mode === "attach"
                    ? "border-indigo-400/60 bg-indigo-500/10"
                    : "border-slate-700 bg-slate-950 hover:border-slate-600"
                }`}
              >
                <input
                  type="radio"
                  name="task-execution-mode"
                  className="sr-only"
                  checked={mode === "attach"}
                  onChange={() => setMode("attach")}
                  disabled={submitting}
                />
                <div className="text-sm font-medium text-slate-100">External attach</div>
                <div className="mt-1 text-[11px] leading-relaxed text-slate-400">
                  Issues a one-time attach code for an existing external runtime session.
                </div>
              </label>
            </div>
          </fieldset>

          <div>
            <label htmlFor="task-title" className="mb-1.5 block text-xs font-medium text-slate-300">
              Title
            </label>
            <input
              id="task-title"
              value={title}
              onChange={(event) => setTitle(event.target.value)}
              disabled={submitting}
              placeholder="Fix the flaky test"
              className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
            />
          </div>

          <div>
            <label htmlFor="task-goal" className="mb-1.5 block text-xs font-medium text-slate-300">
              Goal
            </label>
            <textarea
              id="task-goal"
              value={goal}
              onChange={(event) => setGoal(event.target.value)}
              disabled={submitting}
              rows={3}
              placeholder="Describe what the agent should accomplish in the workspace…"
              className="console-scrollbar w-full resize-y rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
            />
            <p className="mt-1 text-[11px] text-slate-500">
              {mode === "managed"
                ? "The goal is sent as the first prompt to the linked managed session."
                : mode === "launch"
                  ? "The goal is passed to the worker when it runs the configured runtime command."
                  : "The goal is stored on the task for the external runtime attach flow."}
            </p>
          </div>

          {mode === "managed" ? (
            <>
              {machines.length === 0 ? (
                <div className="rounded-xl border border-amber-500/30 bg-amber-500/10 p-4 text-sm text-amber-200">
                  No machines are registered yet. Connect a worker before launching a managed
                  task.
                </div>
              ) : (
                <div>
                  <label htmlFor="task-machine" className="mb-1.5 block text-xs font-medium text-slate-300">
                    Machine
                  </label>
                  <select
                    id="task-machine"
                    value={machineId}
                    onChange={(event) => handleMachineChange(event.target.value)}
                    disabled={submitting}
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
                        : "This machine is offline. Start its worker before launching a task."}
                    </p>
                  ) : null}
                </div>
              )}

              <div>
                <label htmlFor="task-runtime" className="mb-1.5 block text-xs font-medium text-slate-300">
                  Runtime
                </label>
                {promptRuntimes.length > 0 ? (
                  <select
                    id="task-runtime"
                    value={runtimeName}
                    onChange={(event) => setRuntimeName(event.target.value)}
                    disabled={submitting}
                    className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none focus:border-indigo-400"
                  >
                    {promptRuntimes.map((runtime) => (
                      <option key={runtime.name} value={runtime.name}>
                        {runtime.name} · {adapterLabel(runtime.adapter)}
                        {runtime.agent_name ? ` · ${runtime.agent_name}` : ""}
                      </option>
                    ))}
                  </select>
                ) : (
                  <div className="rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-xs text-slate-400">
                    {selectedMachine === null
                      ? "Select a machine."
                      : availableRuntimes.length === 0
                        ? "No available runtime is advertised by this worker."
                        : "No prompt-capable runtime is advertised by this worker."}
                  </div>
                )}
                {promptRuntimes.length > 0
                  ? (() => {
                      const selectedRuntime = promptRuntimes.find(
                        (runtime) => runtime.name === runtimeName,
                      );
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
                    })()
                  : null}
              </div>

              <div className="grid gap-3 sm:grid-cols-2">
                <div>
                  <label htmlFor="task-repo" className="mb-1.5 block text-xs font-medium text-slate-300">
                    Repository
                  </label>
                  {repositories.length > 0 ? (
                    <select
                      id="task-repo"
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
                    <input
                      id="task-repo"
                      value={repoName}
                      onChange={(event) => setRepoName(event.target.value)}
                      disabled={submitting}
                      placeholder="demo"
                      className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
                    />
                  )}
                </div>
                <div>
                  <label htmlFor="task-base-ref" className="mb-1.5 block text-xs font-medium text-slate-300">
                    Base ref
                  </label>
                  <input
                    id="task-base-ref"
                    value={baseRef}
                    onChange={(event) => setBaseRef(event.target.value)}
                    disabled={submitting}
                    placeholder="main"
                    className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
                  />
                </div>
              </div>
            </>
          ) : (
            <div className="grid gap-3 sm:grid-cols-2">
              <div>
                <label htmlFor="task-work-repo" className="mb-1.5 block text-xs font-medium text-slate-300">
                  Repository
                </label>
                <input
                  id="task-work-repo"
                  value={repoName}
                  onChange={(event) => setRepoName(event.target.value)}
                  disabled={submitting}
                  placeholder="demo"
                  className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
                />
              </div>
              <div>
                <label htmlFor="task-work-base-ref" className="mb-1.5 block text-xs font-medium text-slate-300">
                  Base ref
                </label>
                <input
                  id="task-work-base-ref"
                  value={baseRef}
                  onChange={(event) => setBaseRef(event.target.value)}
                  disabled={submitting}
                  placeholder="main"
                  className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 font-mono text-sm text-slate-100 outline-none placeholder:text-slate-600 focus:border-indigo-400"
                />
              </div>
              <p className="text-[11px] leading-relaxed text-slate-500 sm:col-span-2">
                {mode === "launch"
                  ? "CLI launch tasks are claimed by a compatible worker through the task queue and runtime command path. They do not get a linked managed session."
                  : "External attach tasks issue a one-time attach code at creation. An external runtime adapter binds its session to this task through the worker attach endpoint."}
              </p>
            </div>
          )}

          {error !== null ? (
            <div className="flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="min-w-0 break-words">{error}</span>
            </div>
          ) : null}

          <div className="flex items-center justify-end gap-2 pt-1">
            <button
              type="button"
              onClick={onClose}
              disabled={submitting}
              className="rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-800 disabled:opacity-50"
            >
              Cancel
            </button>
            <button
              type="submit"
              disabled={!canSubmit}
              className="inline-flex items-center gap-1.5 rounded-lg bg-indigo-500 px-3.5 py-2 text-xs font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {submitting ? <Spinner className="h-3.5 w-3.5" /> : null}
              {submitting
                ? mode === "managed"
                  ? "Launching task…"
                  : "Creating task…"
                : mode === "managed"
                  ? "Launch task"
                  : mode === "attach"
                    ? "Create attach task"
                    : "Create CLI launch task"}
            </button>
          </div>
        </form>
        )}
      </div>
    </div>
  );
}
