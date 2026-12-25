# Agent Hub v2 — M0 and MVP PRD

Status: ready-for-agent

> Integration terminology (post-M5): the three supported integration paths are
> first-class: ACP managed sessions, CLI launch, and external/attach
> integrations (see [integration-architecture.md](integration-architecture.md)).
> Earlier drafts called the Pi/Kilocode external/attach path "legacy
> observation"; that label was a historical misnomer, not a deprecation. Only
> the retired v1 Web page and assets are legacy. Loopback ingest, attach,
> messages/inbox and observed/attached sessions remain supported and must not
> be removed.

## Problem Statement

The owner runs coding agents on several personal machines connected by
Tailscale. The v1 hub gives a single operator view of observed sessions,
machines, tasks, leases, gates, alerts and checkpoints, but it cannot act as
the primary console for an agent:

- the operator still has to switch to a separate local UI to start, watch and
  steer an agent conversation;
- full conversations live only in each runtime's local transcript and cannot
  be browsed or searched from the hub;
- the hub has no way to inspect files or diffs in the workspace an agent is
  changing;
- tasks exist as a backend queue only; there is no task board connecting a
  task to its conversation, workspace, approvals and result;
- adding another agent runtime means inventing another ad hoc hook instead of
  using a standard agent protocol.

The owner wants a self-hosted control console where every managed agent
session runs on a worker, all session activity and files are visible through
one browser UI, and tasks can be driven from a board without SSHing into each
machine or letting the browser connect directly to workers.

## Solution

Extend the existing hub/worker architecture with a standard ACP-hosted runtime
layer and a new WebUI while keeping the worker-outbound WebSocket model,
SQLite ledger, authentication and existing coordination primitives.

- The hub remains the single operator control plane and owns the ledger:
  machines, repositories and runtime descriptors, workspaces, sessions,
  persisted conversation items, tasks, leases, gates, alerts, checkpoints and
  messages. It never accepts inbound connections from workers or the browser
  and only binds to loopback or Tailscale addresses.
- Each worker hosts ACP agent processes over stdio. A managed session is
  created by the hub, gets one isolated Git worktree workspace on the worker,
  and is driven through an ACP protocol subset: initialise, create session,
  send a prompt, stream updates, cancel a turn and close.
- The browser talks only to the hub over HTTP and one UI WebSocket. It renders
  managed session conversations from persisted items plus live deltas, shows a
  read-only file tree and diff for the session's workspace, and includes a
  task board that links tasks to sessions, approvals and files.
- The external/attach integration path (Pi extension and Kilocode attach
  mode) stays available and read-only; it is not the primary managed control
  path. Observed sessions and managed sessions are distinguishable in the
  ledger.

M0 proves the ACP path with a real Pi runtime, freezes the contracts below,
and provides a deterministic fake ACP agent for automated tests. M1 builds the
first end-to-end managed-session vertical slice; M2 adds read-only files and
workspace lifecycle; M3 adds the task board and task-to-session integration;
M4 migrates the remaining panels and approval UX; M5 hardens and packages the
result.

## User Stories

1. As an operator, I want one self-hosted web console for machines, sessions,
   tasks and files, so that I do not need SSH or a separate local UI on each
   machine to supervise coding agents.
2. As an operator, I want managed sessions to run on a worker rather than in
   the browser, so that credentials and runtime processes stay on the machine
   that owns the code.
3. As an operator, I want to choose a machine, repository, base ref and
   configured runtime when creating a session, so that the session starts in
   the right place with an agent I have installed.
4. As an operator, I want each managed session to get its own Git worktree and
   branch, so that concurrent sessions and tasks never overwrite each other or
   my uncommitted work.
5. As an operator, I want to see the worktree branch, base ref and workspace
   state for every session, so that I know what code it is allowed to change.
6. As an operator, I want to send a prompt from the session page, so that I can
   start or continue work without opening a terminal.
7. As an operator, I want assistant text to stream into the conversation as it
   is produced, so that I can follow progress without waiting for a whole turn
   to finish.
8. As an operator, I want assistant reasoning, tool calls, tool call updates,
   usage updates and session status visible as distinct conversation items, so
   that I can understand what the agent is doing.
9. As an operator, I want tool call updates to replace or refine the same
   conversation item, so that a pending tool call does not appear as several
   duplicate cards.
