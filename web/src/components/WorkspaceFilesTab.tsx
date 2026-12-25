import { useEffect, useState } from "react";
import {
  ApiError,
  describeError,
  isUnauthorized,
  listWorkspaceFiles,
  readWorkspaceFile,
} from "../api";
import { resolveSessionCapabilities } from "../capabilities";
import { AlertIcon, RefreshIcon } from "./Icons";
import { Spinner } from "./Spinner";
import type { SessionDetail, WorkspaceEntry, WorkspaceFileContent } from "../types";

interface WorkspaceFilesTabProps {
  detail: SessionDetail;
  onUnauthorized: () => void;
}

interface StructuredFileError {
  code: string;
  message: string;
  size: number;
  maxBytes: number;
  encoding: string;
  binary: boolean;
  tooLarge: boolean;
}

function formatBytes(value: number): string {
  if (!Number.isFinite(value) || value < 0) {
    return "—";
  }
  if (value < 1024) {
    return `${value} B`;
  }
  if (value < 1024 * 1024) {
    return `${(value / 1024).toFixed(1)} KiB`;
  }
  return `${(value / (1024 * 1024)).toFixed(1)} MiB`;
}

function numberDetail(details: Record<string, unknown>, key: string): number {
  const value = details[key];
  return typeof value === "number" && Number.isFinite(value) ? value : 0;
}

function stringDetail(details: Record<string, unknown>, key: string): string {
  const value = details[key];
  return typeof value === "string" ? value : "";
}

function structuredFileError(error: unknown): StructuredFileError | null {
  if (!(error instanceof ApiError)) {
    return null;
  }
  if (error.code !== "binary_file" && error.code !== "file_too_large") {
    return null;
  }
  return {
    code: error.code,
    message: error.message,
    size: numberDetail(error.details, "size"),
    maxBytes: numberDetail(error.details, "max_bytes"),
    encoding: stringDetail(error.details, "encoding"),
    binary: error.details.binary === true || error.code === "binary_file",
    tooLarge: error.details.too_large === true || error.code === "file_too_large",
  };
}

