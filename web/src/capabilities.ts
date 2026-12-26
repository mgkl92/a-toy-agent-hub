import type {
  RuntimeDescriptor,
  SessionCapabilities,
  Task,
  TaskCapabilities,
  TaskDetail,
} from "./types";

export const ADAPTER_ACP_MANAGED = "acp-managed";
export const ADAPTER_CLI_LAUNCH = "cli-launch";
export const ADAPTER_EXTERNAL_ATTACH = "external-attach";
export const ADAPTER_HUB_INTERNAL = "hub-internal";

export function normalizeAdapter(adapter?: string | null): string {
  const value = typeof adapter === "string" ? adapter.trim() : "";
  return value.length > 0 ? value : ADAPTER_ACP_MANAGED;
}

export function adapterLabel(adapter?: string | null): string {
  const effective = normalizeAdapter(adapter);
  switch (effective) {
    case ADAPTER_ACP_MANAGED:
      return "ACP managed";
    case ADAPTER_CLI_LAUNCH:
      return "CLI launch";
    case ADAPTER_EXTERNAL_ATTACH:
      return "External attach";
    case ADAPTER_HUB_INTERNAL:
      return "Hub git audit";
    default:
      return effective;
  }
}

export function defaultSessionCapabilities(adapter?: string | null): SessionCapabilities {
  const effective = normalizeAdapter(adapter);
  const capabilities: SessionCapabilities = {
    view_events: true,
    can_prompt: false,
    can_cancel: false,
    can_close: false,
    streaming_items: false,
    permission_gates: false,
    workspace_files: false,
    workspace_git: false,
    workspace_remove: false,
    inbox_messages: false,
    resume_history: false,
  };
  if (effective === ADAPTER_ACP_MANAGED) {
    capabilities.can_prompt = true;
    capabilities.can_cancel = true;
    capabilities.can_close = true;
    capabilities.streaming_items = true;
    capabilities.permission_gates = true;
    capabilities.workspace_files = true;
    capabilities.workspace_git = true;
    capabilities.workspace_remove = true;
  } else if (effective === ADAPTER_EXTERNAL_ATTACH) {
    capabilities.inbox_messages = true;
  }
  return capabilities;
}

export function resolveSessionCapabilities(
  adapter?: string | null,
  capabilities?: Partial<SessionCapabilities> | null,
): SessionCapabilities {
  if (capabilities !== null && capabilities !== undefined && typeof capabilities === "object") {
    return {
      view_events: capabilities.view_events === true,
      can_prompt: capabilities.can_prompt === true,
      can_cancel: capabilities.can_cancel === true,
      can_close: capabilities.can_close === true,
      streaming_items: capabilities.streaming_items === true,
      permission_gates: capabilities.permission_gates === true,
      workspace_files: capabilities.workspace_files === true,
      workspace_git: capabilities.workspace_git === true,
      workspace_remove: capabilities.workspace_remove === true,
      inbox_messages: capabilities.inbox_messages === true,
      resume_history: capabilities.resume_history === true,
    };
  }
  return defaultSessionCapabilities(adapter);
}

export function resolveRuntimeCapabilities(runtime: RuntimeDescriptor): SessionCapabilities {
  return resolveSessionCapabilities(runtime.adapter, runtime.capabilities);
}

export function describeSessionCapabilities(
  adapter?: string | null,
  capabilities?: Partial<SessionCapabilities> | null,
): string[] {
  const resolved = resolveSessionCapabilities(adapter, capabilities);
  const labels: string[] = [];
  if (resolved.view_events) labels.push("Events");
  if (resolved.can_prompt) labels.push("Prompts");
  if (resolved.can_cancel) labels.push("Cancel");
  if (resolved.can_close) labels.push("Close");
  if (resolved.streaming_items) labels.push("Items");
  if (resolved.permission_gates) labels.push("Gates");
  if (resolved.workspace_files) labels.push("Files");
  if (resolved.workspace_git) labels.push("Git");
  if (resolved.workspace_remove) labels.push("Remove");
  if (resolved.inbox_messages) labels.push("Inbox");
  if (resolved.resume_history) labels.push("Resume Pi history");
  return labels;
}

