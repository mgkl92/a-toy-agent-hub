import type {
  CreateManagedSessionRequest,
  CreateManagedSessionResponse,
  CreateTaskRequest,
  CreateTaskResponse,
  Gate,
  Machine,
  ManagedSession,
  ObservedSession,
  SessionDetail,
  SessionItemPage,
  Task,
  TaskDetail,
  WorkspaceFileContent,
  WorkspaceFileList,
  WorkspaceGitDiff,
  WorkspaceGitStatus,
  WorkspaceRemoveResponse,
} from "./types";

export class ApiError extends Error {
  readonly status: number;
  readonly code: string;
  readonly details: Record<string, unknown>;

  constructor(status: number, code: string, message: string, details: Record<string, unknown> = {}) {
    super(message);
    this.name = "ApiError";
    this.status = status;
    this.code = code;
    this.details = details;
  }
}

interface RequestOptions {
  method?: string;
  body?: unknown;
  signal?: AbortSignal;
}

async function apiRequest<T>(path: string, options: RequestOptions = {}): Promise<T> {
  const response = await fetch(path, {
    method: options.method ?? "GET",
    credentials: "same-origin",
    headers: options.body === undefined ? undefined : { "Content-Type": "application/json" },
    body: options.body === undefined ? undefined : JSON.stringify(options.body),
    signal: options.signal,
  });

  if (!response.ok) {
    let code = "request_failed";
    let message = `HTTP ${response.status}`;
    let details: Record<string, unknown> = {};
    try {
      const payload: unknown = await response.json();
      if (typeof payload === "object" && payload !== null && !Array.isArray(payload)) {
        details = payload as Record<string, unknown>;
        if (typeof details.error === "string" && details.error.length > 0) {
          code = details.error;
        }
        if (typeof details.message === "string" && details.message.length > 0) {
          message = details.message;
        } else if (code !== "request_failed") {
          message = code;
        }
      }
    } catch {
      // Keep the HTTP status fallback when the error body is not JSON.
    }
    throw new ApiError(response.status, code, message, details);
  }

  if (response.status === 204) {
    return undefined as T;
  }
  return (await response.json()) as T;
}

export function isUnauthorized(error: unknown): boolean {
  return error instanceof ApiError && error.status === 401;
}

export function describeError(error: unknown): string {
  if (error instanceof ApiError) {
    return error.code === error.message ? error.message : `${error.code}: ${error.message}`;
  }
  if (error instanceof Error) {
    return error.message;
  }
  return String(error);
}

export function login(token: string): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>("/api/login", { method: "POST", body: { token } });
}

export function listMachines(signal?: AbortSignal): Promise<Machine[]> {
  return apiRequest<Machine[]>("/api/machines", { signal });
}

export function listManagedSessions(signal?: AbortSignal): Promise<ManagedSession[]> {
  return apiRequest<ManagedSession[]>("/api/managed-sessions", { signal });
}

export function listObservedSessions(signal?: AbortSignal): Promise<ObservedSession[]> {
  return apiRequest<ObservedSession[]>("/api/sessions", { signal });
}

export function getManagedSession(
  sessionId: string,
  signal?: AbortSignal,
): Promise<SessionDetail> {
  return apiRequest<SessionDetail>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}`,
    { signal },
  );
}

export function listSessionItems(
  sessionId: string,
  afterSeq: number,
  signal?: AbortSignal,
): Promise<SessionItemPage> {
  const query = new URLSearchParams({ after_seq: String(afterSeq), limit: "200" });
  return apiRequest<SessionItemPage>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/items?${query.toString()}`,
    { signal },
  );
}

export function createManagedSession(
  request: CreateManagedSessionRequest,
): Promise<CreateManagedSessionResponse> {
  return apiRequest<CreateManagedSessionResponse>("/api/managed-sessions", {
    method: "POST",
    body: request,
  });
}

export function sendSessionPrompt(sessionId: string, prompt: string): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/prompt`,
    { method: "POST", body: { prompt } },
  );
}

export function cancelManagedSession(sessionId: string): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/cancel`,
    { method: "POST", body: {} },
  );
}

export function closeManagedSession(sessionId: string): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/close`,
    { method: "POST", body: {} },
  );
}

function workspaceQuery(path: string, options: Record<string, string> = {}): string {
  const query = new URLSearchParams();
  if (path.length > 0) {
    query.set("path", path);
  }
  for (const [key, value] of Object.entries(options)) {
    query.set(key, value);
  }
  const text = query.toString();
  return text.length > 0 ? `?${text}` : "";
}

export function listWorkspaceFiles(
  sessionId: string,
  path = "",
  options: { depth?: number; limit?: number } = {},
  signal?: AbortSignal,
): Promise<WorkspaceFileList> {
  const params: Record<string, string> = {};
  if (options.depth !== undefined) {
    params.depth = String(options.depth);
  }
  if (options.limit !== undefined) {
    params.limit = String(options.limit);
  }
  return apiRequest<WorkspaceFileList>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/files${workspaceQuery(path, params)}`,
    { signal },
  );
}

export function readWorkspaceFile(
  sessionId: string,
  path: string,
  signal?: AbortSignal,
): Promise<WorkspaceFileContent> {
  return apiRequest<WorkspaceFileContent>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/file${workspaceQuery(path)}`,
    { signal },
  );
}

export function getWorkspaceGitStatus(
  sessionId: string,
  path = "",
  signal?: AbortSignal,
): Promise<WorkspaceGitStatus> {
  return apiRequest<WorkspaceGitStatus>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/git/status${workspaceQuery(path)}`,
    { signal },
  );
}

export function getWorkspaceGitDiff(
  sessionId: string,
  path = "",
  signal?: AbortSignal,
): Promise<WorkspaceGitDiff> {
  return apiRequest<WorkspaceGitDiff>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/git/diff${workspaceQuery(path)}`,
    { signal },
  );
}

export function removeManagedWorkspace(sessionId: string): Promise<WorkspaceRemoveResponse> {
  return apiRequest<WorkspaceRemoveResponse>(
    `/api/managed-sessions/${encodeURIComponent(sessionId)}/workspace`,
    { method: "DELETE" },
  );
}

export function listTasks(signal?: AbortSignal): Promise<Task[]> {
  return apiRequest<Task[]>("/api/tasks", { signal });
}

export function getTaskDetail(taskId: number, signal?: AbortSignal): Promise<TaskDetail> {
  return apiRequest<TaskDetail>(`/api/tasks/${encodeURIComponent(String(taskId))}`, {
    signal,
  });
}

export function createTask(request: CreateTaskRequest): Promise<CreateTaskResponse> {
  return apiRequest<CreateTaskResponse>("/api/tasks", {
    method: "POST",
    body: request,
  });
}

export function cancelTask(taskId: number): Promise<{ ok: boolean; task: Task }> {
  return apiRequest<{ ok: boolean; task: Task }>(
    `/api/tasks/${encodeURIComponent(String(taskId))}/cancel`,
    { method: "POST", body: {} },
  );
}

export function listGates(signal?: AbortSignal): Promise<Gate[]> {
  return apiRequest<Gate[]>("/api/gates", { signal });
}

export function decideGate(gateId: number, approve: boolean): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>(
    `/api/gates/${gateId}/${approve ? "approve" : "deny"}`,
    { method: "POST", body: {} },
  );
}
