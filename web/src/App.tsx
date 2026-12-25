import { useCallback, useEffect, useRef, useState } from "react";
import { describeError, isUnauthorized, listMachines } from "./api";
import { LoginScreen } from "./components/LoginScreen";
import { Shell } from "./components/Shell";
import { Spinner } from "./components/Spinner";
import { ActivityPage } from "./pages/ActivityPage";
import { AlertsPage } from "./pages/AlertsPage";
import { CheckpointsPage } from "./pages/CheckpointsPage";
import { HistoryPage } from "./pages/HistoryPage";
import { LeasesPage } from "./pages/LeasesPage";
import { MachinesPage } from "./pages/MachinesPage";
import { MessagesPage } from "./pages/MessagesPage";
import { ApprovalsPage } from "./pages/ApprovalsPage";
import { NotFoundPage } from "./pages/PlaceholderPages";
import { SessionsPage } from "./pages/SessionsPage";
import { TasksPage } from "./pages/TasksPage";
import { parseConsoleRoute, RouterProvider, useRouter } from "./router";
import type { HubNotification, Machine } from "./types";
import { useHubSocket } from "./useHubSocket";

function ConsoleApp() {
  const { pathname, navigate } = useRouter();
  const route = parseConsoleRoute(pathname);

  useEffect(() => {
    if (pathname === "/") {
      navigate("/console", { replace: true });
    }
  }, [navigate, pathname]);

  const [auth, setAuth] = useState<"checking" | "loggedOut" | "loggedIn">("checking");
  const [bootNotice, setBootNotice] = useState<string | null>(null);
  const [machines, setMachines] = useState<Machine[]>([]);
  const [machinesLoading, setMachinesLoading] = useState(false);
  const [machinesError, setMachinesError] = useState<string | null>(null);
  const notificationListenerRef = useRef<((notification: HubNotification) => void) | null>(
    null,
  );
  const [reconnectTick, setReconnectTick] = useState(0);

  const refreshMachines = useCallback(async (silent = false) => {
    if (!silent) {
      setMachinesLoading(true);
    }
    try {
      const list = await listMachines();
      setMachines(list);
      setMachinesError(null);
    } catch (error) {
      if (isUnauthorized(error)) {
        setAuth("loggedOut");
        return;
      }
      setMachinesError(describeError(error));
    } finally {
      if (!silent) {
        setMachinesLoading(false);
      }
    }
  }, []);

  const checkAuth = useCallback(async () => {
    try {
      const list = await listMachines();
      setMachines(list);
      setMachinesError(null);
      setBootNotice(null);
      setAuth("loggedIn");
    } catch (error) {
      if (isUnauthorized(error)) {
        setAuth("loggedOut");
      } else {
        setBootNotice(describeError(error));
        setAuth("loggedOut");
      }
    }
  }, []);

  useEffect(() => {
    void checkAuth();
  }, [checkAuth]);

  const handleUnauthorized = useCallback(() => {
    setAuth("loggedOut");
  }, []);

  const subscribeNotifications = useCallback(
    (listener: (notification: HubNotification) => void) => {
      notificationListenerRef.current = listener;
      return () => {
        if (notificationListenerRef.current === listener) {
          notificationListenerRef.current = null;
        }
      };
    },
    [],
  );

  const handleNotification = useCallback(
    (next: HubNotification) => {
      notificationListenerRef.current?.(next);
      if (next.type === "machine") {
        void refreshMachines(true);
      }
    },
    [refreshMachines],
  );

  const handleSocketConnected = useCallback(() => {
    void refreshMachines(true);
    setReconnectTick((value) => value + 1);
  }, [refreshMachines]);

  const socketStatus = useHubSocket(
    auth === "loggedIn",
    handleNotification,
    handleSocketConnected,
  );

  const handleLogin = useCallback(async () => {
    setMachinesLoading(true);
    try {
      const list = await listMachines();
      setMachines(list);
      setMachinesError(null);
      setBootNotice(null);
      setAuth("loggedIn");
    } catch (error) {
      if (isUnauthorized(error)) {
        setBootNotice("Authentication failed. Check the operator token.");
        setAuth("loggedOut");
      } else {
        setBootNotice(describeError(error));
        setAuth("loggedOut");
      }
    } finally {
      setMachinesLoading(false);
    }
  }, []);

  if (auth === "checking") {
    return (
      <div className="flex min-h-screen items-center justify-center gap-2 bg-slate-950 text-xs text-slate-500">
        <Spinner className="h-4 w-4" />
        Connecting to Agent Hub…
      </div>
    );
  }

  if (auth === "loggedOut") {
    return <LoginScreen onLogin={handleLogin} notice={bootNotice} />;
  }

  return (
    <Shell route={route} socketStatus={socketStatus}>
      {route.page === "sessions" ? (
        <SessionsPage
          sessionId={route.sessionId}
          machines={machines}
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "history" ? (
        <HistoryPage
          sessionId={route.sessionId}
          machines={machines}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "machines" ? (
        <MachinesPage
          machines={machines}
          loading={machinesLoading}
          error={machinesError}
          onRefresh={() => void refreshMachines()}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "tasks" ? (
        <TasksPage
          taskId={route.taskId}
          machines={machines}
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "approvals" ? (
        <ApprovalsPage
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "activity" ? (
        <ActivityPage
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "alerts" ? (
        <AlertsPage
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "leases" ? (
        <LeasesPage
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "messages" ? (
        <MessagesPage
          machines={machines}
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : route.page === "checkpoints" ? (
        <CheckpointsPage
          machines={machines}
          subscribeNotifications={subscribeNotifications}
          reconnectTick={reconnectTick}
          onUnauthorized={handleUnauthorized}
        />
      ) : (
        <NotFoundPage />
      )}
    </Shell>
  );
}

export default function App() {
  return (
    <RouterProvider>
      <ConsoleApp />
    </RouterProvider>
  );
}
