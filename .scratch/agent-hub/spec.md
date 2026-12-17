# Agent Hub — Spec

Status: ready-for-agent

## Problem Statement

The owner runs local coding agents on more than one personal machine: a pi (pi-web) agent on one host, the kilocode extension inside VS Code on another, and likely more machines later. Each agent's session state, transcript and working tree live only on the machine where that agent runs. A VPN (Tailscale) gives IP connectivity between the machines, but it does not give the owner any of the following:

- one place to see every machine, session, live activity stream, heartbeat and reported usage;
- a shared ledger that stops two agents from working on the same task, branch or paths at the same time;
- a safe way to move code between machines (file-level bidirectional sync of a live working tree corrupts git state, invents phantom diffs and loses data);
- a way to continue a session on a different machine (pi and kilocode have incompatible local transcript formats and neither is designed for multiple concurrent writers);
- an approval point and alerts for risky agent actions such as destructive shell commands, forced pushes, writes to protected branches, or unbounded network egress.

Platform differences make naive answers worse. Linux, macOS and Windows disagree on SSH server setup, shells and argument quoting, path separators, case sensitivity, line endings, executable bits, symlinks, character encoding, process supervision and sleep behaviour. Any design that hands a command string to a remote shell, rsyncs a dirty worktree, or shares a SQLite file over a network filesystem breaks on at least one of the three platforms.

The owner wants one small self-hosted system ("a toy agent hub") that runs on Linux, macOS and Windows machines, gives a single browser-based monitoring surface, lets multiple local agents cooperate safely, and is built in C++ on Boost.Asio as a vehicle to learn Asio properly.

## Solution

An **agent hub** made of two roles:

- **Hub** — one central service, intended to run on an always-on Linux machine reachable over Tailscale. It owns the shared ledger (machines, sessions, events, tasks, leases, gates, checkpoints), the task scheduler, the protocol, and the embedded browser WebUI. It never initiates connections to workers.
- **Worker** — one background process per machine. It connects outbound to the hub over WSS (plain `ws://` is allowed for local loopback development), registers its machine identity and capabilities, runs dispatched operations through per-OS executor adapters (argv arrays, never shell strings), manages task git worktrees, collects session events from local runtime hooks, and spools events for redelivery while disconnected.

Coordination happens through three ledger primitives instead of shared sessions or synced working trees: **tasks** (unit of work), **leases** (time-bounded ownership of repo-relative path globs) and **gates** (human approval for risky actions). Code moves between machines only through git: a canonical bare repository on the hub, one branch and one worktree per task, and hooks that reject forced pushes and branch-name violations. Sessions are observed as an append-only, read-only event mirror; moving a session to another machine is an explicit, lossy **handoff** through a neutral checkpoint that always creates a new session.

The WebUI is served by the hub with embedded static assets (no frontend build chain). It shows five panels — Machines, Activity, Tasks, Leases, Gates — plus session browsing and handoff controls. First paint comes from plain HTTP/REST snapshots; live updates flow over a hub WebSocket. Workers authenticate with bearer tokens and browsers with an HttpOnly cookie, and the hub binds only to loopback or the Tailscale interface.

kilocode is IDE-bound and is deliberately not part of the control plane: the owner keeps using VS Code Remote-SSH so its session never needs syncing, with optional task-level summaries reported to the hub. pi is integrated through an extension hook that posts events to the worker's loopback endpoint.

## User Stories

