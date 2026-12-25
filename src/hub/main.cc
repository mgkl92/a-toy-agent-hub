#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/logging.h"
#include "common/strings.h"
#include "common/version.h"
#include "hub/config.h"
#include "hub/forge_client.h"
#include "hub/git_hooks.h"
#include "hub/http_server.h"
#include "hub/store.h"

namespace asio = boost::asio;

namespace agent_hub::hub {
namespace {

constexpr char kUsage[] =
    "Usage: agent_hubd [options]\n"
    "\n"
    "Options:\n"
    "  --bind ADDRESS           Loopback or Tailscale address to listen on "
    "(default: 127.0.0.1)\n"
    "  --port PORT              TCP port to listen on (default: 8787)\n"
    "  --db PATH                SQLite database path (default: "
    "agent_hub.sqlite3)\n"
    "  --operator-token TOKEN   Token for operator WebUI login (required)\n"
    "  --worker-token ID=TOKEN  Register a worker credential; repeatable "
    "(at least one required)\n"
    "  --tls-cert PATH          PEM certificate chain for HTTPS/WSS "
    "(requires --tls-key)\n"
    "  --tls-key PATH           PEM private key for HTTPS/WSS "
    "(requires --tls-cert)\n"
    "  --gate-ttl-ms N          Undecided gate TTL in milliseconds "
    "(default: 300000, max: 86400000)\n"
    "  --session-stuck-ms N     Stuck-session alert threshold in "
    "milliseconds (default: 300000, max: 86400000)\n"
    "  --heartbeat-lost-ms N    Heartbeat-lost alert threshold in "
    "milliseconds (default: 15000, max: 86400000)\n"
    "  --token-budget-tokens N  Reported per-session token budget alert "
    "threshold (default: 1000000, max: 1000000000000)\n"
    "  --event-retention-ms N   Delete ledger events older than N ms "
    "(default: 604800000, 0 disables, max: 31536000000)\n"
    "  --message-retention-ms N Delete consumed agent messages older than N ms "
    "(default: 604800000, 0 disables, max: 31536000000)\n"
    "  --alert-retention-ms N   Delete resolved alerts older than N ms "
    "(default: 604800000, 0 disables, max: 31536000000)\n"
    "  --session-item-retention-ms N Delete terminal-session items older "
    "than N ms (default: 2592000000, 0 disables, max: 31536000000)\n"
    "  --git-repo NAME=PATH     Bare git repository hosted by the hub; "
    "repeatable\n"
    "  --protected-branch NAME  Branch protected from pushes; repeatable "
    "(default: main, master)\n"
    "  --forge-url URL          Gitea/Forgejo origin, e.g. https://forge.example "
    "(requires --forge-token and --forge-repo)\n"
    "  --forge-token TOKEN      Token for forge pull request API (required with "
    "--forge-url)\n"
    "  --forge-repo NAME=OWNER/REPO  Map a hub repo to a forge repository; "
    "repeatable\n"
    "  -h, --help               Show this help\n";

bool IsValidRepoName(std::string_view value) {
  if (value.empty()) {
    return false;
  }
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '.' || c == '_' ||
          c == '-')) {
      return false;
    }
  }
  return true;
}

bool IsValidProtectedBranch(std::string_view value) {
  if (value.empty() || value.front() == '/' || value.back() == '/' ||
      value.find("..") != std::string_view::npos ||
      value.find("//") != std::string_view::npos) {
    return false;
  }
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '.' || c == '_' ||
          c == '-' || c == '/')) {
      return false;
    }
  }
  return true;
}

bool ParseInt64InRange(std::string_view value, std::int64_t min,
                       std::int64_t max, std::int64_t* out) {
  std::int64_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec != std::errc() || ptr != value.data() + value.size() ||
      parsed < min || parsed > max) {
    return false;
  }
  *out = parsed;
  return true;
}