10. As an operator, I want to cancel a running turn, so that a stuck or
    unwanted agent action stops promptly.
11. As an operator, I want to see the final stop reason of each turn, so that I
    can distinguish completion, cancellation and failure.
12. As an operator, I want to close a managed session without deleting its
    history or worktree, so that I can review its changes later.
13. As an operator, I want conversation history persisted in the hub and
    paginated, so that restarting the hub or browser does not lose what I saw.
14. As an operator, I want live deltas to be transient and recoverable from
    persisted items, so that a dropped WebSocket does not corrupt history.
15. As an operator, I want a session that lost its worker to remain visible
    with its transcript and a clear lost state, so that I am not misled into
    thinking the agent is still running.
16. As an operator, I want to see which sessions are observed-only and which
    are managed, so that I know whether a session can accept prompts and
    control commands.
17. As an operator, I want to browse a managed session's worktree files
    read-only, so that I can inspect code without leaving the console.
18. As an operator, I want to view text files with size, encoding and binary
    handling, so that large or binary files do not break the UI.
19. As an operator, I want to see git status and diff for a managed session's
    workspace, so that I can review changes before deciding what to do next.
20. As an operator, I want file access confined to the session's workspace
    root, so that path traversal or escaping symlinks cannot expose unrelated
    host files.
21. As an operator, I want all file requests relayed through the hub to the
    owning worker, so that the browser still needs only one authenticated
    endpoint.
22. As an operator, I want the task board to show tasks in lifecycle columns,
    so that I can see what is queued, running, waiting for approval, finished
    or failed at a glance.
23. As an operator, I want to create and cancel tasks from the board, so that
    the board is not merely a read-only report.
24. As an operator, I want tasks to link to their managed session, branch,
    worktree, alerts and approvals, so that a task card is an entry point to
    everything about that work.
25. As an operator, I want launching a task to use the same managed runtime and
    workspace model as a chat session, so that one mechanism owns process and
    worktree lifecycle.
26. As an operator, I want pending approvals to appear in one place and block
    only the session or task that requested them, so that risky extension or
    tool actions require a human decision and time out safely.
27. As an operator, I want machines to advertise available repositories and
    runtimes, so that session creation can explain why a machine is not a
    valid target instead of failing later.
28. As an operator, I want a clear error when a machine, repository or runtime
    is offline, unavailable or unconfigured, so that I can fix the worker
    locally.
29. As an operator, I want the new console to include the existing machine,
    alerts, messages, leases and gate visibility over time, so that I do not
    lose operational history when the v1 page is replaced.
30. As an operator, I want deep links to sessions, tasks and workspace files,
    so that I can bookmark or share a specific place in the console.
31. As a worker, I want to register the repositories and ACP runtimes I can
    host without sending repository absolute paths or credentials to the hub,
    so that secrets and host layout remain local.
32. As a worker, I want to create a worktree and branch for a hub-allocated
    workspace, so that the hub only needs an opaque workspace identifier and
    repo-relative paths.
33. As a worker, I want to launch a long-lived ACP process with bidirectional
    stdio, so that streaming and cancellation work without capturing a process
    only after it exits.
34. As a worker, I want to manage multiple managed sessions with bounded
    resources and reliable process-tree cleanup, so that one crashed or stuck
    agent cannot take down the worker or leave orphan processes.
35. As a worker, I want to spool unacknowledged conversation items separately
    from audit events, so that a hub outage neither loses final transcript
    items nor mixes retention rules.
36. As a worker, I want to stream ephemeral deltas and retry durable item
    upserts idempotently after reconnect, so that reconnects do not create
    duplicate messages or tool calls.
37. As a worker, I want to advertise only runtimes that are actually installed
    and configured, so that the hub does not dispatch a session it cannot
    start.
38. As a worker, I want runtime configuration to use explicit argv arrays and
    never a shell string, so that commands behave consistently across Windows,
    Linux and macOS.
39. As an owner, I want model and provider credentials to stay on the worker,
    so that the hub database and browser never hold agent credentials.
40. As an owner, I want managed agents to run under a documented OS account and
    threat model, so that worktree path checks are not mistaken for a sandbox.
41. As a maintainer, I want protocol version 2 with explicit capability
    negotiation and a clean rejection of old workers, so that new runtime
    frames do not corrupt v1 implementations.
