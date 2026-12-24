import type { ReactNode } from "react";
import { AppLink } from "../router";

function PageFrame({ children }: { children: ReactNode }) {
  return (
    <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4 sm:p-6">
      <div className="mx-auto max-w-2xl">{children}</div>
    </div>
  );
}

export function NotFoundPage() {
  return (
    <PageFrame>
      <div className="rounded-2xl border border-slate-800 bg-slate-900/50 p-6 text-center">
        <div className="text-3xl font-semibold text-slate-700">404</div>
        <h1 className="mt-2 text-base font-semibold text-slate-200">Console route not found</h1>
        <p className="mt-1 text-sm text-slate-500">
          This console route does not exist. Continue with sessions, tasks, or operations.
        </p>
        <div className="mt-5 flex flex-wrap justify-center gap-2">
          <AppLink
            to="/console"
            className="rounded-lg bg-indigo-500 px-3 py-2 text-xs font-medium text-white transition hover:bg-indigo-400"
          >
            Go to Sessions
          </AppLink>
          <AppLink
            to="/console/tasks"
            className="rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-300 transition hover:bg-slate-800"
          >
            Open Tasks
          </AppLink>
          <AppLink
            to="/console/activity"
            className="rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-300 transition hover:bg-slate-800"
          >
            Open Activity
          </AppLink>
        </div>
      </div>
    </PageFrame>
  );
}
