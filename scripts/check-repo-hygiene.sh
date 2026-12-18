#!/bin/sh
# Checks cross-platform repository hygiene for the current Git checkout.
set -eu

usage() {
  cat <<'EOF'
Usage: check-repo-hygiene.sh [--check-config]

Validate .gitattributes, tracked path case collisions, tracked symlinks and
LF line endings in the Git index and working tree.

Options:
  --check-config  Also require core.autocrlf=false, and on Windows
                  core.filemode=false and core.longpaths=true.
  -h, --help      Show this help
EOF
}

check_config=0
if [ "$#" -gt 1 ]; then
  echo "error: too many arguments" >&2
  usage >&2
  exit 2
fi
if [ "$#" -eq 1 ]; then
  case "$1" in
    --check-config) check_config=1 ;;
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

if ! command -v awk >/dev/null 2>&1; then
  echo "error: awk is required" >&2
  exit 2
fi

script_dir=$(cd -P "$(dirname "$0")" && pwd)
repo_root=$(git -C "$script_dir" rev-parse --show-toplevel 2>/dev/null) || {
  echo "error: not inside a Git repository" >&2
  exit 2
}
cd "$repo_root"

failures=0
has_eol_issues=0
record_failure() {
  printf 'repo hygiene: %s\n' "$*" >&2
  failures=$((failures + 1))
}

check_config() {
  autocrlf=$(git config --bool --get core.autocrlf 2>/dev/null || true)
  if [ "$autocrlf" != "false" ]; then
    record_failure \
      "core.autocrlf must be false (git config core.autocrlf false)"
  fi
  case "$(uname -s 2>/dev/null || true)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
      filemode=$(git config --bool --get core.filemode 2>/dev/null || true)
      if [ "$filemode" != "false" ]; then
        record_failure \
          "core.filemode must be false on Windows" \
          "(git config core.filemode false)"
      fi
      longpaths=$(git config --bool --get core.longpaths 2>/dev/null || true)
      if [ "$longpaths" != "true" ]; then
        record_failure \
          "core.longpaths must be true on Windows" \
          "(git config core.longpaths true)"
      fi
      ;;
  esac
}

check_attributes() {
  if [ ! -f .gitattributes ]; then
    record_failure ".gitattributes is missing"
    return
  fi
  if ! awk '
    /^[[:space:]]*#/ { next }
    /^[[:space:]]*$/ { next }
    {
      line = $0
      sub(/^[[:space:]]+/, "", line)
      sub(/[[:space:]]+$/, "", line)
      count = split(line, fields, /[[:space:]]+/)
      if (fields[1] != "*") next
      has_text = 0
      has_lf = 0
      for (i = 2; i <= count; i++) {
        if (fields[i] == "text" || fields[i] == "text=auto") has_text = 1
        if (fields[i] == "eol=lf") has_lf = 1
      }
      if (has_text && has_lf) found = 1
    }
    END { exit(found ? 0 : 1) }
  ' .gitattributes; then
    record_failure ".gitattributes must force LF text (* text=auto eol=lf)"
  fi
  if awk '
    /^[[:space:]]*#/ { next }
    /(^|[[:space:]])eol=crlf($|[[:space:]])/ { found = 1 }
    END { exit(found ? 0 : 1) }
  ' .gitattributes; then
    record_failure ".gitattributes must not contain eol=crlf overrides"
  fi
  if awk '
    function is_binary_asset(pattern) {
      return pattern == "*.png" || pattern == "*.ico"
    }
    /^[[:space:]]*#/ { next }
    $0 ~ /^[[:space:]]*$/ { next }
    {
      line = $0
      sub(/^[[:space:]]+/, "", line)
      sub(/[[:space:]]+$/, "", line)
      count = split(line, fields, /[[:space:]]+/)
      if (count < 2 || is_binary_asset(fields[1])) next
      for (i = 2; i <= count; i++) {
        if (fields[i] == "-text" || fields[i] == "!text" ||
            fields[i] == "binary") {
          found = 1
        }
      }
    }
    END { exit(found ? 0 : 1) }
  ' .gitattributes; then
    record_failure \
      ".gitattributes may only mark *.png or *.ico as binary or -text"
  fi
}

check_symlinks() {
  if ! index_entries=$(git -c core.quotePath=false ls-files -s); then
    echo "error: failed to read the Git index" >&2
    exit 2
  fi
  symlinks=$(printf '%s\n' "$index_entries" |
    awk -F '\t' '$1 ~ /^120000 / { print $2 }')
  if [ -n "$symlinks" ]; then
    record_failure "tracked symlinks are not allowed:
$symlinks"
  fi
}

check_case_collisions() {
  if ! tracked_paths=$(git -c core.quotePath=false ls-files); then
    echo "error: failed to list tracked files" >&2
    exit 2
  fi
  collisions=$(printf '%s\n' "$tracked_paths" | LC_ALL=C awk '
    $0 == "" { next }
    {
      path = $0
      count = split(path, parts, "/")
      prefix = ""
      for (i = 1; i <= count; i++) {
        if (i == 1) {
          prefix = parts[i]
        } else {
          prefix = prefix "/" parts[i]
        }
        key = tolower(prefix)
        if (!(key in seen)) {
          seen[key] = prefix
        } else if (seen[key] != prefix) {
          print seen[key] " <-> " prefix
        }
      }
    }
  ')
  if [ -n "$collisions" ]; then
    record_failure "case-insensitive path collisions:
$collisions"
  fi
}

check_eols() {
  if ! eol_entries=$(git -c core.quotePath=false ls-files --eol); then
    echo "error: failed to check line endings" >&2
    exit 2
  fi
  eol_issues=$(printf '%s\n' "$eol_entries" | LC_ALL=C awk -F '\t' '
    $0 == "" { next }
    {
      path = $2
      if (path == "") path = $0
      split($1, fields, /[[:space:]]+/)
      index_eol = fields[1]
      worktree_eol = fields[2]
      if (index_eol == "i/-text" || worktree_eol == "w/-text") {
        if (index_eol != "i/-text" || worktree_eol != "w/-text") {
          print path ": mixed text/binary detection (" index_eol " " \
                worktree_eol ")"
        }
        next
      }
      if (index_eol != "i/lf" && index_eol != "i/none") {
        print path ": index line endings are " index_eol
      }
      if (worktree_eol != "w/lf" && worktree_eol != "w/none") {
        print path ": working tree line endings are " worktree_eol
      }
    }
  ')
  if [ -n "$eol_issues" ]; then
    has_eol_issues=1
    record_failure "text files must use LF line endings:
$eol_issues"
  fi
}

if [ "$check_config" -eq 1 ]; then
  check_config
fi
check_attributes
check_symlinks
check_case_collisions
check_eols

if [ "$failures" -ne 0 ]; then
  printf 'repository hygiene check failed with %d issue(s)\n' "$failures" >&2
  echo "Run 'sh scripts/setup-repo-hygiene.sh' to configure Git." >&2
  if [ "$has_eol_issues" -ne 0 ]; then
    echo "Existing clones with CRLF working-tree files can refresh them by" >&2
    echo "saving local changes, deleting those files and running" >&2
    echo "'git checkout -- <paths>' to restore them from the index." >&2
  fi
  exit 1
fi
echo "repository hygiene OK"