42. As a maintainer, I want external/attach observation ingestion, task
    attachment and agent messaging to keep working through their existing
    loopback endpoints,
    so that deploying v2 does not break current Pi or Kilocode use.
43. As a maintainer, I want a deterministic fake ACP agent that exercises
    streaming, tool updates, cancellation, permission requests and errors, so
    that CI tests managed sessions without network access or model accounts.
44. As a maintainer, I want the hub and worker tested through the public
    protocol seam with the fake ACP agent and real binaries, so that tests
    assert observable behavior instead of internal classes.
45. As a maintainer, I want the real Pi ACP compatibility smoke test run
    explicitly when a local Pi installation is available, so that third-party
    adapter drift is discovered without making CI depend on credentials.
46. As a maintainer, I want the hub WebUI built from a typed frontend source
    tree into embedded assets, so that the UI can be modern and interactive
    without requiring Node at runtime or reading files from disk by request
    path.
47. As a maintainer, I want the old static WebUI replaced only after the new
    shell serves sessions, tasks, files and existing machine/approval views, so
    that operators keep a working console during the migration.
48. As a maintainer, I want workspace and conversation data covered by explicit
    retention and size limits, so that SQLite and worker disks do not grow
    without bound.
49. As a maintainer, I want a graceful shutdown to cancel active prompts,
    stop ACP child trees, flush durable items and drain database work, so that
    restarts leave a consistent ledger.
50. As a maintainer, I want the milestone acceptance criteria and open
    contracts recorded in the repository, so that implementation and review
    share the same vocabulary.

## Implementation Decisions

### Vocabulary

- **Managed session**: a session whose ACP runtime process and worktree are
  owned by a worker and controlled through hub APIs.
- **Observed session**: a session created from Pi/Kilocode external/attach
  ingestion or attach tasks; it is read-only and cannot receive ACP control
  commands.
- **Workspace**: one hub-visible record for a worker-local working directory
  isolated as a Git worktree. The hub stores an opaque identifier, repo name,
  base ref, branch and lifecycle state; it never stores the host absolute path.
- **Turn**: one user prompt sent to a managed session and its streamed
  response ending with a stop reason.
- **Session item**: a persisted, ordered conversation record (user message,
  assistant message, reasoning, tool call, usage, error or turn end).
- **Delta**: an ephemeral streaming fragment associated with an item; deltas
  are pushed live but are not persisted.
- **Runtime descriptor**: worker-advertised configured ACP runtime name,
  protocol version and availability, plus optional agent/version info observed
  when a session initializes. It never contains the executable path, argv or
  environment.
- **Repository descriptor**: worker-advertised repository name and default
  base ref derived from the repository's current HEAD when not otherwise
  configured; the path stays in worker configuration.

### Workspaces and worktrees

- Every writable managed session must run in its own Git worktree. Directly
  running a managed session in a shared repository working tree is not a
  supported mode.
- Non-Git directories cannot host managed sessions. The hub/worker returns a
  clear error rather than silently falling back to a shared directory.
- Hub allocates a workspace record before dispatching creation. Worker creates
  the worktree under its configured worktree root and reports branch and head
  commit; the worktree path is derived locally and never sent to the hub.
- Branch conventions remain compatible with the existing Git hooks:
  task workspaces use the existing task branch convention, and standalone
  managed-session workspaces use `agent/<machine_id>-w<workspace_id>`.
  Repository hooks must accept both and reject all other branch names.
- A task launch creates or reuses one workspace for the task and its managed
  session. M1 implements standalone managed sessions through the new runtime
  manager; M3 migrates task launch to that same manager while keeping the old
  launch/attach modes working until parity is verified.
- Closing a managed session stops its runtime but keeps the worktree and
  branch for review. Workspace removal is an explicit operator action and must
  refuse to delete a workspace with an active session or uncommitted changes
  unless a future force option is intentionally added.
- Repository bootstrap (copying ignored files such as environment files or
  installing dependencies) is not implemented in M0/M1. The workspace contract
  leaves room for a worker-local configured bootstrap step later.

### Managed session lifecycle

- Hub allocates the session identifier; worker records the native ACP session
  identifier returned by the runtime and keeps the mapping local.
