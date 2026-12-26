import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  describeError,
  isUnauthorized,
  listPiWebHistorySessions,
  readPiWebHistoryMessages,
} from "../api";
import {
  AlertIcon,
  ArrowLeftIcon,
  ChevronIcon,
  HistoryIcon,
  RefreshIcon,
} from "../components/Icons";
import { CreateSessionModal } from "../components/CreateSessionModal";
import { Spinner } from "../components/Spinner";
import { formatRelativeTime, formatTimestamp, shortId } from "../format";
import { historyPath, sessionPath, useRouter } from "../router";
import type {
  Machine,
  PiWebHistoryMessage,
  PiWebHistoryReadResult,
  PiWebHistorySession,
} from "../types";

interface HistoryPageProps {
  sessionId: string | null;
  machines: Machine[];
  reconnectTick: number;
  onUnauthorized: () => void;
}

const SESSION_PAGE_LIMIT = 50;
const MESSAGE_PAGE_LIMIT = 30;

function roleLabel(message: PiWebHistoryMessage): string {
  switch (message.role) {
    case "user":
      return "You";
    case "assistant":
      return "Assistant";
    case "tool":
      return message.tool_name ? `Tool · ${message.tool_name}` : "Tool";
    case "system":
      return "System";
    case "bash":
      return "Bash";
    case "custom":
      return "Custom";
    case "compaction":
      return "Compaction";
    default:
      return message.role || "Message";
  }
}

function TinyBadge({
  children,
  tone = "slate",
}: {
  children: string;
  tone?: "slate" | "amber" | "rose";
}) {
  const tones: Record<string, string> = {
    slate: "border-slate-700 bg-slate-800/80 text-slate-300",
    amber: "border-amber-400/30 bg-amber-500/10 text-amber-200",
    rose: "border-rose-400/30 bg-rose-500/10 text-rose-200",
  };
  return (
    <span
      className={`inline-flex shrink-0 items-center rounded-full border px-1.5 py-0.5 text-[10px] font-medium ${tones[tone]}`}
    >
      {children}
    </span>
  );
}