function isTerminalTaskState(state: string): boolean {
  return state === "done" || state === "failed" || state === "cancelled";
}

export function defaultTaskCapabilities(task: Partial<Task>): TaskCapabilities {
  const mode = task.execution_mode ?? "launch";
  const state = task.state ?? "pending";
  const managed = mode === "managed";
  const attach = mode === "attach";
  const branch = typeof task.branch === "string" ? task.branch : "";
  const ownerMachine = typeof task.owner_machine === "string" ? task.owner_machine : "";
  const ownerSession = typeof task.owner_session === "string" ? task.owner_session : "";
  return {
    can_cancel: !isTerminalTaskState(state),
    can_prompt: managed,
    attach_code: attach && state === "pending",
    can_create_pr: branch.length > 0 && (task.pull_request === null || task.pull_request === undefined),
    can_refresh_pr: task.pull_request !== null && task.pull_request !== undefined,
    can_export_checkpoint: ownerMachine.length > 0 && ownerSession.length > 0,
    can_open_session: managed && ownerSession.length > 0,
    workspace_files: managed,
    workspace_git: managed,
    workspace_remove: managed,
    inbox_messages: attach,
  };
}

export function resolveTaskCapabilities(
  task?: Partial<Task> | null,
  capabilities?: Partial<TaskCapabilities> | null,
): TaskCapabilities {
  if (capabilities !== null && capabilities !== undefined && typeof capabilities === "object") {
    return {
      can_cancel: capabilities.can_cancel === true,
      can_prompt: capabilities.can_prompt === true,
      attach_code: capabilities.attach_code === true,
      can_create_pr: capabilities.can_create_pr === true,
      can_refresh_pr: capabilities.can_refresh_pr === true,
      can_export_checkpoint: capabilities.can_export_checkpoint === true,
      can_open_session: capabilities.can_open_session === true,
      workspace_files: capabilities.workspace_files === true,
      workspace_git: capabilities.workspace_git === true,
      workspace_remove: capabilities.workspace_remove === true,
      inbox_messages: capabilities.inbox_messages === true,
    };
  }
  return defaultTaskCapabilities(task ?? {});
}

export function resolveTaskDetailCapabilities(detail: TaskDetail): TaskCapabilities {
  const task = detail.task ?? detail;
  const explicit = detail.capabilities ?? task.capabilities;
  const capabilities = resolveTaskCapabilities(task, explicit);
  if (explicit === undefined && detail.session !== null) {
    const sessionAdapter = detail.session.adapter || adapterForTask(task);
    const sessionCapabilities = resolveSessionCapabilities(
      sessionAdapter,
      detail.session.capabilities,
    );
    capabilities.can_prompt = capabilities.can_prompt && sessionCapabilities.can_prompt;
    capabilities.workspace_files = capabilities.workspace_files && sessionCapabilities.workspace_files;
    capabilities.workspace_git = capabilities.workspace_git && sessionCapabilities.workspace_git;
    capabilities.workspace_remove = capabilities.workspace_remove && sessionCapabilities.workspace_remove;
    capabilities.inbox_messages = capabilities.inbox_messages && sessionCapabilities.inbox_messages;
  }
  return capabilities;
}

export function adapterForTask(task: Pick<Task, "execution_mode">): string {
  if (task.execution_mode === "managed") return ADAPTER_ACP_MANAGED;
  if (task.execution_mode === "attach") return ADAPTER_EXTERNAL_ATTACH;
  if (!task.execution_mode || task.execution_mode === "launch") return ADAPTER_CLI_LAUNCH;
  return task.execution_mode;
}

export function taskAdapterLabel(task: Pick<Task, "execution_mode">): string {
  return adapterLabel(adapterForTask(task));
}
