import type { ReactNode } from "react";
import { AppLink } from "../router";
import { ExternalIcon } from "../components/Icons";

function PageFrame({ children }: { children: ReactNode }) {
  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4 sm:p-6">
      <div className="mx-auto max-w-2xl">{children}</div>
    </div>
  );
}

export function TasksPage() {
  return (
    <PageFrame>
      <div className="rounded-2xl border border-slate-800 bg-slate-900/50 p-6">
        <span className="inline-flex rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-[11px] font-medium text-indigo-200">
          M3
        </span>
        <h1 className="mt-3 text-lg font-semibold text-slate-100">Task board</h1>
        <p className="mt-2 text-sm leading-relaxed text-slate-400">
          The managed task board with preflight checks, launch, tracking, and review will replace
          the task queue view in M3. Until then, the legacy console remains available for existing
          tasks, leases, and checkpoints.
        </p>
        <div className="mt-5 flex flex-wrap gap-2">
          <a
            href="/"
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-800"
          >
            <ExternalIcon className="h-3.5 w-3.5" />
            Open legacy console
          </a>
          <AppLink
            to="/console"
            className="rounded-lg bg-slate-800 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-700"
          >
            Back to Sessions
          </AppLink>
        </div>
      </div>
    </PageFrame>
  );
}

export function ApprovalsPage() {
  return (
    <PageFrame>
      <div className="rounded-2xl border border-slate-800 bg-slate-900/50 p-6">
        <span className="inline-flex rounded-full border border-indigo-400/30 bg-indigo-500/10 px-2 py-0.5 text-[11px] font-medium text-indigo-200">
          M4
        </span>
        <h1 className="mt-3 text-lg font-semibold text-slate-100">Approvals inbox</h1>
        <p className="mt-2 text-sm leading-relaxed text-slate-400">
          A unified approval inbox will arrive together with the broader UI migration. Pending
          session permission requests are shown inline in the Sessions conversation with approve
          and deny actions. The legacy console still lists all pending gates.
        </p>
        <div className="mt-5 flex flex-wrap gap-2">
          <a
            href="/"
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-800"
          >
            <ExternalIcon className="h-3.5 w-3.5" />
            Open legacy console
          </a>
          <AppLink
            to="/console"
            className="rounded-lg bg-slate-800 px-3 py-2 text-xs text-slate-200 transition hover:bg-slate-700"
          >
            Back to Sessions
          </AppLink>
        </div>
      </div>
    </PageFrame>
  );
}

export function NotFoundPage() {
  return (
    <PageFrame>
      <div className="rounded-2xl border border-slate-800 bg-slate-900/50 p-6 text-center">
        <div className="text-3xl font-semibold text-slate-700">404</div>
        <h1 className="mt-2 text-base font-semibold text-slate-200">Console route not found</h1>
        <p className="mt-1 text-sm text-slate-500">
          This console route does not exist yet. Continue with managed sessions or open the legacy
          console.
        </p>
        <div className="mt-5 flex flex-wrap justify-center gap-2">
          <AppLink
            to="/console"
            className="rounded-lg bg-indigo-500 px-3 py-2 text-xs font-medium text-white transition hover:bg-indigo-400"
          >
            Go to Sessions
          </AppLink>
          <a
            href="/"
            className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-300 transition hover:bg-slate-800"
          >
            <ExternalIcon className="h-3.5 w-3.5" />
            Legacy console
          </a>
        </div>
      </div>
    </PageFrame>
  );
}
