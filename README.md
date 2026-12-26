# a-toy-agent-hub

Cross-machine supervision and coordination for local coding agents. A central
`agent_hubd` service (**hub**) owns a SQLite ledger and a browser WebUI;
**workers** run on each Linux, macOS and Windows machine and connect outbound
to the hub over WebSocket. The design is recorded in
[`.scratch/agent-hub/spec.md`](.scratch/agent-hub/spec.md).

The v2 managed-session direction (ACP-hosted sessions in per-session Git
worktrees, task board, read-only file viewing, new WebUI) and its M0/MVP PRD
live in [`.scratch/agent-hub/v2-mvp-prd.md`](.scratch/agent-hub/v2-mvp-prd.md)
with the M0 proof notes in
[`.scratch/agent-hub/m0-poc-report.md`](.scratch/agent-hub/m0-poc-report.md).

Agent Hub is runtime-agnostic and supports three first-class integration
paths: ACP managed sessions, CLI launch tasks and external/attach integrations.
See
[`.scratch/agent-hub/integration-architecture.md`](.scratch/agent-hub/integration-architecture.md)
for their boundaries and shared contracts. The adapter and capability
contract is described in
[`.scratch/agent-hub/runtime-adapter-capabilities.md`](.scratch/agent-hub/runtime-adapter-capabilities.md).

## Current status

Implemented and exercised by the black-box test suite:

- Hub HTTP API on Boost.Asio/Beast: `GET /healthz`, embedded v2 console
  (`/` and `/console`, `/console/assets/*` with browser-history fallback for
  `/console/...` routes; the retired v1 Web page and its `/app.js`/`/app.css`
  routes return 404), cookie login
  `POST /api/login`, and JSON snapshots for machines, sessions, events,
  tasks, leases, gates, checkpoints, alerts and agent messages
  (`GET /api/messages`). Event
  snapshots support `limit`, `machine_id`, `session_id`,
  `task_id` and FTS5 full-text `q` filters; `POST /api/messages` queues an
  operator-originated message from `hub/operator` to a target machine/session,
  and `POST /api/machines/{machine_id}/revoke` revokes a worker token.
- Coordination API and state machines on the single-writer ledger:
  `POST /api/tasks` creates a pending task, `POST /api/tasks/{id}/cancel`
  cancels it and releases its leases, `POST /api/leases/{id}/revoke` revokes an
  active lease, and `POST /api/gates/{id}/approve` or `/deny` records an
  operator gate decision. Workers claim and update tasks over `/ws/worker`
  (`task_claim`, `task_update`), acquire, renew and release time-bounded path
  leases (`lease_acquire`, `lease_renew`, `lease_release`) and request risky
  operation gates (`gate_request`). Claims check declared capabilities and
  same-machine lease conflicts atomically; lease scopes are validated
  repo-relative POSIX globs with conservative overlap checks (`*`, `?`,
  `**`). TTL expiry, disconnects, task completion/cancellation and operator
  revocation end active leases; undecided gates expire as denied after
  `--gate-ttl-ms` (default 300000) and fail their waiting task. The hub pushes
  `lease_revoked` and `gate_decision` frames to the owning worker and emits
  `task`, `lease` and `gate` notifications to WebUI subscribers.
  `task_claim` accepts either an explicit `task_id` (preserving conflict
  errors) or no `task_id`, in which case the hub atomically picks the first
  eligible pending task for the worker's capabilities and active leases.
  Auto-claim candidates must also match a `repo:<repo>` capability token,
  which workers advertise automatically for each configured `--repo
  NAME=PATH`.
- Managed sessions (M1a backend): protocol version 2 workers advertise
  repository and ACP runtime descriptors in `hello`; `POST
  /api/managed-sessions` validates the machine/runtime/repository descriptor
  and launches an ACP runtime subprocess in a per-session Git worktree
  (`agent/<machine>-w<workspace_id>`) or explicit scratch directory;
  `GET /api/managed-sessions` and `GET /api/managed-sessions/{id}` expose
  metadata and turns, `GET /api/managed-sessions/{id}/items` provides
  cursor-paginated durable session items, and `POST .../prompt`, `.../cancel`
  and `.../close` drive the runtime. `session/request_permission` binds to the
  existing gate ledger with `task_id=0`, including approve/deny/expiry push
  back to the worker. Worker item upserts use a durable outbox with
  `session_item_ack` deduplication and replay on reconnect; ephemeral
  `session_delta` frames, `session_turn_completed` and `session_lost` update
  hub state. Workers advertise optional `adapter` and session
  `capabilities` metadata on runtime descriptors; the hub persists effective
  adapter/capabilities on managed sessions (schema v10 adds
  `resume_history_session_id`; schema v9 added the adapter/capabilities
  columns), projects capabilities on observed sessions and tasks, and returns
  `409 capability_not_supported` when a managed route or permission request
  exceeds the advertised adapter capabilities. Console controls and workspace
  views follow these capabilities with adapter defaults for older snapshots.
  Workers advertise `resume_history` when their ACP host can forward
  `session/load`; older workers default it to false.
- Workspace files and lifecycle (M2): hub-to-worker v2 frames relay
  `workspace_list`, `workspace_read`, `workspace_git_status`,
  `workspace_git_diff` and `workspace_remove`, addressed only by workspace id
  and metadata (the worker resolves the local worktree/scratch path). The
  operator APIs are `GET /api/managed-sessions/{id}/files` (workspace-relative
  tree with `path`, `depth`, `limit` and `truncated`), `GET .../file?path=...`
  (read-only text with UTF-8/size/encoding metadata; binary and oversized
  files return structured `binary_file`/`file_too_large` errors without raw
  bytes), `GET .../git/status`, `GET .../git/diff`, and `DELETE .../workspace`
  (or `POST .../workspace/remove`). Paths are workspace-relative POSIX paths;
  `..`, absolute paths, drive/UNC paths, backslashes, `.git` metadata and
  symlink/junction escapes are rejected. Workspace removal refuses active
  sessions and clean-check failures with `workspace_busy`, removes the
  worktree or scratch directory safely without following links, keeps the Git
  branch, and marks the workspace `removed`. Stable errors include
  `invalid_request`, `session_not_found`, `workspace_not_ready`,
  `workspace_busy`, `worker_timeout`, `path_outside_workspace`,
  `file_too_large`, `binary_file` and `git_error`.
- Lazy Pi Web history browsing: operators can list historical Pi Web sessions
  and read transcripts page by page without importing them into the hub ledger.
  `GET /api/history/sessions?machine_id=...&offset=0&limit=50` (default 50,
  max 200) returns metadata from the worker's Pi Web session index sorted by
  most-recently-modified first; `GET /api/history/sessions/{session_id}/messages?machine_id=...&before_offset=...&limit=30`
  (default 30, max 100) reads pages backward from the transcript tail and
  returns messages oldest-to-newest with `next_before_offset`/`has_more`.
  Transcripts are read on demand by the worker (`--pi-web-dir`), bounded per
  line/page (text, thinking and page byte caps) and never copied into the
  hub database; index/transcript paths are canonicalized and constrained to
  the configured `sessions/` directory, with safe error codes
  `history_not_found`/`history_unavailable`.
