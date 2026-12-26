# Runtime Adapter and Capability Design

Status: implemented design reference

## Goal

Agent Hub is a runtime-agnostic control plane. The hub and v2 console must
not assume that every session is an ACP managed session or that every
runtime supports the same operations. This document defines the adapter and
capability model shared by the three first-class integration paths:

| Adapter id | Integration path | Primary records |
| --- | --- | --- |
| `acp-managed` | ACP managed sessions and managed tasks | `managed_sessions`, `managed_session_turns`, `session_items`, `workspaces` |
| `cli-launch` | CLI launch tasks (`execution_mode=launch`) and their event-only session rows | `tasks`, worker `sessions` telemetry rows, `events`, leases, gates |
| `external-attach` | External/attach integrations, observed sessions and attach tasks (`execution_mode=attach`) | loopback ingest, `sessions` rows, attach tasks, `agent_messages` |
| `hub-internal` | Synthetic hub git-hook audit streams | `sessions` row under `hub-git` |

The adapter id is descriptive metadata. Behaviour is driven by explicit
boolean capabilities so that the hub, workers and console can add adapters
without changing existing frame names, fields or API paths.

## Capabilities

### Session capabilities

Session capabilities describe what an operator or runtime can do with a
session. The JSON object is emitted on managed sessions (`GET
/api/managed-sessions`, `GET /api/managed-sessions/{id}`) and observed
sessions (`GET /api/sessions`). All fields are booleans:

| Capability | Meaning |
| --- | --- |
| `view_events` | Session events can be inspected through `/api/events` or the activity view |
| `can_prompt` | New prompts/turns can be sent to the session |
| `can_cancel` | An active turn can be cancelled |
| `can_close` | The session can be closed while keeping its transcript/workspace |
| `resume_history` | A Pi Web history session can be resumed into a new managed session for this runtime via ACP `session/load` |
| `streaming_items` | The session exposes ordered conversation items and live item/delta updates |
| `permission_gates` | Tool permission requests can be raised as session-scoped gates |
| `workspace_files` | Session workspace listing and file reads are available |
| `workspace_git` | Workspace git status/diff are available for git workspaces |
| `workspace_remove` | Explicit workspace removal is available |
| `inbox_messages` | A local runtime consumes operator/agent messages from the loopback inbox |

Defaults by adapter:

| Adapter | view_events | can_prompt | can_cancel | can_close | resume_history | streaming_items | permission_gates | workspace_files | workspace_git | workspace_remove | inbox_messages |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `acp-managed` | yes | yes | yes | yes | no | yes | yes | yes | yes | yes | no |
| `cli-launch` | yes | no | no | no | no | no | no | no | no | no | no |
| `external-attach` | yes | no | no | no | no | no | no | no | no | no | yes |
| `hub-internal` | yes | no | no | no | no | no | no | no | no | no | no |

### Task capabilities

Task capabilities describe operator actions on a task. The JSON object is
emitted on every task record (`GET /api/tasks`, `GET /api/tasks/{id}`, task
mutation responses):

| Capability | Meaning |
| --- | --- |
| `can_cancel` | The task is not terminal and can be cancelled |
| `can_prompt` | The task is linked to a controllable managed session |
| `attach_code` | A one-time attach code can be issued or rotated (pending attach task) |
| `can_create_pr` | The task has a branch without a linked pull request |
| `can_refresh_pr` | The task has a linked pull request that can be refreshed |
| `can_export_checkpoint` | The task has an owning session eligible for checkpoint export |
| `can_open_session` | The task links to a managed session page |
| `workspace_files` | Linked managed session workspace files can be browsed |
| `workspace_git` | Linked managed session workspace git status/diff can be viewed |
| `workspace_remove` | Linked managed session workspace can be removed |
| `inbox_messages` | The attached external session consumes inbox messages |

For managed tasks, the task detail response narrows workspace and prompt
capabilities with the linked managed session's effective capabilities. Task
cancellation, pull-request creation/refresh, checkpoint export and attach
code rotation keep their existing ledger validation rules; capabilities make
the same rules visible to clients instead of duplicating mode checks in UI
code.

## Protocol v2 compatibility

