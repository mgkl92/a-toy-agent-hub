#ifndef AGENT_HUB_SRC_WORKER_CONFIG_H_
#define AGENT_HUB_SRC_WORKER_CONFIG_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "common/crypto.h"

namespace agent_hub::worker {

inline constexpr char kWorkerUsage[] =
#ifdef _WIN32
    "Usage: agent_worker <run|once|service> [options]\n"
#else
    "Usage: agent_worker <run|once> [options]\n"
#endif
    "\n"
    "Subcommands:\n"
    "  run                      Run the worker service loop with the local\n"
    "                           event ingestion endpoint\n"
    "  once                     Connect once, register and drain the spool,\n"
    "                           then exit\n"
#ifdef _WIN32
    "  service <name> <dir>     Run as a native Windows service named <name>\n"
    "                           in working directory <dir>; accepts run\n"
    "                           options and is started by the SCM\n"
#endif
    "\n"
    "Options:\n"
    "  --hub-url URL            Hub worker WebSocket URL, e.g.\n"
    "                           ws://127.0.0.1:8787/ws/worker or\n"
    "                           wss://hub.example:8787/ws/worker (required)\n"
    "  --ca-bundle PATH         PEM CA bundle for verifying the hub "
    "(required for wss://)\n"
    "  --machine-id ID          Stable machine identifier (required)\n"
    "  --token TOKEN            Per-machine bearer token (required)\n"
    "  --spool PATH             Event spool file (default: "
    "agent_worker.spool)\n"
    "  --spool-max-bytes N      Spool size cap in bytes (default: 67108864)\n"
    "  --capability TOKEN       Declared capability; repeatable\n"
    "  --heartbeat-interval-ms N Heartbeat interval in milliseconds "
    "(default: 5000)\n"
    "  --reconnect-min-ms N     Minimum reconnect delay in milliseconds "
    "(default: 500)\n"
    "  --reconnect-max-ms N     Maximum reconnect delay in milliseconds "
    "(default: 30000)\n"
    "  --ingest-bind ADDRESS    Loopback address for event ingestion "
    "(default: 127.0.0.1)\n"
    "  --ingest-port PORT       Port for event ingestion (default: 8788)\n"
    "  --ingest-token TOKEN     Bearer token for event ingestion "
    "(required for run)\n"
    "  --runtime-command PATH   Runtime executable launched for claimed "
    "tasks; enables the execution loop\n"
    "  --runtime-arg VALUE      Additional runtime argv element; repeatable\n"
    "  --worktree-root PATH     Directory for task git worktrees "
    "(default: agent_worker_worktrees)\n"
    "  --repo NAME=PATH         Local git repository for task repo NAME; "
    "repeatable\n"
    "  --acp-runtime NAME=CMD    Managed ACP runtime command for runtime "
    "NAME; repeatable\n"
    "  --acp-runtime-arg NAME=VALUE\n"
    "                           Argument appended when launching ACP runtime "
    "NAME; repeatable\n"
    "  --pi-web-dir PATH        Pi Web agent directory containing\n"
    "                           pi-web-session-index.json and sessions/; enables\n"
    "                           read-only lazy Pi Web history browsing\n"
    "  --git-command PATH       Git executable (default: git)\n"
    "  --task-poll-ms N         Idle task poll interval (default: 500)\n"
    "  --lease-ttl-ms N         Lease TTL requested for task scopes "
    "(default: 30000)\n"
    "  --task-request-timeout-ms N  Request timeout in milliseconds "
    "(default: 10000)\n"
    "  --task-timeout-ms N      Runtime operation timeout; 0 disables "
    "(default: 300000)\n"
    "  --branch-report-ms N     Interval for polling branch HEAD progress "
    "(default: 2000)\n"
    "  --push-remote NAME       Git remote used to push task branches; "
    "enables automatic push\n"
    "  --git-ssh-command PATH   Absolute ssh executable for git pushes "
    "(requires --git-ssh-key)\n"
    "  --git-ssh-key PATH       Deploy key file for git pushes "
    "(requires --git-ssh-command)\n"
    "  --protected-branch NAME  Branch protected from pushes; repeatable "
    "(default: main, master)\n"
    "  --network-allowlist HOST Allowed network egress host; repeatable\n"
    "  -h, --help               Show this help\n";

struct HubUrl {
  std::string host;
  std::string port;
  std::string target;
  std::string host_header;
  bool secure = false;
};

struct AcpRuntimeConfig {
  std::string name;
  std::string resolved_command;
  std::vector<std::string> args;
};

struct WorkerConfig {
  std::string command;
  HubUrl hub_url;
  std::string machine_id;
  std::string token;
  std::string ca_bundle_path;
  std::string hostname;
  std::string os;
  std::string arch;
  std::string worker_version;
  std::vector<std::string> capabilities;
  std::string spool_path = "agent_worker.spool";
  std::size_t max_spool_bytes = 64 * 1024 * 1024;
  int heartbeat_interval_ms = 5000;
  int reconnect_min_ms = 500;
  int reconnect_max_ms = 30000;
  std::string ingest_bind = "127.0.0.1";
  std::uint16_t ingest_port = 8788;
  common::Sha256Digest ingest_token_hash;
  std::string runtime_command;
  std::vector<std::string> runtime_args;
  std::string worktree_root = "agent_worker_worktrees";
  std::map<std::string, std::string> repos;
  std::map<std::string, AcpRuntimeConfig> acp_runtimes;
  std::string pi_web_dir;
  std::string git_command = "git";
  std::string push_remote;
  std::string git_ssh_command;
  std::string git_ssh_key;
  int branch_report_ms = 2000;
  std::vector<std::string> protected_branches = {"main", "master"};
  std::vector<std::string> network_allowlist;
  int task_poll_ms = 500;
  int lease_ttl_ms = 30000;
  int task_request_timeout_ms = 10000;
  int task_timeout_ms = 300000;
};

// Parses argv for the worker executable. Never throws. Returns false and
// fills `error` on invalid input; sets `*help` for -h/--help.
bool ParseWorkerArgs(int argc, char** argv, WorkerConfig* config, bool* help,
                     std::string* error);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_CONFIG_H_
