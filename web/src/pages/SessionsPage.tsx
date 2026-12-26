import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type KeyboardEvent,
} from "react";
import {
  ApiError,
  cancelManagedSession,
  closeManagedSession,
  describeError,
  getManagedSession,
  isUnauthorized,
  listGates,
  listManagedSessions,
  listObservedSessions,
  listSessionItems,
  sendSessionPrompt,
} from "../api";
import { ConversationItem } from "../components/ConversationItem";
import { CreateSessionModal } from "../components/CreateSessionModal";
import { GatePrompt } from "../components/GatePrompt";
import {
  AlertIcon,
  ArrowLeftIcon,
  CloseIcon,
  PlusIcon,
  RefreshIcon,
  SendIcon,
  SessionsIcon,
  StopIcon,
} from "../components/Icons";
import { Spinner } from "../components/Spinner";
import {
  adapterLabel,
  resolveSessionCapabilities,
} from "../capabilities";
import { StateBadge } from "../components/StateBadge";
import { WorkspaceDiffTab } from "../components/WorkspaceDiffTab";
import { WorkspaceFilesTab } from "../components/WorkspaceFilesTab";
import { WorkspaceTab } from "../components/WorkspaceTab";
import {
  formatRelativeTime,
  formatTimestamp,
  isRecord,
  payloadText,
  sessionWorkspaceSummary,
  shortId,
} from "../format";
import { AppLink, historyPath, sessionPath, useRouter } from "../router";
import type {
  Gate,
  HubNotification,
  Machine,
  ManagedSession,
  ObservedSession,
  SessionDetail,
  SessionItem,
} from "../types";

type NotificationListener = (notification: HubNotification) => void;

interface SessionsPageProps {
  sessionId: string | null;
  machines: Machine[];
  subscribeNotifications: (listener: NotificationListener) => () => void;
  reconnectTick: number;
  onUnauthorized: () => void;
}

type SessionTab = "conversation" | "workspace" | "files" | "diff";
type SessionScope = "managed" | "observed";

const MAX_PROMPT_BYTES = 64 * 1024;
const INITIAL_ITEM_PAGES = 10;

function sessionTabFromLocation(): SessionTab {
  const tab = new URLSearchParams(window.location.search).get("tab");
  if (tab === "workspace" || tab === "files" || tab === "diff" || tab === "conversation") {
    return tab;
  }
  return "conversation";
}

function itemTextEncoderBytes(value: string): number {
  return new TextEncoder().encode(value).length;
}

function UnsupportedCapabilityNotice({ message }: { message: string }) {
  return (
    <div className="mx-auto mt-6 max-w-sm rounded-xl border border-slate-800 bg-slate-900/40 p-5 text-center text-xs leading-relaxed text-slate-500">
      {message}
    </div>
  );
}

function normalizeIncomingItem(
  raw: Partial<SessionItem> & { item_id: string; item_seq: number },
  sessionId: string,
): SessionItem {
  return {
    session_id: typeof raw.session_id === "string" ? raw.session_id : sessionId,
    item_id: raw.item_id,
    item_seq: raw.item_seq,
    turn_id: typeof raw.turn_id === "string" ? raw.turn_id : "",
    kind: typeof raw.kind === "string" ? raw.kind : "unknown",
    payload: isRecord(raw.payload) ? raw.payload : {},
    completed: raw.completed === true,
    truncated: raw.truncated === true,
    outbox_seq: typeof raw.outbox_seq === "number" ? raw.outbox_seq : 0,
    created_at_ms: typeof raw.created_at_ms === "number" ? raw.created_at_ms : Date.now(),
    updated_at_ms: typeof raw.updated_at_ms === "number" ? raw.updated_at_ms : Date.now(),
  };
}

function mergeItem(existing: SessionItem | undefined, incoming: SessionItem): SessionItem {
  if (!existing) {
    return incoming;
  }
  return {
    ...existing,
    ...incoming,
    session_id: existing.session_id || incoming.session_id,
    created_at_ms:
      existing.created_at_ms > 0 ? existing.created_at_ms : incoming.created_at_ms,
    outbox_seq: incoming.outbox_seq > 0 ? incoming.outbox_seq : existing.outbox_seq,
  };
}

function sortItems(items: SessionItem[]): SessionItem[] {
  return [...items].sort((left, right) => {
    if (left.item_seq !== right.item_seq) {
      return left.item_seq - right.item_seq;
    }
    return left.item_id.localeCompare(right.item_id);
  });
}

function upsertItem(previous: SessionItem[], incoming: SessionItem): SessionItem[] {
  const index = previous.findIndex((item) => item.item_id === incoming.item_id);
  if (index === -1) {
    return sortItems([...previous, incoming]);
  }
  const next = [...previous];
  next[index] = mergeItem(previous[index], incoming);
  return next;
}

function mergeItemLists(base: SessionItem[], incoming: SessionItem[]): SessionItem[] {
  let result = base;
  for (const item of incoming) {
    result = upsertItem(result, item);
  }
  return result;
}