- Resuming Pi Web history in the hub: `POST /api/managed-sessions` accepts
  optional `resume_history_session_id` (safe resource name, at most 128
  characters) and the History page offers `Resume in Hub` for a selected
  session. The hub requires the selected runtime to advertise
  `resume_history`, rejects conflicts with an active observed session or an
  active managed session already resuming the same history id with
  `409 history_session_active`, persists the optional
  `resume_history_session_id` on the managed session (schema v10 additive
  column), and sends it in `managed_session_create`. The worker initializes
  the ACP runtime, requires `agentCapabilities.loadSession`, calls
  `session/load` with the original Pi session id and the new managed
  workspace `cwd`, discards replayed transcript updates so they are not stored
  as new hub conversation items, and then accepts normal prompt/cancel/close
  actions. The runtime appends resumed turns to the original Pi session
  transcript; stop any Pi Web process using that session first. Errors map to
  `409 capability_not_supported`, `404 history_not_found`,
  `409 history_session_active`, or `503 history_unavailable`. The History
  browser itself remains read-only and stores nothing in the hub.
- Tasks and managed-session integration (M3): `POST /api/tasks` accepts
  `"execution_mode": "managed"` (and infers managed mode when `machine_id`
  and `runtime` are supplied). Before creating a managed task the hub
  validates the machine, runtime and repository descriptors, then allocates
  the task branch `agent/<machine_id>-<task_id>`, provisions a managed
  session and Git worktree through the same runtime/workspace manager as
  standalone sessions, links `owner_machine`, `owner_session` and `branch`,
  and sends the task goal as the first session prompt. `GET /api/tasks/{id}`
  returns the task plus linked `session`, `workspace`, `gates` and `alerts`;
  `GET /api/tasks` includes linked `session_state` and `workspace_state` for
  board cards. Task state follows its linked managed session: permission
  requests move it to `waiting_gate` and gate decisions resume `running`,
  turn completion maps to `done`/`failed`/`cancelled`, runtime loss or worker
  disconnect marks it `failed`, and session close marks an active task
  `cancelled`. Cancelling a managed task denies its pending session-scoped
  gates and sends `session/cancel` to the worker (best effort). CLI launch
  (`launch`) and external/attach (`attach`) task creation remain supported
  first-class paths; omitting `execution_mode` and managed fields defaults to
  `launch`, and the worker `--runtime-command` path is unchanged.
- Web console (M1b/M2/M3/M4): `web/` is a typed Preact-compatible React
  runtime + Vite + Tailwind CSS app built by CMake (`npm ci` and `npm run build`)
  with production assets embedded into the hub. The bundle is split into
  parallel module chunks and CSS is inlined into the shell to reduce
  high-latency load time. Served at `/console`, it provides token login, a
  persistent navigation shell (primary Sessions, Tasks, Machines, Approvals and
  secondary Operations entries for Activity/Audit, Alerts, Leases, Messages and
  Checkpoints; no v1 link), a separate read-only Observed sessions list for
  external/attached telemetry records with capability-gated links to Activity and operator
  messaging,
  managed session creation for Git worktree or scratch workspaces, durable
  conversation items with cursor pagination and live
  `session_item`/`session_delta` merging, prompt/cancel/close controls,
  inline approval of session-scoped permission gates, workspace metadata and
  turns, a read-only Files tab (directory browser with text preview and
  structured binary/oversized states), a Diff tab (git status, untracked list
  and unified diff, with a scratch-workspace message), a Workspace tab with an
  explicit remove-workspace action and refusal reasons, a Machines descriptor
  view with explicit token revocation, a Tasks board with lifecycle columns
  (Pending, Claimed, Running, Waiting gate, Done, Failed, Cancelled), a task
  creation modal with managed-session, CLI launch and external attach modes
  (attach mode displays the one-time attach code), and a task detail drawer
  linking the managed session,
  workspace Files/Diff tabs, approvals, alerts, pull request, attach-code
  rotation and checkpoint export. A lazy Pi Web history browser
  (`/console/history`, deep-linkable per session) lists historical sessions
  with incremental "Load more sessions" paging, reads transcript pages
  backward with "Load earlier messages"/scroll-near-top loading, prefetches
  one older page at a time and reloads on demand; the browser renders bounded
  message text, reasoning, tool calls/results and timestamps without storing
  history in the hub, and its `Resume in Hub` action opens the managed
  session modal pre-bound to that history id (only runtimes advertising
  `resume_history` are selectable). The Approvals page is a unified inbox for
  pending task- and session-scoped gates with approve/deny actions and recent
  decisions (also reachable at `/console/gates`). M4 migrations add:
  Activity/Audit event search with machine/session/task/keyword filters, live
  event tailing and a selected-session detail linking to messages and alerts;
  an Alerts inbox with client-side state/type/machine/session/keyword filters,
  live refresh, payload inspection and session/task links; a Leases ledger
  with state/search filters and confirmed revocation; an Agent messages page
  with operator compose form, observed/managed target suggestions and
  state/machine/session/keyword filters; and a Checkpoints page with task
  export, neutral payload inspection and destination-machine import with a
  link to the imported session. `/console/audit` and `/console/gates` are
  aliases. The v1 Web page is retired: `/` serves the v2 console, the old
  `/app.js` and `/app.css` routes return 404, and the v1 sources under
  `src/hub/web/` remain untouched for reference. CTest includes a
  `frontend_assets` check for the built bundle.
- Hardening and delivery (M5): session item retention
  (`--session-item-retention-ms`, default 30 days, `0` disables) prunes only
  terminal-session items; black-box coverage verifies protocol v1 hello
  rejection with `unsupported_version`, terminal-only item pruning with active
  sessions preserved, disabled pruning, and durable worker item-outbox replay
  after a hub restart; retired v1 assets are no longer embedded into the hub;
  deployment notes cover worker OS account/threat model, Pi profile duplicate
  ingestion, crash/restart semantics and v1 retirement.
- Worker WebSocket `/ws/worker`: bearer-token auth (with persisted revocation),
  `hello` → `welcome`, heartbeat, sequenced `events` batches deduped by the
  per-session `acked_seq` high-water cursor (retries/replays at or below it
  are acknowledged and ignored, including after retention pruning) and the
  `(machine_id, session_id, seq)` constraint, `cursor_ack` replies and
  echoed `correlation_id` values.
- WebUI WebSocket `/ws/ui`: HttpOnly-cookie auth, live `machine`, `event`,
  `task`, `lease`, `gate`, `checkpoint`, `alert`, `agent_message`,
  `managed_session`, `session_item` and `session_delta` notifications, bounded
  per-client queue that disconnects slow consumers.
- Console operations (M4): create and cancel tasks, inspect and revoke leases,
  create attach tasks and rotate pending attach codes, create/refresh pull requests, and inspect the
  exact proposed operation JSON before approving or denying a gate. Activity
  supports full-text/keyword, machine, session and task filters with a live
  event tail and a selected-session detail that links to messaging and alerts.
  Alerts can be filtered client-side by state, type, machine/session substring
  and keyword (matching id, type, machine/session/task id, branch, message and
  details JSON) with `View session` and `View task` navigation. Agent messages
  show sender/target sessions with queued/delivered/consumed state and
  delivery/consumption timestamps, support client-side state/machine/session
  and keyword filters, and the operator form sends a message directly through
  `POST /api/messages` with inbox-capable observed session target suggestions
  (an observed session's Message link prefills the target fields when its
  adapter declares `inbox_messages`). Checkpoints can be
  exported from a task with an optional system prompt, inspected as neutral
  payloads, and imported onto a chosen machine with a link to the created
  session.