1. As an operator, I want to open one WebUI on the hub and see every connected machine with its online state, last heartbeat and declared capabilities, so that I do not have to SSH into each machine to know whether its agents are alive.
2. As an operator, I want a live activity stream showing each session's latest events (tool calls, command results, errors) as they arrive, so that I can tell what every agent is doing without reading raw transcripts.
3. As an operator, I want an alert when an active session emits no event for a configurable period, so that stuck agents do not sit idle unnoticed.
4. As an operator, I want an alert when a machine's heartbeat is lost, so that I know work on it has stopped and its leases will expire instead of blocking the fleet forever.
5. As an operator, I want an alert when a lease-conflict attempt, branch drift, or reported token budget is exceeded, so that anomalies surface without me watching the dashboard continuously.
6. As an operator, I want tasks listed with repo, branch, owning machine, owning session, required capabilities and status, so that I can see who is doing what.
7. As an operator, I want to create a task from the WebUI or API declaring its repo, goal, base ref, required capabilities and path scope, so that any capable worker can claim it.
8. As a worker, I want to register my machine identity, OS, architecture, worker version and capabilities at connection time, so that the hub only sends me work I can actually run.
9. As an operator, I want the hub to refuse to dispatch a task to any worker that does not declare all of the task's required capabilities, so that POSIX-shell-specific work never lands on a Windows machine without a POSIX shell.
10. As a worker, I want to claim a task atomically, so that two machines cannot start the same task at once.
11. As a worker, I want to acquire a time-bounded lease over repo-relative path globs before editing, and be refused when an overlapping lease is held, so that two agents never edit the same files concurrently.
12. As an operator, I want leases listed with holder, scope, task and expiry, and to revoke one from the WebUI, so that I can recover from a stuck or rogue agent immediately.
13. As an operator, I want leases released automatically when the holder disconnects, its lease TTL elapses, or its task is cancelled, so that a crashed laptop never locks work permanently.
14. As a worker, I want to create or reuse a git worktree on a branch named for my machine and task, so that my edits never collide with another agent's checkout.
15. As a worker, I want all subprocess output, lifecycle transitions and git progress reported as sequence-numbered events, so that the hub can rebuild session history and the owner can audit it.
16. As a worker, I want to spool events locally while disconnected and resume from the last acknowledged sequence cursor after reconnecting, so that network loss or machine sleep never loses history and never creates duplicates.
17. As an operator, I want a read-only searchable mirror of each session's events filtered by machine, session or task, so that I can inspect what happened without touching the runtime's local transcript files.
18. As an operator, I want to export a task's session as a neutral checkpoint and import it on another machine as a new session, with fields the target runtime cannot accept reported as dropped, so that I can continue work elsewhere without pretending the two runtimes share live state.
19. As an owner, I want the hub to have no feature that merges transcripts or automatically syncs live working trees, so that nobody mistakes mirrored or handed-off state for a shared live session.
20. As an owner, I want risky actions (destructive shell commands, forced pushes, pushes to protected branches, network egress outside an allowlist) to suspend the task as a pending gate that only a human can approve or deny in the WebUI, so that an unattended agent cannot cause irreversible damage.
21. As an owner, I want every gate decision recorded with the operation's exact argv, who decided it and when, and to expire undecided gates as denied, so that there is an auditable trail and no silent auto-approval.
22. As a machine admin, I want workers to make only outbound connections to the hub, so that I do not need inbound ports, firewall rules or port forwarding on any machine.
23. As a security-conscious owner, I want each worker to authenticate with a revocable per-machine bearer token and browsers with an HttpOnly session cookie issued at login, so that tokens never appear in URLs or in JavaScript-readable storage.
24. As a security-conscious owner, I want the hub to bind only to loopback or the Tailscale interface, so that the raw service is never exposed to untrusted networks.
25. As an operator, I want worker TLS to verify the hub against a configured CA bundle shipped with the install, so that HTTPS works on all three platforms without relying on OpenSSL's missing OS trust-store integration.
26. As an operator, I want one command per OS to install the worker as a background service — systemd on Linux, launchd on macOS, a service wrapper on Windows — so that it survives reboots and logouts without an open terminal.
27. As a laptop user, I want my machine treated as ephemeral: missed heartbeats are normal events, tasks are resumable and leases expire, so that closing the lid does not stall the fleet.
28. As an operator, I want a health endpoint and structured logs, so that service managers and I can tell the hub is alive and why a connection or request failed.
29. As a maintainer, I want every event submission to be idempotent by machine, session and sequence number, and history ordered by sequence numbers plus a hub-assigned received time, so that skewed laptop clocks cannot reorder or duplicate events.
30. As a maintainer, I want the hub to shut down gracefully on termination signals — cancelling timers and sockets, draining the database writer and closing connections — so that restarts never corrupt the ledger.
31. As a maintainer, I want SQLite access confined to a single writer thread behind a bounded queue with read-only connections for queries, so that a slow network client can never block the event loop or corrupt the database.
32. As a maintainer, I want a slow WebSocket consumer to be disconnected once its per-client send queue exceeds a bound, so that one bad browser tab cannot exhaust hub memory.
33. As a learner, I want hub and worker built on Boost.Asio C++20 awaitables with Boost.Beast for HTTP and WebSocket, so that the project exercises strands, timers, cancellation, signals, SSL, channels and graceful shutdown in a realistic setting.
34. As a pi user, I want a pi extension hook that posts session lifecycle and tool events to the worker's loopback endpoint, so that pi sessions appear in the hub while their local JSONL transcript remains the runtime's own backup.
35. As a kilocode user, I want to keep using VS Code Remote-SSH so that kilocode's IDE-bound sessions stay on one machine without entering the hub's control plane, while optional task-level summaries can still be reported.
36. As an operator, I want workers to push commits to the hub's bare repository using a per-machine deploy key with IdentitiesOnly and an explicit absolute ssh command, so that background services never depend on a user's ssh-agent or keychain.
37. As an operator, I want the hub's git hooks to reject forced pushes, branch names outside the agent branch convention and pushes to protected branches, so that every agent code change is traceable and recoverable.
38. As an operator, I want a worker's declared capabilities (shells, toolchains, OS) to come only from its own report and never be inferred by the hub, so that task routing matches what is actually installed on that host.
39. As a contributor, I want the WebUI to be plain embedded HTML/CSS/JS with no build toolchain, served only from an in-memory asset table, so that the hub ships self-contained and cannot be tricked into reading files from disk by path.
40. As a contributor, I want a worker to ship as a per-OS directory containing the executable and the libraries it needs, built by one CMake preset per platform, so that installation is copy plus service registration.
41. As a contributor, I want to test the whole system through one black-box seam — real hub and worker binaries driven over the public protocol — so that tests describe observable behaviour instead of internal structure.