- Managed session control state is separate from the existing v1 observed
  session state so existing alerts and task attach semantics keep working.
  Managed states are: `provisioning`, `idle`, `running`, `waiting_gate`,
  `lost`, `closed` and `failed`.
- The MVP allows at most one active turn per managed session. A prompt sent
  while another turn is active is rejected with a conflict error rather than
  silently queued in the hub.
- A prompt command is acknowledged once the worker has accepted it for the
  runtime; turn completion arrives as a separate event carrying stop reason
  and optional usage. Cancellation sends `session/cancel` and resolves the
  active turn with a cancelled stop reason when supported by the runtime.
- Runtime process loss marks the session `lost` and preserves all persisted
  items and the workspace. Automatic session reload/resume is out of MVP
  scope; the UI must not imply that a lost session is live.

### ACP integration and runtime host

- The worker acts as an ACP client over newline-delimited JSON-RPC 2.0 stdio
  and implements ACP protocol version 1 for the MVP subset:
  `initialize`, `session/new`, `session/prompt`, `session/cancel`,
  `session/close`, `session/update` notifications and
  `session/request_permission` requests.
- MVP client capabilities advertise no filesystem delegation and no terminal
  delegation (`fs.readTextFile=false`, `fs.writeTextFile=false`,
  `terminal=false`). Agents execute their own tools locally in the worktree.
  File viewing is a separate hub/worker API, not ACP filesystem delegation.
- ACP `session/update` mapping:
  - `agent_message_chunk` and `user_message_chunk` accumulate into message
    items; `agent_thought_chunk` accumulates into a reasoning item.
  - Chunk boundaries are explicit: a contiguous run of chunks of one content
    kind forms one item. Switching between reasoning and assistant text, a
    tool-call item, a plan item, a usage item, or the end of a turn starts a
    new item; text after a tool call is a new message item, not an append to
    the pre-tool text.
  - `tool_call` creates a tool-call item keyed by ACP `toolCallId`;
    `tool_call_update` upserts the same item rather than appending a new one
    and keeps its original item sequence position.
  - `usage_update` updates a per-turn usage item in place; `plan` and
    `plan_update` upsert a plan item; mode/config updates and unknown update
    types are preserved in generic runtime-notice items instead of being
    dropped.
  - Runtime-specific startup/prelude text delivered as message chunks outside
    a prompt turn is stored as a session-level runtime-notice item (no turn
    identifier) rather than an assistant message; the UI may collapse or mark
    it, and runtime configuration may choose quiet startup where supported.
  - A JSON-RPC error response to `session/prompt` persists an error item and
    emits turn completion with `stopReason: error` plus the error code/message;
    the session returns to `idle` if the runtime is still alive, otherwise it
    becomes `lost`. An unexpected runtime exit during a turn emits turn
    completion with `stopReason: runtime_lost` before marking the session
    `lost`.
- `session/request_permission` is mandatory even though the Pi adapter in the
  PoC only emits it for extension UI confirmation. The worker routes pending
  permission requests into the existing gate ledger as session-scoped gates;
  approval selects an allowing option, denial or gate expiry responds with the
  protocol's cancelled outcome, and the session moves to `waiting_gate` while
  a decision is pending.
- Runtime configuration is worker-local and explicit. Worker CLI accepts
  repeatable `--acp-runtime NAME=COMMAND` definitions and repeatable
  `--acp-runtime-arg NAME=VALUE` arguments appended in order to that runtime's
  argv. Runtime and repository names match `[A-Za-z0-9._-]+` and must not
  start with `.`; unknown runtime names, duplicate names and missing command
  paths are configuration errors. Commands are explicit argv arrays and are
  never shell-interpreted. The runtime inherits the worker process environment
  only; there are no hub-supplied environment variables or secrets in the MVP.
  Credentials stay in the worker environment or the runtime's own local
  account; the hub never stores them and never uploads them to browsers.
  Test fixtures are injected the same way, for example defining a `fake`
  runtime whose command is the Node executable and whose arguments point at the
  fake ACP script, so M1 black-box tests do not need a special test-only path.
- The worker advertises only configured, available runtimes in `hello`.
  Descriptor updates on reconnect refresh availability; the hub retains no
  runtime command or secret.
- Runtime processes are supervised with a dedicated bidirectional process
  transport, bounded stdout/stderr buffers, request timeouts, process-group or
  job-object termination and graceful close. Existing one-shot output-capture
  execution remains for CLI launch tasks and git commands.