- SQLite (vendored 3.55.0 amalgamation) in WAL mode with the full schema
  (user_version 10, including workspace, managed-session, turn and session-item
  tables), an FTS5 event index, one database worker thread behind a bounded queue,
  read-only snapshot connections and transactional startup migrations.
  Snapshot queries run on the database worker thread, never on the
  io_context, and all database handlers complete asynchronously. A steady
  timer runs the lease/gate expiry sweep, prunes events older than
  `--event-retention-ms`, deletes consumed agent messages whose consumption
  time is older than `--message-retention-ms`, deletes resolved alerts whose
  resolution time is older than `--alert-retention-ms`, and deletes session
  items older than `--session-item-retention-ms` asynchronously;
  event pruning removes full-text index entries while preserving session
  cursor/state/usage, alerts, tasks and checkpoints, and replayed events at or
  below the preserved session cursor stay acknowledged and ignored. Queued
  and delivered agent messages are never pruned regardless of age. Active
  alerts are never pruned regardless of age, and alert pruning emits no WebUI
  notification; later `/api/alerts` snapshots simply omit removed rows.
  Session item pruning is limited to terminal managed sessions (`closed`,
  `lost`, `failed`) and never removes items from active (`provisioning`,
  `idle`, `running`, `waiting_gate`) sessions; `0` disables item pruning and
  the default retention is 30 days, independent of audit event retention.
- The hub refuses to bind anywhere except loopback or Tailscale addresses,
  and handles termination signals by cancelling timers/sockets, closing live
  connections, draining queued database work and exiting cleanly; a second
  signal forces shutdown immediately.
- Worker executable (`agent_worker`) with `run` and `once` subcommands (plus
  Windows-only `service <service-name> <working-directory>` for native SCM
  supervision): outbound WebSocket connection to the hub, bearer auth, hello
  with declared capabilities and resume cursors, periodic heartbeat, reconnect
  with exponential backoff and jitter, and graceful stop on signals or SCM
  stop/shutdown controls.
- Direct TLS/WSS on the hub with `--tls-cert`/`--tls-key`; all HTTP routes and
  both WebSocket endpoints share the TLS listener. Workers use `wss://` with a
  required `--ca-bundle` PEM bundle and hostname verification; plain `ws://`
  and HTTP remain available for local loopback development.
- Worker local event spool: length-prefixed JSON journal with a size cap,
  monotonic per-session sequence numbers, crash-tail truncation, cursor-ack
  compaction and replay after reconnect or worker restart. Events submitted
  while the hub is unreachable are delivered after reconnect without
  duplicates.
- Worker loopback ingestion endpoint for local runtime hooks: authenticated
  `POST /events` (`Authorization: Bearer <ingest token>`) accepts
  `{session_id, event_type, payload}`, assigns the next sequence number,
  spools the event and returns `{ok, session_id, seq}`; authenticated
  `POST /messages` accepts `{session_id, target_machine_id,
  target_session_id, body}` and forwards an agent-to-agent message to the
  hub, which queues it for the target machine, pushes it to an online worker
  or replays queued messages after reconnecting `hello`, and marks it
  delivered once the target worker spools and acknowledges an
  `agent_message` event. Authenticated `GET /inbox?session_id=...` returns
  delivered but unconsumed messages for a session (proxied to the hub as
  `agent_inbox_fetch`), and `POST /inbox/ack` with `{session_id, message_id}`
  marks a delivered message consumed idempotently (`agent_message_consume` /
  `agent_message_consumed`). Authenticated `GET /healthz` reports local
  readiness. Non-loopback ingest bind addresses are rejected.
- Pi package (`integrations/pi/`) for the worker's loopback endpoint:
  `agent-hub.ts` posts session lifecycle (`session_start`,
  `session_info_changed`, `session_compact`, `agent_start`,
  `agent_settled`, `session_shutdown`), tool (`tool_call`, `tool_result`) and
  `usage` events using a bounded asynchronous queue. Configuration comes from
  `AGENT_HUB_INGEST_URL`, `AGENT_HUB_INGEST_TOKEN` and optional
  `AGENT_HUB_SESSION_ID` (set by the worker for launch-mode tasks);
  non-loopback URLs or a missing token disable reporting without affecting
  pi, and the local JSONL transcript is never touched. While a session is
  active the extension also polls the worker's session inbox, injects each
  delivered message into pi with `pi.sendMessage` (`customType:
  "agent-hub-message"`, `display: true`, `deliverAs: "steer"`,
  `triggerTurn: true`), and acknowledges it only after injection succeeds.
- Pi Web panel card (`integrations/pi/web/agent-hub-card.ts`): the
  `/agent-hub` command opens a right-panel card in Pi Web (and a plain
  terminal fallback in the Pi CLI) showing configuration/status and recent
  inbound messages, with a form that sends agent messages through the
  extension's loopback `/messages` call. The card is a self-contained
  sandboxed module with no network access; the bearer token stays in the
  extension.
- Kilocode VS Code adapter (`integrations/kilocode/`): commands to save the
  ingest token in VS Code SecretStorage, attach the current kilocode session
  to an attach task through loopback `POST /attach`, report task summaries as
  `task_summary` events through loopback `POST /events`, send agent messages
  through loopback `POST /messages`, and review/consume delivered inbox
  messages through `GET /inbox` and `POST /inbox/ack`. A status bar item polls
  the inbox while configured and shows the delivered message count. Loopback
  URL and bearer token checks match the Pi extension; it never parses
  kilocode's internal storage or controls its process.
- Worker task execution loop (enabled by `--runtime-command` in `run` mode):
  polls the next eligible task with `task_claim`, advances it to `running`,
  acquires/renews/releases its path-scope leases, creates or reuses a per-task
  git worktree under `--worktree-root` from `--repo NAME=PATH` on branch
  `agent/<machine_id>-<task_id>`, evaluates gate rules (destructive argv and
  shell patterns, forced pushes, pushes to protected branches, network
  egress outside `--network-allowlist`) and waits for gate decisions,
  executes `--runtime-command`/`--runtime-arg` argv arrays with `{task_id}`,
  `{repo}`, `{branch}`, `{base_ref}`, `{title}`, `{goal}`, `{worktree}`,
  `{session_id}` and `{machine_id}` expansion plus `AGENT_HUB_*` environment
  variables, enforces `--task-timeout-ms`, kills process trees on timeout or
  cancellation, normalizes captured stdout/stderr to UTF-8, refuses shell
  argv operations unless the task declares the matching `shell:*` capability
  and uses an explicit `-c`, `/c` or `-Command` argv form, polls the task
  branch HEAD while the runtime runs and emits `branch_progress` events, and
  reports lifecycle/output events through the spool. With `--push-remote`,
  the worker pushes the task branch after a successful runtime and emits
  `branch_pushed` (or `branch_push_failed`, failing the task); when
  `--git-ssh-command` and `--git-ssh-key` are configured, pushes pass an
  explicit `-c core.sshCommand=...` with `-o IdentitiesOnly=yes`.
- Hub-hosted bare repositories via `--git-repo NAME=PATH` (repeatable): on
  startup the hub installs a managed `pre-receive` hook that rejects pushes to
  configured protected branches (default `main`, `master`, extendable with
  `--protected-branch NAME`), refs outside the task convention
  `agent/<machine_id>-<task_id>` or standalone managed workspace convention
  `agent/<machine_id>-w<workspace_id>`, deletions and non-fast-forward
  updates. The hook appends JSON audit lines
  which the hub ingests idempotently into the ledger as `git_push_accepted` /
  `git_push_rejected` events under synthetic machine `hub-git` and session
  `git:<repo>`, including parsed `machine_id` and `task_id` when the branch
  matches the convention. Existing unmanaged hooks are never overwritten.
