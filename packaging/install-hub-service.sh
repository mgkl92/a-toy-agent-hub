#!/usr/bin/env bash
# Installs agent_hubd as a systemd service on Linux.
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: install-hub-service.sh [options] [--] [agent_hubd args...]

Render and install agent_hubd as a systemd system service on Linux. Arguments
after the installer options are passed verbatim to agent_hubd.

Installer options:
  --print              Print the generated unit and exit without changes
  --binary PATH        Hub executable (default: agent_hubd next to this script)
  --service-name NAME  systemd unit name (default: agent-hubd)
  --unit-dir PATH      Override unit directory (default: /etc/systemd/system)
  --working-dir PATH   Working directory (default: /var/lib/agent-hub)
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

print_only=0
binary=""
service_name="agent-hubd"
unit_dir=""
working_dir="/var/lib/agent-hub"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --print)
      print_only=1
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
  binary="$(script_dir)/agent_hubd"
fi
if [[ "$binary" != /* ]]; then
  binary="$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")"
fi
if [[ ! -x "$binary" ]]; then
  echo "error: hub executable not found or not executable: $binary" >&2
  exit 1
fi
if [[ ! "$service_name" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
  echo "error: invalid service name: $service_name" >&2
  exit 2
fi
if [[ "$working_dir" != /* ]]; then
  working_dir="$(pwd)/$working_dir"
fi

hub_args=("$@")

render_unit() {
  local exec_start
  exec_start=$(escape_systemd_arg "$binary")
  for argument in "${hub_args[@]}"; do
    exec_start+=" $(escape_systemd_arg "$argument")"
  done
  cat <<EOF
[Unit]
Description=Agent Hub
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
WantedBy=multi-user.target
EOF
}

if [[ "$(uname -s)" != "Linux" ]]; then
  echo "error: install-hub-service.sh supports Linux systemd only" >&2
  exit 1
fi

if [[ "$print_only" -eq 1 ]]; then
  render_unit
  exit 0
fi

if [[ "$(id -u)" -ne 0 ]]; then
  echo "error: installing a system hub service requires root" >&2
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
render_unit > "$temporary_path"
chmod 600 "$temporary_path"
mv "$temporary_path" "$unit_path"
trap - EXIT

systemctl daemon-reload
systemctl enable --now "${service_name}.service"
echo "Installed ${unit_path}"