- The worker must isolate managed runtimes from the external/attach observation
  extension/profile where possible, or document and detect duplicate event
  reporting. Managed runtime credentials use the operator's configured local
  profile.

### Session item persistence and streaming

- Persisted session items and audit events are separate records with separate
  sequence cursors and retention policies. Audit event retention must never
  delete conversation history, and conversation item retention must never
  affect v1 observed events.
- Each item has a hub-recorded session scope, stable item identifier,
  per-session monotonic item sequence, kind, payload, completion flag and
  created/updated timestamps. Upserts are idempotent by session and item
  sequence/identifier.
- The worker owns a durable item outbox with its own per-session sequence and
  acknowledgement cursor, independent of the existing audit event spool. It
  persists final item upserts and retries until acknowledged; it does not
  spool deltas.
- Live deltas are best-effort and may be dropped under backpressure. After a
  UI reconnect, the UI reloads the item snapshot from its last seen item
  sequence before applying new deltas.
- Durable item payloads have bounded size and tool output is truncated or
  summarized at the worker before upload; the truncation flag is preserved in
  the item. Item retention deletes old items only for terminal sessions and
  is configurable; active-session items are never pruned by the maintenance
  loop. Default retention is 30 days; zero disables item pruning.
- Hub emits UI WebSocket notifications for item snapshots/changes, item deltas
  and managed session state changes. Slow UI clients are disconnected by the
  existing bounded-queue rule.

### Repository and runtime discovery

- Worker `hello` advertises repository and runtime descriptors alongside
  existing capability tokens so old claim logic keeps functioning.
- Repositories are validated consistently with a single repo-name rule, and
  the hub exposes machine repository/runtime listings for the session creation
  flow. The hub validates the chosen repo and runtime against the machine's
  current advertisement before dispatching.
- Runtime/repository descriptors contain no host absolute paths, commands,
  environment values or credentials.

### Protocol and API contracts

- Wire protocol version becomes 2. Hub and worker require exact version match;
  mismatched peers are rejected with a clear version error. Existing loopback
  observation endpoints on the worker remain unchanged for observed sessions.
- New worker/hub runtime frames use correlation identifiers for commands and
  acknowledgements. Hub-to-worker runtime commands cover workspace/session
  creation, prompt, cancel and close. Worker-to-hub frames cover command
  results, item upserts, item acknowledgements, ephemeral deltas, turn
  completion, permission gates and session loss/failure.
- Item outbox replay is included in the reconnect handshake using a separate
  item cursor. Replayed upserts are acknowledged and deduplicated.
- Operator HTTP APIs:
  - create a managed session with machine, repository, base ref and runtime;
  - list session metadata and workspace summary;
  - read session items with cursor-based pagination;
  - send a prompt, cancel a turn and close a session;
  - create and operate tasks, including task detail with linked session and
    workspace;
  - list workspace files, read a text file and fetch git status/diff for a
    managed session;
  - explicitly remove an idle workspace.
- File APIs accept only workspace-relative POSIX paths, validate the resolved
  path against the workspace root (including symlink/junction checks),
  enforce tree/list/read size limits, report binary files without sending
  raw bytes, and expose `truncated`/`too_large` states.
- Validation failures use stable error codes including: invalid request,
  machine not found, machine offline, repository unavailable, runtime
  unavailable, session not found, session busy, workspace not ready, worker
  timeout, path outside workspace, file too large, binary file and git error.

### WebUI architecture and migration

- The v1 no-build-chain UI rule is superseded. The frontend moves to a typed
  React application built with Vite and Tailwind CSS, using browser history
  routes served by the hub's embedded index fallback.
- Build output is generated at build time and embedded into the hub executable
  like the current assets. The hub never serves frontend files from request
  paths, and the installed runtime needs no Node process or frontend toolchain.
- The UI has a persistent navigation shell with primary destinations:
  Sessions console, Tasks board, Machines, Approvals/Inbox, and secondary
  access to Leases/Audit/Alerts/Messages/Checkpoints as they are migrated.
- Sessions console: session list/create flow, conversation stream with
  collapsible reasoning and tool cards, prompt composer, cancel/close actions,
  workspace/file/diff tabs and clear managed/observed/lost states.