## Implementation Decisions

### Architecture and modules

- One repository, two executables built from shared modules: **protocol** (message types, JSON codec, validation), **hub**, **worker**, and **common** (config, logging, path helpers, error types). Hub and worker compile and link the same protocol code.
- The hub is the only stateful service. It owns the SQLite database, task scheduling, lease conflict checks, gate state, and fan-out of ledger changes to WebUI subscribers.
- Workers hold no authoritative state: only local config, an on-disk event spool for redelivery, and local git worktrees. They connect outbound to the hub and expose only a loopback endpoint for local runtime hooks.
- Default topology: one always-on Linux host runs the hub; any number of Linux, macOS and Windows machines run one worker each. The control plane never uses inbound SSH; SSH is used only for git transport to the hub's bare repo and ad-hoc admin.
- Coordination model is "multi-brain, shared ledger": every machine keeps its own local agent runtime and session; the hub is the shared bookkeeping and approval layer. A single-controller/remote-executor model is rejected, and kilocode is explicitly not integrated into the control plane because it is IDE-bound.
- Task execution has two modes sharing the same ledger behaviour. **Launch mode**: for a claimed task, the worker starts an operator-configured runtime command (argv template) in the task's worktree and registers the resulting session; v1 supports pi this way. **Attach mode**: an already-running local session is associated with a task (e.g. via a task-scoped attach code given to the runtime); v1 supports any runtime that can post events, including manual use of kilocode.

### Protocol and network contracts

