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

export interface SessionCapabilities {
  view_events: boolean;
  can_prompt: boolean;
  can_cancel: boolean;
  can_close: boolean;
  streaming_items: boolean;
  permission_gates: boolean;
  workspace_files: boolean;
  workspace_git: boolean;
  workspace_remove: boolean;
  inbox_messages: boolean;
  resume_history: boolean;
}

export interface TaskCapabilities {
  can_cancel: boolean;
  can_prompt: boolean;
  attach_code: boolean;
  can_create_pr: boolean;
  can_refresh_pr: boolean;
  can_export_checkpoint: boolean;
  can_open_session: boolean;
  workspace_files: boolean;
  workspace_git: boolean;
  workspace_remove: boolean;
  inbox_messages: boolean;
}

export interface RuntimeDescriptor {
  name: string;
  protocol_version: number;
  available: boolean;
  agent_name?: string;
  agent_version?: string;
  adapter?: string;
  capabilities?: Partial<SessionCapabilities>;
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
  adapter?: string;
  capabilities?: Partial<SessionCapabilities>;
  resume_history_session_id?: string;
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
  adapter?: string;
  capabilities?: Partial<SessionCapabilities>;
}

export interface PiWebHistorySession {
  session_id: string;
  title: string;
  preview: string;
  working_dir: string;
  message_count: number;
  created_at_ms: number;
  modified_at_ms: number;
}

export interface PiWebHistorySessionList {
  ok: boolean;
  machine_id: string;
  offset: number;
  limit: number;
  total: number;
  has_more: boolean;
  sessions: PiWebHistorySession[];
}

export interface PiWebHistoryMessage {
  message_id: string;
  role: string;
  text: string;
  thinking: string;
  tool_name: string;
  tool_call_id: string;
  is_error: boolean;
  truncated: boolean;
  timestamp_ms: number;
}

export interface PiWebHistoryReadResult {
  ok: boolean;
  machine_id: string;
  session_id: string;
  title: string;
  working_dir: string;
  message_count: number;
  next_before_offset: number;
  has_more: boolean;
  messages: PiWebHistoryMessage[];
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

export interface WorkspaceEntry {
  path: string;
  name: string;
  type: "file" | "directory" | string;
  size: number;
  symlink: boolean;
}

export interface WorkspaceFileList {
  ok: boolean;
  session_id: string;
  workspace_id: number;
  path: string;
  depth: number;
  limit: number;
  entry_limit?: number;
  truncated: boolean;
  entries: WorkspaceEntry[];
}

export interface WorkspaceFileContent {
  ok: boolean;
  session_id: string;
  workspace_id: number;
  path: string;
  size: number;
  encoding: string;
  binary: boolean;
  too_large: boolean;
  truncated: boolean;
  max_bytes: number;
  content: string;
}

export interface WorkspaceGitStatusEntry {
  path: string;
  state: string;
  index_status?: string;
  worktree_status?: string;
  original_path?: string;
  untracked: boolean;
}

export interface WorkspaceGitStatus {
  ok: boolean;
  session_id: string;
  workspace_id: number;
  path: string;
  clean: boolean;
  truncated: boolean;
  entries: WorkspaceGitStatusEntry[];
}

export interface WorkspaceGitDiff {
  ok: boolean;
  session_id: string;
  workspace_id: number;
  path: string;
  diff: string;
  truncated: boolean;
  has_changes: boolean;
  max_bytes: number;
  untracked: string[];
}

export interface WorkspaceRemoveResponse {
  ok: boolean;
  session_id: string;
  workspace_id: number;
  workspace: Workspace;
  session: ManagedSession;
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
  resume_history_session_id?: string;
}


export interface PullRequest {
  number: number;
  url: string;
  state: string;
  title: string;
  head_branch: string;
  base_branch: string;
}

export interface Task {
  id: number;
  title: string;
  goal: string;
  repo: string;
  base_ref: string;
  branch: string;
  required_capabilities: string[];
  path_scope: string[];
  execution_mode: string;
  state: string;
  owner_machine: string;
  owner_session: string;
  created_at_ms: number;
  updated_at_ms: number;
  pull_request: PullRequest | null;
  capabilities?: Partial<TaskCapabilities>;
  session_state?: string;
  workspace_state?: string;
}

export interface AlertRecord {
  id: number;
  type: string;
  state: string;
  machine_id: string;
  session_id: string;
  task_id: number;
  branch: string;
  message: string;
  details: Record<string, unknown>;
  trigger_count: number;
  first_triggered_at_ms: number;
  last_triggered_at_ms: number;
  resolved_at_ms: number | null;
}

export interface TaskDetail extends Task {
  ok: boolean;
  task: Task;
  session: SessionDetail | null;
  workspace: Workspace | null;
  session_id?: string;
  gates: Gate[];
  alerts: AlertRecord[];
}

export interface CreateTaskRequest {
  title: string;
  goal: string;
  repo: string;
  base_ref: string;
  execution_mode: "launch" | "attach" | "managed";
  required_capabilities?: string[];
  path_scope?: string[];
  machine_id?: string;
  runtime?: string;
}

export interface CreateTaskResponse {
  ok: boolean;
  task: Task;
  session?: SessionDetail;
  workspace?: Workspace;
  session_id?: string;
  attach_code?: string;
}

export interface CreateManagedSessionResponse {
  ok: boolean;
  session: ManagedSession;
}

export interface EventRecord {
  id: number;
  machine_id: string;
  session_id: string;
  seq: number;
  event_type: string;
  payload: Record<string, unknown>;
  received_at_ms: number;
}

export interface Lease {
  id: number;
  repo: string;
  path_glob: string;
  holder_machine: string;
  holder_session: string;
  task_id: number;
  granted_at_ms: number;
  expires_at_ms: number;
  state: string;
}

export interface AgentMessage {
  id: number;
  from_machine_id: string;
  from_session_id: string;
  to_machine_id: string;
  to_session_id: string;
  body: string;
  state: string;
  created_at_ms: number;
  delivered_at_ms: number | null;
  consumed_at_ms: number | null;
}

export interface Checkpoint {
  id: number;
  task_id: number;
  source_machine: string;
  payload: Record<string, unknown>;
  dropped_fields_note: string;
  created_at_ms: number;
}

export interface ExportCheckpointResponse {
  ok: boolean;
  checkpoint: Checkpoint;
}

export interface ImportCheckpointResponse {
  ok: boolean;
  checkpoint_id: number;
  task_id: number;
  source_machine: string;
  machine_id: string;
  session_id: string;
  dropped_fields_note: string;
}

export interface RevokeMachineResponse {
  ok: boolean;
  machine_id: string;
  revoked: boolean;
}

export interface RevokeLeaseResponse {
  ok: boolean;
  lease: Lease;
  revoked: boolean;
}

export interface SendAgentMessageResponse {
  ok: boolean;
  message: AgentMessage;
}

export interface RotateAttachCodeResponse {
  ok: boolean;
  task_id: number;
  attach_code: string;
  expires_at_ms?: number;
}

export interface BulletActionResponse {
  ok: boolean;
  task?: Task;
}

export interface HubNotification {
  type: string;
  task_id?: number;
  alert_id?: number;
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
  id?: number;
  event_id?: number;
  seq?: number;
  event_type?: string;
  payload?: Record<string, unknown>;
  received_at_ms?: number;
  lease_id?: number;
  checkpoint_id?: number;
  message_id?: number;
}
