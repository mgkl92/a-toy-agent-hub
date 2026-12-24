import { useCallback, useMemo, useState, type FormEvent } from "react";
import {
  describeError,
  exportTaskCheckpoint,
  importCheckpoint,
  isUnauthorized,
  listCheckpoints,
} from "../api";
import { AlertIcon, CheckpointsIcon, RefreshIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { formatRelativeTime, formatTimestamp, prettyJson } from "../format";
import { AppLink } from "../router";
import type {
  Checkpoint,
  HubNotification,
  ImportCheckpointResponse,
  Machine,
} from "../types";
import { useLiveList } from "../useLiveList";

interface CheckpointsPageProps {
  machines: Machine[];
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

function CheckpointCard({
  checkpoint,
  machineOptions,
  onImported,
  onUnauthorized,
}: {
  checkpoint: Checkpoint;
  machineOptions: string[];
  onImported: (result: ImportCheckpointResponse) => void;
  onUnauthorized: () => void;
}) {
  const [targetMachine, setTargetMachine] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const runImport = async () => {
    const machineId = targetMachine.trim();
    if (!machineId) {
      setError("Destination machine id is required");
      return;
    }
    setBusy(true);
    setError(null);
    try {
      const result = await importCheckpoint(checkpoint.id, machineId);
      onImported(result);
    } catch (importError) {
      if (isUnauthorized(importError)) {
        onUnauthorized();
        return;
      }
      setError(describeError(importError));
    } finally {
      setBusy(false);
    }
  };

  return (
    <li className="rounded-xl border border-slate-800 bg-slate-900/50 p-4">
      <div className="flex flex-wrap items-start justify-between gap-2">
        <div className="flex min-w-0 flex-wrap items-center gap-2">
          <span className="font-mono text-xs text-slate-500">#{checkpoint.id}</span>
          <span className="text-sm font-medium text-slate-200">
            Task #{checkpoint.task_id}
          </span>
          <span className="rounded-full border border-slate-700 bg-slate-900 px-2 py-0.5 font-mono text-[11px] text-slate-400">
            from {checkpoint.source_machine}
          </span>
        </div>
        <span
          className="text-[11px] text-slate-500"
          title={formatTimestamp(checkpoint.created_at_ms)}
        >
          {formatRelativeTime(checkpoint.created_at_ms)}
        </span>
      </div>

      <p className="mt-2 text-[11px] text-slate-500">
        created {formatTimestamp(checkpoint.created_at_ms)} · dropped fields:{" "}
        <span className="text-slate-400">
          {checkpoint.dropped_fields_note || "none"}
        </span>
      </p>

      <details className="mt-2.5">
        <summary className="cursor-pointer select-none text-[11px] font-medium text-slate-500 hover:text-slate-300">
          Neutral payload
        </summary>
        <pre className="console-scrollbar mt-2 max-h-72 overflow-auto rounded-lg border border-slate-800 bg-slate-950/70 p-2.5 text-[11px] leading-relaxed text-slate-300">
          {prettyJson(checkpoint.payload)}
        </pre>
      </details>

      <div className="mt-3 flex flex-wrap items-center gap-2">
        <input
          type="text"
          value={targetMachine}
          onChange={(event) => setTargetMachine(event.target.value)}
          list="checkpoint-machine-list"
          placeholder="Destination machine id"
          aria-label={`Destination machine id for checkpoint ${checkpoint.id}`}
          className="min-w-0 flex-1 rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none sm:max-w-xs"
        />
        <button
          type="button"
          disabled={busy}
          onClick={() => void runImport()}
          className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
        >
          {busy ? <Spinner className="h-3.5 w-3.5" /> : null}
          Import
        </button>
        {machineOptions.length > 0 ? (
          <span className="text-[11px] text-slate-600">
            {machineOptions.length} {machineOptions.length === 1 ? "machine" : "machines"}{" "}
            available
          </span>
        ) : null}
      </div>
      {error !== null ? (
        <div className="mt-2 flex items-start gap-2 text-xs text-rose-300">
          <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
          <span className="break-words">{error}</span>
        </div>
      ) : null}
    </li>
  );
}

export function CheckpointsPage({
  machines,
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: CheckpointsPageProps) {
  const load = useCallback((signal?: AbortSignal) => listCheckpoints(signal), []);
  const { items, loading, error, refresh } = useLiveList<Checkpoint>({
    load,
    notificationTypes: ["checkpoint"],
    subscribeNotifications,
    reconnectTick,
    onUnauthorized,
  });
  const [exportTaskId, setExportTaskId] = useState("");
  const [exportPrompt, setExportPrompt] = useState("");
  const [exporting, setExporting] = useState(false);
  const [exportError, setExportError] = useState<string | null>(null);
  const [status, setStatus] = useState<{ message: string; linkTo?: string } | null>(null);

  const machineOptions = useMemo(
    () => [...new Set(machines.map((machine) => machine.machine_id))].sort(),
    [machines],
  );
  const handleExport = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    const taskIdText = exportTaskId.trim();
    if (!/^[1-9]\d*$/.test(taskIdText)) {
      setExportError("Task id must be a positive integer.");
      return;
    }
    setExporting(true);
    setExportError(null);
    setStatus(null);
    try {
      const result = await exportTaskCheckpoint(Number(taskIdText), exportPrompt.trim());
      setStatus({
        message: `Exported checkpoint #${result.checkpoint.id} from task #${taskIdText}.`,
      });
      setExportPrompt("");
      await refresh(true);
    } catch (exportFailure) {
      if (isUnauthorized(exportFailure)) {
        onUnauthorized();
        return;
      }
      setExportError(describeError(exportFailure));
    } finally {
      setExporting(false);
    }
  };

  const handleImported = (result: ImportCheckpointResponse) => {
    setStatus({
      message: `Imported checkpoint #${result.checkpoint_id} on ${result.machine_id} as session ${result.session_id}.`,
      linkTo: `/console/activity?${new URLSearchParams({
        machine_id: result.machine_id,
        session_id: result.session_id,
      }).toString()}`,
    });
    void refresh(true);
  };

  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-6xl p-4 sm:p-6">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div>
            <h1 className="flex items-center gap-2 text-lg font-semibold text-slate-100">
              <CheckpointsIcon className="h-5 w-5 text-indigo-300" />
              Checkpoints
            </h1>
            <p className="mt-1 text-xs text-slate-500">
              Export neutral handoff checkpoints from task sessions and import them onto a
              destination machine to start a new observed session.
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

        <datalist id="checkpoint-machine-list">
          {machineOptions.map((machineId) => (
            <option key={machineId} value={machineId} />
          ))}
        </datalist>

        <form
          onSubmit={(event) => void handleExport(event)}
          className="mt-4 rounded-2xl border border-slate-800 bg-slate-900/50 p-4"
        >
          <h2 className="text-sm font-semibold text-slate-200">Export checkpoint</h2>
          <p className="mt-1 text-xs text-slate-500">
            Export from a task that has an owner session. Optionally attach a system prompt.
          </p>
          <div className="mt-3 grid gap-2 sm:grid-cols-[minmax(0,10rem)_minmax(0,1fr)_auto]">
            <input
              type="number"
              min={1}
              value={exportTaskId}
              onChange={(event) => setExportTaskId(event.target.value)}
              placeholder="Task id"
              aria-label="Checkpoint task id"
              required
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <input
              type="text"
              value={exportPrompt}
              onChange={(event) => setExportPrompt(event.target.value)}
              placeholder="Optional system prompt for checkpoint"
              aria-label="Checkpoint system prompt"
              className="rounded-lg border border-slate-700 bg-slate-950/60 px-2.5 py-1.5 text-xs text-slate-200 placeholder:text-slate-600 focus:border-indigo-400/60 focus:outline-none"
            />
            <button
              type="submit"
              disabled={exporting}
              className="inline-flex items-center justify-center gap-1.5 rounded-lg bg-indigo-500 px-3 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {exporting ? <Spinner className="h-3.5 w-3.5" /> : null}
              Export checkpoint
            </button>
          </div>
          {exportError !== null ? (
            <div className="mt-2 flex items-start gap-2 text-xs text-rose-300">
              <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
              <span className="break-words">{exportError}</span>
            </div>
          ) : null}
        </form>

        {status !== null ? (
          <div className="mt-4 rounded-xl border border-emerald-500/30 bg-emerald-500/10 px-3 py-2 text-xs text-emerald-200">
            <span>{status.message}</span>
            {status.linkTo ? (
              <AppLink
                to={status.linkTo}
                className="ml-2 inline-flex text-emerald-100 underline decoration-emerald-300/50 underline-offset-2 hover:text-white"
              >
                View imported session
              </AppLink>
            ) : null}
          </div>
        ) : null}

        {error !== null ? (
          <div className="mt-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{error}</span>
          </div>
        ) : null}

        {loading && items.length === 0 ? (
          <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading checkpoints…
          </div>
        ) : items.length === 0 ? (
          <div className="mt-5 rounded-xl border border-dashed border-slate-800 p-8 text-center">
            <p className="text-sm font-medium text-slate-300">No checkpoints yet.</p>
            <p className="mt-1 text-xs text-slate-500">
              Export a checkpoint from a task session or open a task detail to create one.
            </p>
          </div>
        ) : (
          <>
            <div className="mt-4 flex items-center justify-between text-[11px] text-slate-500">
              <span>
                {items.length} {items.length === 1 ? "checkpoint" : "checkpoints"}
              </span>
              <span>Neutral handoff ledger</span>
            </div>
            <ul className="mt-2 space-y-3">
              {items.map((checkpoint) => (
                <CheckpointCard
                  key={checkpoint.id}
                  checkpoint={checkpoint}
                  machineOptions={machineOptions}
                  onImported={handleImported}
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
