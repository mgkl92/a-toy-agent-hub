# Agent Hub Integration Architecture

Status: implementation reference

Agent Hub is a runtime-agnostic control plane. Its hub/worker protocol,
ledger, task board and console are not ACP-specific. Three integration paths
are first-class and officially supported:

| Path | Task `execution_mode` / entry point | Worker surface | Session model | Hub control |
| --- | --- | --- | --- | --- |
| ACP managed | `managed`; `POST /api/managed-sessions` or managed task creation with `machine_id` and `runtime` | ACP runtime host (`--acp-runtime`), managed-session and workspace managers, durable item outbox | `managed_sessions` with workspaces, turns and session items; `/api/managed-sessions` | prompt, cancel, close, permission gates, workspace files/diff/remove; optional Pi Web history resume (`resume_history_session_id` via ACP `session/load`) |
| CLI launch | `launch` (default when no mode or managed fields are supplied); worker auto-claim loop | `--runtime-command`/`--runtime-arg`, git worktrees, path leases, gate policy, process executor, event spool | task queue plus events; worker-generated session row in `sessions` (`/api/sessions`) | claim/cancel, leases, gates, checkpoints, branch/PR flows; no ACP conversation items |
| External/attach | `attach`; loopback `POST /attach` binds an external session; loopback ingest also serves standalone observed sessions | loopback ingest (`POST /events`, `POST /attach`, `POST /messages`, `GET /inbox`, `POST /inbox/ack`, `GET /healthz`) with Pi and Kilocode adapters | observed/attached session row in `sessions` (`/api/sessions`); attach tasks link `owner_session` | event mirror, attach binding, messages/inbox, task summary and task lifecycle; no runtime process control |

## 1. ACP managed sessions

- A worker advertises configured ACP runtimes and repositories in protocol v2
  `hello` as opaque descriptors (`name`, `protocol_version`, `available`,
  optional agent info; repository `name` and `default_base_ref`). Host paths,
  argv, environment values and credentials never leave the worker.
- The hub provisions a workspace record and a managed session, then sends
  `managed_session_create` to the worker. The worker creates a per-session Git
  worktree (`agent/<machine_id>-w<workspace_id>`) or an explicit scratch
  workspace, launches the configured ACP runtime as an argv subprocess and
  drives ACP protocol version 1 over newline-delimited JSON-RPC stdio.
- The hub stores managed-session state, turns and durable session items
  separately from observed audit events. Persistent item upserts go through a
  worker item outbox with acknowledgements and replay; live `session_delta`
  frames are ephemeral and recoverable from persisted items.
- Operators drive the session through prompt, cancel and close actions
  (`session/prompt`, `session/cancel`, `session/close` equivalent frames).
  Permission requests become session-scoped gates in the existing ledger and
  pause the turn as `waiting_gate`. Workspace file listing/reading, git
  status/diff and explicit workspace removal are relayed through the hub to the
  owning worker without exposing host absolute paths.
- Managed tasks use the same runtime and workspace manager as standalone
  sessions; task state follows the linked managed session. Runtime loss or a
  worker disconnect marks the session `lost` and active tasks failed; close
  keeps the transcript and worktree for review.
- Pi Web history resume is an optional ACP-managed entry point: `POST
  /api/managed-sessions` accepts `resume_history_session_id` when the selected
  runtime advertises `resume_history`. The store rejects conflicts with an
  active observed session or active managed session for the same id with
  `history_session_active` (409), and persists the id on the managed session
  (schema v10 additive column). The worker requires
  `agentCapabilities.loadSession`, calls `session/load` with the original Pi
  session id in the new managed workspace, suppresses replayed transcript
  updates so they are not stored as new hub conversation items, and then
  handles prompts/cancel/close normally. The runtime appends future turns to
  the original Pi JSONL transcript; stop Pi Web before resuming. Unsupported
  runtimes map to `capability_not_supported` (409), missing histories to
  `history_not_found` (404), and other load failures to `history_unavailable`
  (503). Console History exposes this as `Resume in Hub`; resumed session
  detail links back to the history entry.

## 2. CLI launch

- A launch task is created with `"execution_mode": "launch"`, which is also
  the default when neither a mode nor managed fields are supplied. It is
  claimed by a worker running the task execution loop
  (`--runtime-command`/`--runtime-arg`), subject to declared capabilities,
  `repo:<name>` tokens and active path leases.
- The worker claims and advances the task, acquires/renews path leases, prepares
  or reuses the task worktree on `agent/<machine_id>-<task_id>`, evaluates gate
  policy (shell risk, pushes, protected branches, network egress), runs the
  configured argv template with placeholder and `AGENT_HUB_*` environment
  expansion, captures bounded UTF-8 output events, reports branch progress and
  optionally pushes the task branch. Timeout, cancellation and lease revocation
  terminate the process tree.
