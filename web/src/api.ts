import type {
  CreateManagedSessionRequest,
  CreateManagedSessionResponse,
  Gate,
  Machine,
  ManagedSession,
  ObservedSession,
  SessionDetail,
  SessionItemPage,
} from "./types";

export class ApiError extends Error {
  readonly status: number;
  readonly code: string;

  constructor(status: number, code: string, message: string) {
    super(message);
    this.name = "ApiError";
    this.status = status;
    this.code = code;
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
    try {
      const body = (await response.json()) as { error?: unknown; message?: unknown };
      if (typeof body.error === "string" && body.error.length > 0) {
        code = body.error;
      }
      if (typeof body.message === "string" && body.message.length > 0) {
        message = body.message;
      } else if (code !== "request_failed") {
        message = code;
      }
    } catch {
      // Keep the HTTP status fallback when the error body is not JSON.
    }
    throw new ApiError(response.status, code, message);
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

export function listGates(signal?: AbortSignal): Promise<Gate[]> {
  return apiRequest<Gate[]>("/api/gates", { signal });
}

export function decideGate(gateId: number, approve: boolean): Promise<{ ok: boolean }> {
  return apiRequest<{ ok: boolean }>(
    `/api/gates/${gateId}/${approve ? "approve" : "deny"}`,
    { method: "POST", body: {} },
  );
}
