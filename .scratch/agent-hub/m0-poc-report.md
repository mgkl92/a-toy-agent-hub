# Agent Hub v2 — M0 ACP PoC Report

Date: 2026-12-21

## Purpose

Before implementing the runtime host, verify that a worker-style process can
drive a real coding agent through ACP over stdio using the planned minimal
client subset, and record adapter quirks that affect the hub data model.

## Environment

- Windows host
- Pi coding agent 1.5.2 (`pi --mode rpc` is used internally by the adapter)
- `pi-acp` 0.0.36 (third-party MIT adapter, depends on ACP SDK 0.26)
- Node.js 22.23.5
- Existing Pi profile and provider configuration already present on the host

The probe lived in a temporary directory outside the repository. No token or
credential values were printed or written into this report.

## Probe steps and observations

1. Installed `pi-acp@0.0.36` in a temporary directory and spawned the adapter
   as a child process with ACP JSON-RPC over stdin/stdout.
2. Sent `initialize` with `protocolVersion: 1`, no filesystem/terminal client
   capabilities and client info:
   - adapter returned `protocolVersion: 1`, agent info
     `pi-acp 0.0.36`, and capabilities:
     `loadSession=true`, `sessionCapabilities` listing/close/delete,
     `promptCapabilities` image=true, audio=false, embeddedContext=false,
     `_meta.steering.supported=true`;
   - adapter advertised a terminal auth method for Pi setup.
3. Sent `session/new` with an absolute temporary workspace and empty
   `mcpServers`:
   - returned `sessionId`, model/config options, modes and metadata;
   - emitted startup/prelude text as an `agent_message_chunk` before the
     answer. The prelude included installed skills and extension names; it was
     not part of the model response.
4. Sent `session/prompt` with a single text content block:
   - received `session_info_update` (running true), `usage_update`,
     `available_commands_update`;
   - received `agent_thought_chunk` deltas while the model reasoned;
   - received `agent_message_chunk` text `ACP_POC_OK`;
   - received final `usage_update` with used tokens and cost, then
     `session_info_update` running=false;
   - request resolved with `{"stopReason":"end_turn"}`.
5. Sent `session/close`; adapter returned `{}` and child exited with code 0.
6. Slow prompt cancellation probe:
   - sent `session/prompt` asking for a long slow response;
   - waited briefly, then sent notification `session/cancel`;
   - prompt request resolved with `{"stopReason":"cancelled"}`;
   - adapter returned to idle and closed cleanly.

## Contract-relevant findings

- Pi executes tools locally; `pi-acp` does not delegate `fs/*` or `terminal/*`.
  Worker client capabilities should advertise false for both in the MVP.
- `pi-acp` does not require permission requests for built-in Pi tools. Its
  permission path is used for Pi extension confirmation/select UI dialogs.
  ACP permission handling is still required for compatibility with other
  agents and for those extension dialogs.
- Startup prelude arrives as an ordinary assistant message chunk. The hub
  must preserve it as an item (marked or rendered as runtime notice where
  possible) and must not assume the first `agent_message_chunk` is the answer.
  Runtime configuration can use Pi's quiet startup setting if desired.
- The spawned Pi runtime inherits the host's user Pi profile and extensions.
  The first probe inherited the existing Agent Hub extension with its ingestion
  environment present; a follow-up probe removed the observation ingestion
  environment variables and the extension loaded from the profile and warned
  that its ingest token was absent. Managed runtimes need an isolated profile
  or explicit duplicate-reporting controls.
- `pi-acp` is a small third-party adapter with a protocol-version-1 handshake
  and an SDK version older than current npm releases. Pin and smoke-test it;
  keep a direct `pi --mode rpc` bridge as fallback if compatibility breaks.
- ACP JSON-RPC framing is newline-delimited UTF-8 JSON records. Request IDs are
  direction-local; agent-to-client requests (`session/request_permission`)
  must be answered while normal notifications continue streaming.

## Decision

Proceed with ACP protocol version 1 as the managed runtime interface and keep
the minimal operator subset frozen in the v2 MVP PRD. Use a deterministic fake
ACP agent in CI and keep the real Pi run as an explicit compatibility smoke.

## Reproducible smoke script validation (2026-12-25)

- Environment: Windows host, Pi 1.10.0, `pi-acp` 0.0.36, Node.js 22.23.5.
- Command: `node scripts/real_pi_acp_smoke.mjs --adapter-entry <temp>/pi-acp/dist/index.js --require-cancel`.
- The script removed `AGENT_HUB_INGEST_URL`, `AGENT_HUB_INGEST_TOKEN` and
  `AGENT_HUB_SESSION_ID` from the adapter environment to avoid duplicate
  observation ingestion.
- Observations:
  - `initialize` returned `protocolVersion: 1` with agent info `pi-acp 0.0.36`.
  - `session/new` returned a native session id and streamed the Pi startup
    prelude plus response as 3 `agent_message_chunk` updates (3488 characters,
    55 thought characters, 3 usage updates), ending with `stopReason:
    end_turn`.
  - `session/cancel` resolved the active prompt with `stopReason: cancelled`
    after one cancellation probe.
  - `session/close` succeeded and the adapter exited with code 0.
- No credentials or model text samples were printed, and the temporary
  workspace was removed after the run.
