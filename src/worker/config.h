#ifndef AGENT_HUB_SRC_WORKER_CONFIG_H_
#define AGENT_HUB_SRC_WORKER_CONFIG_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "common/crypto.h"

namespace agent_hub::worker {

inline constexpr char kWorkerUsage[] =
    "Usage: agent_worker <run|once> [options]\n"
    "\n"
    "Subcommands:\n"
    "  run                      Run the worker service loop with the local\n"
    "                           event ingestion endpoint\n"
    "  once                     Connect once, register and drain the spool,\n"
    "                           then exit\n"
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
    "  -h, --help               Show this help\n";

struct HubUrl {
  std::string host;
  std::string port;
  std::string target;
  std::string host_header;
  bool secure = false;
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
};

// Parses argv for the worker executable. Never throws. Returns false and
// fills `error` on invalid input; sets `*help` for -h/--help.
bool ParseWorkerArgs(int argc, char** argv, WorkerConfig* config, bool* help,
                     std::string* error);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_CONFIG_H_