export function SessionsPage({
  sessionId,
  machines,
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: SessionsPageProps) {
  const { navigate } = useRouter();
  const selectedIdRef = useRef<string | null>(sessionId);
  selectedIdRef.current = sessionId;

  const [listScope, setListScope] = useState<SessionScope>("managed");
  const [sessions, setSessions] = useState<ManagedSession[]>([]);
  const [sessionsLoading, setSessionsLoading] = useState(true);
  const [sessionsError, setSessionsError] = useState<string | null>(null);
  const [observedSessions, setObservedSessions] = useState<ObservedSession[]>([]);
  const [observedLoading, setObservedLoading] = useState(false);
  const [observedError, setObservedError] = useState<string | null>(null);

  const [detail, setDetail] = useState<SessionDetail | null>(null);
  const [detailLoading, setDetailLoading] = useState(false);
  const [detailError, setDetailError] = useState<string | null>(null);
  const [items, setItems] = useState<SessionItem[]>([]);
  const [itemsLoading, setItemsLoading] = useState(false);
  const [itemsLoadingMore, setItemsLoadingMore] = useState(false);
  const [itemsError, setItemsError] = useState<string | null>(null);
  const [itemsHasMore, setItemsHasMore] = useState(false);
  const [nextCursor, setNextCursor] = useState(0);
  const [gates, setGates] = useState<Gate[]>([]);

  const [actionError, setActionError] = useState<string | null>(null);
  const [createOpen, setCreateOpen] = useState(false);
  const [activeTab, setActiveTab] = useState<SessionTab>(() => sessionTabFromLocation());
  const [composerText, setComposerText] = useState("");
  const [sendingPrompt, setSendingPrompt] = useState(false);
  const [cancelling, setCancelling] = useState(false);
  const [closing, setClosing] = useState(false);
  const [reloadNonce, setReloadNonce] = useState(0);

  const scrollRef = useRef<HTMLDivElement | null>(null);
  const stickToBottomRef = useRef(true);
  const listScopeRef = useRef<SessionScope>("managed");
  listScopeRef.current = listScope;
  const sessionsTimerRef = useRef<number | undefined>(undefined);
  const observedTimerRef = useRef<number | undefined>(undefined);
  const selectedTimerRef = useRef<number | undefined>(undefined);
  const gatesTimerRef = useRef<number | undefined>(undefined);

  const handleError = useCallback(
    (error: unknown, setter: (message: string | null) => void) => {
      if (isUnauthorized(error)) {
        onUnauthorized();
        return;
      }
      setter(describeError(error));
    },
    [onUnauthorized],
  );

  const loadSessions = useCallback(async () => {
    try {
      const list = await listManagedSessions();
      setSessions(list);
      setSessionsError(null);
    } catch (error) {
      handleError(error, setSessionsError);
    } finally {
      setSessionsLoading(false);
    }
  }, [handleError]);

  const loadObservedSessions = useCallback(async () => {
    setObservedLoading(true);
    try {
      const list = await listObservedSessions();
      setObservedSessions(list);
      setObservedError(null);
    } catch (error) {
      handleError(error, setObservedError);
    } finally {
      setObservedLoading(false);
    }
  }, [handleError]);

  const refreshSelected = useCallback(async () => {
    const id = selectedIdRef.current;
    if (id === null) {
      return;
    }
    try {
      const [nextDetail, nextGates] = await Promise.all([
        getManagedSession(id),
        listGates(),
      ]);
      if (selectedIdRef.current !== id) {
        return;
      }
      setDetail(nextDetail);
      setGates(nextGates);
      setDetailError(null);
    } catch (error) {
      if (isUnauthorized(error)) {
        onUnauthorized();
        return;
      }
      if (error instanceof ApiError && error.code === "session_not_found") {
        setDetailError(describeError(error));
      }
    }
  }, [onUnauthorized]);

  const loadGates = useCallback(async () => {
    try {
      const list = await listGates();
      setGates(list);
    } catch (error) {
      if (isUnauthorized(error)) {
        onUnauthorized();
      }
    }
  }, [onUnauthorized]);

  const scheduleSessionsRefresh = useCallback(() => {
    if (sessionsTimerRef.current !== undefined) {
      return;
    }
    sessionsTimerRef.current = window.setTimeout(() => {
      sessionsTimerRef.current = undefined;
      void loadSessions();
    }, 150);
  }, [loadSessions]);

  const scheduleObservedRefresh = useCallback(() => {
    if (observedTimerRef.current !== undefined) {
      return;
    }
    observedTimerRef.current = window.setTimeout(() => {
      observedTimerRef.current = undefined;
      void loadObservedSessions();
    }, 200);
  }, [loadObservedSessions]);

  const scheduleSelectedRefresh = useCallback(() => {
    if (selectedTimerRef.current !== undefined) {
      return;
    }
    selectedTimerRef.current = window.setTimeout(() => {
      selectedTimerRef.current = undefined;
      void refreshSelected();
    }, 100);
  }, [refreshSelected]);

  const scheduleGatesRefresh = useCallback(() => {
    if (gatesTimerRef.current !== undefined) {
      return;
    }
    gatesTimerRef.current = window.setTimeout(() => {
      gatesTimerRef.current = undefined;
      void loadGates();
    }, 100);
  }, [loadGates]);

  useEffect(() => {
    void loadSessions();
  }, [loadSessions]);

  useEffect(() => {
    if (listScope === "observed") {
      void loadObservedSessions();
    }
  }, [listScope, loadObservedSessions]);

  useEffect(() => {
    if (reconnectTick > 0) {
      if (listScopeRef.current === "observed") {
        void loadObservedSessions();
      } else {
        void loadSessions();
      }
    }
  }, [reconnectTick, loadSessions, loadObservedSessions]);

  useEffect(() => {
    return () => {
      if (sessionsTimerRef.current !== undefined) {
        window.clearTimeout(sessionsTimerRef.current);
      }
      if (observedTimerRef.current !== undefined) {
        window.clearTimeout(observedTimerRef.current);
      }
      if (selectedTimerRef.current !== undefined) {
        window.clearTimeout(selectedTimerRef.current);
      }
      if (gatesTimerRef.current !== undefined) {
        window.clearTimeout(gatesTimerRef.current);
      }
    };
  }, []);

  useEffect(() => {
    if (sessionId === null) {
      setDetail(null);
      setDetailError(null);
      setDetailLoading(false);
      setItems([]);
      setItemsError(null);
      setItemsLoading(false);
      setItemsHasMore(false);
      setNextCursor(0);
      setGates([]);
      setActionError(null);
      setComposerText("");
      setActiveTab("conversation");
      return;
    }

    const controller = new AbortController();
    let cancelled = false;
    setDetail(null);
    setDetailLoading(true);
    setDetailError(null);
    setItems([]);
    setItemsLoading(true);
    setItemsError(null);
    setItemsHasMore(false);
    setNextCursor(0);
    setItemsLoadingMore(false);
    setActionError(null);
    setComposerText("");
    setActiveTab(sessionTabFromLocation());
    stickToBottomRef.current = true;

    const loadDetailAndGates = async (): Promise<ManagedSession | null> => {
      try {
        const [nextDetail, nextGates] = await Promise.all([
          getManagedSession(sessionId, controller.signal),
          listGates(controller.signal),
        ]);
        if (cancelled) {
          return null;
        }
        setDetail(nextDetail);
        setGates(nextGates);
        return nextDetail;
      } catch (error) {
        if (cancelled || (error instanceof DOMException && error.name === "AbortError")) {
          return null;
        }
        if (isUnauthorized(error)) {
          onUnauthorized();
          return null;
        }
        setDetailError(describeError(error));
        return null;
      } finally {
        if (!cancelled) {
          setDetailLoading(false);
        }
      }
    };

    const loadInitialItems = async () => {
      try {
        let cursor = 0;
        let collected: SessionItem[] = [];
        let hasMore = false;
        for (let page = 0; page < INITIAL_ITEM_PAGES; page += 1) {
          const result = await listSessionItems(sessionId, cursor, controller.signal);
          if (cancelled) {
            return;
          }
          collected = mergeItemLists(collected, result.items);
          cursor = result.next_cursor;
          hasMore = result.has_more;
          if (!hasMore) {
            break;
          }
        }
        if (cancelled) {
          return;
        }
        setItems((previous) => mergeItemLists(collected, previous));
        setNextCursor(cursor);
        setItemsHasMore(hasMore);
      } catch (error) {
        if (cancelled || (error instanceof DOMException && error.name === "AbortError")) {
          return;
        }
        if (isUnauthorized(error)) {
          onUnauthorized();
          return;
        }
        setItemsError(describeError(error));
      } finally {
        if (!cancelled) {
          setItemsLoading(false);
        }
      }
    };

    void (async () => {
      const loadedDetail = await loadDetailAndGates();
      if (cancelled) {
        return;
      }
      const capabilities =
        loadedDetail !== null
          ? resolveSessionCapabilities(loadedDetail.adapter, loadedDetail.capabilities)
          : null;
      if (capabilities?.streaming_items === true) {
        await loadInitialItems();
      } else if (!cancelled) {
        setItemsLoading(false);
      }
    })();
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [sessionId, reloadNonce, onUnauthorized]);

  useEffect(() => {
    return subscribeNotifications((notification) => {
      switch (notification.type) {
        case "managed_session": {
          scheduleSessionsRefresh();
          if (notification.session_id === selectedIdRef.current) {
            scheduleSelectedRefresh();
          }
          break;
        }
        case "session_item": {
          const rawItem = notification.item;
          const itemSessionId = notification.session_id;
          if (
            typeof itemSessionId === "string" &&
            rawItem !== undefined &&
            typeof rawItem.item_id === "string" &&
            typeof rawItem.item_seq === "number"
          ) {
            const incoming = normalizeIncomingItem(
              { ...rawItem, item_id: rawItem.item_id, item_seq: rawItem.item_seq },
              itemSessionId,
            );
            setSessions((previous) =>
              previous.map((session) =>
                session.session_id === itemSessionId
                  ? {
                      ...session,
                      last_item_seq: Math.max(session.last_item_seq, incoming.item_seq),
                    }
                  : session,
              ),
            );
            if (itemSessionId === selectedIdRef.current) {
              setItems((previous) => upsertItem(previous, incoming));
              setDetail((previous) =>
                previous !== null && previous.session_id === itemSessionId
                  ? {
                      ...previous,
                      last_item_seq: Math.max(previous.last_item_seq, incoming.item_seq),
                    }
                  : previous,
              );
            }
          }
          break;
        }
        case "session_delta": {
          const { item_id: itemId, item_seq: itemSeq, delta } = notification;
          if (
            notification.session_id !== selectedIdRef.current ||
            typeof itemId !== "string" ||
            typeof itemSeq !== "number" ||
            typeof delta !== "string"
          ) {
            break;
          }
          setItems((previous) => {
            const index = previous.findIndex((item) => item.item_id === itemId);
            if (index >= 0) {
              const existing = previous[index];
              if (existing === undefined) {
                return previous;
              }
              const nextItem: SessionItem = {
                ...existing,
                completed: false,
                payload: {
                  ...existing.payload,
                  text: payloadText(existing.payload) + delta,
                },
                updated_at_ms: Date.now(),
              };
              const next = [...previous];
              next[index] = nextItem;
              return next;
            }
            const placeholder: SessionItem = {
              session_id: selectedIdRef.current ?? "",
              item_id: itemId,
              item_seq: itemSeq,
              turn_id: typeof notification.turn_id === "string" ? notification.turn_id : "",
              kind: typeof notification.kind === "string" ? notification.kind : "agent_message",
              payload: { text: delta },
              completed: false,
              truncated: false,
              outbox_seq: 0,
              created_at_ms: Date.now(),
              updated_at_ms: Date.now(),
            };
            return sortItems([...previous, placeholder]);
          });
          break;
        }
        case "gate": {
          scheduleGatesRefresh();
          break;
        }
        case "event": {
          if (listScopeRef.current === "observed") {
            scheduleObservedRefresh();
          }
          break;
        }
        default:
          break;
      }
    });
  }, [
    subscribeNotifications,
    scheduleGatesRefresh,
    scheduleObservedRefresh,
    scheduleSelectedRefresh,
    scheduleSessionsRefresh,
  ]);

  useEffect(() => {
    if (!stickToBottomRef.current) {
      return;
    }
    const element = scrollRef.current;
    if (element !== null) {
      element.scrollTop = element.scrollHeight;
    }
  }, [items, detail?.state, activeTab]);

  const sortedSessions = useMemo(
    () => [...sessions].sort((left, right) => right.updated_at_ms - left.updated_at_ms),
    [sessions],
  );

  const detailCapabilities = useMemo(
    () =>
      detail !== null
        ? resolveSessionCapabilities(detail.adapter, detail.capabilities)
        : null,
    [detail],
  );

  const pendingSessionGates = useMemo(
    () =>
      gates.filter(
        (gate) =>
          gate.state === "pending" &&
          gate.task_id === 0 &&
          sessionId !== null &&
          gate.session_id === sessionId,
      ),
    [gates, sessionId],
  );

  const availableTabs = useMemo(() => {
    const tabs: { id: SessionTab; label: string }[] = [
      { id: "conversation", label: "Conversation" },
    ];
    if (
      detailCapabilities !== null &&
      (detailCapabilities.workspace_files ||
        detailCapabilities.workspace_git ||
        detailCapabilities.workspace_remove)
    ) {
      tabs.push({ id: "workspace", label: "Workspace" });
    }
    if (detailCapabilities?.workspace_files === true) {
      tabs.push({ id: "files", label: "Files" });
    }
    if (detailCapabilities?.workspace_git === true) {
      tabs.push({ id: "diff", label: "Diff" });
    }
    return tabs;
  }, [detailCapabilities]);

  const openSession = (id: string) => {
    navigate(sessionPath(id));
  };

  const selectTab = (tab: SessionTab) => {
    setActiveTab(tab);
    if (sessionId !== null) {
      const target =
        tab === "conversation"
          ? sessionPath(sessionId)
          : `${sessionPath(sessionId)}?tab=${tab}`;
      window.history.replaceState({}, "", target);
    }
  };

  const handleCreated = (session: ManagedSession) => {
    setCreateOpen(false);
    setSessions((previous) => {
      const filtered = previous.filter((item) => item.session_id !== session.session_id);
      return [session, ...filtered];
    });
    navigate(sessionPath(session.session_id));
  };

  const loadMoreItems = async () => {
    if (
      sessionId === null ||
      detailCapabilities?.streaming_items !== true ||
      itemsLoadingMore ||
      !itemsHasMore
    ) {
      return;
    }
    const id = sessionId;
    setItemsLoadingMore(true);
    setItemsError(null);
    try {
      const result = await listSessionItems(id, nextCursor);
      if (selectedIdRef.current !== id) {
        return;
      }
      setItems((previous) => mergeItemLists(previous, result.items));
      setNextCursor(result.next_cursor);
      setItemsHasMore(result.has_more);
    } catch (error) {
      if (isUnauthorized(error)) {
        onUnauthorized();
        return;
      }
      setItemsError(describeError(error));
    } finally {
      setItemsLoadingMore(false);
    }
  };

  const handleSendPrompt = async () => {
    if (
      sessionId === null ||
      detail === null ||
      detail.state !== "idle" ||
      detailCapabilities?.can_prompt !== true
    ) {
      return;
    }
    const prompt = composerText.trim();
    if (prompt.length === 0 || itemTextEncoderBytes(prompt) > MAX_PROMPT_BYTES) {
      return;
    }
    const id = sessionId;
    setSendingPrompt(true);
    setActionError(null);
    try {
      await sendSessionPrompt(id, prompt);
      if (selectedIdRef.current === id) {
        setComposerText("");
      }
      scheduleSelectedRefresh();
      scheduleSessionsRefresh();
    } catch (error) {
      handleError(error, setActionError);
    } finally {
      setSendingPrompt(false);
    }
  };

  const handleComposerKeyDown = (event: KeyboardEvent<HTMLTextAreaElement>) => {
    if (event.key === "Enter" && !event.shiftKey && !event.nativeEvent.isComposing) {
      event.preventDefault();
      void handleSendPrompt();
    }
  };

  const handleCancel = async () => {
    if (sessionId === null) {
      return;
    }
    setCancelling(true);
    setActionError(null);
    try {
      await cancelManagedSession(sessionId);
      scheduleSelectedRefresh();
      scheduleSessionsRefresh();
    } catch (error) {
      handleError(error, setActionError);
    } finally {
      setCancelling(false);
    }
  };

  const handleClose = async () => {
    if (sessionId === null) {
      return;
    }
    const confirmed = window.confirm(
      "Close this managed session? The transcript remains stored and the workspace is kept on the worker.",
    );
    if (!confirmed) {
      return;
    }
    setClosing(true);
    setActionError(null);
    try {
      await closeManagedSession(sessionId);
      scheduleSelectedRefresh();
      scheduleSessionsRefresh();
    } catch (error) {
      handleError(error, setActionError);
    } finally {
      setClosing(false);
    }
  };

  const promptBytes = itemTextEncoderBytes(composerText);
  const idle = detail?.state === "idle";
  const promptTooLarge = promptBytes > MAX_PROMPT_BYTES;
  const canSend =
    detailCapabilities?.can_prompt === true &&
    idle &&
    composerText.trim().length > 0 &&
    !promptTooLarge &&
    !sendingPrompt;
  const canCancel =
    detailCapabilities?.can_cancel === true &&
    detail !== null &&
    (detail.state === "running" || detail.state === "waiting_gate");
  const canClose =
    detailCapabilities?.can_close === true &&
    detail !== null &&
    detail.state !== "closed" &&
    detail.state !== "provisioning";

  const composerPlaceholder = !detail
    ? "Loading session…"
    : detailCapabilities?.can_prompt !== true
      ? "This adapter does not accept prompts from the hub."
      : detail.state === "idle"
        ? "Message the agent… (Enter to send, Shift+Enter for newline)"
        : detail.state === "running"
          ? "Agent is running… cancel the turn to interrupt."
          : detail.state === "waiting_gate"
            ? "Waiting for permission approval above…"
            : detail.state === "provisioning"
              ? "Session is provisioning…"
              : `Session is ${detail.state}; prompts are disabled.`;

  return (
    <div className="flex min-h-0 flex-1 overflow-hidden">
      <section
        className={`${
          sessionId !== null ? "hidden lg:flex" : "flex"
        } w-full shrink-0 flex-col border-r border-slate-800/80 lg:w-80 xl:w-96`}
      >
        <div className="flex h-14 shrink-0 items-center justify-between gap-2 border-b border-slate-800/80 px-4">
          <div className="min-w-0">
            <h1 className="text-sm font-semibold text-slate-100">
              {listScope === "managed" ? "Managed sessions" : "Observed sessions"}
            </h1>
            <p className="text-[11px] text-slate-500">
              {listScope === "managed"
                ? `${sessions.length} ${sessions.length === 1 ? "session" : "sessions"}`
                : `${observedSessions.length} read-only`}
            </p>
          </div>
          <div className="flex items-center gap-1.5">
            <button
              type="button"
              onClick={() =>
                void (listScope === "managed" ? loadSessions() : loadObservedSessions())
              }
              className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
              title="Refresh sessions"
              aria-label="Refresh sessions"
            >
              <RefreshIcon className="h-4 w-4" />
            </button>
            <button
              type="button"
              onClick={() => setCreateOpen(true)}
              className="inline-flex items-center gap-1.5 rounded-lg bg-indigo-500 px-2.5 py-1.5 text-xs font-medium text-white transition hover:bg-indigo-400"
            >
              <PlusIcon className="h-3.5 w-3.5" />
              New session
            </button>
          </div>
        </div>

        <div className="flex shrink-0 items-center gap-1 border-b border-slate-800/80 px-3 py-2">
          <button
            type="button"
            onClick={() => setListScope("managed")}
            className={`rounded-lg px-2.5 py-1 text-xs font-medium transition ${
              listScope === "managed"
                ? "bg-slate-800 text-slate-100"
                : "text-slate-500 hover:bg-slate-900 hover:text-slate-300"
            }`}
          >
            Managed <span className="ml-1 text-[10px] text-slate-500">{sessions.length}</span>
          </button>
          <button
            type="button"
            onClick={() => setListScope("observed")}
            className={`rounded-lg px-2.5 py-1 text-xs font-medium transition ${
              listScope === "observed"
                ? "bg-slate-800 text-slate-100"
                : "text-slate-500 hover:bg-slate-900 hover:text-slate-300"
            }`}
          >
            Observed{" "}
            <span className="ml-1 text-[10px] text-slate-500">{observedSessions.length}</span>
          </button>
        </div>

        {listScope === "observed" ? (
          <div className="mx-3 mt-3 rounded-lg border border-slate-800 bg-slate-900/40 px-3 py-2 text-[11px] leading-relaxed text-slate-500">
            Observed sessions are read-only telemetry records from external/attached integrations
            such as Pi and Kilocode; the hub does not control their runtime. Attach an external
            session to a task with its attach code, inspect its events in{" "}
            <AppLink to="/console/activity" className="text-indigo-300 hover:text-indigo-200">
              Activity
            </AppLink>
            {" "}or browse full Pi Web transcripts in{" "}
            <AppLink to="/console/history" className="text-indigo-300 hover:text-indigo-200">
              Pi Web history
            </AppLink>
            .
          </div>
        ) : null}

        {listScope === "managed" && sessionsError !== null ? (
          <div className="mx-3 mt-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{sessionsError}</span>
          </div>
        ) : null}
        {listScope === "observed" && observedError !== null ? (
          <div className="mx-3 mt-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <span className="min-w-0 break-words">{observedError}</span>
          </div>
        ) : null}

        <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-2">
          {listScope === "managed" ? (
            sessionsLoading && sessions.length === 0 ? (
              <div className="flex items-center justify-center gap-2 py-10 text-xs text-slate-500">
                <Spinner className="h-4 w-4" />
                Loading sessions…
              </div>
            ) : sortedSessions.length === 0 ? (
              <div className="mx-2 mt-6 rounded-xl border border-dashed border-slate-800 p-5 text-center">
                <SessionsIcon className="mx-auto h-6 w-6 text-slate-600" />
                <p className="mt-2 text-sm font-medium text-slate-300">No managed sessions yet</p>
                <p className="mt-1 text-xs leading-relaxed text-slate-500">
                  Create a session on an online worker to start a runtime conversation from the hub.
                </p>
                <button
                  type="button"
                  onClick={() => setCreateOpen(true)}
                  className="mt-3 inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 transition hover:bg-slate-800"
                >
                  <PlusIcon className="h-3.5 w-3.5" />
                  New session
                </button>
              </div>
            ) : (
              <div className="space-y-1.5">
                {sortedSessions.map((session) => {
                  const selected = session.session_id === sessionId;
                  return (
                    <button
                      key={session.session_id}
                      type="button"
                      onClick={() => openSession(session.session_id)}
                      className={`w-full rounded-xl border p-3 text-left transition ${
                        selected
                          ? "border-indigo-400/40 bg-indigo-500/10"
                          : "border-transparent bg-slate-900/40 hover:border-slate-700 hover:bg-slate-900"
                      }`}
                    >
                      <div className="flex items-center justify-between gap-2">
                        <span
                          className="truncate font-mono text-xs text-slate-200"
                          title={session.session_id}
                        >
                          {shortId(session.session_id, 26)}
                        </span>
                        <StateBadge state={session.state} />
                      </div>
                      <div className="mt-1.5 truncate text-xs text-slate-400">
                        {session.machine_id} · {session.runtime} ·{" "}
                        {adapterLabel(session.adapter)}
                      </div>
                      <div className="mt-1 flex items-center justify-between gap-2 text-[11px] text-slate-500">
                        <span className="truncate">{sessionWorkspaceSummary(session)}</span>
                        <span className="shrink-0" title={formatTimestamp(session.updated_at_ms)}>
                          {formatRelativeTime(session.updated_at_ms)}
                        </span>
                      </div>
                      {session.error_message ? (
                        <div className="mt-1.5 truncate text-[11px] text-rose-300/80">
                          {session.error_message}
                        </div>
                      ) : null}
                    </button>
                  );
                })}
              </div>
            )
          ) : observedLoading && observedSessions.length === 0 ? (
            <div className="flex items-center justify-center gap-2 py-10 text-xs text-slate-500">
              <Spinner className="h-4 w-4" />
              Loading observed sessions…
            </div>
          ) : observedSessions.length === 0 ? (
            <div className="mx-2 mt-6 rounded-xl border border-dashed border-slate-800 p-5 text-center">
              <SessionsIcon className="mx-auto h-6 w-6 text-slate-600" />
              <p className="mt-2 text-sm font-medium text-slate-300">No observed sessions yet</p>
              <p className="mt-1 text-xs leading-relaxed text-slate-500">
                Pi and Kilocode integrations report observed sessions through the worker loopback
                ingest endpoint. They appear here as read-only external/attached telemetry records.
              </p>
            </div>
          ) : (
            <div className="space-y-1.5">
              {[...observedSessions]
                .sort((left, right) => {
                  if (left.machine_id !== right.machine_id) {
                    return left.machine_id.localeCompare(right.machine_id);
                  }
                  return left.session_id.localeCompare(right.session_id);
                })
                .map((session) => {
                  const activityTarget = `/console/activity?${new URLSearchParams({
                    machine_id: session.machine_id,
                    session_id: session.session_id,
                  }).toString()}`;
                  const messageTarget = `/console/messages?${new URLSearchParams({
                    target_machine_id: session.machine_id,
                    target_session_id: session.session_id,
                  }).toString()}`;
                  const capabilities = resolveSessionCapabilities(
                    session.adapter,
                    session.capabilities,
                  );
                  return (
                    <div
                      key={`${session.machine_id}:${session.session_id}`}
                      className="rounded-xl border border-slate-800/70 bg-slate-900/40 p-3"
                      title={session.working_dir}
                    >
                      <div className="flex items-center justify-between gap-2">
                        <span
                          className="truncate font-mono text-xs text-slate-200"
                          title={session.session_id}
                        >
                          {shortId(session.session_id, 26)}
                        </span>
                        <span className="shrink-0 rounded-full border border-slate-700 bg-slate-800/70 px-2 py-0.5 text-[11px] text-slate-300">
                          {session.state || "observed"}
                        </span>
                      </div>
                      <div className="mt-1.5 truncate text-xs text-slate-400">
                        {session.machine_id} · {session.runtime || "unknown"} ·{" "}
                        {adapterLabel(session.adapter)}
                        {session.label ? ` · ${session.label}` : ""}
                      </div>
                      <div className="mt-1 flex items-center justify-between gap-2 text-[11px] text-slate-500">
                        <span>read-only · acked seq {session.acked_seq}</span>
                        <span>
                          {session.last_event_ms
                            ? formatRelativeTime(session.last_event_ms)
                            : "no events"}
                        </span>
                      </div>
                      {capabilities.view_events || capabilities.inbox_messages ? (
                        <div className="mt-2 flex items-center gap-3 text-[11px]">
                          {capabilities.view_events ? (
                            <AppLink
                              to={activityTarget}
                              className="text-indigo-300 transition hover:text-indigo-200"
                            >
                              View events
                            </AppLink>
                          ) : null}
                          {capabilities.inbox_messages ? (
                            <AppLink
                              to={messageTarget}
                              className="text-slate-400 transition hover:text-slate-200"
                            >
                              Message
                            </AppLink>
                          ) : null}
                        </div>
                      ) : null}
                    </div>
                  );
                })}
            </div>
          )}
        </div>
      </section>

      <section
        className={`${
          sessionId !== null ? "flex" : "hidden lg:flex"
        } min-h-0 min-w-0 flex-1 flex-col`}
      >
        {sessionId === null ? (
          <div className="flex h-full items-center justify-center p-6">
            <div className="max-w-sm text-center">
              <div className="mx-auto flex h-11 w-11 items-center justify-center rounded-xl border border-slate-800 bg-slate-900 text-slate-500">
                <SessionsIcon className="h-5 w-5" />
              </div>
              <h2 className="mt-3 text-sm font-semibold text-slate-200">No session selected</h2>
              <p className="mt-1.5 text-xs leading-relaxed text-slate-500">
                Choose a managed session from the list, or create a new one to start a runtime
                conversation on a worker.
              </p>
              <button
                type="button"
                onClick={() => setCreateOpen(true)}
                className="mt-4 inline-flex items-center gap-1.5 rounded-lg bg-indigo-500 px-3 py-2 text-xs font-medium text-white transition hover:bg-indigo-400"
              >
                <PlusIcon className="h-3.5 w-3.5" />
                New session
              </button>
            </div>
          </div>
        ) : detailError !== null && detail === null && !detailLoading ? (
          <div className="flex h-full flex-col">
            <div className="flex h-14 shrink-0 items-center gap-2 border-b border-slate-800/80 px-3">
              <button
                type="button"
                onClick={() => navigate("/console/sessions")}
                className="rounded-lg p-1.5 text-slate-400 hover:bg-slate-800 hover:text-slate-200"
                aria-label="Back to sessions"
              >
                <ArrowLeftIcon className="h-4 w-4" />
              </button>
              <span className="truncate font-mono text-xs text-slate-400">{sessionId}</span>
            </div>
            <div className="flex flex-1 items-center justify-center p-6">
              <div className="max-w-sm text-center">
                <AlertIcon className="mx-auto h-6 w-6 text-rose-400" />
                <h2 className="mt-3 text-sm font-semibold text-slate-200">
                  Could not load session
                </h2>
                <p className="mt-1.5 break-words text-xs text-slate-400">{detailError}</p>
                <div className="mt-4 flex justify-center gap-2">
                  <button
                    type="button"
                    onClick={() => setReloadNonce((value) => value + 1)}
                    className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 hover:bg-slate-800"
                  >
                    Retry
                  </button>
                  <button
                    type="button"
                    onClick={() => navigate("/console/sessions")}
                    className="rounded-lg bg-slate-800 px-3 py-1.5 text-xs text-slate-200 hover:bg-slate-700"
                  >
                    Back to sessions
                  </button>
                </div>
              </div>
            </div>
          </div>
        ) : detail === null ? (
          <div className="flex h-full items-center justify-center gap-2 text-xs text-slate-500">
            <Spinner className="h-4 w-4" />
            Loading session…
          </div>
        ) : (
          <>
            <header className="flex h-14 shrink-0 items-center gap-2 border-b border-slate-800/80 px-3 sm:px-4">
              <button
                type="button"
                onClick={() => navigate("/console/sessions")}
                className="rounded-lg p-1.5 text-slate-400 hover:bg-slate-800 hover:text-slate-200 lg:hidden"
                aria-label="Back to sessions"
              >
                <ArrowLeftIcon className="h-4 w-4" />
              </button>
              <div className="min-w-0 flex-1">
                <div className="flex items-center gap-2">
                  <h1
                    className="truncate font-mono text-sm text-slate-100"
                    title={detail.session_id}
                  >
                    {detail.session_id}
                  </h1>
                  <StateBadge state={detail.state} />
                  <span className="hidden rounded-full border border-slate-700 bg-slate-800/70 px-2 py-0.5 text-[10px] font-medium text-slate-400 sm:inline">
                    {adapterLabel(detail.adapter)}
                  </span>
                </div>
                <div className="mt-0.5 truncate text-[11px] text-slate-500">
                  {detail.machine_id} · {detail.runtime}
                  {detail.agent_name
                    ? ` · ${detail.agent_name}${detail.agent_version ? ` ${detail.agent_version}` : ""}`
                    : ""}
                  {" · "}
                  {sessionWorkspaceSummary(detail)}
                  {detail.resume_history_session_id ? (
                    <>
                      {" · resumed from "}
                      <AppLink
                        to={historyPath(
                          detail.resume_history_session_id,
                          detail.machine_id,
                        )}
                        className="font-mono text-indigo-300 underline decoration-indigo-400/40 hover:text-indigo-200"
                      >
                        {shortId(detail.resume_history_session_id, 24)}
                      </AppLink>
                    </>
                  ) : null}
                </div>
              </div>
              <div className="flex shrink-0 items-center gap-1.5">
                <button
                  type="button"
                  onClick={() => void refreshSelected()}
                  className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
                  title="Reload session"
                  aria-label="Reload session"
                >
                  <RefreshIcon className="h-4 w-4" />
                </button>
                {canCancel ? (
                  <button
                    type="button"
                    disabled={cancelling}
                    onClick={() => void handleCancel()}
                    className="inline-flex items-center gap-1.5 rounded-lg border border-amber-400/30 bg-amber-500/10 px-2.5 py-1.5 text-xs font-medium text-amber-200 transition hover:bg-amber-500/20 disabled:cursor-not-allowed disabled:opacity-50"
                    title="Cancel active turn"
                  >
                    {cancelling ? (
                      <Spinner className="h-3.5 w-3.5" />
                    ) : (
                      <StopIcon className="h-3.5 w-3.5" />
                    )}
                    <span className="hidden sm:inline">Cancel turn</span>
                  </button>
                ) : null}
                {canClose ? (
                  <button
                    type="button"
                    disabled={closing}
                    onClick={() => void handleClose()}
                    className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs font-medium text-slate-300 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
                    title="Close session"
                  >
                    {closing ? (
                      <Spinner className="h-3.5 w-3.5" />
                    ) : (
                      <CloseIcon className="h-3.5 w-3.5" />
                    )}
                    <span className="hidden sm:inline">Close</span>
                  </button>
                ) : null}
              </div>
            </header>

            <div className="flex shrink-0 items-center gap-1 border-b border-slate-800/80 px-3">
              {availableTabs.map((tab) => (
                <button
                  key={tab.id}
                  type="button"
                  onClick={() => selectTab(tab.id)}
                  className={`relative px-3 py-2.5 text-xs font-medium transition ${
                    activeTab === tab.id
                      ? "text-slate-100"
                      : "text-slate-500 hover:text-slate-300"
                  }`}
                >
                  {tab.label}
                  {tab.id === "conversation" && items.length > 0 ? (
                    <span className="ml-1.5 text-[10px] text-slate-600">{items.length}</span>
                  ) : null}
                  {activeTab === tab.id ? (
                    <span className="absolute inset-x-2 bottom-0 h-0.5 rounded-full bg-indigo-400" />
                  ) : null}
                </button>
              ))}
            </div>

            {actionError !== null ? (
              <div className="mx-4 mt-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
                <span className="min-w-0 flex-1 break-words">{actionError}</span>
                <button
                  type="button"
                  onClick={() => setActionError(null)}
                  className="text-rose-300 hover:text-rose-100"
                  aria-label="Dismiss error"
                >
                  <CloseIcon className="h-3.5 w-3.5" />
                </button>
              </div>
            ) : null}

            {activeTab === "conversation" ? (
              <div className="flex min-h-0 flex-1 flex-col">
                <div
                  ref={scrollRef}
                  onScroll={() => {
                    const element = scrollRef.current;
                    if (element !== null) {
                      stickToBottomRef.current =
                        element.scrollHeight - element.scrollTop - element.clientHeight < 120;
                    }
                  }}
                  className="console-scrollbar min-h-0 flex-1 overflow-y-auto px-4 py-4"
                >
                  {detail.error_message ? (
                    <div className="mx-auto mb-4 max-w-3xl rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                      {detail.error_code ? `${detail.error_code}: ` : ""}
                      {detail.error_message}
                    </div>
                  ) : null}
                  {itemsError !== null ? (
                    <div className="mx-auto mb-4 max-w-3xl rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                      {itemsError}
                    </div>
                  ) : null}
                  {detailCapabilities?.streaming_items !== true ? (
                    <UnsupportedCapabilityNotice message="This adapter does not expose streaming conversation items." />
                  ) : itemsLoading && items.length === 0 ? (
                    <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
                      <Spinner className="h-4 w-4" />
                      Loading conversation…
                    </div>
                  ) : items.length === 0 ? (
                    <div className="mx-auto flex h-full max-w-sm flex-col items-center justify-center text-center">
                      <SessionsIcon className="h-6 w-6 text-slate-700" />
                      <p className="mt-2 text-xs text-slate-500">
                        {detailCapabilities?.can_prompt === true
                          ? "No conversation items yet. Send a prompt when the session is idle."
                          : "No conversation items yet."}
                      </p>
                    </div>
                  ) : (
                    <div className="mx-auto max-w-3xl space-y-4">
                      {items.map((item) => (
                        <ConversationItem key={item.item_id} item={item} />
                      ))}
                      {itemsHasMore ? (
                        <div className="flex justify-center pt-1">
                          <button
                            type="button"
                            disabled={itemsLoadingMore}
                            onClick={() => void loadMoreItems()}
                            className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:opacity-50"
                          >
                            {itemsLoadingMore ? "Loading more items…" : "Load more items"}
                          </button>
                        </div>
                      ) : null}
                    </div>
                  )}
                </div>

                {detailCapabilities?.permission_gates === true && pendingSessionGates.length > 0 ? (
                  <div className="border-t border-slate-800/80 bg-slate-950/70 px-4 py-3">
                    <div className="console-scrollbar mx-auto max-h-72 max-w-3xl space-y-2 overflow-y-auto">
                      {pendingSessionGates.map((gate) => (
                        <GatePrompt
                          key={gate.id}
                          gate={gate}
                          onUnauthorized={onUnauthorized}
                          onDecided={() => {
                            scheduleGatesRefresh();
                            scheduleSelectedRefresh();
                            scheduleSessionsRefresh();
                          }}
                        />
                      ))}
                    </div>
                  </div>
                ) : null}

                {detailCapabilities?.can_prompt === true ? (
                  <div className="shrink-0 border-t border-slate-800/80 bg-slate-950/80 px-4 py-3">
                    <div className="mx-auto max-w-3xl">
                    <div className="flex items-end gap-2 rounded-xl border border-slate-700/80 bg-slate-900 p-2 focus-within:border-indigo-400/70">
                      <textarea
                        value={composerText}
                        onChange={(event) => setComposerText(event.target.value)}
                        onKeyDown={handleComposerKeyDown}
                        disabled={!idle || sendingPrompt}
                        rows={2}
                        placeholder={composerPlaceholder}
                        className="console-scrollbar max-h-48 min-h-[44px] flex-1 resize-y bg-transparent px-2 py-1.5 text-sm text-slate-100 placeholder:text-slate-600 focus:outline-none disabled:cursor-not-allowed disabled:text-slate-500"
                      />
                      <button
                        type="button"
                        disabled={!canSend}
                        onClick={() => void handleSendPrompt()}
                        className="inline-flex h-9 shrink-0 items-center gap-1.5 rounded-lg bg-indigo-500 px-3 text-xs font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:bg-slate-800 disabled:text-slate-500"
                      >
                        {sendingPrompt ? (
                          <Spinner className="h-3.5 w-3.5" />
                        ) : (
                          <SendIcon className="h-3.5 w-3.5" />
                        )}
                        Send
                      </button>
                    </div>
                    <div className="mt-1.5 flex items-center justify-between gap-2 px-1 text-[10px] text-slate-600">
                      <span>
                        {idle
                          ? "Enter sends · Shift+Enter adds a newline"
                          : detail.state === "running"
                            ? "Cancel the turn to send another prompt."
                            : detail.state === "waiting_gate"
                              ? "Approve or deny the pending permission gate to continue."
                              : "This session is not accepting prompts."}
                      </span>
                      <span className={promptTooLarge ? "text-rose-400" : ""}>
                        {promptBytes.toLocaleString()} / {MAX_PROMPT_BYTES.toLocaleString()} bytes
                      </span>
                    </div>
                  </div>
                  </div>
                ) : (
                  <div className="shrink-0 border-t border-slate-800/80 bg-slate-950/80 px-4 py-3">
                    <div className="mx-auto max-w-3xl rounded-xl border border-slate-800 bg-slate-900/40 px-3 py-2 text-xs text-slate-500">
                      This adapter does not accept prompts from the hub. Session content is read-only in this view.
                    </div>
                  </div>
                )}
              </div>
            ) : activeTab === "workspace" ? (
              <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4">
                {detailCapabilities !== null &&
                (detailCapabilities.workspace_files ||
                  detailCapabilities.workspace_git ||
                  detailCapabilities.workspace_remove) ? (
                  <WorkspaceTab
                    detail={detail}
                    onUnauthorized={onUnauthorized}
                    onWorkspaceRemoved={() => {
                      scheduleSelectedRefresh();
                      scheduleSessionsRefresh();
                    }}
                  />
                ) : (
                  <UnsupportedCapabilityNotice message="Workspace inspection is not supported by this session adapter." />
                )}
              </div>
            ) : activeTab === "files" ? (
              <div className="min-h-0 flex-1 overflow-hidden p-4">
                {detailCapabilities?.workspace_files === true ? (
                  <WorkspaceFilesTab detail={detail} onUnauthorized={onUnauthorized} />
                ) : (
                  <UnsupportedCapabilityNotice message="Workspace files are not supported by this session adapter." />
                )}
              </div>
            ) : (
              <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4">
                {detailCapabilities?.workspace_git === true ? (
                  <WorkspaceDiffTab detail={detail} onUnauthorized={onUnauthorized} />
                ) : (
                  <UnsupportedCapabilityNotice message="Workspace git diff is not supported by this session adapter." />
                )}
              </div>
            )}
          </>
        )}
      </section>

      {createOpen ? (
        <CreateSessionModal
          machines={machines}
          onClose={() => setCreateOpen(false)}
          onCreated={handleCreated}
          onUnauthorized={onUnauthorized}
        />
      ) : null}
    </div>
  );
}
