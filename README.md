# a-toy-agent-hub

Cross-machine supervision and coordination for local coding agents. A central
`agent_hubd` service (**hub**) owns a SQLite ledger and a browser WebUI;
**workers** run on each Linux, macOS and Windows machine and connect outbound
to the hub over WebSocket. The design is recorded in
[`.scratch/agent-hub/spec.md`](.scratch/agent-hub/spec.md).

## Current status (first slice)

Implemented and exercised by the black-box test suite:

- Hub HTTP API on Boost.Asio/Beast: `GET /healthz`, embedded WebUI
  (`/`, `/app.js`, `/app.css`), cookie login `POST /api/login`, and JSON
  snapshots for machines, sessions, events, tasks, leases, gates and
  checkpoints.
- Worker WebSocket `/ws/worker`: bearer-token auth, `hello` → `welcome`,
  heartbeat, sequenced `events` batches with idempotent dedupe on
  `(machine_id, session_id, seq)` and `cursor_ack` replies.
- WebUI WebSocket `/ws/ui`: HttpOnly-cookie auth, live `machine` and `event`
  notifications, bounded per-client queue that disconnects slow consumers.
- SQLite (vendored 3.55.0 amalgamation) in WAL mode with the full v1 schema,
  one writer thread behind a bounded queue, read-only snapshot connections and
  startup migrations.
- Signal-driven shutdown (`SIGINT`, plus `SIGTERM` on POSIX).

Next slices (tracked in the spec): worker executable, direct TLS/WSS listener,
task/lease/gate APIs and scheduler, git worktrees and hooks, checkpoint
handoff, pi hook, alerts, sanitizer/CI matrix.

## Build and test

Prerequisites:

- CMake >= 3.29, Ninja, Git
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

## Running the hub

```bash
./build/mingw-debug/src/hub/agent_hubd.exe \
  --bind 127.0.0.1 --port 8787 --db agent_hub.sqlite3 \
  --operator-token change-me \
  --worker-token machine-a=worker-secret-a \
  --worker-token machine-b=worker-secret-b
```

Options: `--bind`, `--port`, `--db`, `--operator-token` (required),
`--worker-token MACHINE_ID=TOKEN` (repeatable, at least one required),
`--help`.

Open `http://127.0.0.1:8787/`, sign in with the operator token, and watch
connected machines and live events arrive.

## Repository layout

- `src/common/` – logging, crypto helpers (SHA-256, RNG, constant-time
  compare), clock, Boost exception termination hooks.
- `src/protocol/` – shared protocol constants, JSON message parsing and
  frame builders.
- `src/hub/` – hub executable, HTTP/WebSocket server, SQLite wrapper, ledger
  store and the embedded WebUI assets (`src/hub/web/`).
- `third_party/sqlite/` – vendored SQLite amalgamation (3.55.0).
- `tests/` – process-level black-box suite: spawns the real hub binary and
  drives it through the public HTTP/WS protocol.
- `cmake/embed_asset.cmake` – build-time generator that embeds WebUI assets.
- `.scratch/agent-hub/spec.md` – product spec for the project.

## Conventions

C++20 with Google C++ Style (`.clang-format`, `.clang-tidy`), exceptions and
RTTI disabled, error codes for fallible operations, all repository text stored
with LF line endings. See `AGENTS.md` for build/test commands that changes
must be verified against.
