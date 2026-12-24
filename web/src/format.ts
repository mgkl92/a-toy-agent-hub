import type { ManagedSession, Workspace } from "./types";

interface StateMeta {
  label: string;
  badge: string;
  dot: string;
}

const STATE_META: Record<string, StateMeta> = {
  provisioning: {
    label: "Provisioning",
    badge: "border-sky-500/30 bg-sky-500/10 text-sky-300",
    dot: "bg-sky-400",
  },
  idle: {
    label: "Idle",
    badge: "border-emerald-500/30 bg-emerald-500/10 text-emerald-300",
    dot: "bg-emerald-400",
  },
  running: {
    label: "Running",
    badge: "border-indigo-400/40 bg-indigo-500/15 text-indigo-200",
    dot: "bg-indigo-400",
  },
  waiting_gate: {
    label: "Waiting approval",
    badge: "border-amber-400/40 bg-amber-500/15 text-amber-200",
    dot: "bg-amber-400",
  },
  lost: {
    label: "Lost",
    badge: "border-rose-500/30 bg-rose-500/10 text-rose-300",
    dot: "bg-rose-400",
  },
  failed: {
    label: "Failed",
    badge: "border-rose-500/30 bg-rose-500/10 text-rose-300",
    dot: "bg-rose-400",
  },
  closed: {
    label: "Closed",
    badge: "border-slate-600 bg-slate-800 text-slate-300",
    dot: "bg-slate-500",
  },
  pending: {
    label: "Pending",
    badge: "border-slate-600 bg-slate-800 text-slate-300",
    dot: "bg-slate-400",
  },
  claimed: {
    label: "Claimed",
    badge: "border-sky-500/30 bg-sky-500/10 text-sky-300",
    dot: "bg-sky-400",
  },
  done: {
    label: "Done",
    badge: "border-emerald-500/30 bg-emerald-500/10 text-emerald-300",
    dot: "bg-emerald-400",
  },
  cancelled: {
    label: "Cancelled",
    badge: "border-slate-600 bg-slate-800 text-slate-300",
    dot: "bg-slate-500",
  },
  approved: {
    label: "Approved",
    badge: "border-emerald-500/30 bg-emerald-500/10 text-emerald-300",
    dot: "bg-emerald-400",
  },
  denied: {
    label: "Denied",
    badge: "border-rose-500/30 bg-rose-500/10 text-rose-300",
    dot: "bg-rose-400",
  },
  expired: {
    label: "Expired",
    badge: "border-slate-600 bg-slate-800 text-slate-300",
    dot: "bg-slate-500",
  },
  active: {
    label: "Active",
    badge: "border-rose-500/30 bg-rose-500/10 text-rose-300",
    dot: "bg-rose-400",
  },
  resolved: {
    label: "Resolved",
    badge: "border-emerald-500/30 bg-emerald-500/10 text-emerald-300",
    dot: "bg-emerald-400",
  },
  queued: {
    label: "Queued",
    badge: "border-sky-500/30 bg-sky-500/10 text-sky-300",
    dot: "bg-sky-400",
  },
  delivered: {
    label: "Delivered",
    badge: "border-indigo-400/40 bg-indigo-500/15 text-indigo-200",
    dot: "bg-indigo-400",
  },
  consumed: {
    label: "Consumed",
    badge: "border-emerald-500/30 bg-emerald-500/10 text-emerald-300",
    dot: "bg-emerald-400",
  },
  released: {
    label: "Released",
    badge: "border-slate-600 bg-slate-800 text-slate-300",
    dot: "bg-slate-500",
  },
  revoked: {
    label: "Revoked",
    badge: "border-rose-500/30 bg-rose-500/10 text-rose-300",
    dot: "bg-rose-400",
  },
};

export function stateMeta(state: string): StateMeta {
  return (
    STATE_META[state] ?? {
      label: state,
      badge: "border-slate-700 bg-slate-800 text-slate-300",
      dot: "bg-slate-400",
    }
  );
}

export function formatTimestamp(ms: number | null | undefined): string {
  if (!ms) {
    return "—";
  }
  return new Intl.DateTimeFormat(undefined, {
    month: "short",
    day: "numeric",
    hour: "2-digit",
    minute: "2-digit",
    second: "2-digit",
  }).format(new Date(ms));
}

export function formatRelativeTime(ms: number | null | undefined): string {
  if (!ms) {
    return "—";
  }
  const diff = Date.now() - ms;
  if (diff < 0) {
    return formatTimestamp(ms);
  }
  const seconds = Math.floor(diff / 1000);
  if (seconds < 10) {
    return "just now";
  }
  if (seconds < 60) {
    return `${seconds}s ago`;
  }
  const minutes = Math.floor(seconds / 60);
  if (minutes < 60) {
    return `${minutes}m ago`;
  }
  const hours = Math.floor(minutes / 60);
  if (hours < 24) {
    return `${hours}h ago`;
  }
  const days = Math.floor(hours / 24);
  if (days < 7) {
    return `${days}d ago`;
  }
  return formatTimestamp(ms);
}

export function formatDuration(startMs: number, endMs: number | null | undefined): string {
  if (!startMs) {
    return "—";
  }
  const end = endMs ?? Date.now();
  const seconds = Math.max(0, Math.floor((end - startMs) / 1000));
  if (seconds < 60) {
    return `${seconds}s`;
  }
  const minutes = Math.floor(seconds / 60);
  const rest = seconds % 60;
  if (minutes < 60) {
    return `${minutes}m ${rest}s`;
  }
  const hours = Math.floor(minutes / 60);
  return `${hours}h ${minutes % 60}m`;
}

export function shortId(value: string, maxLength = 22): string {
  if (value.length <= maxLength) {
    return value;
  }
  const head = Math.ceil((maxLength - 1) / 2);
  const tail = Math.floor((maxLength - 1) / 2);
  return `${value.slice(0, head)}…${value.slice(-tail)}`;
}

export function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

export function payloadText(payload: Record<string, unknown>): string {
  return typeof payload.text === "string" ? payload.text : "";
}

export function prettyJson(value: unknown): string {
  try {
    return JSON.stringify(value, null, 2) ?? "";
  } catch {
    return String(value);
  }
}

export function workspaceLabel(workspace: Workspace): string {
  if (workspace.kind === "scratch") {
    return `scratch w${workspace.id}`;
  }
  if (workspace.repo) {
    return workspace.branch ? `${workspace.repo} · ${workspace.branch}` : workspace.repo;
  }
  return `workspace w${workspace.id}`;
}

export function sessionWorkspaceSummary(session: ManagedSession): string {
  if (session.workspace) {
    return workspaceLabel(session.workspace);
  }
  return `workspace w${session.workspace_id}`;
}