- Tasks board: lifecycle columns driven by the existing task state machine,
  task detail drawer linking session, workspace, files, gates and alerts;
  drag-and-drop may only invoke valid state-transition actions, never write
  arbitrary states directly.
- File view: file tree and read-only text/diff viewer in the session page;
  no online editing, upload or terminal in the MVP.
- M1 must establish the new shell and Sessions page together with the backend
  vertical slice so APIs are exercised by real UI early. The v1 page remains
  available until M4 migration is complete.

### Milestone slicing

- **M0 — proof and contracts**: real Pi ACP smoke PoC; frozen contracts in this
  PRD; deterministic fake ACP agent fixture and fixture self-test; PO decision
  recorded.
- **M1 — managed session vertical slice**: worker runtime host, repository and
  runtime advertisement, workspace/worktree creation, protocol v2 runtime
  frames, hub workspace/session/item storage and APIs, typed frontend build
  chain with production assets embedded into the hub (including CI Node build
  and CTest asset checks), new frontend shell and Sessions page with
  create/prompt/stream/cancel/close; fake ACP end-to-end black-box tests.
- **M2 — workspace files**: read-only file tree, file read, git status/diff,
  path and size safety, workspace cleanup endpoint and managed session history
  pagination/polish.
- **M3 — task board integration**: task board UI and task detail; task launch
  routed through the same runtime/workspace manager; session-scoped permission
  gates surfaced in the approval UI.
- **M4 — console migration**: migrate machines, alerts, messages, leases/gates,
  checkpoints and existing activity views into the new shell; responsive polish
  and theme; retire the v1 page.
- **M5 — hardening and delivery**: worker crash/restart behavior, backpressure,
  grace and item retention, protocol upgrade tests, Windows/Linux packaging
  updates, documentation and deployment notes.

### M0 proof results (executed before implementation)

- Environment: Windows host, Pi 1.5.2, `pi-acp` 0.0.36, Node 22.
- Real ACP probe succeeded end to end: `initialize` returned protocol version
  1 and agent capabilities; `session/new` returned a session id, model config
  options and modes; `session/prompt` streamed reasoning (`agent_thought_chunk`),
  message chunks (`agent_message_chunk`), session info and usage updates, then
  returned `end_turn` with the expected text; `session/cancel` during a slow
  prompt produced `stopReason: cancelled`; `session/close` succeeded and the
  child exited cleanly.
- `pi-acp` does not delegate `fs/*` or `terminal/*`; Pi executes tools locally.
  `session/request_permission` is wired for Pi extension confirmation/select
  dialogs and remains required for other ACP agents.
- Pi emits startup/prelude text as message chunks before the actual answer.
  The console must represent it without corrupting the message stream, and
  managed runtime configuration should support quiet startup where available.
- The runtime inherits user Pi settings/extensions; managed runtime deployment
  must avoid duplicate observation ingestion by the Agent Hub Pi extension and
  must not assume a clean default profile.

## Testing Decisions

- A good test asserts externally observable behavior through public process
  and wire boundaries: HTTP/WebSocket snapshots and frames, real worker and hub
  processes, real worktree/filesystem effects, and ACP messages visible to a
  launched runtime. Tests do not assert internal C++ classes, log wording or
  private SQL schema details except through persisted API behavior.
- **Single primary seam**: one process-level black-box seam launches the real
  hub and worker binaries on loopback with temporary config/database/repo
  fixtures and drives them through public HTTP and WebSocket protocols. For
  managed-session scenarios the worker launches the deterministic fake ACP
  agent fixture instead of a real LLM CLI. Existing v1 black-box tests remain
  in this seam.
- **Fake ACP agent fixture**: a dependency-free Node script speaks ACP
  JSON-RPC over stdio and supports scripted modes: successful streaming with
  tool call/tool update/usage, slow turn until cancel, permission request with
  allow/deny outcomes, prompt error and unexpected process exit. CI uses it on
  hosts with Node; tests skip cleanly if Node is unavailable, matching the
  existing TypeScript/JavaScript test convention.
- **M0 fixture self-test**: a Node test acts as an ACP client against the fake
  agent and checks initialize/protocol rejection, session creation, exact
  streaming order, tool upsert data, cancellation, permission allow/deny and
  cancel-while-permission cleanup, unexpected process exit, prompt error,
  malformed prompt rejection and graceful close. It also asserts every frame
  is valid JSON-RPC so a malformed fixture response fails immediately. This
  verifies the fixture before C++ runtime host tests depend on it.
