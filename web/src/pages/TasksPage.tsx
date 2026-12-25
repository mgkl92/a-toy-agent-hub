import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { describeError, isUnauthorized, listTasks } from "../api";
import { CreateTaskModal } from "../components/CreateTaskModal";
import { AlertIcon, PlusIcon, RefreshIcon, TasksIcon } from "../components/Icons";
import { Spinner } from "../components/Spinner";
import { StateBadge } from "../components/StateBadge";
import { TaskDetailDrawer } from "../components/TaskDetailDrawer";
import { formatRelativeTime, shortId } from "../format";
import { useRouter } from "../router";
import type { HubNotification, Machine, Task } from "../types";

interface TasksPageProps {
  taskId: string | null;
  machines: Machine[];
  subscribeNotifications: (listener: (notification: HubNotification) => void) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

const BOARD_COLUMNS = [
  { state: "pending", label: "Pending" },
  { state: "claimed", label: "Claimed" },
  { state: "running", label: "Running" },
  { state: "waiting_gate", label: "Waiting gate" },
  { state: "done", label: "Done" },
  { state: "failed", label: "Failed" },
  { state: "cancelled", label: "Cancelled" },
];

function executionBadge(mode: string): string {
  if (mode === "managed") {
    return "Managed";
  }
  if (mode === "attach") {
    return "Attach";
  }
  return "Launch";
}

export function TasksPage({
  taskId,
  machines,
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: TasksPageProps) {
  const { navigate } = useRouter();
  const [tasks, setTasks] = useState<Task[]>([]);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [createOpen, setCreateOpen] = useState(false);
  const [detailTick, setDetailTick] = useState(0);
  const refreshTimerRef = useRef<number | undefined>(undefined);
  const detailTimerRef = useRef<number | undefined>(undefined);

  const selectedTaskId = useMemo(() => {
    if (taskId === null || !/^\d+$/.test(taskId)) {
      return null;
    }
    const parsed = Number(taskId);
    return Number.isSafeInteger(parsed) && parsed > 0 ? parsed : null;
  }, [taskId]);

  const loadTasks = useCallback(async () => {
    try {
      const list = await listTasks();
      setTasks(list);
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
      void loadTasks();
    }, 150);
  }, [loadTasks]);

  const scheduleDetailRefresh = useCallback(() => {
    if (detailTimerRef.current !== undefined) {
      return;
    }
    detailTimerRef.current = window.setTimeout(() => {
      detailTimerRef.current = undefined;
      setDetailTick((value) => value + 1);
    }, 120);
  }, []);

  useEffect(() => {
    void loadTasks();
  }, [loadTasks]);

  useEffect(() => {
    if (reconnectTick > 0) {
      void loadTasks();
    }
  }, [reconnectTick, loadTasks]);

  useEffect(() => {
    return subscribeNotifications((notification) => {
      if (
        notification.type === "task" ||
        notification.type === "gate" ||
        notification.type === "managed_session"
      ) {
        scheduleRefresh();
        if (selectedTaskId !== null) {
          if (
            notification.type === "managed_session" ||
            notification.type === "gate" ||
            notification.task_id === selectedTaskId
          ) {
            scheduleDetailRefresh();
          }
        }
      } else if (
        notification.type === "alert" &&
        selectedTaskId !== null
      ) {
        scheduleDetailRefresh();
      }
    });
  }, [
    scheduleDetailRefresh,
    scheduleRefresh,
    selectedTaskId,
    subscribeNotifications,
  ]);

  useEffect(() => {
    return () => {
      if (refreshTimerRef.current !== undefined) {
        window.clearTimeout(refreshTimerRef.current);
      }
      if (detailTimerRef.current !== undefined) {
        window.clearTimeout(detailTimerRef.current);
      }
    };
  }, []);

  const grouped = useMemo(() => {
    const map = new Map<string, Task[]>();
    for (const column of BOARD_COLUMNS) {
      map.set(column.state, []);
    }
    for (const task of tasks) {
      const bucket = map.get(task.state);
      if (bucket !== undefined) {
        bucket.push(task);
      }
    }
    for (const bucket of map.values()) {
      bucket.sort((left, right) => right.updated_at_ms - left.updated_at_ms);
    }
    return map;
  }, [tasks]);

  const closeDrawer = useCallback(() => {
    navigate("/console/tasks");
  }, [navigate]);

  const openTask = useCallback(
    (id: number) => {
      navigate(`/console/tasks/${id}`);
    },
    [navigate],
  );

  return (
    <div className="flex min-h-0 flex-1 flex-col">
      <div className="flex h-14 shrink-0 items-center justify-between gap-3 border-b border-slate-800/80 px-4">
        <div className="min-w-0">
          <h1 className="text-sm font-semibold text-slate-100">Task board</h1>
          <p className="truncate text-[11px] text-slate-500">
            {tasks.length} {tasks.length === 1 ? "task" : "tasks"} · managed sessions, CLI launch
            and attach integrations
          </p>
        </div>
        <div className="flex items-center gap-1.5">
          <button
            type="button"
            onClick={() => void loadTasks()}
            className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
            title="Refresh tasks"
            aria-label="Refresh tasks"
          >
            <RefreshIcon className="h-4 w-4" />
          </button>
          <button
            type="button"
            onClick={() => setCreateOpen(true)}
            className="inline-flex items-center gap-1.5 rounded-lg bg-indigo-500 px-2.5 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400"
          >
            <PlusIcon className="h-3.5 w-3.5" />
            New task
          </button>
        </div>
      </div>

      {error !== null ? (
        <div className="mx-4 mt-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
          <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
          <span className="min-w-0 break-words">{error}</span>
        </div>
      ) : null}

      {loading && tasks.length === 0 ? (
        <div className="flex flex-1 items-center justify-center gap-2 text-xs text-slate-500">
          <Spinner className="h-4 w-4" />
          Loading tasks…
        </div>
      ) : tasks.length === 0 ? (
        <div className="flex flex-1 items-center justify-center p-6">
          <div className="max-w-md rounded-2xl border border-dashed border-slate-800 p-6 text-center">
            <TasksIcon className="mx-auto h-7 w-7 text-slate-600" />
            <p className="mt-2 text-sm font-medium text-slate-300">No tasks yet.</p>
            <p className="mt-1 text-xs leading-relaxed text-slate-500">
              Launch a task on an online worker. New tasks create a managed session and isolated
              Git worktree by default.
            </p>
            <button
              type="button"
              onClick={() => setCreateOpen(true)}
              className="mt-4 inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
            >
              <PlusIcon className="h-3.5 w-3.5" />
              New task
            </button>
          </div>
        </div>
      ) : (
        <div className="console-scrollbar min-h-0 flex-1 overflow-x-auto overflow-y-hidden">
          <div className="flex h-full min-w-max gap-3 p-4">
            {BOARD_COLUMNS.map((column) => {
              const columnTasks = grouped.get(column.state) ?? [];
              return (
                <section
                  key={column.state}
                  className="flex h-full w-72 shrink-0 flex-col rounded-xl border border-slate-800/80 bg-slate-900/30"
                >
                  <div className="flex shrink-0 items-center justify-between border-b border-slate-800/80 px-3 py-2">
                    <span className="text-xs font-semibold text-slate-200">{column.label}</span>
                    <span className="rounded-full border border-slate-700 bg-slate-900 px-1.5 py-0.5 text-[10px] text-slate-400">
                      {columnTasks.length}
                    </span>
                  </div>
                  <div className="console-scrollbar min-h-0 flex-1 space-y-2 overflow-y-auto p-2">
                    {columnTasks.length === 0 ? (
                      <p className="px-1 py-4 text-center text-[11px] text-slate-600">
                        No tasks
                      </p>
                    ) : (
                      columnTasks.map((task) => {
                        const selected = task.id === selectedTaskId;
                        return (
                          <button
                            key={task.id}
                            type="button"
                            onClick={() => openTask(task.id)}
                            className={`w-full rounded-xl border p-3 text-left transition ${
                              selected
                                ? "border-indigo-400/50 bg-indigo-500/10"
                                : "border-slate-800 bg-slate-950/60 hover:border-slate-700 hover:bg-slate-900"
                            }`}
                          >
                            <div className="flex items-start justify-between gap-2">
                              <span className="min-w-0 text-xs font-medium leading-snug text-slate-100">
                                {task.title}
                              </span>
                              <span className="shrink-0 rounded border border-slate-700 bg-slate-900 px-1.5 py-0.5 text-[10px] text-slate-400">
                                {executionBadge(task.execution_mode)}
                              </span>
                            </div>
                            <div className="mt-1.5 truncate font-mono text-[11px] text-slate-500">
                              #{task.id} · {task.repo}
                              {task.branch ? ` · ${task.branch}` : ""}
                            </div>
                            <div className="mt-1.5 flex items-center justify-between gap-2 text-[11px] text-slate-500">
                              <span className="truncate">
                                {task.owner_machine || "unassigned"}
                                {task.owner_session
                                  ? ` · ${shortId(task.owner_session, 18)}`
                                  : ""}
                              </span>
                              <span
                                className="shrink-0"
                                title={new Date(task.updated_at_ms).toLocaleString()}
                              >
                                {formatRelativeTime(task.updated_at_ms)}
                              </span>
                            </div>
                            {task.session_state ? (
                              <div className="mt-2 flex items-center gap-1.5">
                                <span className="text-[10px] text-slate-500">Session</span>
                                <StateBadge state={task.session_state} />
                              </div>
                            ) : null}
                            {task.pull_request ? (
                              <div className="mt-1.5 truncate text-[11px] text-indigo-300">
                                PR #{task.pull_request.number} · {task.pull_request.title}
                              </div>
                            ) : null}
                          </button>
                        );
                      })
                    )}
                  </div>
                </section>
              );
            })}
          </div>
        </div>
      )}

      {createOpen ? (
        <CreateTaskModal
          machines={machines}
          onClose={() => setCreateOpen(false)}
          onCreated={(createdTaskId) => {
            setCreateOpen(false);
            scheduleRefresh();
            openTask(createdTaskId);
          }}
          onUnauthorized={onUnauthorized}
        />
      ) : null}

      {selectedTaskId !== null ? (
        <TaskDetailDrawer
          taskId={selectedTaskId}
          refreshTick={detailTick}
          onClose={closeDrawer}
          onChanged={scheduleRefresh}
          onUnauthorized={onUnauthorized}
        />
      ) : null}
    </div>
  );
}
