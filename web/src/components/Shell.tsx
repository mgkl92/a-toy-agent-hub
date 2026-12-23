import type { ReactNode } from "react";
import { AppLink, useRouter, type ConsoleRoute } from "../router";
import type { SocketStatus } from "../useHubSocket";
import { ConnectionPill } from "./ConnectionPill";
import {
  ApprovalsIcon,
  ExternalIcon,
  MachinesIcon,
  SessionsIcon,
  TasksIcon,
} from "./Icons";

interface NavItem {
  to: string;
  label: string;
  icon: (props: { className?: string }) => ReactNode;
  active: (route: ConsoleRoute) => boolean;
}

const NAV_ITEMS: NavItem[] = [
  {
    to: "/console",
    label: "Sessions",
    icon: SessionsIcon,
    active: (route) => route.page === "sessions",
  },
  {
    to: "/console/tasks",
    label: "Tasks",
    icon: TasksIcon,
    active: (route) => route.page === "tasks",
  },
  {
    to: "/console/machines",
    label: "Machines",
    icon: MachinesIcon,
    active: (route) => route.page === "machines",
  },
  {
    to: "/console/approvals",
    label: "Approvals",
    icon: ApprovalsIcon,
    active: (route) => route.page === "approvals",
  },
];

export function Shell({
  route,
  socketStatus,
  children,
}: {
  route: ConsoleRoute;
  socketStatus: SocketStatus;
  children: ReactNode;
}) {
  const { pathname } = useRouter();

  return (
    <div className="flex h-screen flex-col overflow-hidden bg-slate-950 text-slate-100 md:flex-row">
      <aside className="flex shrink-0 flex-col border-b border-slate-800/80 bg-slate-950 md:w-60 md:border-b-0 md:border-r">
        <div className="flex h-14 items-center gap-2.5 px-4">
          <div className="flex h-8 w-8 shrink-0 items-center justify-center rounded-lg border border-indigo-400/30 bg-indigo-500/15 text-xs font-semibold text-indigo-200">
            AH
          </div>
          <div className="min-w-0">
            <div className="truncate text-sm font-semibold text-slate-100">Agent Hub</div>
            <div className="truncate text-[11px] text-slate-500">Control console</div>
          </div>
          <ConnectionPill status={socketStatus} className="ml-auto md:hidden" />
        </div>

        <nav className="console-scrollbar flex gap-1 overflow-x-auto border-t border-slate-800/70 px-2 py-2 md:flex-1 md:flex-col md:overflow-visible md:border-t-0 md:px-3 md:py-3">
          {NAV_ITEMS.map((item) => {
            const Icon = item.icon;
            const isActive = item.active(route);
            return (
              <AppLink
                key={item.to}
                to={item.to}
                className={`flex shrink-0 items-center gap-2.5 rounded-lg px-3 py-2 text-sm transition ${
                  isActive
                    ? "bg-slate-800/80 font-medium text-slate-100"
                    : "text-slate-400 hover:bg-slate-900 hover:text-slate-200"
                }`}
              >
                <Icon
                  className={`h-4 w-4 shrink-0 ${isActive ? "text-indigo-300" : "text-slate-500"}`}
                />
                <span>{item.label}</span>
              </AppLink>
            );
          })}

          <div className="mx-2 hidden my-3 h-px bg-slate-800/80 md:block" />
          <a
            href="/"
            className="flex shrink-0 items-center gap-2.5 rounded-lg px-3 py-2 text-sm text-slate-500 transition hover:bg-slate-900 hover:text-slate-300"
            title="Open the legacy v1 console"
          >
            <ExternalIcon className="h-4 w-4 shrink-0" />
            <span>Legacy console</span>
          </a>
        </nav>

        <div className="hidden border-t border-slate-800/70 p-3 md:block">
          <div className="flex items-center justify-between">
            <span className="text-[11px] uppercase tracking-wider text-slate-500">Realtime link</span>
            <ConnectionPill status={socketStatus} />
          </div>
          <p className="mt-2 truncate text-[11px] text-slate-600" title={pathname}>
            M1 · Managed sessions
          </p>
        </div>
      </aside>

      <main className="flex min-h-0 min-w-0 flex-1 flex-col overflow-hidden">{children}</main>
    </div>
  );
}