- Self-hosted forge integration (Gitea/Forgejo API subset): configure
  `--forge-url URL`, `--forge-token TOKEN` and repeatable `--forge-repo
  NAME=OWNER/REPO` together to enable pull requests for task branches. The
  URL must be an origin (`http://` only for loopback hosts, `https://`
  otherwise), and the token is sent only as an authorization header, never
  logged or placed in URLs. `POST /api/tasks/{id}/pull-request` (optional
  JSON `title` and `body`) creates one pull request from the task branch to
  its base ref and stores the returned number, URL, title, branches and
  `state` in the task's `pull_request` snapshot; duplicate, pending-branch,
  unmapped-repo and forge failures return stable JSON errors. `POST
  /api/tasks/{id}/pull-request/refresh` syncs `open`/`closed`/`merged` state
  and records `merged_at_ms` on first observation. Task JSON always includes
  `pull_request` (`null` until created), and changes emit WebUI `task`
  notifications. The hub never merges or closes pull requests; merging stays
  a manual forge action.
- Hub-derived alerts persisted in the ledger and exposed at `GET /api/alerts`
  (active first, then resolved history, `limit` default 200 / max 500):
  `session_stuck` (active session idle past `--session-stuck-ms`, default
  300000), `heartbeat_lost` (machine heartbeat older than
  `--heartbeat-lost-ms`, default 15000, also the machine `online` threshold),
  `lease_conflict` (refused overlapping `lease_acquire`), `branch_drift`
  (`branch_progress` reporting a branch/repo other than the task's assigned
  branch, or a hub git hook rejecting `branch_convention` /
  `non_fast_forward` pushes) and `token_budget_exceeded` (cumulative reported
  `usage` tokens over `--token-budget-tokens`, default 1000000). Alert JSON
  carries `id`, `type`, `state`, `machine_id`, `session_id`, `task_id`,
  `branch`, `message`, `details`, `trigger_count`, `first_triggered_at_ms`,
  `last_triggered_at_ms` and `resolved_at_ms`. Repeated triggers update one
  active alert per `(type, dedupe_key)`; resolved alerts remain as history
  until past `--alert-retention-ms` (default 604800000, 0 disables; only
  resolved alerts with a non-null resolution time older than the window are
  deleted, and active alerts are never pruned). Alert changes are broadcast on
  maintenance sweeps (coalesced per alert) as WebUI `alert` notifications
  carrying `alert_id` and refresh the Activity panel alerts list.
- Attach mode: tasks created with `"execution_mode": "attach"` get a
  one-time attach code (returned at creation, rotatable with `POST
  /api/tasks/{task_id}/attach-code`, stored only as a hash). A worker's
  loopback `POST /attach` (`{attach_code, session_id}` plus optional
  `runtime`/`label`) forwards `attach_session`; the hub validates the code,
  capabilities and active leases, creates/updates the session row, assigns
  ownership and branch, and returns `session_attached`. The worker then
  advances the task to `running`, acquires and renews its path leases, emits
  `task_attached`, and completes the task with `done` when the session posts
  `session_shutdown`. Lease revocation or a final worker disconnect fails the
  task, and operator cancellation marks it `cancelled`. Auto-claim ignores
  attach tasks and explicit `task_claim` rejects them with `invalid_state`.
- Handoff checkpoints: `POST /api/tasks/{task_id}/checkpoint` (optional JSON
  `{"system_prompt": "..."}`) asks the task's owning worker to build a
  neutral checkpoint from the task session's retained ledger events (events
  already past `--event-retention-ms` are not exported), and `POST
  /api/checkpoints/{checkpoint_id}/import` with `{"machine_id": "..."}`
  sends the stored checkpoint to an online destination worker, which spools a
  `session_imported` event under a new `handoff-<machine>-<checkpoint>-<random>`
  session and returns its `session_id`. The neutral payload carries version,
  task id, optional system prompt, ordered messages (role, content and
  tool-call summaries), files touched, source machine and a
  `dropped_fields_note` listing runtime-specific fields dropped during
  export; source sessions and task state are never mutated. New frames
  `checkpoint_export_request` / `checkpoint_exported` and
  `checkpoint_import_request` / `checkpoint_imported` carry the exchange, and
  stored checkpoints emit a `checkpoint` WebUI notification in addition to
  appearing in `GET /api/checkpoints`.
- Service packaging and CI: `cmake --install <build-dir> --prefix <dir>`
  stages a flat per-platform directory with `agent_hubd`, `agent_worker`, the
  shared libraries they need (adjacent, with `$ORIGIN`/`@loader_path` install
  RPATH where applicable) and OS-specific service installers. Linux hub
  installation renders and registers a systemd unit; the POSIX worker
  installer selects Linux systemd (system or `--user`) or macOS launchd
  (`LaunchDaemon` or `--user` `LaunchAgent` with `ProcessType` `Background`,
  `RunAtLoad` and `KeepAlive`); the Windows PowerShell installer registers
  `agent_worker service <service-name> <working-directory>` as a native SCM
  service with automatic restart recovery and stdout/stderr logs under
  `<working-directory>\logs`. Installers support
  `--print` (POSIX) / `--dry-run` (Windows) previews and write credential
  bearing service files owner-only. `.github/workflows/ci.yml` runs a Linux,
  macOS and Windows (MinGW-w64) build/test/install matrix, with extra Linux
  ASan/UBSan, clang-tidy and repository-hygiene jobs.
- Repository hygiene: `.gitattributes` normalizes all text files to LF; a
  repository checker validates attributes, case-insensitive path collisions,
  tracked symlinks, index/working-tree EOLs and (with `--check-config`)
  LF-friendly Git settings, allowing binary exemptions only for `*.png` and
  `*.ico`. `scripts/setup-repo-hygiene.sh` sets repo-local
  `core.autocrlf=false` (plus `core.filemode=false` and `core.longpaths=true`
  on Windows) and installs a pre-commit hook; `repo_hygiene` runs in CTest
  when POSIX `sh` and `awk` are available, and a dedicated
  `linux-repo-hygiene` CI job checks a fresh Linux checkout.

## Repository hygiene

All repository text is stored and checked out with LF line endings;
`.gitattributes` applies `text=auto eol=lf` and marks binary assets. After
cloning, bootstrap local Git configuration and the pre-commit hook once:

```bash
sh scripts/setup-repo-hygiene.sh
```

This sets `core.autocrlf=false` for this repository, sets
`core.filemode=false` and `core.longpaths=true` on Windows
(Git Bash/MSYS/Cygwin), and installs `.githooks/pre-commit` as
`.git/hooks/pre-commit` with an executable bit so the repo does not rely on
tracked executable bits. The hook runs
`scripts/check-repo-hygiene.sh --check-config` before each commit. The setup
script and checker require POSIX `sh`, `git` and `awk`. Existing clones that
previously checked out CRLF line endings should save local changes, delete the
affected tracked files, and restore them with `git checkout -- <paths>` so
they are written with LF. The checker verifies:

- `.gitattributes` forces LF text and has no `eol=crlf` overrides; binary
  exemptions (`binary` or `-text`) are permitted only for `*.png`/`*.ico`;
- no tracked path prefixes (files or directories) collide when ASCII
  lowercased;
- no tracked symlinks (`120000` index mode);
- every tracked text file is LF in both the index and working tree;
- `core.autocrlf=false`, plus `core.filemode=false` and
  `core.longpaths=true` on Windows when `--check-config` is passed.

