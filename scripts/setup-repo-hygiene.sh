#!/bin/sh
# Configures LF-friendly Git settings and installs the hygiene hook.
set -eu

usage() {
  cat <<'EOF'
Usage: setup-repo-hygiene.sh [--force]

Configure core.autocrlf=false (plus core.filemode=false and
core.longpaths=true on Windows) and install .githooks/pre-commit into
.git/hooks/pre-commit with an executable bit.

Options:
  --force     Replace an existing different pre-commit hook
  -h, --help  Show this help
EOF
}

force=0
if [ "$#" -gt 1 ]; then
  echo "error: too many arguments" >&2
  usage >&2
  exit 2
fi
if [ "$#" -eq 1 ]; then
  case "$1" in
    --force) force=1 ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
fi

script_dir=$(cd -P "$(dirname "$0")" && pwd)
repo_root=$(git -C "$script_dir" rev-parse --show-toplevel 2>/dev/null) || {
  echo "error: not inside a Git repository" >&2
  exit 2
}
cd "$repo_root"

hook_src="$repo_root/.githooks/pre-commit"
checker="$repo_root/scripts/check-repo-hygiene.sh"
if [ ! -f "$hook_src" ] || [ ! -f "$checker" ]; then
  echo "error: hygiene hook or checker is missing" >&2
  exit 1
fi

git config core.autocrlf false
case "$(uname -s 2>/dev/null || true)" in
  MINGW*|MSYS*|CYGWIN*|Windows_NT)
    git config core.filemode false
    git config core.longpaths true
    ;;
esac

hook_dst=$(git rev-parse --git-path hooks/pre-commit)
mkdir -p "$(dirname "$hook_dst")"
if [ -f "$hook_dst" ] && ! cmp -s "$hook_src" "$hook_dst"; then
  if [ "$force" -ne 1 ]; then
    echo "error: $hook_dst exists and differs; rerun with --force" >&2
    exit 1
  fi
fi
cp "$hook_src" "$hook_dst"
chmod +x "$hook_dst"
echo "repository hygiene configured; installed $hook_dst"
