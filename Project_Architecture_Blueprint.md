# Project Architecture Blueprint

**Project:** `a-toy-agent-hub` (Agent Hub)
**Generated:** 2026-12-19
**Repository state:** `main` at `f6bb021` (`feat(alerts): add WebUI filters and resolved alert retention`)
**Analysis configuration:** `PROJECT_TYPE=Auto-detect`, `ARCHITECTURE_PATTERN=Auto-detect`, `DIAGRAM_TYPE=C4/Flow/Component`, `DETAIL_LEVEL=Comprehensive`, code examples / implementation patterns / decision records / extensibility: enabled.

This document describes the architecture as implemented in the repository. The product contract remains `.scratch/agent-hub/spec.md`; this blueprint is a maintainer-facing map of how the code realizes that contract.

---

## Table of Contents

1. [Architecture Detection and Analysis](#1-architecture-detection-and-analysis)
2. [Architectural Overview](#2-architectural-overview)
3. [Architecture Visualization](#3-architecture-visualization)
4. [Core Architectural Components](#4-core-architectural-components)
5. [Architectural Layers and Dependencies](#5-architectural-layers-and-dependencies)
6. [Data Architecture](#6-data-architecture)
7. [Cross-Cutting Concerns Implementation](#7-cross-cutting-concerns-implementation)
8. [Service Communication Patterns](#8-service-communication-patterns)
9. [Technology-Specific Architectural Patterns](#9-technology-specific-architectural-patterns)
10. [Implementation Patterns](#10-implementation-patterns)
11. [Testing Architecture](#11-testing-architecture)
12. [Deployment Architecture](#12-deployment-architecture)
13. [Extension and Evolution Patterns](#13-extension-and-evolution-patterns)
14. [Architectural Pattern Examples](#14-architectural-pattern-examples)
15. [Architectural Decision Records](#15-architectural-decision-records)
16. [Architecture Governance](#16-architecture-governance)
17. [Blueprint for New Development](#17-blueprint-for-new-development)

---

## 1. Architecture Detection and Analysis

### 1.1 Technology stacks

| Area | Implementation |
|---|---|
| Core language / runtime | C++20, exceptions and RTTI disabled, single native `io_context` per process |
| Networking | Boost.Asio awaitables, Boost.Beast HTTP/1.1 + WebSocket, OpenSSL TLS |
| Process execution | Boost.Process v2 with per-OS process-tree termination |
| Data serialization | Boost.JSON |
| Persistence | Vendored SQLite 3.55.0 amalgamation, WAL mode, FTS5, asynchronous single-writer facade |
| Logging | glog |
| Hub WebUI | Plain embedded HTML/CSS/JavaScript, no frontend build chain |
| Integrations | Pi extension in TypeScript (Node type-stripping compatible), Pi Web card module, kilocode VS Code extension in CommonJS |
| Build | CMake >= 3.29, Ninja, vcpkg manifest, presets for Linux/macOS/Windows/sanitizers |
| Packaging | Flat per-OS package with native systemd, launchd and Windows SCM installers |
| Tests | GoogleTest process-level black-box suite, Node extension tests, CMake package smoke test, POSIX hygiene self-test |
| CI | GitHub Actions: Linux/macOS/Windows builds + installs, ASan/UBSan, clang-tidy, repository hygiene |

Primary dependencies are declared in `vcpkg.json`: `boost-asio`, `boost-beast`, `boost-filesystem`, `boost-json`, `boost-process`, `boost-system`, `glog`, `gtest`, `openssl`.

### 1.2 Detected architectural patterns

The system is a **hub-centric distributed modular monolith**:

- **Hub (`agent_hubd`)** is a modular monolith with layered boundaries: configuration/bootstrap, HTTP/WebSocket transport, maintainer/broadcaster runtime, asynchronous application facade (`Store`), and SQLite persistence. It owns all durable shared state.
- **Worker (`agent_worker`)** is an event-driven outbound client/agent runtime with adapters: connection manager, durable local spool, loopback ingestion server, task state machine, process executor, git worktree adapter and gate policy.
- **Hub-and-worker topology** is a central coordinator with outbound-only workers. There are no worker-to-worker connections and no inbound hub-to-worker connections.
- **Protocol-driven port/adapter style** is used at boundaries: JSON frames and a shared `protocol` library define the contract; OS-specific process and service behavior are isolated in executor/service adapters; browser, worker and runtime integrations talk through explicit HTTP/WS ports.
- **Single-writer event-driven persistence**: mutations are serialized on one database thread behind a bounded queue, while completion callbacks hop back to the Asio executor.
- **Snapshot + delta UI**: initial state is REST snapshots; subsequent changes arrive as coalesced WebSocket notifications that trigger targeted refreshes.

Not present: microservices, React/Angular/.NET/Java/Python application runtimes, ORM frameworks, dependency-injection containers, or dynamic service discovery.

---

## 2. Architectural Overview

### 2.1 Guiding principles

1. **The hub is the only authoritative stateful service.** Workers own only local config, a durable event spool, worktrees and side-effect adapters.
2. **Workers are outbound-only and replaceable.** Laptops are ephemeral; lost heartbeats are normal, leases expire, sessions and tasks live in the ledger.
3. **No blocking work on the `io_context`.** SQLite work runs on a dedicated worker thread; subprocess and git work run asynchronously through awaitables/timers.
4. **One writer, bounded queues, explicit backpressure.** Database operations, WebSocket outbound frames, hub requests and worker event queues all have bounds or timeouts.
5. **Errors are values, not exceptions.** `common::Result<T>` and `boost::system::error_code` are used throughout; build flags forbid exceptions/RTTI.
6. **Coordination uses ledger primitives rather than shared sessions.** Tasks, path leases and approval gates coordinate agents; code moves via git; handoff is an explicit lossy checkpoint.
7. **Protocol contracts are explicit and versioned.** Shared message types, stable error codes, correlation IDs and idempotent replay cursors live in `src/protocol/`.
8. **The WebUI is self-contained.** HTML/CSS/JS assets are embedded at build time and served from an in-memory table; there is no runtime filesystem path resolution or frontend toolchain.
9. **Secrets stay out of logs/URLs/JS storage.** Worker tokens are configured and hashed in the ledger; operator login uses an HttpOnly cookie; integration tokens stay in env/SecretStorage and Authorization headers.

### 2.2 Key boundaries

- **Operator boundary:** browser ↔ hub over loopback/Tailscale HTTP(S) and `/ws/ui`, authenticated by operator session cookie.
- **Worker boundary:** worker ↔ hub over `/ws/worker`, authenticated by per-machine bearer token and protocol version handshake.
- **Runtime hook boundary:** local runtime/integration ↔ worker loopback ingest endpoint, authenticated by the worker ingest token.
- **Git boundary:** worker git pushes ↔ hub-hosted bare repositories; managed `pre-receive` hooks enforce branch/non-fast-forward policy and append audit records consumed by the hub.
- **Forge boundary:** hub ↔ Gitea/Forgejo-compatible REST API for pull requests, configured explicitly.
- **Persistence boundary:** all SQLite access is encapsulated in `Store`/`SqliteConnection`; transport code never touches SQLite directly.

---

## 3. Architecture Visualization

### 3.1 System context (C4-style)

```mermaid
flowchart LR
    Operator[Operator Browser]
    Hub[Agent Hub<br/>agent_hubd]
    WorkerA[Worker A<br/>agent_worker]
    WorkerB[Worker B<br/>agent_worker]
    Runtime[Local Agent Runtime<br/>pi / kilocode]
    Git[Git bare repositories<br/>and hub pre-receive hooks]
    Forge[Gitea / Forgejo<br/>Pull Request API]

    Operator -->|HTTPS/WSS + operator cookie| Hub
    WorkerA -->|WSS /ws/worker + machine token| Hub
    WorkerB -->|WSS /ws/worker + machine token| Hub
    Runtime -->|loopback HTTP ingest<br/>/events /attach /messages /inbox| WorkerA
    WorkerA -->|git push over configured remote| Git
    Hub -->|audit JSONL polling| Git
    Hub -->|HTTPS REST + token| Forge
```

### 3.2 Hub component diagram

```mermaid
flowchart TB
    Main[hub/main.cc<br/>CLI + lifecycle + shutdown]
    Config[hub/config.h<br/>CLI configuration]
    Http[hub/http_server.cc<br/>HTTP routes, Worker WS, UI WS]
    Broadcaster[Broadcaster<br/>weak subscriber fan-out]
    Cookie[CookieSessions<br/>in-memory operator sessions]
    Registry[ConnectionRegistry<br/>active socket tracking]
    Maint[MaintenanceLoop<br/>500ms sweeps]
    Store[Store<br/>async ledger facade]
    Sqlite[SqliteConnection / SqliteStatement<br/>RAII wrappers]
    Forge[ForgeClient<br/>PR create/refresh]
    Hooks[git_hooks<br/>hook install + audit parse]
    Assets[Embedded Web assets<br/>index.html / app.js / app.css]
    DB[(SQLite WAL<br/>schema v7 + FTS5)]

    Main --> Config
    Main --> Http
    Main --> Store
    Http --> Broadcaster
    Http --> Cookie
    Http --> Registry
    Http --> Maint
    Maint --> Store
    Http --> Store
    Http --> Forge
    Maint --> Hooks
    Http --> Assets
    Store --> Sqlite
    Sqlite --> DB
```

### 3.3 Worker component diagram

```mermaid
flowchart TB
    Main[worker/main.cc<br/>run/once/service entry]
    WConfig[worker/config<br/>CLI/URL validation]
    Runtime[WorkerRuntime<br/>single strand owner]
    Conn[Connection<br/>outbound WSS/WS + reader/sender]
    Spool[Spool<br/>durable journal]
    Ingest[IngestServer<br/>loopback HTTP]
    Task[TaskRunner<br/>claim/lease/runtime state machine]
    Proc[ProcessExecutor<br/>Boost.Process v2]
    Git[git_worktree<br/>worktree/head/push adapters]
    Gate[gate_policy<br/>risk classification]
    Win[WindowsService<br/>SCM adapter]

    Main --> WConfig
    Main --> Runtime
    Main --> Win
    Runtime --> Conn
    Runtime --> Spool
    Runtime --> Ingest
    Conn --> Runtime
    Ingest --> Spool
    Ingest --> Runtime
    Ingest --> Task
    Runtime --> Task
    Task --> Spool
    Task --> Proc
    Task --> Git
    Task --> Gate
```

### 3.4 Primary data flows

#### Event ingestion and dedupe

```mermaid
sequenceDiagram
    participant RT as Runtime Hook
    participant IS as IngestServer
    participant SP as Spool
    participant WS as Worker Connection
    participant HS as Hub WorkerConnection
    participant ST as Store/SQLite
    participant UI as UI Broadcaster

    RT->>IS: POST /events (ingest token)
    IS->>SP: Append(session, event_type, payload)
    SP-->>IS: SpoolEvent(seq)
    IS-->>RT: {ok, session_id, seq}
    WS->>SP: Pending() batch
    WS->>HS: events frame (<=256 events)
    HS->>ST: RecordEventBatch
    ST->>ST: dedupe by acked_seq + unique key
    ST-->>HS: CursorAck + accepted events
    HS-->>WS: cursor_ack
    WS->>SP: Acknowledge(session, acked_seq)
    HS->>UI: event / alert / task notifications
```

#### Task claim, execution and gate approval

```mermaid
sequenceDiagram
    participant H as Hub
    participant W as Worker TaskRunner
    participant Git as Git worktree
    participant P as ProcessExecutor
    participant Op as Operator UI

    W->>H: task_claim (or auto-pick)
    H-->>W: task_claimed (task + branch)
    W->>H: task_update state=running
    W->>H: lease_acquire path scopes
    H-->>W: lease_granted
    W->>Git: create/reuse worktree on agent/<machine>-<task>
    W->>H: gate_request (risky operation)
    H-->>Op: gate notification
    Op->>H: POST /api/gates/{id}/approve
    H-->>W: gate_decision
    W->>P: Run argv template asynchronously
    P-->>W: stdout/stderr/exit
    W->>H: events + branch_progress + final task_update
    W->>H: lease_release / push
```

---

## 4. Core Architectural Components

### 4.1 `src/common` — shared primitives

**Purpose:** Small dependency-light foundation shared by hub, worker, protocol and tests.

**Contents:**
- `result.h`: `Result<T>` StatusOr-style value with optional stable `error_code` and message.
- `crypto.{h,cc}`: `Sha256Digest` (raw 32-byte digest with constant-time comparison and hex conversion) and `RandomHex`.
- `path_glob.{h,cc}`: repo-relative POSIX path-glob validation and conservative overlap checking (`*`, `?`, `**`, literal ASCII case-insensitive comparison).
- `http.h`: Beast request/response aliases, JSON/error response builders and bearer-token extraction.
- `logging.{h,cc}`: glog initialization; `exception_hooks.cc`: termination behavior for exceptions escaping disabled-exception builds.
- `strings.h`, `time.h`, `version.h`: quoting/string helpers, wall clock helpers, version string.

**Interaction:** No component above `common` is referenced here. Protocol headers use header-only `common/result.h`; hub/worker link `agent_hub_common` for crypto/path/logging.

**Extension pattern:** Add pure, platform-neutral helpers here only when they have no dependency on hub/worker/protocol I/O concerns.

### 4.2 `src/protocol` — wire contract and domain codecs

**Purpose:** Single source of truth for message type discriminators, protocol structs, JSON parsing/building/validation and neutral checkpoint conversion.

**Internal structure:**
- `messages.h/.cc`: protocol version `1`; constant type names for worker→hub, hub→worker and hub→WebUI frames; structs for `Hello`, event batches, task/lease/gate requests/results, agent messages, checkpoints, notifications; `Parse*` and `Build*` helpers; attachment/message body limits (`kMaxEventsPerBatch=256`, message body max 64 KiB).
- `checkpoint.h/.cc`: `BuildNeutralCheckpoint` maps transcript-like ledger events into neutral messages/files and records dropped runtime fields; `ValidateNeutralCheckpoint` validates neutral payloads.

**Interaction:** Hub and worker both compile the same static library. HTTP/WS handlers parse frames into protocol structs, pass validated data to `Store`/`TaskRunner`, and serialize protocol values into responses/notifications. It performs no network or database I/O.

**Evolution:** Adding a frame starts here with constants, structs, parse/build validation and tests. Unknown/malformed types must return stable error codes, never terminate connections.

### 4.3 Hub bootstrap and configuration (`src/hub/main.cc`, `config.h`)

**Purpose:** Validate CLI options, assemble `HubConfig`, install git hooks, own process lifecycle and graceful shutdown.

**Internal structure:**
- `config.h` defines defaults/maxima for gate TTL, session-stuck, heartbeat-lost, token budget, event/message/alert retention, TLS, worker credentials, git repos, protected branches, forge config; `HubConfig` is passed by value/move into `Store`/`HttpServer`.
- `main.cc`:
  - Special internal mode `--git-hook-record` writes hook audit lines without starting the service.
  - Hand-written argv parser with strict numeric ranges and stable error text; failure exits 2, help exits 0.
  - `InstallGitHooks` runs before networking.
  - Creates one `asio::io_context`, one `Store`, one `HttpServer`, installs signal handling, runs `io.run()`, then drains `Store::Close()`.
  - `ShutdownOnSignal` stops accepting/serving, asks active connections to unwind with a 2 s grace period, and forces `io_context::stop()` on a second signal.

**Interaction:** Owns top-level object lifetimes. `HubConfig` is read by `HttpServer`'s maintenance loop; alert thresholds are copied into `AlertConfig` passed to `Store`.

### 4.4 Hub HTTP/WebSocket runtime (`src/hub/http_server.{h,cc}`)

**Purpose:** All operator/worker network entry points, authentication, routing, connection fan-out, maintenance sweeps and lifecycle enforcement on the hub `io_context`.

**Internal structure:**
- `HttpServer::Impl` PIMPL keeps public header small.
- **Transport:** one acceptor; per-connection `asio::strand`; templates for plain `beast::tcp_stream` and TLS `asio::ssl::stream`; type-erased `WsStream`/`WsStreamImpl` unify WebSocket accept/read/write across plain/TLS.
- **WebSocket lifecycle:** `WsConnectionBase` owns bounded outbound deque (64 frames), wake timer, sender pump, receiver loop and idempotent shutdown. `WorkerConnection` handles authenticated worker frames and pending hub→worker requests keyed by correlation ID (limit 32). `UiConnection` is authenticated by cookie and receives broadcast notifications.
- **Auth/session:** `CookieSessions` is in-memory random session tokens with 12 h TTL; `IsOperatorAuthorized` validates `agent_hub_session` cookie; worker upgrade validates bearer token hash and revocation via `Store`.
- **Routing:** `RouteHttp` serves `/healthz`, embedded `/`, `/app.js`, `/app.css`, login, authenticated `/api/*` snapshots and mutations, and upgrades `/ws/worker` / `/ws/ui`.
- **Snapshots:** `kSnapshotRoutes` table maps paths to store snapshot methods with query parsing (`limit`, `machine_id`, `session_id`, `task_id`, `q`).
- **Async adapter:** `RunAsyncWithTimeout` starts a Store callback completion, posts completion back to the connection executor and waits on a timer, keeping the event loop free and bounding waits.
- **Broadcaster:** weak-reference subscriber list; `NotifyTask/Lease/Gate/Checkpoint/Alert/AgentMessage` broadcasts protocol notification frames; slow UI consumers exceeding queue bound are disconnected.
- **ConnectionRegistry:** tracks live HTTP/WS connections for graceful shutdown.
- **MaintenanceLoop:** every 500 ms:
  1. polls git hook audit JSONL files and records audit events;
  2. `ExpireLedgerAsync` for overdue leases/gates and pushes results;
  3. `PruneEventsAsync`;
  4. `PruneAgentMessagesAsync`;
  5. `PruneAlertsAsync`;
  6. `EvaluateAlertsAsync` and broadcasts `alert` notifications for changed alerts.

**Boundary enforcement:** bind address must be loopback or Tailscale ranges; request size limits (8 KiB headers, 256 KiB body), HTTP idle timeout 30 s, TLS handshake timeout 10 s.

**Interaction:** Calls `Store` asynchronously for every state read/write; calls `ForgeClient` for PR create/refresh; calls `git_hooks` parse helpers; sends frames to workers and browser subscribers; never executes SQL directly.

### 4.5 Hub persistence (`src/hub/store.{h,cc}`, `sqlite.{h,cc}`)

**Purpose:** Transactional SQLite ledger with a single writer thread, aligned read connection and asynchronous completion callbacks.

**Internal structure:**
- `SqliteConnection`/`SqliteStatement` are RAII wrappers over `sqlite3*`/`sqlite3_stmt*`, returning bool/error strings instead of throwing.
- `Store` owns:
  - writer connection (WAL, `synchronous=NORMAL`, foreign keys on, busy timeout 5 s);
  - read-only connection guarded by `read_mutex_`;
  - bounded `std::deque<DbOp>` (`kMaxPendingDbOps=1024`) + condition variable + worker thread;
  - typed record structs (`TaskRecord`, `LeaseRecord`, `GateRecord`, `AlertRecord`, `CheckpointRecord`, `AgentMessage`, etc.) and JSON conversion functions.
- `SubmitDb<T>` wraps a lambda returning `common::Result<T>`; `Enqueue` rejects work when full/shutting down and completes asynchronously with `no_buffer_space` on the `io_context`.
- `Store` methods are the application service layer: task creation/claim/attach/update/cancel, lease acquire/renew/release/revoke/expire, gate request/decision/expire, event batch recording and alert triggers, checkpoints, agent message send/fetch/consume, alert evaluation, pruning, snapshots and machine revocation checks.
- **Transaction discipline:** mutations use `BeginTransaction` / `CommitTransaction` / `RollbackDbFailure`; invalid business states return stable failure codes (`*_not_found`, `*_conflict`, `invalid_state`, etc.).

**Interaction:** Hub runtime and maintenance loop are the only callers. Store completions are posted to the owning `io_context`; no Store callback runs on the DB thread.

**Evolution:** Add a migration step to `kSchemaVersion` and `Migrate`; keep SQL changes parameterized and test observable behavior through HTTP/WS black-box tests.

### 4.6 Hub forge client (`src/hub/forge_client.{h,cc}`)

**Purpose:** Minimal Gitea/Forgejo-compatible pull request REST client.

**Internal structure:** `ValidateForgeConfig` enforces all-or-none configuration (URL + token + repo mapping); `ForgeClient` owns a PIMPL using hub `io_context` and TLS streams, validates URL origin (HTTPS except loopback HTTP), sends token only in `Authorization: token ...`, bounds response size/time and maps errors to stable hub error codes.

**Interaction:** Invoked by `HandleCreatePullRequest`/`HandleRefreshPullRequest`; results are persisted into `tasks.pull_request_json` through `Store`. Never merges/closes PRs.

### 4.7 Hub git hooks (`src/hub/git_hooks.{h,cc}`)

**Purpose:** Enforce push policy on hub-hosted bare repositories and feed audit history into the ledger.

**Internal structure:**
- `InstallGitHooks` validates configured bare repos, refuses to overwrite unmanaged hooks, writes a managed `pre-receive` shell script marked `# managed by agent-hub`.
- Hook validates protected branches, `agent/<machine_id>-<task_id>` convention, deletions and non-fast-forward pushes using `git merge-base --is-ancestor`; calls `agent_hubd --git-hook-record` to append one JSON line to `<repo>/agent-hub-hook-events.jsonl`.
- `ReadGitHookAuditLines`/`ParseGitHookAuditLine` consume complete lines; `HttpServer::PollGitHookAudits` records them in `Store` under synthetic machine `hub-git`, session `git:<repo>`, with line number as idempotency key.

**Interaction:** Hook process is outside the hub process; hub audit polling is part of the maintenance loop.

### 4.8 Hub WebUI (`src/hub/web/`, `cmake/embed_asset.cmake`)

**Purpose:** Self-contained operator console served from embedded assets.

**Internal structure:**
- `cmake/embed_asset.cmake` generates C++ byte arrays/headers for `index.html`, `app.js`, `app.css` at build time; `agent_hub_web_assets` target ensures headers exist before build/clang-tidy.
- `index.html`: login and dashboard shell; panels for Machines, Activity (sessions, alerts with client filters, events, checkpoints, agent messages), Tasks, Leases, Gates; forms for tasks, messages, filters and actions.
- `app.js`: plain browser JS with one global `state` object, REST snapshot fetches, WebSocket connection/reconnect with exponential delay, notification handlers scheduling debounced refreshes (100 ms), rendering helpers, optimistic-free server-driven UI, client-side message and alert filters stored in `state.messageFilters`/`state.alertFilters` (survive snapshot/WS refreshes), link/navigation helpers (`View session`, `View task`, related alerts, `locateAlert`).
- `app.css`: dark theme layout and feed/card/filter/highlight styles.

**Interaction:** Fetches hub REST snapshots and listens on `/ws/ui`. Most notifications carry `{type, <id field>}` and trigger debounced targeted snapshot refreshes; `event` notifications additionally carry the full event payload so the unfiltered activity list can prepend immediately. No direct database or filesystem access.

### 4.9 Worker bootstrap and runtime (`src/worker/main.cc`, `worker.{h,cc}`, `config.{h,cc}`)

**Purpose:** Parse worker options, own the worker `io_context`/strand, bind loopback ingest, connect outbound and drive task execution.

**Internal structure:**
- CLI parser supports `run`, `once`, and Windows-only `service <name> <dir>`; validates hub URL (`ws://` loopback or `wss://` with `--ca-bundle`), machine id, token, loopback ingest address, bounded intervals, repo mappings and git/SSH option coupling.
- `WorkerRuntime`:
  - owns `Spool`, optional `IngestServer`, optional TLS context;
  - runs all connection/task/spool coordination on one `asio::strand` (spool access serialized without locks);
  - `Connection` supports plain/TLS WebSocket upgrade, sends `hello` and receives `welcome`, runs `SendLoop`/`ReaderLoop`, handles heartbeat timer, drains spool in batches <=256, handles hub→worker pushes, request correlation, creates/drives its `TaskRunner`, and applies reconnect backoff with jitter;
  - `Run` dispatches to `RunOnce` or `RunService`; `RunOnce` connects/registers/drains pending spool then exits; `RunService` is the reconnect/service loop shared by `run` and the Windows SCM path (the SCM-specific entry lives in `windows_service.cc`).
- `WorkerRuntime` supplies the spool, config and ingest callbacks to `Connection`; `Connection` wires task requests/events between its `TaskRunner`, the spool and hub frames.

**Interaction:** All network activity on worker `io_context`; task and ingest work call back into `Spool`/`Connection`; side effects go through `TaskRunner`→`ProcessExecutor`/`git_worktree`.

### 4.10 Worker local ingestion (`src/worker/ingest_server.{h,cc}`)

**Purpose:** Authenticated loopback HTTP endpoint for local runtimes, Pi extension, kilocode adapter and manual hooks.

**Endpoints:** `POST /events`, `POST /attach`, `POST /messages`, `GET /inbox?session_id=...`, `POST /inbox/ack`, `GET /healthz`. All require bearer ingest token; request/method/JSON validation returns stable error codes; body max 1 MiB, timeouts 5 s/10 s.

**Interaction:** Uses injected callbacks from `WorkerRuntime`/`TaskRunner`: appends events to `Spool`, forwards attach/message/inbox operations over the worker connection with correlation IDs and await timers. Binds only loopback addresses.

### 4.11 Worker event spool (`src/worker/spool.{h,cc}`)

**Purpose:** Durable append-only local event journal and sequence authority.

**Internal structure:** length-prefixed JSON records (`op=event` / ack markers), max record 16 MiB, configurable total size cap (default 64 MiB), in-memory maps of pending events per session and next sequence, startup recovery trims partial trailing crash record, `Append` assigns next per-session monotonic sequence, `Acknowledge` removes events at/below hub cursor and compacts, `ResumeCursors` reports contiguous confirmed cursors for `hello`.

**Interaction:** Owned and accessed on worker strand; `IngestServer` and `TaskRunner` append; `Connection` drains pending batches and applies acks.

### 4.12 Worker task runner (`src/worker/task_runner.{h,cc}`)

**Purpose:** Executes at most one active task per worker connection from claim through completion, including attach mode.

**Internal structure:** `TaskRunner` state machine with `ActiveTask` holding task id, session, repo/branch, worktree, lease IDs, operation controls, timers and gate wait state. Methods:
- `RunLoop`: polls via `task_claim` (auto-pick if configured), handles skip/no_pending, starts task execution.
- `BeginTaskExecution`/`RunTaskStages`: update task to `running`, acquire leases, prepare worktree, start branch progress and lease renewal loops, evaluate gate policy, request gate if needed and wait for decision, run runtime argv via `ProcessExecutor`, capture output/events, report final branch progress, push if configured, release leases and finish task.
- `RunAttachedStages`/`ExecuteAttachedTask`: attach-mode path waiting for `session_shutdown`/attach completion, lease renewal and cleanup.
- Timer loops: lease renewal, branch HEAD polling (`branch_read`/progress events), attach wait; `OperationControl` supports cancellation/abort on lease revocation or stop.
- Runtime argv template expansion for `{task_id}`, `{repo}`, `{branch}`, `{base_ref}`, `{title}`, `{goal}`, `{worktree}`, `{session_id}`, `{machine_id}` and `AGENT_HUB_*` env vars.

**Interaction:** Sends request frames through callbacks to `Connection`, writes events through `Spool`, invokes `ProcessExecutor`, `git_worktree` and `gate_policy`.

### 4.13 Worker process executor and gate policy

- **`ProcessExecutor`** (`process_executor.{h,cc}`): structured `Operation{argv, cwd, env, timeout, max output}`; uses Boost.Process v2 asynchronously; captures bounded stdout/stderr; on timeout/cancel kills process tree (POSIX process group / Windows job object); returns `OperationResult` with launch/timeout/cancel/exit/output metadata. Never invokes a host shell implicitly; shell usage requires explicit shell capability/argv form checked by policy/config.
- **`gate_policy`** (`gate_policy.{h,cc}`): pure classification of argv operations: destructive shell commands, forced pushes, pushes to protected branches, network egress outside allowlist; `InspectShellInvocation` detects shell argv and explicit `-c`/`/c`/`-Command` form. Returns `GateDecision{requires_gate, risk_reason}` consumed by TaskRunner before execution.

### 4.14 Worker git worktree adapter (`src/worker/git_worktree.{h,cc}`)

**Purpose:** Per-task branch/worktree lifecycle and push adapter isolated from task state machine.

**Functions:** `PrepareTaskWorktree` creates or reuses directory, checks branch existence, runs `git worktree add` on branch `agent/<machine_id>-<task_id>` with async process executor; `ReadWorktreeHead` reads HEAD without optional locks; `PushTaskBranch` pushes with non-force refspec and explicit `core.sshCommand` + `IdentitiesOnly=yes` when SSH command/key configured. All git calls use argv arrays.

### 4.15 Worker Windows service adapter (`src/worker/windows_service.{h,cc}`)

**Purpose:** Native SCM integration on Windows without wrapper process.

**Structure:** `RunWindowsService` parses service name/working directory and run args, registers service control handler mapping start/stop/shutdown, creates `WorkerRuntime` on the service thread's `io_context`, reports start pending/running/stop pending/stopped, redirects stdout/stderr to `<working-directory>\logs\worker.out.log` and `worker.err.log`, sets working directory and runs the same coroutine lifecycle as `run`.

### 4.16 Integrations (`integrations/pi`, `integrations/kilocode`)

- **Pi package** (`agent-hub.ts`, `web/agent-hub-card.ts`): registers event handlers for lifecycle/tool/usage events, sanitizes/truncates payloads, uses bounded asynchronous `EventShipper` (queue 128, serialized fetch, 2 s timeout, exponential retry for transient failures, drop-and-warn for permanent 4xx, shutdown flush), polls `/inbox` and injects messages via `pi.sendMessage` with idempotent ack retry; exposes `/agent-hub` terminal panel and Pi Web card via `pi-web/v1/claim-ui`; validates loopback URL and keeps token out of panel state.
- **Kilocode VS Code extension** (`extension.js`, `client.js`): plain CommonJS no-build adapter; commands for Set Ingest Token (SecretStorage), Attach Session, Report Task Summary, Send Message, Inbox (copy body to clipboard before `/inbox/ack`), status bar polling; validates loopback URL/machine/session/body and uses bearer token only on loopback requests; never reads kilocode internals.

**Interaction:** Both are external clients of the worker loopback ingest endpoint; they are intentionally outside the hub/worker control plane and require operator invocation/configuration.

---

## 5. Architectural Layers and Dependencies

### 5.1 Compile-time dependency direction

```text
common (no upward dependencies)
  ▲          ▲
  │          │ (header-only Result usage)
protocol ────┘
  ▲     ▲
  │     │
hub     worker
  │       │
sqlite3 (vendored, linked only by hub)
  │
third_party/sqlite
```

- `common` depends on OpenSSL Crypto, glog and build options; no dependency on protocol/hub/worker.
- `protocol` depends on Boost.JSON and common headers; no networking, storage or hub/worker dependency.
- `hub` links common, protocol, sqlite3, Boost.Asio/Beast/JSON/OpenSSL/glog/Threads; contains transport/application/persistence/forge/git-hook layers.
- `worker` links common, protocol, Boost.Asio/Beast/JSON/Process/OpenSSL/glog/Threads; contains runtime/adapters.
- `tests` link common/protocol/GTest/Asio/Beast/JSON/OpenSSL and depend on built hub/worker binaries; extension tests are Node scripts.

### 5.2 Layer rules and current adherence

- **Through hub layers:** `HttpServer` → `Store` (async calls only) → `SqliteConnection`; `Store` never includes `http_server` or holds transport state.
- **Through worker layers:** `WorkerRuntime` owns spool/connection/task coordination; `TaskRunner` reaches OS/git through `ProcessExecutor`/`git_worktree`; `IngestServer` only exposes callbacks and does not touch network/hub sockets directly.
- **Protocol purity:** no SQL/socket code in `src/protocol`.
- **Cross-cutting placement:** logging/HTTP/response helpers in `common`; auth/session, broadcaster and maintenance in hub runtime; validation split between protocol parsing, HTTP query/body validation and Store business rules.
- **Known pragmatic exceptions:** `HttpServer` directly calls `ForgeClient`/git-hook parsing helpers because they are hub-local adapters; `Store` contains alert evaluation and retention logic as application service logic rather than separate domain classes (intentional for a small single-writer ledger). There are no circular include/link dependencies among modules.

---

## 6. Data Architecture

### 6.1 SQLite topology

- One SQLite database in WAL mode with `PRAGMA synchronous=NORMAL`, `foreign_keys=ON`, `busy_timeout=5000`.
- Schema version: **7** (`kSchemaVersion` in `src/hub/store.cc`), created transactionally with base schema plus incremental migrations (`v1→v2` FTS5, `v2→v3` alerts/reported tokens, `v3→v4` attach fields, `v4→v5` agent messages, `v5→v6` consumption time, `v6→v7` pull request snapshot).
- Startup rejects newer schema versions; migration failure aborts hub startup.

### 6.2 Logical tables and relationships

| Table | Key columns / indexes | Role |
|---|---|---|
| `machines` | `machine_id` PK, token hash, revoked flag, first/last seen, capabilities JSON | Registered worker identity and online/revocation state |
| `sessions` | `(machine_id, session_id)` PK, runtime/label/working dir, `state`, `last_event_ms`, `acked_seq`, `reported_tokens` | Observed runtime session mirror and cursor/usage high-water mark |
| `events` | `id` PK, unique `(machine_id, session_id, seq)`, type, payload JSON, `received_at_ms`; FTS5 virtual table + insert/update/delete triggers | Append-only event ledger; full-text search index |
| `tasks` | `id` PK, title/goal/repo/base/branch, capability/scope JSON, execution mode, attach code hash, state, owner, timestamps, `pull_request_json` | Units of coordinated work and attach/launch state |
| `leases` | `id` PK, repo/path glob, holder machine/session, task id, granted/expires, state | Time-bounded path ownership |
| `gates` | `id` PK, task/machine/session, operation JSON, risk reason, state, decided_by/at, created | Human approval records for risky operations |
| `checkpoints` | `id` PK, task/source machine, payload JSON, dropped note, created | Neutral handoff export/import payloads |
| `alerts` | `id` PK, type/dedupe key, state/machine/session/task/branch/message/details, trigger count/timestamps, resolved_at, notified; partial unique index on active `(type,dedupe_key)`; state/time index | Derived alert state/history |
| `agent_messages` | `id` PK, sender/target machine/session, body, state (`queued`/`delivered`/`consumed`), created/delivered/consumed times; target/state/id index | Durable agent/operator messaging and inbox state |

Logical relationships are maintained transactionally in Store code (e.g., task ownership/session links, alert dedupe, message delivery transition); schema uses explicit JSON columns for extensible payloads rather than separate relation tables.

### 6.3 Data access and transformation

- All queries use prepared statements and bound parameters; JSON columns are serialized via Boost.JSON helpers (`TaskToJson`, `LeaseToJson`, `GateToJson`, `AlertToJson`, etc.).
- Snapshots are projection queries on the read-only connection, clamped limits (events max 500, alerts max 500/limit default 200, messages latest 500, inbox page max 100).
- Event ingestion transactionally checks cursor high-water mark, inserts new events idempotently, updates session cursor/last event/usage, resolves stuck-session alerts, updates delivered agent messages, and triggers alerts for relevant events.
- Alert evaluation is a single transaction over active sessions/machines/leases/tasks/token usage; creates/updates one active alert per dedupe key, resolves cleared conditions and returns changed rows with `notified=0` for broadcast.

### 6.4 Retention and data lifecycle

- **Events:** `--event-retention-ms` (default 7 days, 0 disabled, max 365 days) deletes old events and FTS entries while preserving session cursor/state/usage, alerts/tasks/checkpoints; replaying pruned seq <= acked_seq is acknowledged without resurrection.
- **Agent messages:** `--message-retention-ms` deletes only `consumed` rows with `consumed_at_ms` older than cutoff; queued/delivered rows survive.
- **Alerts:** `--alert-retention-ms` deletes only `resolved` rows with non-null `resolved_at_ms` older than cutoff; active alerts are never deleted; pruning emits no WebUI notification and snapshots naturally omit removed rows.
- Checkpoints persist for task lifetime; events already pruned are not exported.

### 6.5 Caching and consistency

No external cache. In-memory runtime state:
- `CookieSessions`, `Broadcaster` subscriber weak refs, connected worker registry/`ready_for_pushes` flags;
- worker spool in-memory pending map (rebuilt from journal on startup);
- hub reads use a separate read-only connection but queries are still dispatched through the single DB worker thread; Write/read serialization inside Store avoids cross-thread SQLite contention. WAL permits external readers if needed.

---

## 7. Cross-Cutting Concerns Implementation

### 7.1 Authentication and authorization

- **Operator:** configured `--operator-token` hashed (`Sha256Digest`) and constant-time compared on `POST /api/login`; successful login creates a random in-memory session token with an `HttpOnly; SameSite=Strict` cookie (12 h TTL, plus `Secure` when TLS is configured). API routes under `/api/` and `/ws/ui` require this cookie. Logout is not persisted; restart invalidates sessions by design.
- **Worker:** `--worker-token ID=TOKEN` entries store SHA-256 token hashes in `machines`; `/ws/worker` validates bearer token hash, rejects revoked machines, and revocation disconnects active worker connections. Rotated token hash clears revocation on re-registration (Store checks same/different hash semantics).
- **Runtime/loopback:** worker ingest endpoint compares SHA-256 of bearer ingest token; binds loopback only. Integration tokens remain in env/SecretStorage; never returned in API JSON or logs.
- **Forge:** token sent only in `Authorization: token` header to configured origin; validation rejects credentials/path/query in URL and non-loopback `http://`.

### 7.2 Error handling and resilience

- No exceptions/RTTI in project C++; `common::Result<T>` carries success/value or stable error code + message; Asio operations use `asio::as_tuple(asio::use_awaitable)` to convert errors to structured bindings.
- HTTP returns JSON error envelopes `{error, message}` with stable codes; WebSocket protocol errors return `{type:"error", code, message, correlation_id?}` without terminating the process.
- Store backpressure: bounded DB queue returns `no_buffer_space` asynchronously rather than blocking; Store failure in maintenance is logged and loop continues.
- Worker resilience: spool preserves events across disconnect/crash/restart; reconnect backoff with jitter; retries idempotent by session sequence cursor; pending hub requests have timeouts and cancel callbacks; task operations have timeout/cancel controls and process-tree termination; lease renewal loops keep ownership alive.
- External integrations: bounded queues/timeouts, transient vs permanent failure classification, shutdown flush for pi, idempotent ack retry.

### 7.3 Logging and observability

- glog initialized at process startup (`InitLogging`); structured key=value log lines for lifecycle, task/lease/gate transitions, protocol errors, retention counts, shutdown signals.
- `GET /healthz` returns status/version on both hub and worker ingest endpoint.
- WebUI receives notification deltas; snapshots provide current state; no metrics export/dashboard (out of scope v1).
- Secrets/tokens are excluded from logs, URLs and response bodies.

### 7.4 Validation responsibilities

- **CLI:** hand-written parsers validate option presence, ranges, cross-option constraints (TLS pair, forge triple, SSH options, worker ingest loopback), and fail with exit code 2 + usage.
- **Protocol:** shared parse/validate functions check JSON shape, size limits, version, correlation ID format and business field constraints before Store mutation.
- **Domain rules:** Store transactions enforce ownership, capabilities, lease overlap, state transitions, attach-code hash consumption, idempotent consumption and alert dedupe.
- **Worker policy:** gate policy classifies destructive/network/forced-push operations; shell invocation checks explicit command form; process executor bounds output/timeout.
- **Routing:** HTTP route handlers check method, auth, positive IDs, body size and JSON object shape before calling Store.

### 7.5 Configuration management

- Hub config defaults are compile-time constants (`src/hub/config.h`) with `static_assert` tie-ins to usage text; runtime configuration is CLI arguments (no config file).
- Worker config likewise defaults in `worker/config.h`, documented in `kWorkerUsage`; service installers render arguments into unit/plist/SCM registration.
- Pi/kilocode integration config comes from environment variables and VS Code SecretStorage/settings; loopback URLs validated at startup/command time.
- No feature flags; optional features are disabled by omitting config (forge, TLS, git repos, runtime command, push remote).

---

## 8. Service Communication Patterns

### 8.1 Protocols and formats

| Boundary | Protocol | Format / auth |
|---|---|---|
| Browser ↔ Hub | HTTP/1.1 + WebSocket, optional TLS | JSON bodies/frames; HttpOnly operator cookie for `/api/*` and `/ws/ui` |
| Worker ↔ Hub | WebSocket `/ws/worker` over plain or TLS | JSON text frames; bearer worker token at upgrade; `hello` protocol version handshake |
| Runtime ↔ Worker | Loopback HTTP/1.1 | JSON; bearer ingest token; endpoints `/events`, `/attach`, `/messages`, `/inbox`, `/inbox/ack`, `/healthz` |
| Hub ↔ Forge | HTTPS (or loopback HTTP) REST | Gitea/Forgejo subset; `Authorization: token` header |
| Git ↔ Hub | SSH/local git transport + managed `pre-receive` hook | Hook exits nonzero on policy violation; JSONL audit file ingested by hub |
| Hub → Browser | `/ws/ui` push notifications | JSON `{type, <id field>}` deltas mostly trigger snapshot refreshes; `event` notifications include full event fields |

### 8.2 Request/response and async patterns

- **HTTP snapshots:** request handler parses query, calls `RunAsync` → Store callback, awaits timer-backed waiter, returns JSON; no blocking DB calls on io_context.
- **Worker WS request/response:** worker sends frame with `correlation_id`; hub `WorkerConnection` keeps pending completion map (max 32), replies `*_sent/*_claimed/*_attached/*_updated/...` echoing correlation; unknown/invalid frames return error with stable code. Hub-initiated requests (checkpoint export/import) have their own correlation IDs and worker responses echo them.
- **Push channel:** hub `WorkerConnection::PushFrame` pushes hub→worker frames (`lease_revoked`, `gate_decision`, `agent_message`, checkpoint request) through bounded queue; UI notifications go through `Broadcaster` weak subscribers. Outbound queue overflow or write failure disconnects the slow consumer.
- **Idempotency:** event dedupe by `(machine_id, session_id, seq)` + session `acked_seq`; agent message delivery acknowledges `queued`→`delivered` once; consumption is idempotent; git audit line numbers idempotent; checkpoint import always creates new session.
- **Time budgets:** HTTP idle 30 s, body/header limits; worker request/attach waits 10 s; forge waits 15 s hub / 10 s request; runtime task timeout configurable; reconnect backoff bounded by min/max.
- **Versioning:** `kProtocolVersion=1` in hello/welcome; schema versioned via PRAGMA user_version; no URL versioning for REST API in v1; stable error codes are contract-tested.

### 8.3 Service discovery and deployment topology

- No service discovery; hub URL for workers and forge URL/repo mappings are explicit configuration.
- Hub binds only allowed loopback/Tailscale addresses; remote access uses direct TLS or local Tailscale serve; worker connects outbound to configured URL.
- Local runtime hooks discover worker via configured loopback URL/token; workers advertise `repo:<name>` capabilities for task routing.

---

## 9. Technology-Specific Architectural Patterns

### 9.1 C++20 / Asio / Beast

- **Awaitable coroutine services:** `asio::awaitable<T>` methods with `co_spawn` and `asio::detached` for top-level loops; all I/O uses `asio::as_tuple(asio::use_awaitable)` to handle error codes without exceptions.
- **Executor discipline:** hub uses `io_context` + `strand` per connection; runtime state fields are touched on connection executor; Store callbacks post back to originating executor. Worker uses one `strand<io_context::executor_type>` for `WorkerRuntime` shared state.
- **Timers as coordination primitives:** `steady_timer` wake timers for WS sender loops, maintenance timer, heartbeat/reconnect/gate wait/lease renewal/branch polling, request timeout waiters and shutdown grace polling.
- **Bounded queues / fan-out:** WS outbound deque limit 64 (`kMaxOutgoingFrames`), Store DB queue limit 1024, worker pending hub request limit 32; `Broadcaster` uses `weak_ptr` subscribers and broadcasts outside lock.
- **Type-erased transport:** `WsStream`/`WsStreamImpl<Layer>` allows plain and TLS streams to share WS connection lifecycle without virtual inheritance of Beast stream types.
- **RAII wrappers:** `SqliteConnection`/`SqliteStatement`, `std::unique_ptr` for PIMPL and read DB, `shared_from_this` for async connection coroutines; no raw new/delete in project code.
- **No exceptions/RTTI build:** `-fno-exceptions -fno-rtti` (non-MSVC) and `exception_hooks.cc` termination handler; business errors use `Result<T>`/`error_code`.

### 9.2 SQLite persistence patterns

- Single writer connection + read-only snapshot connection; WAL, foreign keys, busy timeout; no ORM.
- Transactional migrations at startup; operational transactions wrap multi-statement state transitions.
- FTS5 content table with triggers keeps search index synchronized; retention deletes rows and triggers delete FTS entries.
- `SELECT EXISTS` prechecks avoid unnecessary transactions for cleanup sweeps; `sqlite3_changes` returns deleted counts.

### 9.3 Plain JavaScript WebUI

- No modules/framework/build; single script loaded by `index.html`.
- Global `state`, rendering functions by panel, DOM built with `createElement`/`textContent` (avoids HTML injection via server strings).
- Snapshot-first rendering with WebSocket-triggered debounced targeted refreshes (`scheduleAlertsRefresh`, `scheduleMessagesRefresh`, etc.).
- Client-side filter state in memory is independent of server snapshots; forms prevent default submit; input/change events apply immediately; alert/message empty-state messages distinguish no data from no matches.

### 9.4 TypeScript/CommonJS integrations

- Pi extension is a host extension using Node/pi APIs indirectly; no build step, runs under Node type-stripping or Pi loader; sanitization and bounded queues isolate runtime callback behavior from network failures.
- Pi Web card is a self-contained module rendered in sandboxed frame using theme CSS vars and `card.send`/`card.cancel`; no network access in card.
- Kilocode extension uses CommonJS `client.js` wrapper around `fetch` with URL/token/auth validation and no external dependencies; VS Code APIs are injected as module dependency for testability.

### 9.5 Platform adapters

- `ProcessExecutor` contains POSIX vs Windows process group/job object behavior behind one async interface.
- `windows_service.cc` is the only SCM-specific code; compiled on all platforms but active on Windows.
- Packaging installers are OS-specific scripts (`systemd`, `launchd`, PowerShell SCM) that render service definitions and pass arguments safely.

There are no detected .NET, Java, React, Angular, Python, Flutter or container/orchestration application patterns in this repository.

---

## 10. Implementation Patterns

### 10.1 Interface design and abstraction boundaries

- **Small interface + concrete adapter where platform differs:** `WsStream` abstracts Beast WS; `ProcessExecutor` hides POSIX/Windows process mechanics; `git_worktree` exposes awaitable functions rather than a class hierarchy; `IngestServer` takes injected callbacks instead of knowing `WorkerRuntime` internals.
- **Value structs at boundaries:** protocol structs and Store records (`TaskRecord`, `LeaseRecord`, `GateRecord`, etc.) carry plain values/JSON; conversion to JSON is centralized in `*ToJson`.
- **PIMPL for public components:** `HttpServer` and `ForgeClient` hide implementation types from their headers, keeping includes and rebuild surface small.

### 10.2 Service implementation patterns

- **Coroutine orchestration:** top-level `Run()` starts long-lived connection loop; `Connection` spawns reader/writer/task loops on same strand; `TaskRunner` uses timers and state in `ActiveTask`, communicating through callback-based `Request` awaitables with correlation waiters.
- **State machine transitions:** task states (`pending → claimed → running → waiting_gate → done/failed/cancelled`), lease states (`active → expired/released/revoked`), gate states (`pending → approved/denied/expired`), message states (`queued → delivered → consumed`), alert states (`active → resolved`) are enforced in single-writer transactions; callbacks push only deltas, never authoritative state.
- **Failure classification:** Store returns stable business error codes; HTTP routes map to status; worker treats hub error codes distinctly; protocol errors log and continue connection.

### 10.3 Repository/query implementation patterns

- `Store::SubmitDb` wraps a lambda returning `Result<T>`; completion callback receives moved result via shared state. `SubmitSnapshot` additionally holds `read_mutex_` and runs query against read-only connection.
- Mutating operations follow this repeated pattern:
  1. validate request fields / decode JSON;
  2. `BeginTransaction`;
  3. prepared `SELECT`/`UPDATE`/`INSERT` with binding and `Step()` checks;
  4. on failure `RollbackDbFailure<T>`;
  5. on success `CommitTransaction`;
  6. return value or typed business failure.
- Pruning uses `retention_ms <= 0 || now_ms <= retention_ms` early return, `cutoff = now_ms - retention_ms`, `SELECT EXISTS` precheck, then transaction with `DELETE` and `sqlite3_changes`.

### 10.4 HTTP/API handler patterns

- `RouteHttp` dispatches by method/path before awaiting handler; auth middleware sits between path parsing and route logic for `/api/*`.
- Handlers parse body as JSON object with `ParseJsonObject`, extract required fields with validation helpers, call `RunAsync<T>` or `RunSnapshot`, serialize results with `MakeJsonResponse`/`MakeErrorResponse`.
- Worker request helpers generate correlation IDs, register completion waiters, enforce timeouts (`RunAsyncWithTimeout`) and translate failures to stable HTTP errors (`worker_offline`, `worker_timeout`, `worker_busy`, etc.).

### 10.5 Domain model and validation patterns

- Protocol parsers are strict about types/cardinality and limits; unknown fields are ignored where appropriate; malformed frames produce structured errors.
- Machine IDs validated `[A-Za-z0-9._-]+` not starting with `.`; path globs validated as repo-relative POSIX patterns; URLs validated as origins with scheme/host/port constraints; body sizes bounded at protocol/HTTP layers.
- Attach codes are one-time secrets stored only as hash; task JSON never exposes code/hash.
- Alert dedupe keys are type-specific (`machine:<id>`, `session:<machine>/<session>`, task/ref/message keys) and active uniqueness is enforced by partial unique index.

### 10.6 Worker runtime patterns

- Spool is updated synchronously on worker strand; network sends are asynchronous batches; ack compaction happens after hub cursor advances.
- TaskRunner creates per-task timers (lease renew, branch progress, attach wait), cancels/cleans them in `finally`-style coroutine unwinding, and releases leases before terminal failed/done updates where required.
- Runtime command argv placeholders/env expansion is centralized in `BuildRuntimeOperation`; gate checks happen before process launch; timeout/cancel controls propagate into `ProcessExecutor`.
- Push behavior is opt-in via `--push-remote`; SSH requires explicit command/key and emits audit-friendly git errors.

### 10.7 WebUI incremental render pattern

- `refreshAll` fetches initial snapshots in parallel; each notification type maps to a scheduled refresh function guarded by boolean flags to coalesce bursts (`alertsRefreshScheduled`, etc.).
- Client-side filters store normalized lowercase values; filter predicates pure over snapshot objects; clearing resets DOM controls then re-renders from `state.alerts`/`state.messages` without server round trip.
- Related alert buttons call `locateAlert(id)` which updates highlighted id, scrolls into view and toggles class in existing list DOM.

---

## 11. Testing Architecture

### 11.1 Test boundaries and organization

- **Primary seam:** process-level black-box tests in `tests/hub_blackbox_test.cc` (~7,900 lines) drive real compiled `agent_hubd` and `agent_worker` binaries over public HTTP/WS protocol, using temporary directories/ports/databases.
- `tests/support.{h,cc}` provides blocking HTTP/HTTPS request helpers, `ChildProcess`, `WsClient`, free-port picker and TLS fixture helpers; tests do not include hub/worker internals beyond shared protocol/common.
- **Coverage groups:**
  - auth, cookie login, health/static assets;
  - worker handshake/version refusal, event dedupe/replay/cursor ack;
  - snapshots and query validation;
  - task lifecycle, capability/lease conflict, auto-claim, cancellation;
  - lease grant/renew/release/expiry/disconnect/revoke;
  - gate request/approve/deny/expiry;
  - attach mode/attach code rotation/one-time behavior;
  - checkpoints export/import/dropped fields;
  - alerts thresholds/lease conflict/branch drift/token budget/dedupe/recovery/retention;
  - event/message/alert retention and zero-disable;
  - agent-to-agent and operator messages, delivery, inbox fetch/consume;
  - forge PR create/refresh against local `MockForgeServer` HTTP fixture;
  - git hooks/worktree/push and branch convention rejection;
  - TLS/WSS, graceful shutdown/restart persistence;
  - protocol malformed/unknown frames and slow consumer backpressure;
  - CLI limits/help and installed package smoke.
- **Extension tests:** `tests/pi_extension_test.mjs` and `tests/kilocode_extension_test.mjs` run under Node with fake extension APIs/DOM and real hub/worker loopback endpoints to verify event sanitization/queueing, inbox injection/ack, panel props/send, commands, polling and error paths.
- **Package smoke:** `tests/package_smoke_test.cmake` performs `cmake --install`, runs installed binaries with help, checks Windows/POSIX installer output (`--dry-run`/`--print`) without modifying host.
- **Repository hygiene:** `tests/repo_hygiene_test.sh` self-tests `scripts/check-repo-hygiene.sh` against temporary repos, then CTest checks current checkout.

### 11.2 Test doubles and data

- Real hub/worker binaries are the system under test; test fixtures use in-process mini clients (`WsClient`) and local mock forge HTTP server (no external services/network).
- Runtime execution tests use scripted executable/scripts as task runtime and temporary git repos/worktrees; TLS tests generate ephemeral certificate files in temp dirs.
- No browser automation/DOM test seam; WebUI behavior is asserted via embedded asset serving assertions and UI WebSocket protocol tests (static asset assertions include controls/filter strings/CSS class names).

### 11.3 Tools and CI integration

- GoogleTest + CTest; CMake presets `debug`, `release`, `asan`, `mingw-debug`, `mingw-release`.
- CI matrix: Linux/macOS release build+test+install+artifact, Windows MinGW release build+test+install+artifact, Linux ASan/UBSan, Linux clang-tidy over `src/*.cc` after generating WebUI asset headers, Linux repo hygiene/setup/hook. Node 22 is set up for extension tests.
- CTest timings/limits protect against hangs; tests assert externally observable behavior rather than log wording or private internals.

---

## 12. Deployment Architecture

### 12.1 Runtime topology

```mermaid
flowchart TB
    subgraph HubHost["Always-on hub host (Linux x86_64 recommended)"]
        Hubd["agent_hubd<br/>systemd service"]
        DB[("SQLite WAL database<br/>agent_hub.sqlite3")]
        Repos["Bare git repositories<br/>managed pre-receive hooks"]
        Hubd --> DB
        Hubd --> Repos
    end

    subgraph LaptopA["Laptop / machine A"]
        WorkerA["agent_worker run<br/>systemd/launchd/SCM"]
        RuntimeA["pi runtime"]
        WorkerA --> RuntimeA
        RuntimeA -->|loopback ingest| WorkerA
    end

    subgraph LaptopB["Laptop / machine B"]
        WorkerB["agent_worker run<br/>service"]
        VSCode["kilocode in VS Code<br/>Remote-SSH"]
        VSCode -->|loopback HTTP| WorkerB
    end

    WorkerA -->|WSS outbound| Hubd
    WorkerB -->|WSS outbound| Hubd
    Browser["Operator browser"] -->|HTTPS/WSS| Hubd
    Forge["Gitea / Forgejo"] <-->|REST PR API| Hubd
```

### 12.2 Packaging and service management

- CMake `install` stages a flat directory: `agent_hubd`, `agent_worker`, required runtime shared libraries (adjacent; install RPATH `$ORIGIN` on Linux / `@loader_path` on macOS), and OS-specific installers.
- **Hub Linux:** `packaging/install-hub-service.sh` renders systemd unit (working dir default `/var/lib/agent-hub`, `Restart=on-failure`, SIGTERM, journal logs), installs to `/etc/systemd/system`, enables/starts; supports `--print` preview; requires root.
- **Worker:** `packaging/install-worker-service.sh` installs Linux systemd (system or `--user`) or macOS launchd (`LaunchDaemon`/`LaunchAgent` with background process type/keepalive); `packaging/install-worker-service.ps1` registers native Windows SCM service with `agent_worker service <name> <dir>`, automatic restart recovery and log redirection; both support preview and write owner-only service files where secrets appear.
- **Hub TLS/WSS:** direct TLS configured with `--tls-cert`/`--tls-key` PEM pair; without them plain HTTP/WS for local loopback development. Workers use `wss://` with required `--ca-bundle` PEM and hostname verification; plain `ws://` rejects `--ca-bundle`.
- **Exposure constraint:** hub refuses bind addresses outside loopback/Tailscale ranges; intended access path is local/Tailscale, optionally via `tailscale serve`.
- **Configuration across environments:** hub/worker arguments passed through service installers/SCM; runtime integration env vars (ingest URL/token/session id) are supplied to worker/runtime environment; no containerization or cloud-specific deployment code in repository.
- **CI artifacts:** `agent-hub-linux-x64`, `agent-hub-macos`, `agent-hub-windows-x64` uploaded from release build/install jobs.

---

## 13. Extension and Evolution Patterns

### 13.1 Adding a new feature while preserving architecture

1. Update `.scratch/agent-hub/spec.md` first when contracts/decisions change; update README/CLI docs with validation text where applicable.
2. Put pure shared behavior/types in `common` or `protocol`; avoid transport/persistence leakage.
3. For a new protocol frame/message: add constants/structs/parse/build validation in `src/protocol`, hub dispatch in `WorkerConnection`/`HttpServer`, worker handler in `Connection`/`TaskRunner`/`IngestServer`, and black-box tests in `tests/hub_blackbox_test.cc`.
4. For a new persisted domain operation: add schema migration in `Store::Migrate`, record structs/JSON converters in `store.h/cc`, transaction method with stable failure codes, expose via HTTP/WS or maintenance loop, and test through public seam.
5. For a new alert type: define trigger/resolve conditions in `Store` event processing or `EvaluateAlertsAsync`, use type-specific dedupe key and details JSON, extend WebUI type filter options, document spec/README and add retention/notification tests.
6. For a new WebUI control: edit `src/hub/web/index.html`, `app.js`, `app.css` with no build chain; add static asset assertions in `HealthAndStaticAssets` and use existing snapshot/notification patterns; do not introduce disk path serving.

### 13.2 Modification safety rules

- Preserve stable error codes and JSON field names; add optional fields rather than breaking existing snapshots.
- Keep active alert uniqueness and active-alert retention invariants; never prune queued/delivered messages or active alerts.
- Keep all SQLite access inside Store/database thread; never call SQLite from `io_context`.
- Keep all network I/O on the single `io_context` with per-connection strands; use bounded queues/timeouts for new paths.
- Keep no-exception/no-RTTI build clean; use `Result<T>`/error codes and RAII.
- When changing schema, append migration step and bump `kSchemaVersion`; never mutate old migration scripts.
- Keep embedded asset serving in-memory; update tests to reflect changed asset strings/IDs.

### 13.3 Integration extension patterns

- New runtime adapter: implement against worker loopback ingest API (`/events`, `/messages`, `/inbox`, `/inbox/ack`, optional `/attach`), validate loopback URL/token, keep runtime-specific parsing/sanitization in adapter, never bypass worker spool/hub ledger.
- New external system: add a dedicated client (like `ForgeClient`) on hub `io_context` with explicit timeouts/size caps/secret handling, validate config origins, map failures to stable codes; keep secret out of logs/URLs/JSON.
- New executor/platform: keep `Operation` structured argv/env/cwd/timeout and isolate OS-specific launch/kill/service code behind adapters.

### 13.4 Deprecation and compatibility

- Protocol version mismatch is refused explicitly with error frame; future incompatible protocol bumps should update `kProtocolVersion` and handshake handling.
- Schema migrations are forward-only; hub refuses newer DB schema than binary. Deprecating JSON fields requires snapshot compatibility tests and spec update.
- Worker spool format is versionless JSON records; changes must preserve backward-readable append/truncate behavior or include explicit record versioning and migration strategy.

---

## 14. Architectural Pattern Examples

### 14.1 Error-as-value boundary (`src/common/result.h`)

```cpp
template <typename T>
class Result {
 public:
  static Result Success(T value);
  static Result Failure(std::string code, std::string error);
  bool ok() const;
  const T& value() const;
  const std::string& error_code() const;
  const std::string& error() const;
};
```

Callers branch on `ok()`/`error_code()` and propagate `Failure` without exceptions; protocol/session code uses `Result<T>` for validation and Store callbacks.

### 14.2 Type-erased WS transport (`src/hub/http_server.cc`)

```cpp
class WsStream {
 public:
  virtual asio::awaitable<ErrorCode> Accept(
      const http::request<http::string_body>& request) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncRead(
      beast::flat_buffer& buffer) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncWrite(
      asio::const_buffer buffer) = 0;
  virtual bool GotText() const = 0;
  virtual tcp::socket& LowestSocket() = 0;
};
```

`WsStreamImpl<Layer>` instantiates for plain `tcp_stream` and TLS stream, allowing `WsConnectionBase`, `WorkerConnection` and `UiConnection` to share one bounded queue/sender/receiver implementation.

### 14.3 Bounded single-writer queue and completion hop (`src/hub/store.cc`)

```cpp
bool Store::Enqueue(DbOp op) {
  bool queued = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!stop_requested_ && queue_.size() < kMaxPendingDbOps) {
      queue_.push_back(std::move(op));
      queued = true;
    }
  }
  if (queued) {
    queue_cv_.notify_one();
    return true;
  }
  if (op.complete) {
    auto complete = std::move(op.complete);
    boost::asio::post(*io_, [complete = std::move(complete)]() mutable {
      complete(boost::system::errc::make_error_code(
          boost::system::errc::no_buffer_space));
    });
  }
  return false;
}
```

Mutations serialize on the database thread; completion callbacks are posted to `io_`, while transport handlers await them via `RunAsyncWithTimeout`.

### 14.4 Transactional prune pattern (`Store::PruneAlertsAsync`)

```cpp
void Store::PruneAlertsAsync(std::int64_t now_ms,
                             std::int64_t retention_ms,
                             ResultCompletion<int> complete) {
  SubmitDb<int>(
      [now_ms, retention_ms](sqlite3* db) -> common::Result<int> {
        if (retention_ms <= 0 || now_ms <= retention_ms) {
          return common::Result<int>::Success(0);
        }
        const std::int64_t cutoff_ms = now_ms - retention_ms;
        ErrorCode ec;
        // 1. SELECT EXISTS(...) precheck returns Success(0) if no rows match.
        // 2. BeginTransaction; prepare/bind/step DELETE FROM alerts
        //    WHERE state = 'resolved' AND resolved_at_ms IS NOT NULL
        //    AND resolved_at_ms < ?; rollback on any failure.
        const int removed = sqlite3_changes(db);
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        return common::Result<int>::Success(removed);
      },
      std::move(complete));
}
```

The same shape is used for event/message retention and domain mutations, with rollback on any prepare/step/commit failure.

### 14.5 Worker runtime single-strand ownership (`src/worker/worker.h`)

```cpp
class WorkerRuntime {
  boost::asio::strand<boost::asio::io_context::executor_type> strand_;
  Spool spool_;
  std::unique_ptr<IngestServer> ingest_;
  std::shared_ptr<boost::asio::ssl::context> tls_context_;
  ...
};
```

`IngestServer`, `Connection`, `TaskRunner` callbacks and spool mutation all post/run on `strand_`, eliminating locks around spool/session state while keeping network handlers asynchronous.

### 14.6 Request correlation and timeout pattern (`HttpServer::SendWorkerRequest`, `WorkerConnection`)

Hub generates a correlation id, registers a completion in `WorkerConnection::pending_requests`, sends a build frame, and awaits `RunAsyncWithTimeout`; worker replies echo the correlation id; completion resolves/cancels the waiter; timeout returns `worker_timeout`. Worker→hub requests use the same `Request` waiter pattern in `TaskRunner`.

### 14.7 Extension boundary example (Pi EventShipper/InboxConsumer)

`EventShipper` keeps a bounded queue, serializes sends, classifies HTTP/network outcomes into `ok`/`drop`/`retry`, backs off retry timer, and flushes on shutdown; `InboxConsumer` polls `/inbox`, injects via `pi.sendMessage` once per message id, then acknowledges via `/inbox/ack` with retry without re-injection. Both stay outside hub/worker process boundaries and only speak loopback HTTP.

---

## 15. Architectural Decision Records

### ADR-1: Single-writer SQLite ledger behind an async facade

- **Context:** Hub must serve concurrent HTTP/WS clients without blocking the event loop or corrupting state on crashes; project is intentionally small/self-hosted.
- **Decision:** One database thread owns a bounded operation queue; writes use one read-write connection, snapshots use a read-only connection, completions post to Asio executor; WAL/FTS5/foreign keys enabled; migrations embedded transactionally.
- **Consequences:** Simple deterministic concurrency and testability; all DB work serialized (acceptable for toy scale); no direct DB calls from transport; backpressure surfaces as async failure.

### ADR-2: Hub-centric, outbound-only worker topology

- **Context:** Machines are behind NAT/ephemeral laptops; control plane should not require inbound SSH/ports; code movement must not sync dirty worktrees.
- **Decision:** Workers connect outbound over WSS to hub; hub never initiates worker connections; code moves via git branches/bare repos; handoff uses neutral checkpoints.
- **Consequences:** Easy NAT/security model and graceful reconnect; worker needs local spool/reconnect logic; hub is single point of coordination (by design).

### ADR-3: C++20 with exceptions/RTTI disabled and coroutine error-code flow

- **Context:** Toy-learning project on Boost.Asio; cross-platform binary builds; desire predictable error handling.
- **Decision:** C++20, `-fno-exceptions -fno-rtti` for project code; `Result<T>` + `error_code` + `asio::as_tuple(asio::use_awaitable)`; glog for diagnostics; no raw new/delete.
- **Consequences:** Explicit failure paths and Ray/RAII-friendly code; more verbose error propagation; third-party exceptions terminate via hooks; developers must avoid throwing APIs.

### ADR-4: Single `io_context` with strands, timers and bounded queues

- **Context:** Need concurrent connections, async workers, graceful shutdown and slow-consumer protection without thread-per-connection.
- **Decision:** One `io_context` per process (hub/worker/tests); strand per connection, strand for worker runtime; all sockets/timers owned by it; bounded WS outgoing queues, DB queue, hub request limits; cancellation via timers/operations.
- **Consequences:** Predictable execution and clean shutdown; slow consumers disconnected or rejected; blocking work must be offloaded (DB thread/subprocess awaitables); careful lifetime management with shared state/coroutines.

### ADR-5: Embedded static WebUI with snapshot + delta model

- **Context:** Hub should be self-contained with no frontend build chain or filesystem serving risk.
- **Decision:** Plain HTML/CSS/JS embedded at build time; serve from in-memory asset table; initial REST snapshots plus `/ws/ui` notification deltas; debounced client refresh; filters client-side.
- **Consequences:** Zero build/runtime asset dependencies and simple security boundary; no component framework; UI behavior tested by asset assertions/protocol tests rather than browser automation.

### ADR-6: Git-only code movement with hub-managed hooks

- **Context:** Live working-tree sync corrupts git state; task edits need isolation and auditability.
- **Decision:** Per-task branch/worktree on worker; hub hosts bare repos; managed `pre-receive` hook rejects protected/non-convention/non-fast-forward pushes and writes JSONL audit; hub ingests events under synthetic `hub-git` session; optional forge PR integration never auto-merges.
- **Consequences:** Auditable, recoverable code flow and cross-platform-safe git transport; requires configured git/SSH push options and bare repo setup; hooks must remain managed/unmodified.

### ADR-7: Explicit lossy handoff via neutral checkpoints

- **Context:** pi and kilocode have incompatible local transcript formats; sharing live session state is unsafe.
- **Decision:** Export task session events into neutral messages/files/dropped-note checkpoint; import creates new session on destination worker; unknown/runtime-specific state reported dropped; never mutate source session.
- **Consequences:** Cross-runtime continuation with honest information loss; checkpoint lifetime tied to task; no transcript-format adapters in hub.

### ADR-8: Coarse-grained retention with invariant-preserving deletion

- **Context:** Long-running ledger accumulates events/messages/alerts; must bound storage without losing operational state.
- **Decision:** Configurable ms-based retention (`0` disables, max 365 days) for events, consumed messages and resolved alerts; event pruning preserves session cursor/usage and checkpoints; messages prune only consumed; alerts prune only resolved with non-null resolved time, active never pruned; pruning emits no notifications.
- **Consequences:** Storage bounded and operational invariants preserved; history beyond window naturally absent from snapshots; requires tests for boundary/active/disabled behavior.

### ADR-9: Durable spool with at-least-once delivery and high-water dedupe

- **Context:** Workers may disconnect/sleep/crash while runtimes emit events; hub requires ordered, duplicate-free session history.
- **Decision:** Worker appends length-prefixed JSON spool records with monotonic per-session sequence; hub dedupes by session `acked_seq` + unique constraint; acks compact spool; replay after pruning stays ignored.
- **Consequences:** No event loss on reconnect/restart and idempotent delivery; local spool disk usage bounded by config; cleanup/compaction logic must preserve sequence high-water marks.

### ADR-10: Separate operator/machine/ingest identities and loopback-only ingest

- **Context:** Browser, fleet workers and local runtime hooks have different trust boundaries.
- **Decision:** Operator token → HttpOnly in-memory cookie; per-machine worker bearer tokens hashed/revocable in ledger; worker ingest endpoint binds loopback only with separate token; integrations read token from env/SecretStorage; TLS/WSS with explicit CA bundle for remote.
- **Consequences:** Clear least-privilege boundaries and no token exposure in URLs/JS storage; local setup requires managing three credential types and CA bundle for WSS.

---

## 16. Architecture Governance

- **Specification-driven contracts:** `.scratch/agent-hub/spec.md` records product scope, protocol/JSON contracts, persistence invariants, alert semantics, testing decisions and out-of-scope items; changes to contracts should update spec and README.
- **Repository guide:** `AGENTS.md` defines build/test presets, code conventions, scope/commit conventions and required baseline-then-change verification.
- **Code style/tooling:** `.clang-format`, `.clang-tidy`; C++ builds with `-Wall -Wextra -Wpedantic`, ASan/UBSan preset; clang-tidy CI job checks all `src/**/*.cc` with compile commands and generated asset headers.
- **Repository hygiene contract:** `.gitattributes` forces LF text and restricts binary exemptions to `*.png`/`*.ico`; `scripts/check-repo-hygiene.sh` checks attributes, case-insensitive tracking collisions, symlink modes, LF in index/worktree and Git config; `scripts/setup-repo-hygiene.sh` installs pre-commit hook; CI runs hygiene and self-test on Linux and Windows.
- **Automated tests:** CTest runs black-box suite, hygiene self-test, package smoke, extension tests when toolchain present; CI matrix builds/tests/installs on Linux, macOS, Windows MinGW, plus sanitizers/clang-tidy/hygiene.
- **Review practices evident:** spec/readme sync, black-box tests as acceptance seam, no browser automation seam, stable error-code assertions, asset-serving assertions for WebUI changes, no private-internal unit-test seams for domain behavior.
- **Documentation upkeep:** `README.md` current status/options/runbook; `Project_Architecture_Blueprint.md` (this document) generated from commit state; update blueprint when module boundaries, protocol, schema, deployment or testing architecture materially changes.

---

## 17. Blueprint for New Development

### 17.1 Development workflow by feature type

| Feature | Starting point | Required layers / tests |
|---|---|---|
| New event type / payload | Protocol constants/validation; worker/integration emit; Store event handling if semantic | `src/protocol`, `src/hub/store.cc` event transaction, black-box event/alert tests |
| New coordination mutation (task/lease/gate) | Spec + protocol request/response; Store transaction; hub route or WS dispatch | `src/protocol`, `src/hub/store.{h,cc}`, `http_server.cc`, worker client if applicable, black-box tests |
| New alert type | `AlertConfig` if threshold; trigger/resolve in Store; unique dedupe key/details; WebUI filter option | `store.cc` (event/sweep), `app.js/index.html` filter, spec/README, tests |
| New WebUI control/panel | `src/hub/web/index.html`, `app.js`, `app.css`; use snapshot/delta pattern | `HealthAndStaticAssets` assertions; UI WS tests if new notification; keep no build chain |
| New retention domain | Config constant/default/usage/parser; Store prune method with precheck/transaction; maintenance call; log | `config.h`, `main.cc`, `store.{h,cc}`, `http_server.cc` Maintain loop, retention + CLI tests, docs |
| New integration adapter | Loopback ingest API; auth/URL validation; bounded queue/retry | integration files, Node integration test with real worker/hub, README |
| New git/executor behavior | Structured `Operation`; worker adapter; policy config | `worker/process_executor` or `git_worktree`, `gate_policy`, black-box worker tests with fixture |
| New platform service | Packaging installer + process entry | packaging script, package smoke assertions, CI platform job |

### 17.2 Implementation templates

- **Store operation skeleton:**

```cpp
void Store::SomeMutationAsync(Input input, ResultCompletion<Record> complete) {
  SubmitDb<Record>(
      [input = std::move(input)](sqlite3* db) -> common::Result<Record> {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<Record>::Failure(ec.message());
        }
        // prepare/bind/step; on error RollbackDbFailure<Record>.
        // Validate business state; return Failure("code", "message").
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<Record>(db, ec.message());
        }
        return common::Result<Record>::Success(std::move(record));
      },
      std::move(complete));
}
```

- **HTTP route/handler skeleton:** add `kSnapshotRoutes` entry or `RouteHttp` branch under `/api/` auth; parse query/JSON; validate; `co_await RunAsync<T>` or `RunSnapshot`; map `Result` failure to stable status/code; return `MakeJsonResponse`/`MakeErrorResponse`.
- **Worker timer loop skeleton:** create `steady_timer` on executor; loop with `expires_after`/`async_wait(asio::as_tuple(...))`, check stop/cancel errors; make cleanup idempotent in owning coroutine; share state through strand-confined structs.
- **WebUI addition:** add IDs to `index.html`; store/filter/apply/render pure helpers in `app.js`; attach `input`/`change`/`submit` listeners in `boot()`; add CSS in `app.css`; update `HealthAndStaticAssets` assertions.

### 17.3 Common pitfalls

- Calling SQLite or blocking filesystem/git/process waits from `io_context` — always use Store DB thread or async adapters.
- Touching Store completion objects from DB thread or assuming callbacks run on connection strand — post via executor, keep lifetimes shared.
- Forgetting `asio::as_tuple` / ignoring timer cancellation errors — can terminate or spin on shutdown; review coroutine unwinding.
- Introducing exceptions/RTTI or raw new/delete — build flags/AGENTS forbid; use `Result<T>`, RAII, `unique_ptr`.
- Serving assets from disk or adding a frontend build step — violates embedded asset contract and security boundary.
- Pruning active alerts or queued/delivered messages; emitting notifications for prune sweeps — violates documented invariants.
- Breaking idempotency: event seq/acked_seq, attach code one-time hash, message delivery/consumption transitions, git audit line idempotency.
- Losing secret hygiene: putting tokens in URLs/query logs/JSON responses/JS storage; forge/config URL validation bypass.
- Changing worker protocol without correlation IDs/stable error codes or updating both parser/builder and black-box tests.
- Assuming case-sensitive paths or LF/CRLF preservation — repo hygiene and cross-platform tests are part of the build contract.
- Adding browser automation or violating "no exceptions/RTTI" in tests/build files without updating spec/testing decisions.

### 17.4 Keeping this blueprint current

Update this document whenever any of these change:

- new executable/module, CMake target or dependency boundary;
- protocol frame/version/error-code contract or HTTP endpoint set;
- schema table/migration/retention policy or alert invariant;
- authentication/config/deployment topology or packaging installer flow;
- test seam/CI matrix or new integration runtime.

**Generation note:** This blueprint was generated on 2026-12-19 from repository commit `f6bb021` using automatic technology/pattern detection and comprehensive analysis; it should be reviewed alongside `.scratch/agent-hub/spec.md` before major architectural changes.
