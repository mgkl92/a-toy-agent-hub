import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useState,
  type MouseEvent,
  type ReactNode,
} from "react";

interface RouterValue {
  pathname: string;
  search: string;
  navigate: (to: string, options?: { replace?: boolean }) => void;
}

const RouterContext = createContext<RouterValue | null>(null);

export function RouterProvider({ children }: { children: ReactNode }) {
  const [location, setLocation] = useState(() => ({
    pathname: window.location.pathname,
    search: window.location.search,
  }));

  useEffect(() => {
    const handlePopState = () =>
      setLocation({ pathname: window.location.pathname, search: window.location.search });
    window.addEventListener("popstate", handlePopState);
    return () => window.removeEventListener("popstate", handlePopState);
  }, []);

  const navigate = useCallback((to: string, options?: { replace?: boolean }) => {
    if (options?.replace) {
      window.history.replaceState({}, "", to);
    } else {
      window.history.pushState({}, "", to);
    }
    setLocation({ pathname: window.location.pathname, search: window.location.search });
  }, []);

  const value = useMemo(
    () => ({ pathname: location.pathname, search: location.search, navigate }),
    [location.pathname, location.search, navigate],
  );
  return <RouterContext.Provider value={value}>{children}</RouterContext.Provider>;
}

export function useRouter(): RouterValue {
  const value = useContext(RouterContext);
  if (value === null) {
    throw new Error("useRouter must be used inside RouterProvider");
  }
  return value;
}

interface AppLinkProps {
  to: string;
  className?: string;
  title?: string;
  children: ReactNode;
  onClick?: (event: MouseEvent<HTMLAnchorElement>) => void;
}

export function AppLink({ to, className, title, children, onClick }: AppLinkProps) {
  const { navigate } = useRouter();

  const handleClick = (event: MouseEvent<HTMLAnchorElement>) => {
    onClick?.(event);
    if (event.defaultPrevented) {
      return;
    }
    if (event.button !== 0 || event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) {
      return;
    }
    if (!to.startsWith("/console")) {
      return;
    }
    event.preventDefault();
    navigate(to);
  };

  return (
    <a href={to} className={className} title={title} onClick={handleClick}>
      {children}
    </a>
  );
}

export type ConsoleRoute =
  | { page: "sessions"; sessionId: string | null }
  | { page: "history"; sessionId: string | null }
  | { page: "machines" }
  | { page: "tasks"; taskId: string | null }
  | { page: "approvals" }
  | { page: "activity" }
  | { page: "alerts" }
  | { page: "leases" }
  | { page: "messages" }
  | { page: "checkpoints" }
  | { page: "not_found" };

export function sessionPath(sessionId: string): string {
  return `/console/sessions/${encodeURIComponent(sessionId)}`;
}

export function historyPath(sessionId: string | null, machineId?: string): string {
  const base =
    sessionId === null
      ? "/console/history"
      : `/console/history/${encodeURIComponent(sessionId)}`;
  if (!machineId) {
    return base;
  }
  return `${base}?${new URLSearchParams({ machine_id: machineId }).toString()}`;
}

export function parseConsoleRoute(pathname: string): ConsoleRoute {
  const clean =
    pathname.length > 1 && pathname.endsWith("/") ? pathname.slice(0, -1) : pathname;

  if (clean === "/" || clean === "/console" || clean === "/console/sessions") {
    return { page: "sessions", sessionId: null };
  }
  if (clean.startsWith("/console/sessions/")) {
    const raw = clean.slice("/console/sessions/".length);
    if (raw.length > 0 && !raw.includes("/")) {
      let sessionId = raw;
      try {
        sessionId = decodeURIComponent(raw);
      } catch {
        // Keep the raw segment when percent-decoding fails.
      }
      return { page: "sessions", sessionId };
    }
  }
  if (clean === "/console/machines") {
    return { page: "machines" };
  }
  if (clean === "/console/history") {
    return { page: "history", sessionId: null };
  }
  if (clean.startsWith("/console/history/")) {
    const raw = clean.slice("/console/history/".length);
    if (raw.length > 0 && !raw.includes("/")) {
      let sessionId = raw;
      try {
        sessionId = decodeURIComponent(raw);
      } catch {
        // Keep the raw segment when percent-decoding fails.
      }
      return { page: "history", sessionId };
    }
  }
  if (clean === "/console/tasks") {
    return { page: "tasks", taskId: null };
  }
  if (clean.startsWith("/console/tasks/")) {
    const raw = clean.slice("/console/tasks/".length);
    if (raw.length > 0 && !raw.includes("/")) {
      let taskId = raw;
      try {
        taskId = decodeURIComponent(raw);
      } catch {
        // Keep the raw segment when percent-decoding fails.
      }
      return { page: "tasks", taskId };
    }
  }
  if (clean === "/console/approvals" || clean === "/console/gates") {
    return { page: "approvals" };
  }
  if (clean === "/console/activity" || clean === "/console/audit") {
    return { page: "activity" };
  }
  if (clean === "/console/alerts") {
    return { page: "alerts" };
  }
  if (clean === "/console/leases") {
    return { page: "leases" };
  }
  if (clean === "/console/messages") {
    return { page: "messages" };
  }
  if (clean === "/console/checkpoints") {
    return { page: "checkpoints" };
  }
  return { page: "not_found" };
}
