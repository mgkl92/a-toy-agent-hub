#!/bin/sh
# Self-test for scripts/check-repo-hygiene.sh and the repo checkout.
set -eu

script_dir=$(cd -P "$(dirname "$0")" && pwd)
source_repo=$(cd -P "$script_dir/.." && pwd)
checker="$source_repo/scripts/check-repo-hygiene.sh"
tmp_root=$(mktemp -d "${TMPDIR:-/tmp}/agent_hub_hygiene.XXXXXX")
output="$tmp_root/output.txt"
cleanup() {
  rm -rf "$tmp_root"
}
trap cleanup EXIT HUP INT TERM

repo=""
check_status=0

new_repo() {
  repo="$tmp_root/$1"
  mkdir -p "$repo/scripts"
  cp "$checker" "$repo/scripts/check-repo-hygiene.sh"
  git -C "$repo" init -q
  git -C "$repo" config core.autocrlf false
  git -C "$repo" config core.filemode false
  git -C "$repo" config core.longpaths true
  git -C "$repo" config core.ignorecase false
  printf '# attributes\n* text=auto eol=lf\n*.png binary\n*.ico binary\n' \
    > "$repo/.gitattributes"
  printf 'hello\n' > "$repo/a.txt"
  git -C "$repo" add .gitattributes a.txt scripts/check-repo-hygiene.sh
}

run_checker() {
  if sh "$repo/scripts/check-repo-hygiene.sh" "$@" > "$output" 2>&1; then
    check_status=0
  else
    check_status=$?
  fi
}

expect_ok() {
  run_checker "$@"
  if [ "$check_status" -ne 0 ]; then
    cat "$output" >&2
    echo "FAIL: expected hygiene check to pass" >&2
    exit 1
  fi
}

expect_fail() {
  label=$1
  shift
  run_checker "$@"
  if [ "$check_status" -eq 0 ]; then
    echo "FAIL: expected hygiene check to fail ($label)" >&2
    cat "$output" >&2
    exit 1
  fi
}

new_repo clean
expect_ok --check-config

new_repo missing-default
printf '* text=auto\n' > "$repo/.gitattributes"
expect_fail "missing default" --check-config

new_repo crlf-override
printf '*.txt text eol=crlf\n' >> "$repo/.gitattributes"
expect_fail "crlf override" --check-config

new_repo binary-override
printf '*.ps1 binary\n' >> "$repo/.gitattributes"
expect_fail "binary keyword override" --check-config

new_repo unset-text-override
printf '*.ps1 -text\n' >> "$repo/.gitattributes"
expect_fail "unset text override" --check-config

new_repo case-collision
blob=$(printf 'value\n' | git -C "$repo" hash-object -w --stdin)
git -C "$repo" update-index --add --cacheinfo 100644,"$blob",src/Foo.txt
git -C "$repo" update-index --add --cacheinfo 100644,"$blob",src/foo.txt
expect_fail "case collision" --check-config

new_repo directory-collision
blob=$(printf 'value\n' | git -C "$repo" hash-object -w --stdin)
git -C "$repo" update-index --add --cacheinfo 100644,"$blob",src/Dir/a.txt
git -C "$repo" update-index --add --cacheinfo 100644,"$blob",src/dir/b.txt
expect_fail "directory collision" --check-config

new_repo tracked-symlink
blob=$(printf 'target\n' | git -C "$repo" hash-object -w --stdin)
git -C "$repo" update-index --add --cacheinfo 120000,"$blob",link
expect_fail "tracked symlink" --check-config

new_repo crlf-worktree
printf 'one\r\ntwo\r\n' > "$repo/bad.txt"
git -C "$repo" add bad.txt 2>/dev/null
expect_fail "working tree CRLF" --check-config
rm "$repo/bad.txt"
git -C "$repo" checkout -- bad.txt
expect_ok --check-config

new_repo crlf-index
blob=$(printf 'one\r\ntwo\r\n' | git -C "$repo" hash-object -w --stdin)
git -C "$repo" update-index --add --cacheinfo 100644,"$blob",raw.txt
expect_fail "index CRLF" --check-config

new_repo bad-autocrlf
git -C "$repo" config core.autocrlf true
expect_fail "core.autocrlf" --check-config

  case "$(uname -s 2>/dev/null || true)" in
  MINGW*|MSYS*|CYGWIN*|Windows_NT)
    new_repo bad-filemode
    git -C "$repo" config core.filemode true
    expect_fail "core.filemode" --check-config

    new_repo bad-longpaths
    git -C "$repo" config core.longpaths false
    expect_fail "core.longpaths" --check-config
    ;;
esac

new_repo setup-hook
mkdir -p "$repo/.githooks"
cp "$source_repo/.githooks/pre-commit" "$repo/.githooks/pre-commit"
cp "$source_repo/scripts/setup-repo-hygiene.sh" \
  "$repo/scripts/setup-repo-hygiene.sh"
if ! sh "$repo/scripts/setup-repo-hygiene.sh" > "$output" 2>&1; then
  cat "$output" >&2
  echo "FAIL: setup-repo-hygiene.sh failed" >&2
  exit 1
fi
if [ ! -x "$repo/.git/hooks/pre-commit" ]; then
  echo "FAIL: pre-commit hook was not installed executable" >&2
  exit 1
fi
if ! (cd "$repo" && sh .git/hooks/pre-commit) > "$output" 2>&1; then
  cat "$output" >&2
  echo "FAIL: installed pre-commit hook failed" >&2
  exit 1
fi

if sh "$checker" > "$output" 2>&1; then
  :
else
  cat "$output" >&2
  echo "FAIL: current repository failed hygiene check" >&2
  exit 1
fi
echo "repo hygiene self-test OK"