function HistoryMessageCard({ message }: { message: PiWebHistoryMessage }) {
  const label = roleLabel(message);
  const timestamp = message.timestamp_ms
    ? formatTimestamp(message.timestamp_ms)
    : "";
  const isUser = message.role === "user";
  const text = message.text || "(empty message)";
  const thinking = message.thinking ? (
    <details className="w-full max-w-[92%] rounded-xl border border-slate-800 bg-slate-900/50">
      <summary className="flex cursor-pointer list-none items-center gap-1.5 px-3 py-2 text-xs text-slate-400 hover:text-slate-200 [&::-webkit-details-marker]:hidden">
        <ChevronIcon className="h-3.5 w-3.5" />
        <span className="font-medium">Reasoning</span>
      </summary>
      <div className="whitespace-pre-wrap break-words border-t border-slate-800 px-3 py-2.5 text-xs leading-relaxed text-slate-400">
        {message.thinking}
      </div>
    </details>
  ) : null;
  if (message.role === "system") {
    return (
      <details className="rounded-xl border border-slate-800 bg-slate-900/40">
        <summary className="flex cursor-pointer list-none items-center gap-2 px-3 py-2 text-xs text-slate-400 hover:text-slate-200 [&::-webkit-details-marker]:hidden">
          <ChevronIcon className="h-3.5 w-3.5" />
          <span className="font-medium">{label}</span>
          {timestamp ? (
            <span className="ml-auto text-[11px] text-slate-600">{timestamp}</span>
          ) : null}
          {message.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        </summary>
        <div className="whitespace-pre-wrap break-words border-t border-slate-800 px-3 py-2.5 text-xs leading-relaxed text-slate-400">
          {text}
        </div>
      </details>
    );
  }
  let bubbleClass =
    "max-w-[92%] rounded-2xl rounded-bl-md border border-slate-700/70 bg-slate-900 px-3.5 py-2.5 text-sm leading-relaxed text-slate-100";
  if (isUser) {
    bubbleClass =
      "max-w-[88%] rounded-2xl rounded-br-md border border-indigo-400/25 bg-indigo-500/15 px-3.5 py-2.5 text-sm leading-relaxed text-indigo-50";
  } else if (message.role === "tool") {
    bubbleClass = `max-w-full rounded-xl border px-3.5 py-2.5 font-mono text-xs leading-relaxed ${
      message.is_error
        ? "border-rose-400/30 bg-rose-500/10 text-rose-100"
        : "border-slate-800 bg-slate-900/70 text-slate-300"
    }`;
  } else if (message.role === "bash") {
    bubbleClass =
      "max-w-[92%] rounded-xl rounded-bl-md border border-amber-400/20 bg-amber-500/5 px-3.5 py-2.5 font-mono text-xs leading-relaxed text-amber-100";
  } else if (message.role === "compaction") {
    bubbleClass =
      "max-w-[92%] rounded-xl rounded-bl-md border border-violet-400/20 bg-violet-500/5 px-3.5 py-2.5 text-xs leading-relaxed text-violet-100";
  } else if (message.role === "custom") {
    bubbleClass =
      "max-w-[92%] rounded-xl rounded-bl-md border border-emerald-400/20 bg-emerald-500/5 px-3.5 py-2.5 text-sm leading-relaxed text-emerald-50";
  }
  return (
    <div className={`flex flex-col gap-1.5 ${isUser ? "items-end" : "items-start"}`}>
      <div className="flex flex-wrap items-center gap-2 text-[11px] text-slate-500">
        <span>{label}</span>
        {message.tool_call_id ? (
          <span className="font-mono text-slate-600" title={message.tool_call_id}>
            {shortId(message.tool_call_id, 18)}
          </span>
        ) : null}
        {message.is_error ? <TinyBadge tone="rose">error</TinyBadge> : null}
        {message.truncated ? <TinyBadge tone="amber">truncated</TinyBadge> : null}
        {timestamp ? (
          <span title={timestamp} className="text-slate-600">
            {timestamp}
          </span>
        ) : null}
      </div>
      {thinking}
      <div className={`${bubbleClass} whitespace-pre-wrap break-words`}>{text}</div>
    </div>
  );
}

export function HistoryPage({
  sessionId,
  machines,
  reconnectTick,
  onUnauthorized,
}: HistoryPageProps) {
  const { navigate, search } = useRouter();
  const searchMachineId = useMemo(
    () => new URLSearchParams(search).get("machine_id") ?? "",
    [search],
  );
  const fallbackMachineId = useMemo(() => {
    const online = machines.find((machine) => machine.online);
    return online?.machine_id ?? machines[0]?.machine_id ?? "";
  }, [machines]);
  const machineId = useMemo(() => {
    if (
      searchMachineId &&
      machines.some((machine) => machine.machine_id === searchMachineId)
    ) {
      return searchMachineId;
    }
    return fallbackMachineId;
  }, [fallbackMachineId, machines, searchMachineId]);

  const [sessions, setSessions] = useState<PiWebHistorySession[]>([]);
  const [total, setTotal] = useState(0);
  const [hasMore, setHasMore] = useState(false);
  const [nextOffset, setNextOffset] = useState(0);
  const [listLoading, setListLoading] = useState(false);
  const [listLoadingMore, setListLoadingMore] = useState(false);
  const [listError, setListError] = useState<string | null>(null);

  const [messages, setMessages] = useState<PiWebHistoryMessage[]>([]);
  const [historyMeta, setHistoryMeta] = useState<{
    title: string;
    working_dir: string;
    message_count: number;
  } | null>(null);
  const [messagesLoading, setMessagesLoading] = useState(false);
  const [messagesError, setMessagesError] = useState<string | null>(null);
  const [hasOlder, setHasOlder] = useState(false);
  const [nextBeforeOffset, setNextBeforeOffset] = useState(0);
  const [loadingEarlier, setLoadingEarlier] = useState(false);
  const [reloadNonce, setReloadNonce] = useState(0);
  const [reloadMessagesNonce, setReloadMessagesNonce] = useState(0);
  const [resumeOpen, setResumeOpen] = useState(false);

  const messageViewRef = useRef<HTMLDivElement | null>(null);
  const prefetchRef = useRef<{
    selection: string;
    beforeOffset: number;
    result: PiWebHistoryReadResult;
  } | null>(null);
  const selection = `${machineId}:${sessionId ?? ""}`;
  const selectionRef = useRef(selection);
  selectionRef.current = selection;
  const machineIdRef = useRef(machineId);
  machineIdRef.current = machineId;
  const listLoadingMoreRef = useRef(false);
  const listGenerationRef = useRef(0);

  const handleError = useCallback(
    (error: unknown, setter: (message: string | null) => void) => {
      if (error instanceof DOMException && error.name === "AbortError") {
        return;
      }
      if (isUnauthorized(error)) {
        onUnauthorized();
        return;
      }
      setter(describeError(error));
    },
    [onUnauthorized],
  );

  useEffect(() => {
    ++listGenerationRef.current;
    listLoadingMoreRef.current = false;
    if (!machineId) {
      setSessions([]);
      setTotal(0);
      setHasMore(false);
      setNextOffset(0);
      setListLoading(false);
      setListLoadingMore(false);
      setListError(null);
      return;
    }
    const controller = new AbortController();
    let cancelled = false;
    setListLoadingMore(false);
    setSessions([]);
    setTotal(0);
    setHasMore(false);
    setNextOffset(0);
    setListLoading(true);
    setListError(null);
    const load = async () => {
      try {
        const page = await listPiWebHistorySessions(
          machineId,
          0,
          SESSION_PAGE_LIMIT,
          controller.signal,
        );
        if (cancelled) {
          return;
        }
        setSessions(page.sessions);
        setTotal(page.total);
        setHasMore(page.has_more);
        setNextOffset(page.offset + page.sessions.length);
      } catch (error) {
        if (cancelled) {
          return;
        }
        handleError(error, setListError);
      } finally {
        if (!cancelled) {
          setListLoading(false);
        }
      }
    };
    void load();
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [handleError, machineId, reconnectTick, reloadNonce]);

  const loadMoreSessions = useCallback(async () => {
    if (
      !machineId ||
      listLoading ||
      listLoadingMore ||
      listLoadingMoreRef.current ||
      !hasMore
    ) {
      return;
    }
    const requestedMachine = machineId;
    const generation = listGenerationRef.current;
    listLoadingMoreRef.current = true;
    setListLoadingMore(true);
    setListError(null);
    try {
      const page = await listPiWebHistorySessions(
        requestedMachine,
        nextOffset,
        SESSION_PAGE_LIMIT,
      );
      if (
        machineIdRef.current !== requestedMachine ||
        listGenerationRef.current !== generation
      ) {
        return;
      }
      setSessions((previous) => {
        const seen = new Set(previous.map((session) => session.session_id));
        const appended = page.sessions.filter(
          (session) => !seen.has(session.session_id),
        );
        return [...previous, ...appended];
      });
      setTotal(page.total);
      setHasMore(page.has_more);
      setNextOffset(page.offset + page.sessions.length);
    } catch (error) {
      if (
        machineIdRef.current !== requestedMachine ||
        listGenerationRef.current !== generation
      ) {
        return;
      }
      handleError(error, setListError);
    } finally {
      if (
        machineIdRef.current === requestedMachine &&
        listGenerationRef.current === generation
      ) {
        listLoadingMoreRef.current = false;
        setListLoadingMore(false);
      }
    }
  }, [handleError, hasMore, listLoading, listLoadingMore, machineId, nextOffset]);

  useEffect(() => {
    if (!sessionId || !machineId) {
      setMessages([]);
      setHistoryMeta(null);
      setMessagesError(null);
      setMessagesLoading(false);
      setHasOlder(false);
      setNextBeforeOffset(0);
      setLoadingEarlier(false);
      prefetchRef.current = null;
      return;
    }
    const controller = new AbortController();
    const activeSelection = `${machineId}:${sessionId}`;
    let cancelled = false;
    prefetchRef.current = null;
    setMessages([]);
    setHistoryMeta(null);
    setMessagesError(null);
    setMessagesLoading(true);
    setHasOlder(false);
    setNextBeforeOffset(0);
    setLoadingEarlier(false);

    const load = async () => {
      try {
        const result = await readPiWebHistoryMessages(
          machineId,
          sessionId,
          0,
          MESSAGE_PAGE_LIMIT,
          controller.signal,
        );
        if (cancelled) {
          return;
        }
        setMessages(result.messages);
        setHistoryMeta({
          title: result.title,
          working_dir: result.working_dir,
          message_count: result.message_count,
        });
        setHasOlder(result.has_more);
        setNextBeforeOffset(result.next_before_offset);
        requestAnimationFrame(() => {
          const view = messageViewRef.current;
          if (view) {
            view.scrollTop = view.scrollHeight;
          }
        });
        if (result.has_more && result.next_before_offset > 0) {
          const beforeOffset = result.next_before_offset;
          void readPiWebHistoryMessages(
            machineId,
            sessionId,
            beforeOffset,
            MESSAGE_PAGE_LIMIT,
            controller.signal,
          )
            .then((older) => {
              if (cancelled || older.messages.length === 0) {
                return;
              }
              prefetchRef.current = {
                selection: activeSelection,
                beforeOffset,
                result: older,
              };
            })
            .catch(() => {
              // Prefetch failures are retried when the user loads earlier items.
            });
        }
      } catch (error) {
        if (cancelled) {
          return;
        }
        handleError(error, setMessagesError);
      } finally {
        if (!cancelled) {
          setMessagesLoading(false);
        }
      }
    };
    void load();
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [
    handleError,
    machineId,
    reloadMessagesNonce,
    sessionId,
  ]);

  const loadEarlier = useCallback(async () => {
    if (
      !sessionId ||
      !machineId ||
      !hasOlder ||
      loadingEarlier ||
      messagesLoading ||
      nextBeforeOffset <= 0
    ) {
      return;
    }
    const activeSelection = `${machineId}:${sessionId}`;
    const beforeOffset = nextBeforeOffset;
    setLoadingEarlier(true);
    setMessagesError(null);
    const view = messageViewRef.current;
    const previousHeight = view?.scrollHeight ?? 0;
    const previousTop = view?.scrollTop ?? 0;
    try {
      let result: PiWebHistoryReadResult | null = null;
      const cached = prefetchRef.current;
      if (
        cached &&
        cached.selection === activeSelection &&
        cached.beforeOffset === beforeOffset
      ) {
        result = cached.result;
        prefetchRef.current = null;
      }
      if (result === null) {
        result = await readPiWebHistoryMessages(
          machineId,
          sessionId,
          beforeOffset,
          MESSAGE_PAGE_LIMIT,
        );
      }
      if (selectionRef.current !== activeSelection) {
        return;
      }
      const loaded = result;
      setMessages((previous) => {
        const seen = new Set(previous.map((message) => message.message_id));
        const older = loaded.messages.filter(
          (message) => !seen.has(message.message_id),
        );
        return [...older, ...previous];
      });
      setHasOlder(loaded.has_more);
      setNextBeforeOffset(loaded.next_before_offset);
      requestAnimationFrame(() => {
        const element = messageViewRef.current;
        if (element) {
          element.scrollTop =
            previousTop + (element.scrollHeight - previousHeight);
        }
      });
      if (loaded.has_more && loaded.next_before_offset > 0) {
        const nextOffsetForPrefetch = loaded.next_before_offset;
        void readPiWebHistoryMessages(
          machineId,
          sessionId,
          nextOffsetForPrefetch,
          MESSAGE_PAGE_LIMIT,
        )
          .then((older) => {
            if (
              selectionRef.current !== activeSelection ||
              older.messages.length === 0
            ) {
              return;
            }
            prefetchRef.current = {
              selection: activeSelection,
              beforeOffset: nextOffsetForPrefetch,
              result: older,
            };
          })
          .catch(() => {
            // Prefetch failures are retried when the user loads earlier items.
          });
      }
    } catch (error) {
      handleError(error, setMessagesError);
    } finally {
      if (selectionRef.current === activeSelection) {
        setLoadingEarlier(false);
      }
    }
  }, [
    handleError,
    hasOlder,
    loadingEarlier,
    machineId,
    messagesLoading,
    nextBeforeOffset,
    sessionId,
  ]);

  const handleMessagesScroll = useCallback(() => {
    const element = messageViewRef.current;
    if (
      element !== null &&
      element.scrollTop < 64 &&
      hasOlder &&
      !loadingEarlier &&
      !messagesLoading
    ) {
      void loadEarlier();
    }
  }, [hasOlder, loadEarlier, loadingEarlier, messagesLoading]);

  const selectedSummary =
    sessions.find((session) => session.session_id === sessionId) ?? null;
  const title =
    historyMeta?.title || selectedSummary?.title || sessionId || "Session";
  const workingDir =
    historyMeta?.working_dir || selectedSummary?.working_dir || "";
  const messageCount =
    historyMeta?.message_count ?? selectedSummary?.message_count ?? 0;

  return (
    <div className="flex min-h-0 flex-1 overflow-hidden">
      <section
        className={`${
          sessionId !== null ? "hidden lg:flex" : "flex"
        } w-full shrink-0 flex-col border-r border-slate-800/80 lg:w-80 xl:w-96`}
      >
        <div className="flex h-14 shrink-0 items-center justify-between gap-2 border-b border-slate-800/80 px-4">
          <div className="min-w-0">
            <h1 className="text-sm font-semibold text-slate-100">Pi Web history</h1>
            <p className="text-[11px] text-slate-500">
              {listLoading && sessions.length === 0
                ? "Loading sessions…"
                : `${total} ${total === 1 ? "session" : "sessions"} · lazy read-only`}
            </p>
          </div>
          <button
            type="button"
            onClick={() => setReloadNonce((value) => value + 1)}
            className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
            title="Refresh sessions"
            aria-label="Refresh Pi Web history sessions"
          >
            <RefreshIcon className="h-4 w-4" />
          </button>
        </div>

        <div className="shrink-0 border-b border-slate-800/80 px-3 py-2.5">
          <label className="block text-[10px] font-medium uppercase tracking-wider text-slate-500">
            Machine
            <select
              value={machineId}
              onChange={(event) =>
                navigate(
                  event.target.value
                    ? historyPath(null, event.target.value)
                    : "/console/history",
                )
              }
              className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-2 py-1.5 text-xs text-slate-200 outline-none focus:border-indigo-400/60"
            >
              {machines.length === 0 ? (
                <option value="">No machines registered</option>
              ) : (
                machines.map((machine) => (
                  <option key={machine.machine_id} value={machine.machine_id}>
                    {machine.machine_id}
                    {machine.online ? "" : " (offline)"}
                  </option>
                ))
              )}
            </select>
          </label>
        </div>

        <div className="mx-3 mt-3 shrink-0 rounded-lg border border-slate-800 bg-slate-900/40 px-3 py-2 text-[11px] leading-relaxed text-slate-500">
          Reads session metadata on demand from the worker&apos;s Pi Web directory and
          fetches transcripts page by page. The hub does not store history messages.
          Use Resume in Hub to continue a stopped session as an ACP managed session;
          resumed turns append to the Pi transcript.
        </div>

        {listError !== null ? (
          <div className="mx-3 mt-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
            <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
            <div className="min-w-0 flex-1 break-words">
              <div>{listError}</div>
              <button
                type="button"
                onClick={() => setReloadNonce((value) => value + 1)}
                className="mt-1.5 text-[11px] text-rose-100 underline hover:text-white"
              >
                Retry
              </button>
            </div>
          </div>
        ) : null}

        <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-2">
          {!machineId ? (
            <div className="mx-2 mt-6 rounded-xl border border-dashed border-slate-800 p-5 text-center">
              <HistoryIcon className="mx-auto h-6 w-6 text-slate-600" />
              <p className="mt-2 text-sm font-medium text-slate-300">
                No machines available
              </p>
              <p className="mt-1 text-xs leading-relaxed text-slate-500">
                Connect a worker with <span className="font-mono">--pi-web-dir</span>{" "}
                configured to browse Pi Web history.
              </p>
            </div>
          ) : listLoading && sessions.length === 0 ? (
            <div className="flex items-center justify-center gap-2 py-10 text-xs text-slate-500">
              <Spinner className="h-4 w-4" />
              Loading Pi Web sessions…
            </div>
          ) : sessions.length === 0 ? (
            <div className="mx-2 mt-6 rounded-xl border border-dashed border-slate-800 p-5 text-center">
              <HistoryIcon className="mx-auto h-6 w-6 text-slate-600" />
              <p className="mt-2 text-sm font-medium text-slate-300">
                No Pi Web history sessions
              </p>
              <p className="mt-1 text-xs leading-relaxed text-slate-500">
                Make sure the worker was started with{" "}
                <span className="font-mono">--pi-web-dir</span> pointing at the Pi Web
                agent directory containing{" "}
                <span className="font-mono">pi-web-session-index.json</span>.
              </p>
            </div>
          ) : (
            <div className="space-y-1.5">
              {sessions.map((session) => {
                const selected = session.session_id === sessionId;
                return (
                  <button
                    key={session.session_id}
                    type="button"
                    onClick={() =>
                      navigate(historyPath(session.session_id, machineId))
                    }
                    className={`w-full rounded-xl border p-3 text-left transition ${
                      selected
                        ? "border-indigo-400/40 bg-indigo-500/10"
                        : "border-transparent bg-slate-900/40 hover:border-slate-700 hover:bg-slate-900"
                    }`}
                    title={session.session_id}
                  >
                    <div className="flex items-start justify-between gap-2">
                      <span className="min-w-0 flex-1 truncate text-xs font-medium text-slate-200">
                        {session.title || shortId(session.session_id, 26)}
                      </span>
                      <span
                        className="shrink-0 text-[11px] text-slate-500"
                        title={formatTimestamp(
                          session.modified_at_ms || session.created_at_ms,
                        )}
                      >
                        {session.modified_at_ms
                          ? formatRelativeTime(session.modified_at_ms)
                          : "—"}
                      </span>
                    </div>
                    {session.preview ? (
                      <p className="mt-1.5 line-clamp-2 text-xs leading-relaxed text-slate-400">
                        {session.preview}
                      </p>
                    ) : null}
                    <div className="mt-1.5 flex items-center justify-between gap-2 text-[11px] text-slate-500">
                      <span className="truncate font-mono">
                        {shortId(session.session_id, 24)}
                      </span>
                      <span className="shrink-0">
                        {session.message_count} messages
                      </span>
                    </div>
                  </button>
                );
              })}
              {hasMore ? (
                <button
                  type="button"
                  onClick={() => void loadMoreSessions()}
                  disabled={listLoadingMore}
                  className="mt-2 w-full rounded-lg border border-slate-700 px-3 py-2 text-xs text-slate-300 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
                >
                  {listLoadingMore
                    ? "Loading more sessions…"
                    : `Load more sessions (${sessions.length}/${total})`}
                </button>
              ) : null}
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
                <HistoryIcon className="h-5 w-5" />
              </div>
              <h2 className="mt-3 text-sm font-semibold text-slate-200">
                No Pi Web session selected
              </h2>
              <p className="mt-1.5 text-xs leading-relaxed text-slate-500">
                Choose a session to load its transcript lazily from the worker&apos;s
                local Pi Web history.
              </p>
            </div>
          </div>
        ) : (
          <>
            <header className="flex min-h-14 shrink-0 items-center gap-2 border-b border-slate-800/80 px-3 py-2 sm:px-4">
              <button
                type="button"
                onClick={() => navigate(historyPath(null, machineId))}
                className="rounded-lg p-1.5 text-slate-400 hover:bg-slate-800 hover:text-slate-200 lg:hidden"
                aria-label="Back to history sessions"
              >
                <ArrowLeftIcon className="h-4 w-4" />
              </button>
              <div className="min-w-0 flex-1">
                <div className="flex items-center gap-2">
                  <h1
                    className="truncate text-sm font-semibold text-slate-100"
                    title={title}
                  >
                    {title}
                  </h1>
                  <span className="hidden shrink-0 rounded-full border border-slate-700 bg-slate-800/70 px-2 py-0.5 text-[10px] font-medium text-slate-400 sm:inline">
                    Read-only
                  </span>
                  <button
                    type="button"
                    onClick={() => setResumeOpen(true)}
                    className="shrink-0 rounded-lg border border-indigo-400/40 bg-indigo-500/15 px-2.5 py-1 text-[11px] font-medium text-indigo-100 transition hover:bg-indigo-500/25"
                  >
                    Resume in Hub
                  </button>
                </div>
                <div className="mt-0.5 flex flex-wrap items-center gap-x-2 gap-y-0.5 truncate text-[11px] text-slate-500">
                  <span className="font-mono" title={sessionId}>
                    {shortId(sessionId, 28)}
                  </span>
                  <span>{machineId}</span>
                  <span>{messageCount} messages</span>
                  {workingDir ? (
                    <span className="truncate" title={workingDir}>
                      {workingDir}
                    </span>
                  ) : null}
                </div>
              </div>
              <button
                type="button"
                onClick={() => setReloadMessagesNonce((value) => value + 1)}
                className="rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200"
                title="Reload messages"
                aria-label="Reload messages"
              >
                <RefreshIcon className="h-4 w-4" />
              </button>
            </header>

            {messagesError !== null && messages.length === 0 ? (
              <div className="flex flex-1 items-center justify-center p-6">
                <div className="max-w-md text-center">
                  <AlertIcon className="mx-auto h-6 w-6 text-rose-400" />
                  <h2 className="mt-3 text-sm font-semibold text-slate-200">
                    Could not load Pi Web transcript
                  </h2>
                  <p className="mt-1.5 whitespace-pre-wrap break-words text-xs text-slate-400">
                    {messagesError}
                  </p>
                  <button
                    type="button"
                    onClick={() => setReloadMessagesNonce((value) => value + 1)}
                    className="mt-4 rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-200 hover:bg-slate-800"
                  >
                    Retry
                  </button>
                </div>
              </div>
            ) : messagesLoading && messages.length === 0 ? (
              <div className="flex flex-1 items-center justify-center gap-2 text-xs text-slate-500">
                <Spinner className="h-4 w-4" />
                Loading Pi Web transcript…
              </div>
            ) : (
              <div
                ref={messageViewRef}
                onScroll={handleMessagesScroll}
                className="console-scrollbar min-h-0 flex-1 overflow-y-auto p-4"
              >
                {hasOlder ? (
                  <div className="mb-4 flex justify-center">
                    <button
                      type="button"
                      onClick={() => void loadEarlier()}
                      disabled={loadingEarlier}
                      className="rounded-lg border border-slate-700 px-3 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
                    >
                      {loadingEarlier
                        ? "Loading earlier messages…"
                        : "Load earlier messages"}
                    </button>
                  </div>
                ) : null}
                {messagesError !== null ? (
                  <div className="mb-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                    <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
                    <div className="min-w-0 flex-1 break-words">
                      <div>{messagesError}</div>
                      <button
                        type="button"
                        onClick={() => void loadEarlier()}
                        className="mt-1.5 text-[11px] text-rose-100 underline hover:text-white"
                      >
                        Retry
                      </button>
                    </div>
                  </div>
                ) : null}
                {messages.length === 0 ? (
                  <div className="mx-auto mt-10 max-w-sm rounded-xl border border-dashed border-slate-800 p-5 text-center">
                    <p className="text-sm font-medium text-slate-300">
                      No transcript messages
                    </p>
                    <p className="mt-1 text-xs leading-relaxed text-slate-500">
                      This Pi Web session has no displayable messages yet.
                    </p>
                  </div>
                ) : (
                  <div className="space-y-4">
                    {messages.map((message, index) => (
                      <HistoryMessageCard
                        key={`${message.message_id}-${index}`}
                        message={message}
                      />
                    ))}
                  </div>
                )}
              </div>
            )}
          </>
        )}
      </section>

      {resumeOpen && sessionId !== null ? (
        <CreateSessionModal
          machines={machines}
          initialMachineId={machineId}
          resumeHistory={{ sessionId, title }}
          onClose={() => setResumeOpen(false)}
          onCreated={(session) => {
            setResumeOpen(false);
            navigate(sessionPath(session.session_id));
          }}
          onUnauthorized={onUnauthorized}
        />
      ) : null}
    </div>
  );
}