- Transport is HTTP/1.1 and WebSocket over TLS, implemented with Boost.Beast on Boost.Asio awaitables and OpenSSL. Hub and workers use C++20 coroutines; every socket is consumed from a single strand.
- Plain HTTP endpoints: a health probe; login endpoint that sets the session cookie; snapshot reads for machines, sessions, tasks, leases, gates and checkpoints; mutation endpoints `POST /api/tasks`, `POST /api/tasks/{task_id}/cancel`, `POST /api/leases/{lease_id}/revoke`, `POST /api/gates/{gate_id}/approve`, `POST /api/gates/{gate_id}/deny`, creating/importing handoff checkpoints (later slice), and revoking a machine's worker token (`POST /api/machines/{machine_id}/revoke`); static asset delivery for the WebUI. All snapshot and mutation payloads are JSON. Task creation requires non-empty `title`, `goal`, `repo`, `base_ref`, a `required_capabilities` array of capability tokens, and a non-empty `path_scope` array of repo-relative path globs. Event snapshots accept `limit`, `machine_id`, `session_id`, `task_id` and full-text `q` filters.
- Two WebSocket endpoints: one for workers, one for browsers. Browser clients authenticate via the cookie from login because browser WebSocket clients cannot set custom headers; workers authenticate via the bearer token on upgrade.
- WebSocket messages are JSON text frames, one object per frame, each carrying a `type` discriminator. Worker request frames may include a caller-chosen string `correlation_id`; hub responses (`welcome`, `cursor_ack`, coordination responses and `error`) echo it when present. Unknown types, malformed JSON, invalid correlation ids and unsupported protocol versions produce a structured error response with a stable `code` (including `bad_json`, `invalid_message`, `invalid_correlation_id`, `unknown_type`, `unsupported_version`, `machine_revoked`, `token_revoked`) and a warning log event; they never terminate the process.
- Worker-to-hub message kinds: `hello` (machine id, hostname, OS, arch, worker version, declared capabilities, per-session resume cursors), `heartbeat`, `events` (batched, each with session id and monotonically increasing sequence number), `task_claim`, `task_update`, `lease_acquire`, `lease_renew`, `lease_release`, `gate_request`, response frames for future dispatched operations, and `error` frames refusing an invalid handshake welcome. Hub-to-worker kinds: `welcome`, `cursor_ack`, `task_claimed`, `task_updated`, `lease_granted`, `lease_renewed`, `lease_released`, `gate_pending`, pushed `lease_revoked` and `gate_decision` notifications, future dispatched operations (prepare worktree, run runtime command, run argv operation, cancel), and `error`. Coordination requests and responses return stable business error codes: protocol-validation codes `invalid_task`, `invalid_lease`, `invalid_gate`, `invalid_path_glob`, `invalid_json`, `invalid_request`, `invalid_correlation_id`, `not_registered`; ledger/business codes `task_not_found`, `task_conflict`, `task_not_owned`, `capability_missing`, `lease_not_found`, `lease_conflict`, `lease_not_held`, `gate_not_found`, `gate_expired`, `invalid_state`; infrastructure failures surface as `store_error`.
- The hello handshake carries a protocol version; mismatched versions are refused with an explicit error on both sides.
- Delivery is at-least-once with idempotent dedupe on `(machine_id, session_id, seq)`. A reconnecting worker replays spooled events after its last acknowledged cursor. Per-session order is sequence order; cross-session order uses the hub-assigned received time, never device clocks.
- All operations sent to a worker are structured values: argv list, working directory, environment overrides, timeout, and an optional required shell capability. Shell-string execution is never part of the protocol.
- Worker-to-hub connections use reconnect with exponential backoff and jitter; the connection manager never keeps session state that is not recoverable from the spool plus the ledger.

### Auth and exposure

- Per-machine bearer tokens are provisioned in hub configuration, stored hashed, and revocable. Operators revoke a machine token through `POST /api/machines/{machine_id}/revoke`; revocation persists in the ledger, disconnects active worker connections with `machine_revoked`, and rejects reconnection with that token. Rotating the configured token for a machine (a different token hash) allows the machine to register again and clears the revoked flag. Browser sessions are a single operator login exchanging a configured token for an HttpOnly, SameSite=Strict cookie with an expiry.
- The worker's local ingestion endpoint requires its own configured ingest bearer token (separate from the hub worker token) and binds loopback addresses only.
- Tokens never appear in query strings, URLs, logs or JavaScript-readable storage.
- The hub binds to loopback or the Tailscale interface only. Remote TLS may be terminated by `tailscale serve`; direct TLS with an explicit certificate is supported for the bound address.
- Direct TLS is configured on the hub with `--tls-cert` and `--tls-key` PEM files and serves HTTPS and WSS on the same listener; omitting both keeps plain HTTP/WS for local loopback development. Workers connect with `wss://` and verify the hub against a configured `--ca-bundle` PEM bundle shipped with the install (required for `wss://`), because OpenSSL does not use the OS trust store; hostname verification is on. Plain `ws://` remains available for local development and rejects `--ca-bundle`.
- Outbound-only worker connections mean no inbound firewall rules, port forwarding or SSH daemon are needed on any OS for the control plane.

### Persistence