The only protocol extension is optional metadata on `hello` runtime
descriptors (`runtimes`):

```json
{
  "name": "fake",
  "protocol_version": 1,
  "available": true,
  "agent_name": "fake-acp-agent",
  "agent_version": "0.0.1",
  "adapter": "acp-managed",
  "capabilities": {
    "view_events": true,
    "can_prompt": true,
    "can_cancel": true,
    "can_close": true,
    "resume_history": true,
    "streaming_items": true,
    "permission_gates": true,
    "workspace_files": true,
    "workspace_git": true,
    "workspace_remove": true,
    "inbox_messages": false
  }
}
```

Compatibility rules:

- `adapter` and `capabilities` are optional and ignored by peers that do not
  understand them. Existing frame names, JSON field names, `execution_mode`
  values (`launch`, `attach`, `managed`) and endpoint paths are unchanged.
- A runtime descriptor without `adapter`/`capabilities` (older workers,
  existing tests and fixtures) is interpreted as `acp-managed` with the full
  default ACP capability set. A worker that advertises an explicit
  `capabilities` object is trusted only for the boolean fields it declares;
  omitted fields default to false. In particular `resume_history` defaults to
  false even for the implicit `acp-managed` fallback because older workers do
  not implement managed resume; current workers advertise `resume_history:
  true` on ACP runtime descriptors and still check `agentCapabilities.loadSession`
  during worker initialization.
- Protocol version checks are unchanged: `hello` still requires an exact
  protocol v2 match and non-v2 hellos are refused the same way as before.
- Hub-to-worker frames for managed sessions remain the same. If a worker
  advertises a managed runtime without a capability, the hub rejects the
  corresponding operator action with `409 capability_not_supported` before
  mutating state or sending a worker request.

## Hub data model and migration

- `machines.runtimes_json` already stores opaque runtime descriptors; it now
  also preserves the optional `adapter` and `capabilities` fields. No worker
  host paths, argv or credentials are stored.
- Schema version 9 adds two additive columns to `managed_sessions`:
  `adapter TEXT NOT NULL DEFAULT ''` and
  `capabilities_json TEXT NOT NULL DEFAULT ''`. Existing rows keep working
  and resolve to the `acp-managed` defaults. New managed sessions persist
  the effective adapter and capability snapshot captured from the selected
  runtime descriptor at provisioning time.
- Schema version 10 adds `resume_history_session_id TEXT NOT NULL DEFAULT ''`
  to `managed_sessions`. Existing rows default to empty; resumed rows echo the
  optional `resume_history_session_id` in managed session JSON and retain it
  after close. Creation with a non-empty id checks, inside the store
  transaction, that no observed session on the same machine with that id is
  `active` and that no managed session on the same machine with that resume id
  is provisioning/idle/running/waiting_gate; conflicts return
  `history_session_active`. The optional `managed_session_create` protocol
  field is emitted only when non-empty, so existing frames are unchanged.
- Observed session rows in `sessions` keep their existing schema. Their
  adapter and capabilities are projected from the row source and, when
  present, the latest owning task `execution_mode`: launch task telemetry is
  `cli-launch`, synthetic git audit is `hub-internal`, and other observed or
  attached sessions are `external-attach`.
- Task capabilities are projected from the existing task row (`execution_mode`,
  `state`, `branch`, `owner_session`, `pull_request_json`) and, for task
  detail, narrowed by the linked managed session capabilities.

All path isolation rules remain in force: workspace operations remain keyed by
hub workspace metadata and repo-relative POSIX paths, never host absolute
paths; capability metadata is opaque and contains no secrets.

## Hub routing rules

Capability checks are enforced server-side, not only hidden in the UI:

| Route | Required capability | Failure |
| --- | --- | --- |
| `POST /api/managed-sessions` with `resume_history_session_id` | `resume_history` | `409 capability_not_supported` |
| `POST /api/managed-sessions/{id}/prompt` | `can_prompt` | `409 capability_not_supported` |
| `POST /api/managed-sessions/{id}/cancel` | `can_cancel` | `409 capability_not_supported` |
| `POST /api/managed-sessions/{id}/close` | `can_close` | `409 capability_not_supported` |
| `GET /api/managed-sessions/{id}/items` | `streaming_items` | `409 capability_not_supported` |
| `GET /api/managed-sessions/{id}/files` and `/file` | `workspace_files` | `409 capability_not_supported` |
| `GET /api/managed-sessions/{id}/git/status` and `/git/diff` | `workspace_git` | `409 capability_not_supported` |
| `DELETE /api/managed-sessions/{id}/workspace` | `workspace_remove` | `409 capability_not_supported` |
| worker `permission_request` | `permission_gates` | `capability_not_supported` error frame |

Existing state checks (`invalid_state`, `session_busy`, `workspace_not_ready`,
`workspace_busy`) still run after the capability gate for capable adapters.
Task routes keep their existing validation and error codes; their operations
are advertised through task capabilities for clients.

Resume errors map to stable HTTP statuses: `capability_not_supported` (hub
gate or worker `session/load` unavailable / JSON-RPC `-32601`) 409,
`history_not_found` (JSON-RPC `-32602` with unknown session id) 404,
`history_session_active` (store conflict guard) 409, and
`history_unavailable` (other `session/load` failures or non-object result)
503. The hub gives the worker create request 30 seconds instead of the
default 10 to accommodate transcript reload.

## Console behaviour

The v2 console normalizes capability objects with adapter-based fallbacks so
old snapshots or cached payloads still render:

- Sessions page: managed session header shows the adapter label; prompt
  composer, cancel/close buttons, conversation items, workspace/files/diff
  tabs and gate prompts are shown only when their capabilities are present.
  Observed session cards show the adapter and expose View events / Message
  actions only when `view_events` / `inbox_messages` are present.
- Task drawer and subscriptions: cancel task, attach code, create/refresh PR,
  export checkpoint, linked session links and attach inbox links are driven by
  task/session capabilities. Details include the adapter id; session-scoped
  gates use adapter-neutral labels.
- Activity and Approvals: observed session detail shows the adapter and
  capability labels, and Message links require `inbox_messages`. Session-scoped
  approval entries are labeled generically instead of assuming a single
  runtime kind.
- Machines and creation dialogs: runtime descriptors show adapter labels and
  supported capability badges; descriptors without metadata display as
  `acp-managed`. Managed task creation only offers runtimes whose effective
  capabilities allow prompts. The task dialog also offers CLI launch and
  external attach modes, and external attach displays the one-time attach code
  once.
- Workspace tabs: Workspace, Files and Diff views refuse to render data
  controls when their capability is absent and show an explicit unsupported
  notice instead of issuing rejected requests.
- History and Sessions: the History page `Resume in Hub` action opens the
  session creation modal bound to that history id and machine; only runtimes
  advertising `resume_history` are selectable, the modal warns that future
  turns append to the original Pi transcript and that active sessions are
  rejected, and creation success navigates to the new managed session.
  Managed session details with `resume_history_session_id` show a link back to
  the History page entry (`resumed from ...`). The history browser itself
  stays read-only.

## Existing integration guarantees

- ACP managed sessions continue to use full capabilities by default,
  including fake ACP fixtures and existing databases.
- CLI launch continues to use the worker auto-claim path, runtime argv
  execution, leases, gates, events, checkpoints and branch/PR flow; its
  observed telemetry rows advertise `cli-launch` read-only capabilities.
- External/attach continues to use loopback ingest (`/events`, `/attach`,
  `/messages`, `/inbox`, `/inbox/ack`), Pi and Kilocode extensions, attach
  codes, lease acquisition and task completion; observed/attached rows expose
  `external-attach` with `inbox_messages`.
- Pi Web history remains an independent read-only transcript browser and is
  not classified as a runtime adapter. Its optional `Resume in Hub` handoff
  creates a managed ACP session with `resume_history_session_id`: the worker
  requires `agentCapabilities.loadSession`, suppresses notifications and
  buffers during `session/load` so replayed transcript updates are not stored
  as new hub session items, and sets the native session id to the resumed id.
  Subsequent prompts are appended by the runtime to the same Pi JSONL
  transcript inside the managed workspace; operators stop Pi Web first. The
  hub itself still never writes runtime session files.