- Events are spooled and replayed with per-session sequence deduplication like
  any other worker telemetry; the task's events form the audit trail and
  checkpoint-export source. Launch tasks do not get managed conversation items
  or hub-driven ACP prompt/cancel/close controls; operators supervise them
  through the task board, leases, gates, events, checkpoints and pull requests.

## 3. External/attach integrations

- The worker exposes a loopback-only authenticated ingestion endpoint using
  its separate ingest bearer token. Local runtime adapters post telemetry to
  `POST /events`, fetch delivered messages from `GET /inbox?session_id=...` and
  acknowledge consumption with `POST /inbox/ack`; `POST /messages` sends
  agent-to-agent messages through the hub.
- Pi integration (`integrations/pi/`): the extension reports session lifecycle,
  tool and usage events, polls the inbox, injects delivered messages into the
  active pi session and acknowledges them after injection. Its `/agent-hub`
  command renders a terminal panel in the Pi CLI and a sandboxed Pi Web card
  that sends messages through the extension's loopback `/messages` call.
- Kilocode integration (`integrations/kilocode/`): the VS Code extension stores
  the ingest token in VS Code SecretStorage, binds an existing IDE session to a
  pending attach task through `POST /attach` with a one-time attach code,
  reports optional `task_summary` events, sends messages and reviews/consumes
  delivered inbox messages by copying a selected body to the clipboard before
  acknowledging it. It never parses kilocode's internal storage, launches or
  controls its process, or forwards arbitrary transcripts.
- Attach tasks use `"execution_mode": "attach"`. The hub issues a one-time
  hashed attach code (rotatable through `POST /api/tasks/{task_id}/attach-code`),
  validates it with capabilities and active leases, creates or updates the
  observed/attached session row, assigns ownership and branch, and returns
  `session_attached`. The worker advances the task to `running`, acquires and
  renews path leases, reports `task_attached`, and completes the task on
  `session_shutdown` (or fails it on lease revocation, cancellation or final
  disconnect).
- Observed sessions are read-only hub telemetry records with links to Activity,
  alerts, checkpoints and operator messaging. Operator messages sent through
  `POST /api/messages` or the loopback endpoint are queued in the ledger,
  pushed to the target worker when online (or replayed after `hello`), marked
  `delivered` when the target spools the `agent_message` event, and marked
  `consumed` only after explicit inbox acknowledgement.

## Shared contracts and invariants

- Protocol v2 requires an exact version match; non-v2 `hello` frames are
  rejected with `unsupported_version`. Existing frame names, JSON fields,
  `execution_mode` values (`launch`, `attach`, `managed`), API paths and
  database semantics are frozen contracts; future extensions must be optional
  and ignorable by existing peers.
- One `io_context` owns all network work with per-connection strands and
  bounded queues; all SQLite access runs through the `Store` database worker
  thread behind a bounded queue. Handlers never touch SQLite directly.
- Worker loopback ingestion binds loopback addresses only. Paths cross the wire
  as workspace/repo-relative POSIX strings; workspace reads reject traversal,
  absolute/drive/UNC paths, backslashes, `.git` metadata and symlink/junction
  escapes. Tokens travel only in headers or secret storage and are never logged
  or placed in URLs.
- Pi Web history browsing (`--pi-web-dir`) is an optional read-only,
  on-demand transcript browser, not a fourth integration path: it never copies
  transcripts into the hub ledger and does not directly control the runtime.
  Its explicit `Resume in Hub` action hands a stopped history session to the
  ACP managed path via `session/load` (subject to the `resume_history`
  runtime capability and active-session conflict guard); the runtime then
  appends resumed turns to the original Pi transcript in the managed
  workspace.

## Retired v1 Web page

`src/hub/web/` contains the retired v1 Web page for reference only; it is not
built, embedded or served. `/` and `/console` serve the v2 console and the old
`/app.js` and `/app.css` routes return 404. The word "legacy" is reserved for
this retired v1 Web surface and superseded pre-v2 contracts; it never describes
the supported CLI launch or external/attach integration paths.

## Extension direction

New runtimes and IDE/plugin integrations should be added as worker-side
adapters or extension hooks that advertise their capabilities through
compatible optional protocol fields and reuse the shared ledger, tasks, leases,
gates, messages and loopback ingest boundaries. Hub routing and console actions
are driven by advertised session/adapter capabilities rather than assuming
only ACP sessions are controllable; see
[`runtime-adapter-capabilities.md`](runtime-adapter-capabilities.md) for the
adapter ids, session/task capability fields and compatibility rules.