export function WorkspaceFilesTab({ detail, onUnauthorized }: WorkspaceFilesTabProps) {
  const [directoryPath, setDirectoryPath] = useState("");
  const [entries, setEntries] = useState<WorkspaceEntry[]>([]);
  const [listLoading, setListLoading] = useState(false);
  const [listError, setListError] = useState<string | null>(null);
  const [truncated, setTruncated] = useState(false);
  const [listReload, setListReload] = useState(0);

  const [selectedPath, setSelectedPath] = useState<string | null>(null);
  const [file, setFile] = useState<WorkspaceFileContent | null>(null);
  const [fileLoading, setFileLoading] = useState(false);
  const [fileError, setFileError] = useState<string | null>(null);
  const [structuredError, setStructuredError] = useState<StructuredFileError | null>(null);
  const [fileReload, setFileReload] = useState(0);

  const workspaceReady = detail.workspace.state === "ready";
  const capabilities = resolveSessionCapabilities(detail.adapter, detail.capabilities);
  const supported = capabilities.workspace_files;

  useEffect(() => {
    setDirectoryPath("");
    setEntries([]);
    setListError(null);
    setTruncated(false);
    setSelectedPath(null);
    setFile(null);
    setFileError(null);
    setStructuredError(null);
  }, [detail.session_id, detail.workspace.state]);

  useEffect(() => {
    if (!supported || !workspaceReady) {
      setEntries([]);
      setListLoading(false);
      setListError(null);
      return;
    }
    const controller = new AbortController();
    let cancelled = false;
    setListLoading(true);
    setListError(null);
    void listWorkspaceFiles(
      detail.session_id,
      directoryPath,
      { depth: 1, limit: 500 },
      controller.signal,
    )
      .then((result) => {
        if (cancelled) {
          return;
        }
        setEntries(result.entries);
        setTruncated(result.truncated);
      })
      .catch((error: unknown) => {
        if (cancelled || (error instanceof DOMException && error.name === "AbortError")) {
          return;
        }
        if (isUnauthorized(error)) {
          onUnauthorized();
          return;
        }
        setListError(describeError(error));
      })
      .finally(() => {
        if (!cancelled) {
          setListLoading(false);
        }
      });
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [detail.session_id, supported, workspaceReady, directoryPath, listReload, onUnauthorized]);

  useEffect(() => {
    if (selectedPath === null || !supported || !workspaceReady) {
      setFile(null);
      setFileLoading(false);
      setFileError(null);
      setStructuredError(null);
      return;
    }
    const controller = new AbortController();
    let cancelled = false;
    setFileLoading(true);
    setFileError(null);
    setStructuredError(null);
    setFile(null);
    void readWorkspaceFile(detail.session_id, selectedPath, controller.signal)
      .then((result) => {
        if (cancelled) {
          return;
        }
        setFile(result);
      })
      .catch((error: unknown) => {
        if (cancelled || (error instanceof DOMException && error.name === "AbortError")) {
          return;
        }
        if (isUnauthorized(error)) {
          onUnauthorized();
          return;
        }
        const structured = structuredFileError(error);
        if (structured !== null) {
          setStructuredError(structured);
          return;
        }
        setFileError(describeError(error));
      })
      .finally(() => {
        if (!cancelled) {
          setFileLoading(false);
        }
      });
    return () => {
      cancelled = true;
      controller.abort();
    };
  }, [detail.session_id, supported, workspaceReady, selectedPath, fileReload, onUnauthorized]);

  const pathSegments = directoryPath.length > 0 ? directoryPath.split("/") : [];

  if (!supported) {
    return (
      <div className="flex h-full items-center justify-center rounded-xl border border-dashed border-slate-800 p-6 text-center">
        <div>
          <AlertIcon className="mx-auto h-6 w-6 text-slate-600" />
          <p className="mt-2 text-sm font-medium text-slate-300">Workspace files</p>
          <p className="mt-1 max-w-sm text-xs leading-relaxed text-slate-500">
            Workspace file browsing is not supported by this session adapter.
          </p>
        </div>
      </div>
    );
  }

  return (
    <div className="flex h-full min-h-0 flex-col">
      <div className="mb-3 flex shrink-0 flex-wrap items-center justify-between gap-2">
        <div>
          <h3 className="text-sm font-semibold text-slate-100">Workspace files</h3>
          <p className="mt-0.5 text-[11px] text-slate-500">
            Read-only file browser for the session workspace. Paths are relative to the workspace root.
          </p>
        </div>
        <button
          type="button"
          disabled={!supported || !workspaceReady || listLoading}
          onClick={() => setListReload((value) => value + 1)}
          className="inline-flex items-center gap-1.5 rounded-lg border border-slate-700 px-2.5 py-1.5 text-xs text-slate-300 transition hover:bg-slate-800 disabled:cursor-not-allowed disabled:opacity-50"
        >
          <RefreshIcon className="h-3.5 w-3.5" />
          Refresh files
        </button>
      </div>

      {!workspaceReady ? (
        <div className="flex flex-1 flex-col items-center justify-center rounded-xl border border-dashed border-slate-800 p-6 text-center">
          <AlertIcon className="h-6 w-6 text-slate-600" />
          <p className="mt-2 text-sm font-medium text-slate-300">
            Workspace is {detail.workspace.state}
          </p>
          <p className="mt-1 max-w-sm text-xs leading-relaxed text-slate-500">
            {detail.workspace.state === "removed"
              ? "This workspace has been removed from the worker. Create a new session to inspect files again."
              : "Files can be browsed once the workspace is ready on the worker."}
          </p>
        </div>
      ) : (
        <div className="grid min-h-0 flex-1 gap-3 lg:grid-cols-[minmax(0,20rem)_minmax(0,1fr)]">
          <section className="flex min-h-0 flex-col overflow-hidden rounded-xl border border-slate-800 bg-slate-900/50">
            <div className="flex shrink-0 flex-wrap items-center gap-1 border-b border-slate-800 px-3 py-2 text-[11px] text-slate-400">
              <button
                type="button"
                onClick={() => setDirectoryPath("")}
                className="rounded px-1.5 py-0.5 hover:bg-slate-800 hover:text-slate-200"
              >
                Workspace root
              </button>
              {pathSegments.map((segment, index) => {
                const segmentPath = pathSegments.slice(0, index + 1).join("/");
                return (
                  <span key={segmentPath} className="flex items-center gap-1">
                    <span className="text-slate-600">/</span>
                    <button
                      type="button"
                      onClick={() => setDirectoryPath(segmentPath)}
                      className="max-w-[10rem] truncate rounded px-1.5 py-0.5 font-mono hover:bg-slate-800 hover:text-slate-200"
                      title={segmentPath}
                    >
                      {segment}
                    </button>
                  </span>
                );
              })}
            </div>

            <div className="console-scrollbar min-h-0 flex-1 overflow-y-auto">
              {listLoading && entries.length === 0 ? (
                <div className="flex items-center justify-center gap-2 py-10 text-xs text-slate-500">
                  <Spinner className="h-4 w-4" />
                  Loading files…
                </div>
              ) : listError !== null ? (
                <div className="m-3 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                  <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
                  <span className="min-w-0 break-words">{listError}</span>
                </div>
              ) : (
                <div className="p-1.5">
                  {directoryPath.length > 0 ? (
                    <button
                      type="button"
                      onClick={() => {
                        const parent = pathSegments.slice(0, -1).join("/");
                        setDirectoryPath(parent);
                        setSelectedPath(null);
                      }}
                      className="flex w-full items-center gap-2 rounded-lg px-2.5 py-1.5 text-left text-xs text-slate-400 hover:bg-slate-800/70 hover:text-slate-200"
                    >
                      <span className="w-4 text-center font-mono text-slate-500">..</span>
                      <span>Parent directory</span>
                    </button>
                  ) : null}
                  {entries.length === 0 ? (
                    <div className="px-3 py-8 text-center text-xs text-slate-500">
                      This directory is empty.
                    </div>
                  ) : (
                    <div className="space-y-0.5">
                      {entries.map((entry) => {
                        const isDirectory = entry.type === "directory";
                        const selected = selectedPath === entry.path;
                        return (
                          <button
                            key={entry.path}
                            type="button"
                            onClick={() => {
                              if (isDirectory) {
                                setDirectoryPath(entry.path);
                                setSelectedPath(null);
                              } else {
                                setSelectedPath(entry.path);
                                setFileReload((value) => value + 1);
                              }
                            }}
                            className={`flex w-full items-center gap-2 rounded-lg px-2.5 py-1.5 text-left text-xs transition ${
                              selected
                                ? "bg-indigo-500/15 text-indigo-100"
                                : "text-slate-300 hover:bg-slate-800/70"
                            }`}
                            title={entry.path}
                          >
                            <span
                              className={`w-4 shrink-0 text-center font-mono text-[9px] ${
                                isDirectory ? "text-sky-300" : "text-slate-500"
                              }`}
                            >
                              {isDirectory ? "DIR" : "FILE"}
                            </span>
                            <span className="min-w-0 flex-1 truncate">{entry.name}</span>
                            {entry.symlink ? (
                              <span
                                className="shrink-0 rounded border border-amber-500/30 px-1 text-[9px] text-amber-300"
                                title="Symlink or junction within the workspace"
                              >
                                link
                              </span>
                            ) : null}
                            {!isDirectory ? (
                              <span className="shrink-0 text-[10px] text-slate-500">
                                {formatBytes(entry.size)}
                              </span>
                            ) : null}
                          </button>
                        );
                      })}
                    </div>
                  )}
                  {truncated ? (
                    <div className="mx-1.5 mt-2 rounded-lg border border-amber-500/25 bg-amber-500/10 px-2.5 py-2 text-[11px] text-amber-200">
                      Directory listing was truncated by the worker entry limit.
                    </div>
                  ) : null}
                </div>
              )}
            </div>
          </section>

          <section className="flex min-h-0 flex-col overflow-hidden rounded-xl border border-slate-800 bg-slate-900/50">
            <div className="flex shrink-0 items-center justify-between gap-2 border-b border-slate-800 px-3 py-2">
              <div className="min-w-0">
                <div className="truncate font-mono text-[11px] text-slate-300" title={selectedPath ?? ""}>
                  {selectedPath ?? "No file selected"}
                </div>
                {file !== null ? (
                  <div className="mt-0.5 text-[10px] text-slate-500">
                    {formatBytes(file.size)} · {file.encoding} · max {formatBytes(file.max_bytes)}
                  </div>
                ) : null}
              </div>
              {selectedPath !== null ? (
                <button
                  type="button"
                  disabled={fileLoading}
                  onClick={() => setFileReload((value) => value + 1)}
                  className="shrink-0 rounded-lg border border-slate-700 p-1.5 text-slate-400 transition hover:bg-slate-800 hover:text-slate-200 disabled:opacity-50"
                  title="Reload file"
                  aria-label="Reload file"
                >
                  <RefreshIcon className="h-3.5 w-3.5" />
                </button>
              ) : null}
            </div>

            <div className="console-scrollbar min-h-0 flex-1 overflow-auto">
              {selectedPath === null ? (
                <div className="flex h-full items-center justify-center p-6 text-center">
                  <p className="max-w-xs text-xs leading-relaxed text-slate-500">
                    Select a file in the tree to view its text content. Files are read-only and
                    binary or oversized files are reported without transferring raw bytes.
                  </p>
                </div>
              ) : fileLoading ? (
                <div className="flex items-center justify-center gap-2 py-12 text-xs text-slate-500">
                  <Spinner className="h-4 w-4" />
                  Loading file…
                </div>
              ) : structuredError !== null ? (
                <div className="m-4 rounded-xl border border-amber-500/30 bg-amber-500/10 p-4 text-xs text-amber-100">
                  <div className="flex items-center gap-2 font-medium">
                    <AlertIcon className="h-4 w-4 shrink-0" />
                    {structuredError.tooLarge
                      ? "File is too large to display"
                      : structuredError.binary
                        ? "Binary file not displayed"
                        : "File cannot be displayed"}
                  </div>
                  <p className="mt-2 leading-relaxed text-amber-100/80">
                    {structuredError.message}
                  </p>
                  <dl className="mt-3 grid gap-x-4 gap-y-1 text-[11px] text-amber-100/70 sm:grid-cols-2">
                    <div>
                      <dt className="inline text-amber-100/50">Size: </dt>
                      <dd className="inline">{formatBytes(structuredError.size)}</dd>
                    </div>
                    <div>
                      <dt className="inline text-amber-100/50">Maximum preview: </dt>
                      <dd className="inline">{formatBytes(structuredError.maxBytes)}</dd>
                    </div>
                    {structuredError.encoding ? (
                      <div>
                        <dt className="inline text-amber-100/50">Encoding: </dt>
                        <dd className="inline">{structuredError.encoding}</dd>
                      </div>
                    ) : null}
                    <div>
                      <dt className="inline text-amber-100/50">Code: </dt>
                      <dd className="inline font-mono">{structuredError.code}</dd>
                    </div>
                  </dl>
                  <p className="mt-3 text-[11px] leading-relaxed text-amber-100/60">
                    The worker did not send file bytes. Choose another file to keep browsing.
                  </p>
                </div>
              ) : fileError !== null ? (
                <div className="m-4 flex items-start gap-2 rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
                  <AlertIcon className="mt-0.5 h-3.5 w-3.5 shrink-0" />
                  <span className="min-w-0 break-words">{fileError}</span>
                </div>
              ) : file !== null ? (
                <pre className="min-h-full whitespace-pre-wrap break-words p-4 font-mono text-xs leading-relaxed text-slate-200">
                  {file.content.length > 0 ? file.content : "(empty file)"}
                </pre>
              ) : null}
            </div>
          </section>
        </div>
      )}
    </div>
  );
}