`sh scripts/check-repo-hygiene.sh` runs the file checks alone. When POSIX
`sh` and `awk` are available, the `repo_hygiene` CTest case runs
`sh tests/repo_hygiene_test.sh`, which exercises the checker against
temporary repositories (including failure cases) and the current checkout.
CI also has a lightweight `linux-repo-hygiene` job that bootstraps with the
setup script and runs the check on a fresh Linux checkout as the arbiter for
case and CRLF problems.

## Build and test

Prerequisites:

- CMake >= 3.29, Ninja, Git
- Node.js 22+ with npm (builds and embeds the `web/` console assets)
- vcpkg with `VCPKG_ROOT` set and `vcpkg` on `PATH`
- C++20 compiler (GCC 13+, Clang 16+, MSVC 19.4+; validated so far on
  MinGW-w64 GCC 16.2)

```bash
# Linux / macOS
export VCPKG_ROOT=/path/to/vcpkg
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

```bash
# Windows (MinGW-w64, static triplet)
export VCPKG_ROOT=D:/vcpkg
export PATH="/d/vcpkg:$PATH"
cmake --preset mingw-debug
cmake --build --preset mingw-debug
ctest --preset mingw-debug
```

Other presets: `release` / `mingw-release`, and `asan` (GCC/Clang with
AddressSanitizer + UndefinedBehaviorSanitizer). Dependencies come from the
vcpkg manifest (`vcpkg.json`); SQLite is vendored under `third_party/sqlite`.

## Packaging and service installation

`cmake --install` produces the per-platform package directory with the
executables, required shared libraries and the service installers:

```bash
# Linux / macOS
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
cmake --install build/release --prefix dist/linux-x64  # or dist/macos

# Windows (MinGW-w64, static triplet)
cmake --preset mingw-release
cmake --build --preset mingw-release
ctest --preset mingw-release --output-on-failure
cmake --install build/mingw-release --prefix dist/windows-x64
```

The Linux hub installs as a systemd unit, and the worker installs with one
command per OS (arguments after the installer options are passed to the
binary; the POSIX worker installer adds `run`, the Windows installer adds
`service <service-name> <working-directory>`):

```bash
# Linux hub (systemd, system unit)
sudo ./dist/linux-x64/install-hub-service.sh \
  --bind 127.0.0.1 --port 8787 --db /var/lib/agent-hub/hub.sqlite3 \
  --operator-token change-me --worker-token machine-a=worker-secret-a

# Linux worker (systemd; add --user for a user unit)
sudo ./dist/linux-x64/install-worker-service.sh \
  --hub-url ws://127.0.0.1:8787/ws/worker \
  --machine-id machine-a --token worker-secret-a \
  --spool /var/lib/agent-hub/worker.spool \
  --ingest-token local-hook-secret

# macOS worker (launchd LaunchDaemon; add --user for a LaunchAgent)
sudo ./dist/macos/install-worker-service.sh \
  --hub-url ws://127.0.0.1:8787/ws/worker \
  --machine-id machine-a --token worker-secret-a \
  --spool /var/lib/agent-hub/worker.spool \
  --ingest-token local-hook-secret

# Windows worker (PowerShell, native Windows service)
.\dist\windows-x64\install-worker-service.ps1 `
  --hub-url ws://127.0.0.1:8787/ws/worker `
  --machine-id machine-a --token worker-secret-a `
  --spool C:\ProgramData\AgentHub\worker.spool `
  --ingest-token local-hook-secret