bool ParseArgs(int argc, char** argv, HubConfig* config, bool* help,
               std::string* error) {
  std::string operator_token;
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument = argv[i];
    if (argument == "--help" || argument == "-h") {
      *help = true;
      return true;
    }
    if (i + 1 >= argc) {
      *error = "missing value for option: " + std::string(argument);
      return false;
    }
    const std::string_view value = argv[++i];
    if (argument == "--bind") {
      config->bind_address = std::string(value);
    } else if (argument == "--port") {
      int port = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), port);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          port < 1 || port > 65535) {
        *error = "invalid port: " + std::string(value);
        return false;
      }
      config->port = static_cast<std::uint16_t>(port);
    } else if (argument == "--db") {
      config->db_path = std::string(value);
    } else if (argument == "--operator-token") {
      operator_token = std::string(value);
    } else if (argument == "--worker-token") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0 ||
          equals + 1 >= value.size()) {
        *error = "--worker-token expects MACHINE_ID=TOKEN";
        return false;
      }
      const std::string_view machine_id = value.substr(0, equals);
      if (!common::IsValidMachineId(machine_id)) {
        *error = "--worker-token machine id must match [A-Za-z0-9._-]+ and "
                 "not start with '.'";
        return false;
      }
      WorkerCredential credential;
      credential.machine_id = std::string(machine_id);
      credential.token_hash =
          common::Sha256Digest::Compute(value.substr(equals + 1));
      config->worker_credentials.push_back(std::move(credential));
    } else if (argument == "--tls-cert") {
      if (value.empty()) {
        *error = "--tls-cert must not be empty";
        return false;
      }
      config->tls_cert_path = std::string(value);
    } else if (argument == "--tls-key") {
      if (value.empty()) {
        *error = "--tls-key must not be empty";
        return false;
      }
      config->tls_key_path = std::string(value);
    } else if (argument == "--gate-ttl-ms") {
      std::int64_t ttl_ms = 0;
      if (!ParseInt64InRange(value, 1, kMaxGateTtlMs, &ttl_ms)) {
        *error = "invalid gate-ttl-ms: " + std::string(value);
        return false;
      }
      config->gate_ttl_ms = ttl_ms;
    } else if (argument == "--session-stuck-ms") {
      std::int64_t threshold_ms = 0;
      if (!ParseInt64InRange(value, 1, kMaxAlertThresholdMs,
                             &threshold_ms)) {
        *error = "invalid session-stuck-ms: " + std::string(value);
        return false;
      }
      config->session_stuck_ms = threshold_ms;
    } else if (argument == "--heartbeat-lost-ms") {
      std::int64_t threshold_ms = 0;
      if (!ParseInt64InRange(value, 1, kMaxAlertThresholdMs,
                             &threshold_ms)) {
        *error = "invalid heartbeat-lost-ms: " + std::string(value);
        return false;
      }
      config->heartbeat_lost_ms = threshold_ms;
    } else if (argument == "--token-budget-tokens") {
      std::int64_t budget = 0;
      if (!ParseInt64InRange(value, 1, kMaxTokenBudgetTokens, &budget)) {
        *error = "invalid token-budget-tokens: " + std::string(value);
        return false;
      }
      config->token_budget_tokens = budget;
    } else if (argument == "--event-retention-ms") {
      std::int64_t retention_ms = 0;
      if (!ParseInt64InRange(value, 0, kMaxEventRetentionMs,
                             &retention_ms)) {
        *error = "invalid event-retention-ms: " + std::string(value);
        return false;
      }
      config->event_retention_ms = retention_ms;
    } else if (argument == "--message-retention-ms") {
      std::int64_t retention_ms = 0;
      if (!ParseInt64InRange(value, 0, kMaxMessageRetentionMs,
                             &retention_ms)) {
        *error = "invalid message-retention-ms: " + std::string(value);
        return false;
      }
      config->message_retention_ms = retention_ms;
    } else if (argument == "--alert-retention-ms") {
      std::int64_t retention_ms = 0;
      if (!ParseInt64InRange(value, 0, kMaxAlertRetentionMs,
                             &retention_ms)) {
        *error = "invalid alert-retention-ms: " + std::string(value);
        return false;
      }
      config->alert_retention_ms = retention_ms;
    } else if (argument == "--session-item-retention-ms") {
      std::int64_t retention_ms = 0;
      if (!ParseInt64InRange(value, 0, kMaxSessionItemRetentionMs,
                             &retention_ms)) {
        *error = "invalid session-item-retention-ms: " +
                 std::string(value);
        return false;
      }
      config->session_item_retention_ms = retention_ms;
    } else if (argument == "--git-repo") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0 ||
          equals + 1 >= value.size()) {
        *error = "--git-repo expects NAME=PATH";
        return false;
      }
      const std::string_view name = value.substr(0, equals);
      if (!IsValidRepoName(name)) {
        *error = "invalid git repo name: " + std::string(name);
        return false;
      }
      for (const GitRepoConfig& existing : config->git_repos) {
        if (existing.name == name) {
          *error = "duplicate git repo name: " + std::string(name);
          return false;
        }
      }
      GitRepoConfig repo;
      repo.name = std::string(name);
      repo.path = std::string(value.substr(equals + 1));
      config->git_repos.push_back(std::move(repo));
    } else if (argument == "--protected-branch") {
      if (!IsValidProtectedBranch(value)) {
        *error = "invalid protected branch: " + std::string(value);
        return false;
      }
      config->protected_branches.emplace_back(value);
    } else if (argument == "--forge-url") {
      config->forge.url = std::string(value);
    } else if (argument == "--forge-token") {
      config->forge.token = std::string(value);
    } else if (argument == "--forge-repo") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0 ||
          equals + 1 >= value.size()) {
        *error = "--forge-repo expects NAME=OWNER/REPO";
        return false;
      }
      ForgeRepoConfig repo;
      repo.name = std::string(value.substr(0, equals));
      repo.owner_repo = std::string(value.substr(equals + 1));
      config->forge.repos.push_back(std::move(repo));
    } else {
      *error = "unknown option: " + std::string(argument);
      return false;
    }
  }
  if (operator_token.empty()) {
    *error = "--operator-token is required";
    return false;
  }
  if (config->worker_credentials.empty()) {
    *error = "at least one --worker-token is required";
    return false;
  }
  if (config->tls_cert_path.empty() != config->tls_key_path.empty()) {
    *error = "--tls-cert and --tls-key must be provided together";
    return false;
  }
  std::string forge_error;
  if (!ValidateForgeConfig(config->forge, &forge_error)) {
    *error = forge_error;
    return false;
  }
  config->operator_token_hash = common::Sha256Digest::Compute(operator_token);
  return true;
}

