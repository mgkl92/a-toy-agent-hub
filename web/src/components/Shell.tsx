import type { ReactNode } from "react";
import { AppLink, useRouter, type ConsoleRoute } from "../router";
import type { SocketStatus } from "../useHubSocket";
import { ConnectionPill } from "./ConnectionPill";
import {
  ActivityIcon,
  AlertsIcon,
  ApprovalsIcon,
  CheckpointsIcon,
  HistoryIcon,
  LeasesIcon,
  MachinesIcon,
  MessagesIcon,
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
    to: "/console/history",
    label: "Pi Web history",
    icon: HistoryIcon,
    active: (route) => route.page === "history",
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

const LEDGER_NAV_ITEMS: NavItem[] = [
  {
    to: "/console/activity",
    label: "Activity",
    icon: ActivityIcon,
    active: (route) => route.page === "activity",
  },
  {
    to: "/console/alerts",
    label: "Alerts",
    icon: AlertsIcon,
    active: (route) => route.page === "alerts",
  },
  {
    to: "/console/leases",
    label: "Leases",
    icon: LeasesIcon,
    active: (route) => route.page === "leases",
  },
  {
    to: "/console/messages",
    label: "Messages",
    icon: MessagesIcon,
    active: (route) => route.page === "messages",
  },
  {
    to: "/console/checkpoints",
    label: "Checkpoints",
    icon: CheckpointsIcon,
    active: (route) => route.page === "checkpoints",
  },
];

function renderNavItem(item: NavItem, route: ConsoleRoute): ReactNode {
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
}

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
    <div className="console-shell flex h-screen flex-col overflow-hidden bg-slate-950 text-slate-100 md:flex-row">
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

        <nav className="console-scrollbar flex shrink-0 gap-1 overflow-x-auto border-t border-slate-800/70 px-2 py-2 md:flex-1 md:flex-col md:overflow-y-auto md:overflow-x-hidden md:border-t-0 md:px-3 md:py-3">
          {NAV_ITEMS.map((item) => renderNavItem(item, route))}

          <div className="mx-2 hidden my-2 h-px shrink-0 bg-slate-800/80 md:block" />
          <div className="hidden px-3 pb-1 pt-1 text-[10px] font-medium uppercase tracking-wider text-slate-600 md:block">
            Operations
          </div>
          {LEDGER_NAV_ITEMS.map((item) => renderNavItem(item, route))}
        </nav>

        <div className="hidden border-t border-slate-800/70 p-3 md:block">
          <div className="flex items-center justify-between">
            <span className="text-[11px] uppercase tracking-wider text-slate-500">Realtime link</span>
            <ConnectionPill status={socketStatus} />
          </div>
          <p className="mt-2 truncate text-[11px] text-slate-600" title={pathname}>
            v2 console · M4
          </p>
        </div>
      </aside>

      <main className="flex min-h-0 min-w-0 flex-1 flex-col overflow-hidden">{children}</main>
    </div>
  );
}