- One SQLite database in WAL mode with foreign keys on and a busy timeout, owned by the hub. All writes go through one writer thread fed by a bounded queue; reads use read-only connections. Embedded migrations run transactionally at startup.
- Tables and their minimum columns:
  - `machines`: stable operator-assigned machine id, display name, OS, architecture, worker version, declared capabilities (JSON), token hash, revoked flag, first seen, last seen.
  - `sessions`: composite key (machine id, session id), runtime kind, label, working directory recorded as repo-relative POSIX path (or empty), state, last event time, last acknowledged sequence number.
  - `events`: surrogate id, machine id, session id, sequence number, type, payload (JSON), hub received time, with a unique constraint on (machine id, session id, sequence number) and a full-text index over searchable text.
  - `tasks`: id, title, goal, repo, base ref, branch, required capabilities (JSON), path scope (JSON), state, owning machine, owning session, created/updated timestamps.
  - `leases`: id, repo, path glob, holder machine, holder session, task id, granted time, expiry time, state.
  - `gates`: id, task id, machine id, session id, proposed operation (exact argv or git action), risk reason, state, deciding operator, decided time, created time.
  - `checkpoints`: id, task id, source machine, neutral payload (JSON), dropped fields note, created time.
- Events are append-only; there is no update or delete API. Retention is configurable per event age; checkpoints live for the lifetime of their task.
- Event text search uses SQLite full-text indexing in v1; no external search service is introduced.

### Scheduling, leases and gates

- Task state machine: `pending` → `claimed` → `running` → `waiting_gate` → `done`, `failed` or `cancelled`. Transitions are single-writer transactions. A worker may claim a task only if it declares all required capabilities and holds no conflicting lease for the task's path scope; otherwise the hub responds with `capability_missing` or `lease_conflict`, and concurrent claims yield `task_conflict` for all but one worker. Claiming assigns ownership and the branch `agent/<machine_id>-<task_id>`. The owning worker advances `claimed` to `running`, sets or confirms its owning session, and finishes with `done` or `failed`; the operator cancels through `POST /api/tasks/{task_id}/cancel`, which is allowed from any non-terminal state, releases the task's active leases and denies its pending gates. Terminal task states release active leases automatically.
- Capabilities are flat string tokens declared by the worker and required by the task, covering at least OS family, available shells and named tools. The hub never infers capability from OS name or version.
- Lease scopes are repo-relative POSIX path globs passed to `lease_acquire` with a `repo`, `task_id`, `ttl_ms` and optional `session_id`; the repo must match the task's repo and the TTL must be between 1 ms and 24 hours. Globs are limited to 1024 bytes. Absolute paths, colons/drive letters, backslash separators, control characters, empty segments, and `.` or `..` segments are rejected at validation time. Within a lease segment, `*` matches zero or more characters and `?` matches one character; a segment that is exactly `**` matches zero or more path segments. Overlap is computed conservatively over globs inside the single-writer transaction, comparing literals ASCII case-insensitively so case-insensitive platforms are covered. Lease states are `active`, `expired`, `released` and `revoked`. Holders renew with `lease_renew` and release with `lease_release`; the operator revokes active leases with `POST /api/leases/{lease_id}/revoke`. Expiry marks a lease `expired`; holder disconnect, terminal task completion and task cancellation mark it `released`; operator revocation marks it `revoked` (or `expired` if its TTL elapsed before the sweep ran). A disconnect releases leases only when no other connection for the same machine remains, so an in-progress reconnect does not drop them. A periodic maintenance sweep expires overdue leases and pending gates and publishes `lease_revoked` pushes plus UI notifications; `lease_revoked` carries the terminal lease state (`released`, `expired` or `revoked`). Leases are ledger state only — never OS-level file locks — because cross-platform lock semantics differ; enforcement is cooperative and audited (a worker refuses to start an edit operation whose declared paths violate its active lease and records the refusal as an event).
- Gate rules run on the worker before executing a proposed operation: destructive shell command patterns, forced pushes, pushes to protected branches, and network egress outside a configured allowlist. A matching operation sends `gate_request` with an exact operation JSON object and risk reason; the hub creates a `pending` gate and moves its running task to `waiting_gate`. Only the authenticated operator can approve or deny a pending gate through `POST /api/gates/{gate_id}/approve` or `/deny`, recording `decided_by` as `operator` and the decided time. Approval resumes the task as `running`; denial records the gate as `denied`, fails the task and releases its active leases. Undecided gates expire after `--gate-ttl-ms` (default 300000, maximum 24 hours) as denied with `decided_by` = `expired`, failing the waiting task and releasing its leases. Task cancellation records pending gates as denied with `decided_by` = `task_cancelled`. Gate decisions are pushed to the owning machine as `gate_decision` frames and published to the WebUI.
- Alerts are derived by the hub: active session with no events for a configurable interval, missing machine heartbeat, refused lease attempts, branch drift, and reported token-budget overrun.
- No automatic merge of code or sessions exists anywhere in the system. Integration is a human or explicitly authorised integrator action; every handoff creates a new session and archives the old one.