// Graceful shutdown: stop accepting, close every active socket and cancel
// timers, wait for connection handlers to unwind (bounded by a short grace
// period), then stop the io_context. A second signal forces io_context stop
// immediately.
asio::awaitable<void> ShutdownOnSignal(asio::io_context* io,
                                       asio::signal_set* signals,
                                       HttpServer* server) {
  auto [ec, signal_number] =
      co_await signals->async_wait(asio::as_tuple(asio::use_awaitable));
  if (ec) {
    co_return;
  }
  LOG(INFO) << "received signal " << signal_number << ", shutting down";
  server->Stop();
  signals->async_wait([io](const boost::system::error_code& wait_ec,
                           int second_signal) {
    if (wait_ec) {
      return;
    }
    LOG(WARNING) << "received second signal " << second_signal
                 << ", forcing shutdown";
    io->stop();
  });
  asio::steady_timer timer(co_await asio::this_coro::executor,
                           std::chrono::milliseconds(10));
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (server->ActiveConnections() > 0) {
    if (std::chrono::steady_clock::now() >= deadline) {
      LOG(WARNING) << "shutdown grace period expired";
      break;
    }
    timer.expires_after(std::chrono::milliseconds(10));
    auto [wait_ec] =
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (wait_ec) {
      co_return;
    }
  }
  io->stop();
}

}  // namespace
}  // namespace agent_hub::hub

int main(int argc, char** argv) {
  if (argc >= 2 && std::string_view(argv[1]) == "--git-hook-record") {
    return agent_hub::hub::RunGitHookRecord(argc, argv);
  }
  agent_hub::common::InitLogging(argv[0]);

  agent_hub::hub::HubConfig config;
  bool help = false;
  std::string error;
  if (!agent_hub::hub::ParseArgs(argc, argv, &config, &help, &error)) {
    std::fprintf(stderr, "error: %s\n\n%s", error.c_str(),
                 agent_hub::hub::kUsage);
    return 2;
  }
  if (help) {
    std::fputs(agent_hub::hub::kUsage, stdout);
    return 0;
  }

  if (!agent_hub::hub::InstallGitHooks(config, argv[0], &error)) {
    LOG(ERROR) << error;
    return 1;
  }

  asio::io_context io;
  agent_hub::hub::AlertConfig alert_config;
  alert_config.session_stuck_ms = config.session_stuck_ms;
  alert_config.heartbeat_lost_ms = config.heartbeat_lost_ms;
  alert_config.token_budget_tokens = config.token_budget_tokens;
  agent_hub::hub::Store store(&io, config.db_path, config.gate_ttl_ms,
                              alert_config);
  if (!store.Open(&error)) {
    LOG(ERROR) << "failed to open store: " << error;
    return 1;
  }

  LOG(INFO) << "agent hub " << agent_hub::common::kVersion << " listening on "
            << config.bind_address << ":" << config.port << " (db: "
            << config.db_path << ", tls="
            << (config.tls_cert_path.empty() ? "off" : "on") << ")";
  agent_hub::hub::HttpServer server(io, std::move(config), &store);
  if (!server.Start(&error)) {
    LOG(ERROR) << "failed to start hub: " << error;
    store.Close();
    return 1;
  }

  asio::signal_set signals(io, SIGINT);
#ifndef _WIN32
  signals.add(SIGTERM);
#endif
  asio::co_spawn(io,
                 agent_hub::hub::ShutdownOnSignal(&io, &signals, &server),
                 asio::detached);

  io.run();
  store.Close();
  return 0;
}
