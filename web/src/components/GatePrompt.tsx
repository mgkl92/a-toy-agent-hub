import { useState } from "react";
import { decideGate, describeError, isUnauthorized } from "../api";
import { prettyJson } from "../format";
import type { Gate } from "../types";
import { AlertIcon } from "./Icons";
import { Spinner } from "./Spinner";

export function GatePrompt({
  gate,
  onDecided,
  onUnauthorized,
}: {
  gate: Gate;
  onDecided: () => void;
  onUnauthorized: () => void;
}) {
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const decide = async (approve: boolean) => {
    setBusy(true);
    setError(null);
    try {
      await decideGate(gate.id, approve);
      onDecided();
    } catch (decisionError) {
      if (isUnauthorized(decisionError)) {
        onUnauthorized();
        return;
      }
      setError(describeError(decisionError));
    } finally {
      setBusy(false);
    }
  };

  return (
    <div className="rounded-xl border border-amber-400/40 bg-amber-500/10 p-3">
      <div className="flex items-start gap-2.5">
        <AlertIcon className="mt-0.5 h-4 w-4 shrink-0 text-amber-300" />
        <div className="min-w-0 flex-1">
          <div className="flex flex-wrap items-center gap-2">
            <span className="text-xs font-semibold text-amber-100">Permission required</span>
            <span className="text-[11px] text-amber-300/70">Gate #{gate.id}</span>
          </div>
          <p className="mt-1 text-sm text-amber-100">{gate.risk_reason || "The agent is requesting permission for an operation."}</p>
          <details className="mt-2">
            <summary className="cursor-pointer select-none text-[11px] font-medium text-amber-300/80 hover:text-amber-200">
              View requested operation
            </summary>
            <pre className="console-scrollbar mt-2 max-h-48 overflow-auto rounded-lg border border-amber-400/20 bg-slate-950/60 p-2.5 text-[11px] leading-relaxed text-amber-100/90">
              {prettyJson(gate.operation)}
            </pre>
          </details>
          {error !== null ? (
            <div className="mt-2 text-xs text-rose-200">{error}</div>
          ) : null}
          <div className="mt-3 flex items-center gap-2">
            <button
              type="button"
              disabled={busy}
              onClick={() => void decide(true)}
              className="inline-flex items-center gap-1.5 rounded-lg bg-emerald-500 px-3 py-1.5 text-xs font-medium text-slate-950 transition hover:bg-emerald-400 disabled:cursor-not-allowed disabled:opacity-50"
            >
              {busy ? <Spinner className="h-3.5 w-3.5" /> : null}
              Approve
            </button>
            <button
              type="button"
              disabled={busy}
              onClick={() => void decide(false)}
              className="inline-flex items-center gap-1.5 rounded-lg border border-slate-600 bg-slate-900 px-3 py-1.5 text-xs font-medium text-slate-200 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
            >
              Deny
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}