- **Real Pi smoke**: an explicit, non-CI compatibility smoke uses an installed
  Pi and `pi-acp` when available and records the ACP handshake/stream/cancel
  behavior. It is not a CI gate because it requires third-party packages,
  credentials and network/model access; drift is handled by updating the
  pinned adapter/runtime contract.
- **M1 black-box scenarios**: create managed session creates workspace and
  branch; session creation rejects non-git repos and unavailable runtimes;
  prompt streams deltas and persists final items; one active turn rule;
  cancel returns cancelled; hub restart preserves items and marks live
  sessions lost; reconnect replays unacknowledged item upserts idempotently;
  tool call updates upsert; permission request blocks as gate and approve/deny
  resumes or cancels; close keeps worktree and history.
- **M2 API scenarios**: file tree/file read/diff expose workspace-relative
  content and worker changes; `..`, absolute paths, Windows drive paths,
  symlink/junction escapes are rejected; oversized/binary files return
  structured states; workspace removal refuses active/dirty workspaces.
- **Frontend testing**: build produces embedded assets served by the hub; the
  new UI loads asset shells and existing static assertions cover key controls
  and client-side helpers. Browser automation is out of scope for M0/M1 and
  can be added when the migrated UI stabilizes.
- **Compatibility tests**: protocol version mismatch is rejected; Pi
  observation and Kilocode attach/ingest tests keep passing; v1 snapshots and
  actions remain available throughout migration.

## Out of Scope

- Using OpenHands Agent Server, Agent Canvas frontend components or its Python
  stack as a runtime dependency; it is a reference architecture only.
- Multi-user accounts, RBAC, SSO, shared organisations or per-user session
  permissions; one operator identity remains.
- Sandboxing or container isolation for managed agents. Worktree path checks
  are a guardrail, not a security boundary against a malicious agent.
- ACP filesystem or terminal delegation; online file editing, upload, embedded
  terminal or browser view in the MVP.
- Session load/resume after worker restart, session fork/delete native
  semantics, and automatic worktree cleanup.
- Managed runtimes other than ACP-configured agents in the first MVP; Kilocode
  remains on its external/attach path until it exposes a suitable CLI/ACP
  adapter.
- Model provider proxying, API key storage in the hub, or automatic runtime
  package installation from the hub.
- Automation/cron/webhook execution, Electron desktop packaging, plugin
  marketplace and cloud/remote-hosted control plane.
- Automatic merge, rebase or conflict resolution; code integration remains a
  human action through existing branch/PR flows.
- Full-text search over conversations, analytics dashboards and metrics export.
- Non-Git directories as managed workspaces.
- Frontend browser automation and visual-regression infrastructure.

## Further Notes

- This spec was synthesized with the `to-spec` workflow from the existing v1
  repository and the v2 architecture discussion. The repository has no issue
  tracker configuration or triage vocabulary configured; the spec is stored
  locally with status `ready-for-agent`. Run `/setup-matt-pocock-skills` before
  publishing specs or tickets to a tracker.
- Existing v1 contracts remain in the existing spec until the v2 milestones land;
  where this PRD changes a contract (frontend build chain, new protocol version,
  managed session ownership, separate item persistence), this PRD supersedes
  for v2 work.
- `pi-acp` is a third-party MIT-licensed adapter (0.0.36 in M0). Pin and test
  adapter compatibility explicitly; a direct Pi RPC bridge remains a fallback
  if the adapter becomes incompatible.
- The M0 probes avoided printing tokens. The first real Pi probe inherited
  the host Pi profile (including its Agent Hub extension configuration)
  and ingestion environment; the follow-up cancellation probe removed the
  observation ingestion environment variables and observed the Agent Hub extension
  load from that profile and warn when its token was absent. Managed runtime
  deployment should isolate or disable duplicate observation hooks in the Pi
  profile used for managed sessions.
- Seam check for the user: M0/M1 tests stay at the existing process-level
  black-box seam (real hub/worker binaries plus fake ACP subprocess), with the
  fake-agent fixture self-test as the only Node-level auxiliary test. No new
  C++ unit-test seam is planned.
