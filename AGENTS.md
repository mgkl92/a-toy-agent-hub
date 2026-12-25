# Agent Guide

## Build and test

Always verify changes with the project presets. Prerequisites: `VCPKG_ROOT`
points at a vcpkg checkout, `vcpkg` is on `PATH`, CMake >= 3.29, Ninja, and a
C++20 compiler.

Linux/macOS:

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Windows (MinGW-w64, `x64-mingw-static` triplet):

```bash
export VCPKG_ROOT=D:/vcpkg
export PATH="/d/vcpkg:$PATH"
cmake --preset mingw-debug
cmake --build --preset mingw-debug
ctest --preset mingw-debug
```

Release presets are `release` and `mingw-release`; `asan` adds
AddressSanitizer + UndefinedBehaviorSanitizer on GCC/Clang. Run the baseline
tests before changing code and run the same preset's tests again afterwards;
do not report work as complete without a passing run.

After cloning, run `sh scripts/setup-repo-hygiene.sh` to set repo-local
`core.autocrlf=false` (plus `core.filemode=false` and `core.longpaths=true` on
Windows) and install the pre-commit hook. When POSIX `sh` and `awk` are
available, `ctest` includes `repo_hygiene`.

## Code conventions

- C++20, Google C++ Style Guide rules (`.clang-format` / `.clang-tidy`).
- Exceptions and RTTI are disabled (`-fno-exceptions -fno-rtti`). Use
  `boost::system::error_code` and `std::function` completions / `co_await`
  with `asio::as_tuple`; do not add `throw`/`try`/`catch` in project code.
  Boost/Asio throwing paths terminate through `src/common/exception_hooks.cc`.
- No raw `new`/`delete`; ownership by value, `std::unique_ptr` or
  `std::shared_ptr`. No `<iostream>` in project code; use glog or `fprintf`.
- Repository text is LF (`.gitattributes`); keep it that way on Windows.
  Do not rely on tracked symlinks or executable bits.
- The single `io_context` owns all network work: one strand per connection,
  bounded per-client send queues, and all SQLite access goes through
  `Store`'s single database worker thread behind a bounded queue. HTTP/WS
  handlers never touch SQLite directly and await snapshots asynchronously.
- UI source lives in `web/` (typed Preact/Vite/Tailwind, built and embedded
  at build time by `cmake/embed_asset.cmake`); never serve files from disk by
  request path. `src/hub/web/` keeps the retired v1 Web page for reference
  only and is not built or served.

## Scope and commits

- Product scope, contracts and out-of-scope items live in
  `.scratch/agent-hub/spec.md`; update it when an implementation decision
  changes the contracts.
- Integration architecture lives in
  `.scratch/agent-hub/integration-architecture.md`: ACP managed, CLI launch
  and external/attach integrations are all first-class supported paths. Use
  "legacy" only for the retired v1 Web page/assets (`src/hub/web/`) or
  historical pre-v2 contracts; never for external/attach integrations, CLI
  launch, observed/attached sessions or loopback ingest. Do not remove
  loopback ingest/attach/messages/inbox or the Pi/Kilocode adapters.
- Commit messages: Conventional Commit title (`<type>(<scope>): <summary>`),
  then a blank line and `-` bullet summary lines.