### Git and code movement

- The hub hosts the canonical bare repository (optionally fronted by a self-hosted forge in a later phase). Workers push and fetch over SSH using a per-machine deploy key with `IdentitiesOnly=yes` and an absolute `core.sshCommand`, never relying on a user's ssh-agent, Keychain or credential helper.
- Branch convention is `agent/<machine_id>-<task_id>`; one task maps to one branch and one git worktree on its worker. Workers never share a worktree or a branch.
- Hub-side git hooks reject forced pushes, branch names outside the convention, and pushes to configured protected branches. Hooks also emit events so git activity appears in the audit trail.
- When a task starts, the worker creates its worktree from the task's base ref, commits frequently, pushes its branch, and reports branch and head commit as task progress events.
- Cross-platform repository hygiene is part of the repo contract: a `.gitattributes` forcing LF in text files; `core.autocrlf=false` everywhere; `core.filemode=false` on Windows; no reliance on tracked symlinks; long paths enabled on Windows; a case-collision check hook; and the Linux CI job as the arbiter where case-insensitivity and CRLF problems surface.
- Workers never sync dirty working trees, build caches, virtualenvs, dependency directories or `.git` between machines.

### Sessions and handoff

- Session observation is a read-only mirror: events flow worker → hub; the hub never writes into a runtime's local session files. Each runtime's own transcript (for pi, its local JSONL file) stays the runtime's backup.
- pi integration is a pi extension/hook that posts session lifecycle, tool and usage events to the worker's authenticated loopback endpoint. No transcript-format adapter for arbitrary runtimes is implemented in the hub.
- A handoff checkpoint is a neutral JSON structure: task id, optional system prompt, ordered messages with role, content and tool-call summaries, files touched, source machine, and a note listing fields dropped as runtime-specific. Export happens on the source worker; import starts a new session on the destination machine and never mutates the source session.
- Lossy runtime-specific state (hidden reasoning, prompt caches, tool-session state) is dropped and reported, never synthesised.

### Worker and executors

- The worker is one OS-native executable with `run` (service loop) and `once` (single-shot/register) subcommands; it is shipped as a per-OS directory containing the executable and needed libraries.
- Worker subsystems: connection manager (outbound WebSocket client over `ws://` or `wss://`, reconnect, cursor resume), heartbeat and capability reporter, local spool (append-only, binary-safe, size-capped, drained after reconnect), command executor, git worktree manager, and the loopback ingestion endpoint for runtime hooks.
- The loopback ingestion endpoint accepts `POST /events` with `Authorization: Bearer <ingest token>` and JSON `{session_id, event_type, payload}`. The worker assigns the next per-session monotonic sequence number, spools the event and returns `{ok, session_id, seq}`. It binds loopback addresses only and serves authenticated `GET /healthz` (same ingest bearer token) for local readiness. The spool is a length-prefixed JSON journal; hub cursor acknowledgements remove acknowledged events (compacting when drained or when the journal approaches its size cap), a partial trailing record from a crash is trimmed at startup, and the spool's per-session sequence high-water mark survives restarts. The hello handshake reports each session's last contiguous confirmed sequence as a resume cursor.
- Executor adapters are the only OS-specific code. An operation is `{argv list, working directory, environment overrides, timeout, optional shell capability}`. The Windows adapter maps it to process creation; the macOS and Linux adapters map it to spawn/exec. Shell-interpreted operations are allowed only when the task declared the matching shell capability and are passed in that shell's explicit argv form (`-c` or `-Command`), never as an unquoted remote command string.
- Working directory, environment overrides, timeout, cancellation, process-tree termination and exit-code normalisation are shared executor semantics across adapters.
- UTF-8 is mandated end to end. Subprocess output is captured as bytes and normalised to UTF-8; the Windows adapter sets the console code page for shells it launches. Paths cross the wire only as repo-relative POSIX UTF-8 strings, and native path conversion happens inside the worker adapters.
- Process supervision: hub as a systemd unit on Linux; workers as a launchd plist on macOS (background process type, keep-alive), a systemd unit on Linux, and a service-wrapper-installed Windows service in v1 (native service-control-manager wrapper later). Workers that need user-session context (anything touching an IDE) run in the logged-in user session rather than as a session-0 service.

