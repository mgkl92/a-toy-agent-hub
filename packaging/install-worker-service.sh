#!/usr/bin/env bash
# Installs agent_worker as a systemd service (Linux) or launchd job (macOS).
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: install-worker-service.sh [options] [--] [agent_worker args...]

Install agent_worker as a background service: systemd on Linux or launchd on
macOS. Arguments after the installer options are passed to agent_worker; the
script adds the "run" subcommand.

Installer options:
  --print              Print the generated unit/plist and exit without changes
  --user               Install a per-user service (systemd user unit or launchd
                       LaunchAgent) instead of a system service
  --binary PATH        Worker executable (default: agent_worker next to script)
  --service-name NAME  Service/unit name (default: agent-worker)
  --unit-dir PATH      Override service definition directory
  --working-dir PATH   Working directory (default: /var/lib/agent-hub;
                       --user: $HOME/.local/state/agent-hub)
  --                   End installer options
  -h, --help           Show this help
EOF
}

script_dir() {
  local source_path="${BASH_SOURCE[0]}"
  while [[ -L "$source_path" ]]; do
    local link_dir
    link_dir=$(cd -P "$(dirname "$source_path")" && pwd)
    source_path=$(readlink "$source_path")
    [[ "$source_path" != /* ]] && source_path="$link_dir/$source_path"
  done
  cd -P "$(dirname "$source_path")" && pwd
}

escape_systemd_arg() {
  local value=$1
  value=${value//\\/\\\\}
  value=${value//\"/\\\"}
  value=${value//%/%%}
  value=${value//\$/\$\$}
  printf '"%s"' "$value"
}

escape_systemd_path() {
  local value=$1
  value=${value//\\/\\\\}
  value=${value//\"/\\\"}
  value=${value//%/%%}
  printf '"%s"' "$value"
}

xml_escape() {
  local value=$1
  local output=""
  local index character
  for ((index = 0; index < ${#value}; index++)); do
    character=${value:index:1}
    case "$character" in
      '&') output+="&amp;" ;;
      '<') output+="&lt;" ;;
      '>') output+="&gt;" ;;
      '"') output+="&quot;" ;;
      "'") output+="&apos;" ;;
      *) output+="$character" ;;
    esac
  done
  printf '%s' "$output"
}

print_only=0
user_mode=0
binary=""
service_name="agent-worker"
unit_dir=""
working_dir=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --print)
      print_only=1
      shift
      ;;
    --user)
      user_mode=1
      shift
      ;;
    --binary)
      [[ $# -ge 2 ]] || { echo "error: --binary requires a path" >&2; exit 2; }
      binary=$2
      shift 2
      ;;
    --service-name)
      [[ $# -ge 2 ]] || { echo "error: --service-name requires a value" >&2; exit 2; }
      service_name=$2
      shift 2
      ;;
    --unit-dir)
      [[ $# -ge 2 ]] || { echo "error: --unit-dir requires a path" >&2; exit 2; }
      unit_dir=$2
      shift 2
      ;;
    --working-dir)
      [[ $# -ge 2 ]] || { echo "error: --working-dir requires a path" >&2; exit 2; }
      working_dir=$2
      shift 2
      ;;
    --)
      shift
      break
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      break
      ;;
  esac
done

if [[ -z "$binary" ]]; then
  binary="$(script_dir)/agent_worker"
fi
if [[ "$binary" != /* ]]; then
  binary="$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")"
fi
if [[ ! -x "$binary" ]]; then
  echo "error: worker executable not found or not executable: $binary" >&2
  exit 1
fi
if [[ ! "$service_name" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
  echo "error: invalid service name: $service_name" >&2
  exit 2
fi
if [[ -z "$working_dir" ]]; then
  if [[ "$user_mode" -eq 1 ]]; then
    working_dir="${XDG_STATE_HOME:-$HOME/.local/state}/agent-hub"
  else
    working_dir="/var/lib/agent-hub"
  fi
fi
if [[ "$working_dir" != /* ]]; then
  working_dir="$(pwd)/$working_dir"
fi

worker_args=("$@")
operation_system=$(uname -s)

render_systemd_unit() {
  local wanted_by="multi-user.target"
  if [[ "$user_mode" -eq 1 ]]; then
    wanted_by="default.target"
  fi
  local exec_start
  exec_start="$(escape_systemd_arg "$binary") run"
  for argument in "${worker_args[@]}"; do
    exec_start+=" $(escape_systemd_arg "$argument")"
  done
  cat <<EOF
[Unit]
Description=Agent Hub Worker
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=$(escape_systemd_path "$working_dir")
ExecStart=${exec_start}
Restart=on-failure
RestartSec=2
KillSignal=SIGTERM
TimeoutStopSec=15
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=${wanted_by}
EOF
}

launchd_label() {
  if [[ "$service_name" == *.* ]]; then
    printf '%s' "$service_name"
  else
    printf 'com.agent-hub.%s' "$service_name"
  fi
}

render_launchd_plist() {
  local label
  label=$(launchd_label)
  local log_dir
  if [[ "$user_mode" -eq 1 ]]; then
    log_dir="$HOME/Library/Logs/agent-hub"
  else
    log_dir="/var/log/agent-hub"
  fi
  cat <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>$(xml_escape "$label")</string>
  <key>ProgramArguments</key>
  <array>
    <string>$(xml_escape "$binary")</string>
    <string>run</string>
EOF
  for argument in "${worker_args[@]}"; do
    printf '    <string>%s</string>\n' "$(xml_escape "$argument")"
  done
  cat <<EOF
  </array>
  <key>WorkingDirectory</key>
  <string>$(xml_escape "$working_dir")</string>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>ProcessType</key>
  <string>Background</string>
  <key>ThrottleInterval</key>
  <integer>5</integer>
  <key>StandardOutPath</key>
  <string>$(xml_escape "$log_dir/worker.out.log")</string>
  <key>StandardErrorPath</key>
  <string>$(xml_escape "$log_dir/worker.err.log")</string>
</dict>
</plist>
EOF
}

if [[ "$operation_system" == "Linux" ]]; then
  if [[ "$print_only" -eq 1 ]]; then
    render_systemd_unit
    exit 0
  fi
  if [[ "$user_mode" -eq 1 ]]; then
    if [[ -z "${HOME:-}" ]]; then
      echo "error: HOME is required for --user" >&2
      exit 1
    fi
    unit_dir="${unit_dir:-${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user}"
    mkdir -p "$unit_dir" "$working_dir"
    if ! command -v systemctl >/dev/null 2>&1; then
      echo "error: systemctl not found; this host does not use systemd" >&2
      exit 1
    fi
    unit_path="${unit_dir}/${service_name}.service"
    temporary_path=$(mktemp "${unit_path}.XXXXXX")
    trap 'rm -f "$temporary_path"' EXIT
    render_systemd_unit > "$temporary_path"
    chmod 600 "$temporary_path"
    mv "$temporary_path" "$unit_path"
    trap - EXIT
    systemctl --user daemon-reload
    systemctl --user enable --now "${service_name}.service"
    echo "Installed ${unit_path}"
    echo "Run 'loginctl enable-linger ${USER:-$LOGNAME}' to start at boot without login."
  else
    if [[ "$(id -u)" -ne 0 ]]; then
      echo "error: installing a system worker service requires root; use --user for a user unit" >&2
      exit 1
    fi
    if ! command -v systemctl >/dev/null 2>&1; then
      echo "error: systemctl not found; this host does not use systemd" >&2
      exit 1
    fi
    unit_dir="${unit_dir:-/etc/systemd/system}"
    mkdir -p "$unit_dir" "$working_dir"
    unit_path="${unit_dir}/${service_name}.service"
    temporary_path=$(mktemp "${unit_path}.XXXXXX")
    trap 'rm -f "$temporary_path"' EXIT
    render_systemd_unit > "$temporary_path"
    chmod 600 "$temporary_path"
    mv "$temporary_path" "$unit_path"
    trap - EXIT
    systemctl daemon-reload
    systemctl enable --now "${service_name}.service"
    echo "Installed ${unit_path}"
  fi
  exit 0
fi

if [[ "$operation_system" == "Darwin" ]]; then
  label=$(launchd_label)
  if [[ "$print_only" -eq 1 ]]; then
    render_launchd_plist
    exit 0
  fi
  if [[ "$user_mode" -eq 1 ]]; then
    if [[ -z "${HOME:-}" ]]; then
      echo "error: HOME is required for --user" >&2
      exit 1
    fi
    unit_dir="${unit_dir:-$HOME/Library/LaunchAgents}"
    log_dir="$HOME/Library/Logs/agent-hub"
    domain="gui/$(id -u)"
    plist_path="${unit_dir}/${label}.plist"
    mkdir -p "$unit_dir" "$working_dir" "$log_dir"
    temporary_path=$(mktemp "${plist_path}.XXXXXX")
    trap 'rm -f "$temporary_path"' EXIT
    render_launchd_plist > "$temporary_path"
    chmod 600 "$temporary_path"
    mv "$temporary_path" "$plist_path"
    trap - EXIT
    launchctl bootout "${domain}/${label}" >/dev/null 2>&1 || true
    launchctl bootstrap "$domain" "$plist_path"
    echo "Installed ${plist_path}"
    echo "Loaded launchd job ${label} in domain ${domain}"
  else
    if [[ "$(id -u)" -ne 0 ]]; then
      echo "error: installing a system worker service requires root; use --user for a LaunchAgent" >&2
      exit 1
    fi
    unit_dir="${unit_dir:-/Library/LaunchDaemons}"
    log_dir="/var/log/agent-hub"
    plist_path="${unit_dir}/${label}.plist"
    mkdir -p "$unit_dir" "$working_dir" "$log_dir"
    temporary_path=$(mktemp "${plist_path}.XXXXXX")
    trap 'rm -f "$temporary_path"' EXIT
    render_launchd_plist > "$temporary_path"
    chown root:wheel "$temporary_path"
    chmod 600 "$temporary_path"
    mv "$temporary_path" "$plist_path"
    trap - EXIT
    launchctl bootout "system/${label}" >/dev/null 2>&1 || true
    launchctl bootstrap system "$plist_path"
    launchctl enable "system/${label}" >/dev/null 2>&1 || true
    echo "Installed ${plist_path}"
    echo "Loaded launchd job ${label} in system domain"
  fi
  exit 0
fi

echo "error: install-worker-service.sh supports Linux systemd and macOS launchd" >&2
exit 1
