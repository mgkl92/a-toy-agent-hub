import { stateMeta } from "../format";

export function StateBadge({ state }: { state: string }) {
  const meta = stateMeta(state);
  return (
    <span
      className={`inline-flex shrink-0 items-center gap-1.5 rounded-full border px-2 py-0.5 text-[11px] font-medium ${meta.badge}`}
    >
      <span
        className={`h-1.5 w-1.5 rounded-full ${meta.dot} ${state === "running" ? "animate-pulse" : ""}`}
      />
      {meta.label}
    </span>
  );
}