### WebUI

- Static assets are embedded into the hub executable at build time and served only from an in-memory table keyed by asset name; paths in requests are never resolved against the filesystem. No frontend build chain; plain JavaScript uses fetch and the browser WebSocket API with automatic reconnect and backoff.
- One page with five panels: Machines (online state, last heartbeat, capabilities, and a revoke action for the worker token), Activity (live event stream, machine/session/task filters and full-text search, stuck and heartbeat alerts), Tasks (queue, state, owner, branch, creation form and cancel action), Leases (holder, scope, expiry, state and revoke action), and Gates (pending risky operations with exact argv detail and approve/deny actions). Session browsing with handoff export/import controls is part of the Tasks and Activity flow.
- Initial render uses REST snapshot reads; after that the page holds a single WebSocket subscription to a multiplexed stream of ledger change events and deltas (`machine`, `event`, `task`, `lease`, `gate`). After reconnect the page re-fetches snapshots before applying new deltas.
- Per-client outgoing queues are bounded; a browser that cannot keep up is disconnected rather than buffered indefinitely.

### Platform, stack and operations

- Targets: hub on Linux x86_64; workers on Linux, macOS and Windows. Laptops are treated as ephemeral nodes. Power-management guidance (`caffeinate`, AC sleep timeouts) is documented but correctness never depends on a machine staying awake.
- SSH server setup is deliberately kept out of the control plane. Where SSH is needed (git transport to the bare repo), it terminates on the Linux hub; platform-specific sshd quirks on Windows and macOS do not enter the design.
- Windows-specific rules: no shell-string parsing anywhere; PowerShell 7 (`pwsh`) is the declared Windows shell; UTF-8 output handling is forced; session-0 isolation means IDE-bound observation (kilocode) stays a user-session concern handled by Remote-SSH.
- Stack: C++20 with exceptions and RTTI disabled; Google C++ Style Guide conventions with `.clang-format` and `.clang-tidy`; CMake ≥ 3.29 with CMakePresets and Ninja; vcpkg manifest for Boost (Asio, Beast, JSON, Process, System) and OpenSSL 3; vendored sqlite3 amalgamation behind a thin RAII wrapper; glog; GoogleTest; hand-rolled argv parsing (CLI11 was rejected because it requires compiler exceptions). Asio is used through error-code overloads with structured-binding awaitable adapters, strands per connection, steady timers for heartbeats and lease TTLs, a signal set plus cancellation for shutdown, and bounded channels for decoupling the database writer and subscribers.
- Concurrency: one `io_context` thread pool sized to the smaller of hardware concurrency and four, a strand per connection, one SQLite writer thread. Handlers never touch the database directly.
- Observability: structured glog output, a health probe, and ledger transition logs carrying task, lease and gate identifiers. Metrics export and dashboards are out of scope for v1.

## Testing Decisions

