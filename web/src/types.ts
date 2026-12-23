export type ManagedSessionState =
  | "provisioning"
  | "idle"
  | "running"
  | "waiting_gate"
  | "lost"
  | "closed"
  | "failed";

export interface RepositoryDescriptor {
  name: string;
  default_base_ref: string;
}

export interface RuntimeDescriptor {
  name: string;
  protocol_version: number;
  available: boolean;
  agent_name?: string;
  agent_version?: string;
}

export interface Machine {
  machine_id: string;
  display_name: string;
  os: string;
  arch: string;
  worker_version: string;
  capabilities: string[];
  repositories: RepositoryDescriptor[];
  runtimes: RuntimeDescriptor[];
  revoked: boolean;
  online: boolean;
  first_seen_ms: number;
  last_seen_ms: number;
}

export interface Workspace {
  id: number;
  machine_id: string;
  kind: string;
  repo: string;
  base_ref: string;
  branch: string;
  head_commit: string;
  state: string;
  created_at_ms: number;
  updated_at_ms: number;
}

export interface Turn {
  session_id: string;
  turn_id: string;
  seq: number;
  state: string;
  stop_reason: string;
  error_code: string;
  error_message: string;
  started_at_ms: number;
  completed_at_ms: number | null;
}

export interface ManagedSession {
  session_id: string;
  machine_id: string;
  workspace_id: number;
  workspace: Workspace;
  runtime: string;
  runtime_protocol_version: number;
  agent_name: string;
  agent_version: string;
  state: ManagedSessionState;
  active_turn_id: string;
  created_at_ms: number;
  updated_at_ms: number;
  closed_at_ms: number | null;
  error_code: string;
  error_message: string;
  last_item_seq: number;
  turns?: Turn[];
}

export interface SessionDetail extends ManagedSession {
  turns: Turn[];
}

export interface ObservedSession {
  machine_id: string;
  session_id: string;
  runtime: string;
  label: string;
  working_dir: string;
  state: string;
  last_event_ms: number | null;
  acked_seq: number;
}

export interface SessionItem {
  session_id: string;
  item_id: string;
  item_seq: number;
  turn_id: string;
  kind: string;
  payload: Record<string, unknown>;
  completed: boolean;
  truncated: boolean;
  outbox_seq: number;
  created_at_ms: number;
  updated_at_ms: number;
}

export interface SessionItemPage {
  ok: boolean;
  items: SessionItem[];
  next_cursor: number;
  has_more: boolean;
}

export interface Gate {
  id: number;
  task_id: number;
  machine_id: string;
  session_id: string;
  operation: Record<string, unknown>;
  risk_reason: string;
  state: string;
  decided_by: string;
  decided_at_ms: number | null;
  created_at_ms: number;
}

export interface CreateManagedSessionRequest {
  machine_id: string;
  runtime: string;
  workspace_kind: "git" | "scratch";
  repo?: string;
  base_ref?: string;
}

export interface CreateManagedSessionResponse {
  ok: boolean;
  session: ManagedSession;
}

export interface HubNotification {
  type: string;
  session_id?: string;
  state?: string;
  item?: Partial<SessionItem> & { item_id: string; item_seq: number };
  turn_id?: string;
  item_id?: string;
  item_seq?: number;
  kind?: string;
  delta?: string;
  gate_id?: number;
  machine_id?: string;
}