```

Installer options include `--binary PATH`, `--service-name NAME` and
`--working-dir PATH`; the POSIX worker installer also accepts `--user`
(user systemd unit or launchd LaunchAgent for workers that need logged-in
user session context). POSIX scripts support `--print` and the PowerShell
script supports `--dry-run` to print the generated unit/plist or planned
native Windows service registration without touching the host. Service
definitions contain worker tokens where the worker arguments include them
and are written owner-readable only (`0600` for POSIX unit/plist files). The
Windows installer registers a native SCM service with automatic restart
recovery (`sc.exe failure`) and no external service wrapper dependency; the
worker service entry redirects stdout/stderr to
`<working-directory>\logs\worker.out.log` and `worker.err.log`.

## Continuous integration

`.github/workflows/ci.yml` runs the same black-box, pi extension and kilocode
adapter tests on Linux, macOS and Windows (MinGW-w64 via MSYS2), installs each
platform package, and uploads it as a workflow artifact. Linux additionally
runs an ASan/UBSan build, a clang-tidy job over `src/*.cc`, and a lightweight
`linux-repo-hygiene` job that bootstraps the pre-commit hook and runs the
checker and shell self-test on a fresh Linux checkout.

## Running the hub

```bash
./build/mingw-debug/src/hub/agent_hubd.exe \
  --bind 127.0.0.1 --port 8787 --db agent_hub.sqlite3 \
  --operator-token change-me \
  --worker-token machine-a=worker-secret-a \
  --worker-token machine-b=worker-secret-b
```

Options: `--bind` (loopback or Tailscale address only; other addresses are
refused), `--port`, `--db`, `--operator-token` (required), `--worker-token
MACHINE_ID=TOKEN` (repeatable, at least one required), `--tls-cert PATH` and
`--tls-key PATH` (PEM certificate chain and private key; provide both or
neither), `--gate-ttl-ms N` (undecided gate lifetime, default 300000,
maximum 24 hours), `--session-stuck-ms N` (stuck-session alert threshold,
default 300000, range 1..86400000), `--heartbeat-lost-ms N` (heartbeat-lost
alert and offline threshold, default 15000, range 1..86400000),
`--token-budget-tokens N` (reported per-session token budget alert threshold,
default 1000000, range 1..1000000000000), `--event-retention-ms N` (delete
ledger events older than N milliseconds, default 604800000 (7 days), range
0..31536000000, 0 disables), `--message-retention-ms N` (delete consumed
agent messages whose consumption time is older than N milliseconds, default
604800000 (7 days), range 0..31536000000, 0 disables), `--alert-retention-ms N`
(delete resolved alerts whose resolution time is older than N milliseconds,
default 604800000 (7 days), range 0..31536000000, 0 disables; active alerts
are never pruned), `--session-item-retention-ms N` (delete items of terminal
managed sessions older than N milliseconds, default 2592000000 (30 days),
range 0..31536000000, 0 disables; live sessions are never pruned),
`--git-repo NAME=PATH` (bare
repository whose managed `pre-receive` hook enforces push policy; repeatable),
`--protected-branch NAME` (repeatable, defaults to `main` and `master`),
`--forge-url URL`, `--forge-token TOKEN` and repeatable `--forge-repo
NAME=OWNER/REPO` (forge pull requests; all three required together, omitting
all disables the feature), `-h` / `--help`. With both TLS options the same listener serves HTTPS and
WSS; without them it serves plain HTTP/WS for local development.

The v2 console at `/` (or `/console`) provides authenticated Sessions, Tasks,
Machines, Approvals, Activity/Audit, Alerts, Leases, Messages, Checkpoints and
Pi Web history pages. Pi Web history is lazy and read-only as a browser: the worker reads its
local `pi-web-session-index.json` and `sessions/**.jsonl` on demand when
started with `--pi-web-dir`; the hub stores nothing and proxies bounded list
and reverse-paginated message reads (`GET /api/history/sessions` and `GET
/api/history/sessions/{id}/messages`). `Resume in Hub` explicitly hands a
stopped history session to a managed ACP runtime via `session/load`, which
then appends new turns to that Pi transcript in a managed workspace. The console serves its CSS inline and
splits JavaScript into parallel module chunks; JS/CSS and JSON API responses
are gzip-compressed when `Accept-Encoding: gzip` is sent. Versioned static URLs
are cached immutably, while unversioned assets carry ETags and answer
conditional requests with 304 Not Modified. Activity accepts free-text search and
machine/session/task filters backed by the hub's FTS index and a live event
tail; Alerts support state, type, machine/session keyword filters with
`View session` / `View task` navigation; Messages supports operator sends
plus filters and delivery timestamps; Checkpoints supports task export and
destination-machine import.

Open `http://127.0.0.1:8787/`, sign in with the operator token, and watch
connected machines and live events arrive.

## Running the worker

```bash
./build/mingw-debug/src/worker/agent_worker.exe run \
  --hub-url ws://127.0.0.1:8787/ws/worker \
  --machine-id machine-a --token worker-secret-a \
  --spool agent_worker.spool \
  --ingest-bind 127.0.0.1 --ingest-port 8788 \
  --ingest-token local-hook-secret \
  --capability os:windows --capability shell:pwsh
```

`run` starts the loopback ingestion endpoint and reconnects to the hub with
exponential backoff until interrupted. `once` performs a single registration,
drains pending spooled events and exits. On Windows, `agent_worker service
<service-name> <working-directory> <run options>` runs the same loop as a
native Windows service managed by the Service Control Manager and appends
stdout/stderr to `<working-directory>\logs\worker.out.log` and
`worker.err.log`. Use `agent_worker --help` for all
options including heartbeat and reconnect intervals, the spool size cap and
`--pi-web-dir PATH` (Pi Web agent directory containing
`pi-web-session-index.json` and `sessions/`; enables read-only, on-demand
Pi Web history browsing for this machine; empty or unset disables it).
`--hub-url` accepts `ws://` for local loopback development or `wss://` for
TLS. A `wss://` URL requires `--ca-bundle PATH`, a PEM CA bundle used to
verify the hub with hostname verification on; `--ca-bundle` is rejected with
`ws://`.

To execute claimed tasks in `run` mode, configure a runtime command and the
repositories it may check out:

```bash
./build/mingw-debug/src/worker/agent_worker.exe run \
  --hub-url ws://127.0.0.1:8787/ws/worker \
  --machine-id machine-a --token worker-secret-a \
  --spool agent_worker.spool \
  --ingest-bind 127.0.0.1 --ingest-port 8788 \
  --ingest-token local-hook-secret \
  --capability os:windows --capability shell:pwsh \
  --runtime-command C:/tools/agent-runtime.exe \
  --runtime-arg --task --runtime-arg {task_id} \
  --repo demo=C:/src/demo \
  --worktree-root C:/worktrees \
  --git-command git \
  --protected-branch main --protected-branch master \
  --network-allowlist api.example.com \
  --push-remote origin \
  --git-ssh-command C:/Windows/System32/OpenSSH/ssh.exe \
  --git-ssh-key C:/keys/machine-a_deploy_key \
  --branch-report-ms 2000 \
  --task-timeout-ms 300000 --lease-ttl-ms 30000
```

Task runtime argv templates expand `{task_id}`, `{repo}`, `{branch}`,
`{base_ref}`, `{title}`, `{goal}`, `{worktree}`, `{session_id}` and
`{machine_id}`; the child also receives matching `AGENT_HUB_*` environment
variables and runs with the task worktree as its working directory. The
worker renews path leases while worktree preparation, gate waits and runtime
execution are in progress. While the runtime runs, the worker polls the task
branch HEAD at `--branch-report-ms` and emits `branch_progress` events when
it changes (and once at completion). With `--push-remote NAME`, a successful
runtime is followed by a git push of the task branch and a `branch_pushed`
event; a failed push emits `branch_push_failed` and fails the task with
reason `push_failed`. `--git-ssh-command PATH` (must be absolute) and
`--git-ssh-key PATH` (must be absolute) add an explicit `core.sshCommand`
with the deploy key and `IdentitiesOnly=yes` to the push without using an
agent or credential helper, and must be provided together with
`--push-remote`. An SSH push remote is rejected unless both SSH flags are
set; local/file remotes push without them. Other options:
`--repo NAME=PATH` (repeatable), `--runtime-arg VALUE` (repeatable),
`--worktree-root PATH`, `--git-command PATH`, `--task-poll-ms N`,
`--task-request-timeout-ms N`, `--protected-branch NAME` (repeatable), and
`--network-allowlist HOST` (repeatable; exact host or `*.suffix` wildcard).
Managed ACP sessions are configured with `--acp-runtime NAME=COMMAND` and
`--acp-runtime-arg NAME=VALUE` (repeatable; commands resolve to an executable
at startup and are advertised to the hub in `hello`).
Each configured `--repo` adds a `repo:<name>` token to the worker's hello
capabilities for auto-claim eligibility. Shell argv operations also require
the task to declare the matching `shell:*` capability and use an explicit
command option.

Local hooks submit events to the loopback endpoint:

```bash
curl -X POST http://127.0.0.1:8788/events \
  -H "Authorization: Bearer local-hook-secret" \
  -H "Content-Type: application/json" \
  -d '{"session_id":"session-1","event_type":"tool_call","payload":{"tool":"read"}}'
```

Agent-to-agent messages use the same loopback ingestion endpoint and bearer
token. The source session and target session are addressed explicitly; the
body is limited to 65536 bytes, and the target machine must have registered
with the hub at least once:

```bash
curl -X POST http://127.0.0.1:8788/messages \
  -H 'Authorization: Bearer local-hook-secret' \
  -H 'Content-Type: application/json' \
  -d '{"session_id":"source-session","target_machine_id":"machine-b","target_session_id":"target-session","body":"please review branch agent/machine-a-7"}'
```

The response contains the queued record (`{ok, message}`); the hub pushes it
to the target worker, which spools an `agent_message` event under the target
session so normal replay and acknowledgement deliver it. The hub marks the
message delivered only when the target session's event is accepted; queued
messages for an offline machine are pushed after its next `hello`.

Operators can also send a message from the authenticated hub API or WebUI
without a worker loopback token. The sender is recorded as `hub/operator`;
no synthetic sender machine or session row is created, and Pi inbox injection
labels it as coming from `hub/operator`:

```bash
curl -X POST http://127.0.0.1:8787/api/messages \
  -H "Cookie: agent_hub_session=<cookie>" \
  -H 'Content-Type: application/json' \
  -d '{"target_machine_id":"machine-b","target_session_id":"target-session","body":"please review the pull request"}'
```

The response is `{ok, message}` with the queued record (body at most 65536
bytes). Malformed JSON returns `400 invalid_json`, other field validation
errors return `400 invalid_request`, an unknown target machine returns `404
machine_not_found`, and missing/invalid operator authentication returns
`401 unauthorized`.

Delivered messages can be fetched and explicitly consumed through the same
loopback endpoint and bearer token:

```bash
curl 'http://127.0.0.1:8788/inbox?session_id=target-session' \
  -H 'Authorization: Bearer local-hook-secret'
curl -X POST http://127.0.0.1:8788/inbox/ack \
  -H 'Authorization: Bearer local-hook-secret' \
  -H 'Content-Type: application/json' \
  -d '{"session_id":"target-session","message_id":1}'
```

The inbox returns up to 100 delivered unconsumed messages in id order;
acknowledging marks the message `consumed` with a timestamp, is idempotent,
and returns the consumed record (`{ok, message}`). Messages that are still
queued cannot be consumed (`409 invalid_state`), and acknowledgements for
another session or unknown id return `404 message_not_found`. Consumed
messages whose consumption time is older than `--message-retention-ms`
(default 604800000, `0` disables) are deleted by maintenance sweeps; queued
and delivered unconsumed messages are never pruned. The Kilocode VS Code
adapter uses these same loopback endpoints: `Agent Hub: Send Message` posts
to `/messages`, and `Agent Hub: Inbox` copies a selected message body to the
clipboard before acknowledging it through `/inbox/ack`.

## Managed runtime deployment notes

- ACP runtime commands are configured as explicit executable paths plus argv
  arrays on the worker (`--acp-runtime NAME=COMMAND` and repeatable
  `--acp-runtime-arg NAME=VALUE`); they are never executed through a shell and
  provider credentials stay in the worker environment or runtime configuration.
  The hub stores only opaque repository/runtime descriptors and never receives
  executable paths, argv or credentials.
- Managed agents run under the same OS account as the worker. Per-session Git
  worktrees and workspace-relative path checks isolate concurrent work and
  reject path escapes, but they are **not a sandbox**: run the worker under a
  dedicated OS account and apply host-level filesystem, network or container
  isolation appropriate to the threat model.
- Managed ACP runtimes inherit the machine's Pi profile. To avoid duplicate
  observation ingestion, disable the Agent Hub Pi extension used for
  external/attach observation in the profile used by managed runtimes (or do
  not export `AGENT_HUB_INGEST_URL` /
  `AGENT_HUB_INGEST_TOKEN` into that environment) and do not assume a clean
  default profile. Configure quiet startup where the adapter supports it so
  startup prelude text does not pollute conversation items.
- A stopped or crashed worker connection marks its live managed sessions
  `lost` and active tasks `failed`; the worker cancels/stops its ACP child
  process tree on graceful shutdown, writes final turn items to its durable
  item outbox (next to the event spool) and replays unacknowledged item upserts
  after reconnect. A hub restart similarly marks live sessions lost; the
  worker reconnects and replays pending items against the existing session
  records. Prune terminal-session items with `--session-item-retention-ms`
  (default 30 days, `0` disables); active sessions are never pruned.
- The v2 console is served at `/` and `/console`; the retired v1 Web page and
  its `/app.js` and `/app.css` routes return 404. Existing JSON
  operator APIs, worker ingestion endpoints and Pi/Kilocode loopback
  integrations are unchanged by the console migration.

## Real Pi ACP compatibility smoke

`scripts/real_pi_acp_smoke.mjs` is an explicit, non-CI compatibility check for
the pinned `pi-acp` adapter and a configured local Pi profile. It drives ACP v1
over stdio JSON-RPC through `initialize`, `session/new`, a streamed prompt,
`session/cancel` and `session/close`, and reports negotiated agent info, stream
counts, stop reasons and clean exit. It never prints credentials, strips
`AGENT_HUB_INGEST_URL` / `AGENT_HUB_INGEST_TOKEN` / `AGENT_HUB_SESSION_ID` from
the adapter environment to avoid duplicate observation ingestion, and uses a
temporary workspace unless `--workspace PATH` is supplied.

```bash
# Install the pinned adapter in a temporary directory, then run the smoke.
adapter_dir="${TMPDIR:-/tmp}/pi-acp-smoke"
npm --prefix "$adapter_dir" install --no-save pi-acp@0.0.36
node scripts/real_pi_acp_smoke.mjs   --adapter-entry "$adapter_dir/node_modules/pi-acp/dist/index.js"   --require-cancel
```

The script exits non-zero on handshake/protocol errors, request timeouts,
missing streamed text, a non-`cancelled` cancel result when
`--require-cancel` is set, or a non-zero adapter exit after `session/close`.
Use `--verbose` to print truncated streamed text samples and
`--keep-workspace` to inspect the temporary workspace. The real Pi run needs a
local Pi profile and model access, so it is intentionally not a CI gate; the
`real_pi_smoke_script` CTest case only exercises the smoke script itself
against `tests/fake_acp_agent.mjs` when Node is available. The script was also
run explicitly on 2026-12-25 against a Windows host with Pi 1.10.0 and
`pi-acp` 0.0.36: handshake, streaming, cancellation and clean close all
matched the M0 observations (see `.scratch/agent-hub/m0-poc-report.md`).

## Pi extension

Install `integrations/pi/` as a local pi package from the repository root:

```bash
pi install ./integrations/pi
```

Alternatively copy the whole folder into `~/.pi/agent/extensions/` or a
project's `.pi/extensions/`; copying only `agent-hub.ts` still works for the
CLI, but the Pi Web `/agent-hub` card needs `package.json` and
`web/agent-hub-card.ts` beside it. Then point the extension at a running
worker:

```bash
export AGENT_HUB_INGEST_URL=http://127.0.0.1:8788
export AGENT_HUB_INGEST_TOKEN=local-hook-secret
pi
```

`AGENT_HUB_INGEST_URL` must be an `http://` loopback origin (`127.0.0.0/8`,
`localhost` or `[::1]`) with no credentials, path, query or fragment; it
defaults to `http://127.0.0.1:8788`. `AGENT_HUB_INGEST_TOKEN` is required and
must match the worker's `--ingest-token`. When the token is missing, the URL
is not a loopback origin, or `fetch` is unavailable, the extension disables
reporting and shows one warning in the UI instead of affecting pi.

When a worker launches pi as a task runtime, the worker already sets
`AGENT_HUB_SESSION_ID` to the task's owning session, so all pi events attach to
that task; export `AGENT_HUB_INGEST_URL` and `AGENT_HUB_INGEST_TOKEN` in the
worker service environment to match the worker's `--ingest-bind`,
`--ingest-port` and `--ingest-token` (otherwise the runtime inherits no token
and the extension stays disabled). When pi is run manually without that
override, events use `ctx.sessionManager.getSessionId()` and the local JSONL
transcript is never read or modified.

The extension reports `session_start` (runtime `pi`, reason, local session id,
optional `label` from the pi session name and active provider/model),
`session_info_changed` (`runtime` and `label`; an empty label clears it),
`session_compact`, `agent_start`, `agent_settled`, `session_shutdown` (runtime
and reason), `tool_call` (`tool` and sanitized `arguments`), `tool_result`
(`tool`, text-only `content` with image placeholders, `is_error` and optional
`duration_ms`) and `usage` events for assistant messages, nested tool-result
usage and compaction (`runtime`, `kind`, provider/model/stop reason when known,
input/output/cache/reasoning/total tokens, cost total and context
tokens/window/percent). Lifecycle payloads omit `cwd` and session file names;
the hub uses `runtime` and `label` to populate the session row. Tool arguments
and tool result text are forwarded as runtime-provided sanitized, truncated
text and may themselves contain absolute paths. Tool arguments are depth- and
size-limited, tool result text is truncated at
8 KiB, and the queue holds at most 128 events; delivery is serialized with a
2 s per-request timeout, capped exponential retry backoff for clear
pre-delivery connection failures and explicit 5xx/408/429 responses,
drop-and-warn for permanent 4xx and ambiguous failures, and a 1.5 s flush
during `session_shutdown`. Handlers never block the agent loop, the bearer
token is only sent in the `Authorization` header and is never logged. While a
session is active the extension polls `GET /inbox?session_id=...` every
500 ms; each delivered message is injected once with `pi.sendMessage` as a
displayed `agent-hub-message` custom message (steer, trigger a turn), then
acknowledged with `POST /inbox/ack`. Failed acknowledgements retry on later
polls without re-injecting, and inbox failures never block the agent loop.

### Pi Web panel

Run `/agent-hub` in an interactive pi session. In the Pi CLI the command
opens a plain terminal panel that shows status, worker origin, session id,
recent inbound messages and send status; press `q` or Esc to close. In Pi Web
the same command claims a right-panel web card (`pi-web/v1/claim-ui`) that
shows the same state and adds a form to send a message to another session:

- Target machine, target session and message body are required; the extension
  validates them and posts `{session_id, target_machine_id,
  target_session_id, body}` to the worker loopback `/messages` endpoint with a
  2 s timeout.
- Recent inbound messages injected by the inbox consumer (up to 20, body
  truncated to 500 characters) are listed newest first with sender and time.
- When `AGENT_HUB_INGEST_TOKEN` is missing or the URL is not a loopback origin,
  the panel opens disabled and shows the reason instead of sending.
- The web card is self-contained with no imports and no network access; all
  network calls stay in the pi extension, the bearer token never appears in
  the card's props or UI text, and the card follows Pi Web theme variables.

## Kilocode VS Code adapter

`integrations/kilocode/` is a plain VS Code extension (no build step) that
acts as a thin operator-invoked bridge for a kilocode session running in VS
Code or Remote-SSH. It never reads kilocode's internal storage or controls
its process. Copy the folder into the VS Code extensions directory of the
machine running the extension host (on Remote-SSH that is the remote host),
for example `~/.vscode/extensions/agent-hub-kilocode-0.1.0` (on Windows
`%USERPROFILE%\.vscode\extensions\agent-hub-kilocode-0.1.0`), or launch VS
Code with `--extensionDevelopmentPath=/path/to/integrations/kilocode` and
reload. Its commands are:

- **Agent Hub: Set Ingest Token** stores the worker ingest token in VS Code
  SecretStorage; leaving the input empty clears it. The token is also read
  from `AGENT_HUB_INGEST_TOKEN`; it is never stored in settings.
- **Agent Hub: Attach Session** prompts for a session id the first time (then
  remembers it in workspace state) and a password-masked attach code, and
  calls the worker loopback `POST /attach` with `{attach_code, session_id,
  runtime, label}`. The worker binds the session to the pending attach task,
  records the session row with runtime `kilocode` by default, and the task
  branch is `agent/<machine_id>-<task_id>`.
- **Agent Hub: Report Task Summary** prompts for a summary (1..16384
  characters) and posts `{session_id, event_type: "task_summary", payload:
  {runtime, summary, label?}}` to loopback `/events`, so the summary appears
  in the hub's session timeline and full-text search.
- **Agent Hub: Send Message** prompts for a target machine id, target session
  id and message body (UTF-8 at most 65536 bytes), then posts
  `{session_id, target_machine_id, target_session_id, body}` to loopback
  `/messages` using the current session id as the sender.
- **Agent Hub: Inbox** fetches delivered unconsumed messages from loopback
  `GET /inbox?session_id=...`. With no messages it shows an informational
  notification; otherwise it opens a Quick Pick with sender, time and a
  body preview (up to 500 characters). Selecting a message copies its full
  body to the VS Code clipboard and only then acknowledges it through
  `POST /inbox/ack`; cancelling leaves it delivered and unconsumed.

While the base URL, token and session id are configured, a status bar item
polls the inbox at `agentHub.inboxPollMs` (default 5000 ms, minimum 250 ms,
`0` disables background polling), shows `Agent Hub: N messages` or
`Agent Hub: inbox` when empty, switches to `Agent Hub: offline` with the
latest error in its tooltip when polling fails, and opens the inbox when
clicked.

Settings (`agentHub.ingestUrl` default `http://127.0.0.1:8788`,
`agentHub.sessionId`, `agentHub.runtime` default `kilocode`, `agentHub.label`
default the workspace folder name, `agentHub.inboxPollMs` default 5000) can be
overridden with `AGENT_HUB_INGEST_URL`, `AGENT_HUB_SESSION_ID`,
`AGENT_HUB_LABEL` and `AGENT_HUB_INGEST_TOKEN`. The ingest URL must be an
`http://` loopback origin (`127.0.0.0/8`, `localhost` or `[::1]`) with no
credentials, path, query or fragment. Every loopback request uses
`Authorization: Bearer <token>` with a 2 s timeout and surfaces failures as
VS Code error notifications without logging the token. The adapter never
forwards arbitrary transcript events.

## Repository layout

- `.github/workflows/ci.yml` - Linux/macOS/Windows CI matrix, ASan/UBSan,
  clang-tidy and repository-hygiene jobs.
- `.githooks/` - pre-commit hook copied and made executable by the setup
  script.
- `packaging/` - OS service installers for systemd, launchd and Windows SCM.
- `scripts/` - repository hygiene checker, setup script and the explicit
  real Pi ACP compatibility smoke (`real_pi_acp_smoke.mjs`).
- `integrations/pi/` – pi package with the extension that forwards session
  lifecycle, tool and usage events to the worker loopback endpoint, consumes
  the session's agent message inbox, and provides the `/agent-hub` terminal
  panel and Pi Web card.
- `integrations/kilocode/` – thin VS Code extension for operator-invoked
  attach-task binding, task-summary reporting, agent message sending and
  inbox review/consumption.
- `src/common/` – logging, crypto helpers (SHA-256, RNG, constant-time
  compare), clock, path-glob validation/overlap, Boost exception
  termination hooks.
- `src/protocol/` – shared protocol constants, JSON message parsing and
  frame builders.
- `src/hub/` – hub executable, HTTP/WebSocket server, SQLite wrapper, ledger
  store, forge pull-request client, managed git hooks/audit ingestion and the
  embedded v2 console assets (`web_assets.cc` embeds `web/`; `src/hub/web/`
  retains the retired v1 sources for reference only and is not built).
- `web/` – Preact (React-compatible) + Vite + Tailwind TypeScript console
  source, built into the hub as the `/` and `/console` WebUI (`package.json`,
  `package-lock.json` and `src/`).
- `src/worker/` – worker executable, outbound WebSocket client, heartbeat and
  reconnect manager, durable event spool, loopback ingestion endpoint, task
  execution loop, process executor, git worktree manager, gate policy and the
  lazy Pi Web history reader (`pi_web_history.*`).
- `third_party/sqlite/` – vendored SQLite amalgamation (3.55.0).
- `tests/` – process-level black-box suite: spawns the real hub and worker
  binaries and drives them through the public HTTP/WS protocol, including the
  deterministic Node ACP runtime fixture (`tests/fake_acp_agent.mjs`) when
  Node is available.
- `cmake/embed_asset.cmake` – build-time generator that turns WebUI assets
  into C++ include snippets compiled by `src/hub/web_assets.cc`.
- `.scratch/agent-hub/spec.md` – product spec for the project.

## Conventions

C++20 with Google C++ Style (`.clang-format`, `.clang-tidy`), exceptions and
RTTI disabled, error codes for fallible operations, all repository text stored
with LF line endings. Run `sh scripts/setup-repo-hygiene.sh` after cloning; the
`repo_hygiene` CTest case (when POSIX `sh` and `awk` are available) and
pre-commit hook enforce the hygiene contract. See `AGENTS.md` for build/test
commands that changes must be verified against.