- A good test asserts externally observable behaviour through a public boundary: real protocol exchanges, ledger snapshots, and real subprocess results. Tests do not assert private classes, internal function calls, log wording or SQL internals.
- **The seam: one process-level black-box seam.** Tests launch the real hub executable on loopback with an ephemeral port, a temporary config and a fresh SQLite file, and talk to it only through the public HTTP and WebSocket protocol via an in-repo protocol test client that speaks the same message types as real workers and browsers. Where a scenario needs a worker, tests launch the real worker executable against that hub with a temporary git fixture (bare repo plus seed commit) and a scripted runtime command standing in for the agent. No unit-test seams inside modules are created for the feature; pure logic such as lease glob matching, path validation and event dedupe is covered through these protocol-level scenarios.
- Scenario groups planned against this seam: worker connect, auth rejection and protocol-version refusal; hello, capabilities and heartbeat; event submission, dedupe on retry, cursor acknowledgement and reconnect replay; snapshot endpoints; machine token revocation disconnecting live workers, persisting across restart, and clearing when re-provisioned with a rotated token; task creation, capability-gated claim and atomic claim contention; lease grant, overlap refusal, TTL expiry, disconnect release and operator revoke; gate creation, approve, deny and deny-on-expiry; task and lease cancellation; worktree/branch creation and hook rejection of forced push and bad branch names; handoff export and import creating a new session and listing dropped fields; health probe; WebUI asset serving, cookie login and live UI subscription with fan-out and slow-consumer disconnect; graceful shutdown under load followed by restart against the same database with state intact; malformed frames and unknown message types rejected without dropping the connection's process.
- A scripted test runtime is an ordinary small executable/script per OS used as the "agent command" for launch-mode tests; it emits deterministic output and events, attempts a risky operation to trigger a gate, and exits with a chosen code on request.
- Test tooling: GoogleTest with ctest, driven per platform by CMake presets. CI runs a Linux, macOS and Windows matrix; the Linux job additionally runs AddressSanitizer and UndefinedBehaviorSanitizer builds and a clang-tidy check job. Because the seam is process-level, the same scenarios run on every OS and double as the check for platform differences in argv handling, UTF-8 normalisation, process-tree termination and path conversion.
- No browser automation seam exists in v1. WebUI behaviour is covered by asset-serving assertions and the UI WebSocket protocol in the black-box seam; visual layout is checked manually.

## Out of Scope

- Multi-tenant accounts, role-based access control, SSO or per-user permissions; v1 has one operator identity.
- Controlling or instrumenting kilocode through the hub, and any attempt to parse its internal storage.
- Live shared sessions between runtimes, CRDT or merge-based transcript synchronisation, and any bidirectional working-tree sync tool (Syncthing, rsync, Unison or equivalent) as a product feature.
- Model inference, provider proxies, storing or forwarding model API keys, and agent prompting policy beyond launching the configured runtime command.
- Automatically merging or rebasing agent branches, auto-resolving code conflicts, or auto-approving gates.
- Running the hub on Windows or macOS, or a hosted/SaaS deployment.
- Browser UI test automation, visual polish passes, charts/analytics dashboards, and metrics export integrations.
- Sandboxing agents (containers, seccomp, jails); the worker assumes the runtime's normal OS user permissions.
- SSH as a control transport, inbound hub-to-worker connections, and supporting a Windows sshd-hosted hub.
- Arbitrary transcript importers beyond the neutral checkpoint adapter for pi.
- A pure single-file static-link distribution for every OS; the distribution unit is a per-OS directory.

## Further Notes

- The project is intentionally a "toy": clarity, correctness and Asio learning come before scale. A single SQLite ledger, a single writer thread and a handful of concurrent connections are deliberate.
- The repository starts empty: there is no existing domain glossary, ADR, agent guide or issue-tracker configuration. Before the next planning step, run `/setup-matt-pocock-skills` to record this repo's issue tracker choice, triage labels and glossary/ADR layout so that `to-spec`, `to-tickets` and `triage` agree on where work lives.
- Vocabulary used in this spec: **hub** is the central service; **worker** is the per-machine daemon; **machine** is a registered host; **runtime** is the local agent software (e.g. pi, kilocode); **session** is one runtime conversation observed via events; **event** is an immutable sequence-numbered record; **task** is the unit of coordinated work; **lease** is time-bounded path ownership; **gate** is a pending human approval for a risky operation; **checkpoint** is the neutral export used for a **handoff**; **capability** is a worker-declared string token required by a task.
- Boost.Asio topics this project intentionally exercises: awaitable coroutines and `co_spawn`, strands and executor affinity, steady timers, `signal_set` and cancellation, SSL streams, bounded channels and awaitable operators for fan-out, composed operations, and graceful shutdown.
- The recommended first implementation slice, if work is split: (1) protocol module plus hub skeleton with health probe, auth, SQLite writer, and the worker WebSocket handshake; (2) worker registration, heartbeat, spool and resume; (3) tasks, leases and capability-gated dispatch; (4) git worktree/branch flow with hub hooks; (5) events mirror and WebUI panels; (6) gates and alerts; (7) handoff checkpoints and pi hook.
- An optional later phase can front the bare repository with a self-hosted forge for pull-request style integration, add native Windows service-manager integration, and add agent-to-agent messaging; none of it changes the contracts above.
