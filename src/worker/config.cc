#include "worker/config.h"

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/ip/address.hpp>
#include <boost/system/error_code.hpp>

#include "common/strings.h"
#include "common/version.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace agent_hub::worker {
namespace {

constexpr std::size_t kMinSpoolBytes = 256;
constexpr std::size_t kMaxSpoolBytes = 1024ULL * 1024ULL * 1024ULL;
constexpr int kMinIntervalMs = 10;
constexpr int kMaxIntervalMs = 24 * 60 * 60 * 1000;
constexpr int kMinPollMs = 20;
constexpr int kMaxPollMs = 60 * 60 * 1000;
constexpr int kMinRequestTimeoutMs = 10;
constexpr int kMaxRequestTimeoutMs = 60 * 60 * 1000;
constexpr int kMaxTaskTimeoutMs = 24 * 60 * 60 * 1000;
constexpr int kMinLeaseTtlMs = 1;
constexpr int kMaxLeaseTtlMs = 24 * 60 * 60 * 1000;
constexpr int kMinBranchReportMs = 50;
constexpr int kMaxBranchReportMs = 60 * 60 * 1000;

bool HasControlOrSpace(std::string_view text) {
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte <= 0x20 || byte == 0x7f) {
      return true;
    }
  }
  return false;
}

std::string DetectHostname() {
#ifdef _WIN32
  char buffer[MAX_COMPUTERNAME_LENGTH + 1] = {};
  DWORD size = static_cast<DWORD>(sizeof(buffer));
  if (GetComputerNameA(buffer, &size) == 0 || size == 0) {
    return "unknown";
  }
  return std::string(buffer, size);
#else
  char buffer[256] = {};
  if (gethostname(buffer, sizeof(buffer) - 1) != 0) {
    return "unknown";
  }
  return std::string(buffer);
#endif
}

std::string DetectOs() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

std::string DetectArch() {
#if defined(__x86_64__) || defined(_M_X64)
  return "x64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#else
  return "unknown";
#endif
}

bool ParseIntOption(std::string_view text, int min_value, int max_value,
                    int* out) {
  int value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc() || ptr != text.data() + text.size() ||
      value < min_value || value > max_value) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseSizeOption(std::string_view text, std::size_t* out) {
  std::uint64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc() || ptr != text.data() + text.size()) {
    return false;
  }
  if (value < kMinSpoolBytes ||
      value > static_cast<std::uint64_t>(kMaxSpoolBytes) ||
      value > static_cast<std::uint64_t>(
                  std::numeric_limits<std::size_t>::max())) {
    return false;
  }
  *out = static_cast<std::size_t>(value);
  return true;
}

bool ParseLoopbackAddress(std::string_view text, std::string* error) {
  boost::system::error_code ec;
  const boost::asio::ip::address address =
      boost::asio::ip::make_address(std::string(text), ec);
  if (ec || !address.is_loopback()) {
    *error = "--ingest-bind must be a loopback address";
    return false;
  }
  return true;
}

bool IsBatchFile(const std::filesystem::path& path) {
  std::string extension = path.extension().string();
  for (char& c : extension) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return extension == ".bat" || extension == ".cmd";
}

bool TryRegularFile(const std::filesystem::path& path, bool* batch_found) {
  std::error_code ec;
  const bool regular = std::filesystem::is_regular_file(path, ec);
  if (ec || !regular) {
    return false;
  }
  if (IsBatchFile(path)) {
    *batch_found = true;
    return false;
  }
  return true;
}

bool ResolveRuntimeCommand(std::string_view command, std::string* resolved,
                           std::string* error) {
  const std::filesystem::path configured{std::string(command)};
  bool batch_found = false;
  const bool has_directory =
      command.find('/') != std::string_view::npos ||
      command.find('\\') != std::string_view::npos ||
      configured.has_root_name();
  if (has_directory) {
    std::error_code ec;
    std::filesystem::path candidate = configured;
    if (candidate.is_relative()) {
      candidate = std::filesystem::absolute(candidate, ec);
      if (ec) {
        *error = "unable to resolve --acp-runtime command: " +
                 std::string(command);
        return false;
      }
    }
    if (TryRegularFile(candidate, &batch_found)) {
      *resolved = candidate.string();
      return true;
    }
    if (!candidate.has_extension()) {
      std::filesystem::path with_exe = candidate;
      with_exe += ".exe";
      if (TryRegularFile(with_exe, &batch_found)) {
        *resolved = with_exe.string();
        return true;
      }
    }
    if (batch_found) {
      *error = "batch runtime commands are not supported; configure an "
               "executable and script argument";
      return false;
    }
    *error = "--acp-runtime command not found: " + std::string(command);
    return false;
  }

  const char* path_env = std::getenv("PATH");
  const std::string_view search_path = path_env == nullptr ? "" : path_env;
#ifdef _WIN32
  constexpr char kPathSeparator = ';';
#else
  constexpr char kPathSeparator = ':';
#endif
  std::size_t start = 0;
  while (start <= search_path.size()) {
    const std::size_t end = search_path.find(kPathSeparator, start);
    const std::string_view entry = end == std::string_view::npos
                                       ? search_path.substr(start)
                                       : search_path.substr(start, end - start);
    if (!entry.empty()) {
      const std::filesystem::path dir{std::string(entry)};
      if (TryRegularFile(dir / configured, &batch_found)) {
        *resolved = (dir / configured).string();
        return true;
      }
#ifdef _WIN32
      if (configured.extension().empty()) {
        for (const char* extension : {".exe", ".com"}) {
          if (TryRegularFile(dir / (std::string(command) + extension),
                             &batch_found)) {
            *resolved = (dir / (std::string(command) + extension)).string();
            return true;
          }
        }
        if (batch_found) {
          *error = "batch runtime commands are not supported; configure an "
                   "executable and script argument";
          return false;
        }
      }
#endif
    }
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  if (batch_found) {
    *error = "batch runtime commands are not supported; configure an "
             "executable and script argument";
    return false;
  }
  *error = "--acp-runtime command not found on PATH: " +
           std::string(command);
  return false;
}

bool ParseHubUrl(std::string_view url, HubUrl* out, std::string* error) {
  bool secure = false;
  std::string_view rest;
  if (url.starts_with("wss://")) {
    secure = true;
    rest = url.substr(6);
  } else if (url.starts_with("ws://")) {
    rest = url.substr(5);
  } else {
    *error = "hub URL must use ws:// or wss://";
    return false;
  }
  if (rest.empty()) {
    *error = "hub URL host is missing";
    return false;
  }
  const std::size_t slash = rest.find('/');
  const std::string_view authority =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  std::string target =
      slash == std::string_view::npos
          ? "/ws/worker"
          : std::string(rest.substr(slash));
  if (authority.empty() || authority.find('@') != std::string_view::npos) {
    *error = "invalid hub URL authority";
    return false;
  }
  if (target.empty() || target.front() != '/') {
    *error = "invalid hub URL path";
    return false;
  }
  HubUrl parsed;
  std::string_view port_text;
  if (authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos || close == 1) {
      *error = "invalid bracketed IPv6 hub host";
      return false;
    }
    parsed.host = std::string(authority.substr(1, close - 1));
    const std::string_view remainder = authority.substr(close + 1);
    if (!remainder.empty()) {
      if (remainder.front() != ':' || remainder.size() == 1) {
        *error = "invalid port after IPv6 hub host";
        return false;
      }
      port_text = remainder.substr(1);
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':') != colon) {
        *error = "IPv6 hub literals must be bracketed";
        return false;
      }
      parsed.host = std::string(authority.substr(0, colon));
      port_text = authority.substr(colon + 1);
    } else {
      parsed.host = std::string(authority);
    }
  }
  if (parsed.host.empty()) {
    *error = "hub URL host is missing";
    return false;
  }
  if (port_text.empty()) {
    parsed.port = secure ? "443" : "80";
  } else {
    int port = 0;
    if (!ParseIntOption(port_text, 1, 65535, &port)) {
      *error = "invalid hub URL port";
      return false;
    }
    parsed.port = std::to_string(port);
  }
  const bool bracket_host = parsed.host.find(':') != std::string::npos;
  parsed.host_header = bracket_host ? "[" + parsed.host + "]" : parsed.host;
  parsed.host_header += ":" + parsed.port;
  parsed.target = std::move(target);
  parsed.secure = secure;
  *out = std::move(parsed);
  return true;
}

}  // namespace

bool ParseWorkerArgs(int argc, char** argv, WorkerConfig* config, bool* help,
                     std::string* error) {
  if (argc < 2) {
    *error = "missing subcommand (run or once)";
    return false;
  }
  const std::string_view subcommand = argv[1];
  if (subcommand == "-h" || subcommand == "--help") {
    *help = true;
    return true;
  }
  if (subcommand != "run" && subcommand != "once") {
    *error = "unknown subcommand: " + std::string(subcommand);
    return false;
  }
  config->command = std::string(subcommand);

  bool has_hub_url = false;
  bool has_machine_id = false;
  bool has_token = false;
  bool has_ca_bundle = false;
  std::string ingest_token;
  std::map<std::string, std::vector<std::string>> pending_runtime_args;
  for (int i = 2; i < argc; ++i) {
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
    if (argument == "--hub-url") {
      if (!ParseHubUrl(value, &config->hub_url, error)) {
        return false;
      }
      has_hub_url = true;
    } else if (argument == "--machine-id") {
      if (!common::IsValidMachineId(value)) {
        *error = "--machine-id must match [A-Za-z0-9._-]+ and not start "
                 "with '.'";
        return false;
      }
      config->machine_id = std::string(value);
      has_machine_id = true;
    } else if (argument == "--token") {
      if (value.empty()) {
        *error = "--token must not be empty";
        return false;
      }
      config->token = std::string(value);
      has_token = true;
    } else if (argument == "--ca-bundle") {
      if (value.empty()) {
        *error = "--ca-bundle must not be empty";
        return false;
      }
      config->ca_bundle_path = std::string(value);
      has_ca_bundle = true;
    } else if (argument == "--spool") {
      if (value.empty()) {
        *error = "--spool must not be empty";
        return false;
      }
      config->spool_path = std::string(value);
    } else if (argument == "--spool-max-bytes") {
      if (!ParseSizeOption(value, &config->max_spool_bytes)) {
        *error = "invalid --spool-max-bytes: " + std::string(value);
        return false;
      }
    } else if (argument == "--capability") {
      if (value.empty()) {
        *error = "--capability must not be empty";
        return false;
      }
      config->capabilities.emplace_back(value);
    } else if (argument == "--heartbeat-interval-ms") {
      if (!ParseIntOption(value, kMinIntervalMs, kMaxIntervalMs,
                          &config->heartbeat_interval_ms)) {
        *error = "invalid --heartbeat-interval-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--reconnect-min-ms") {
      if (!ParseIntOption(value, kMinIntervalMs, kMaxIntervalMs,
                          &config->reconnect_min_ms)) {
        *error = "invalid --reconnect-min-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--reconnect-max-ms") {
      if (!ParseIntOption(value, kMinIntervalMs, kMaxIntervalMs,
                          &config->reconnect_max_ms)) {
        *error = "invalid --reconnect-max-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--ingest-bind") {
      if (!ParseLoopbackAddress(value, error)) {
        return false;
      }
      config->ingest_bind = std::string(value);
    } else if (argument == "--ingest-port") {
      int port = 0;
      if (!ParseIntOption(value, 1, 65535, &port)) {
        *error = "invalid --ingest-port: " + std::string(value);
        return false;
      }
      config->ingest_port = static_cast<std::uint16_t>(port);
    } else if (argument == "--ingest-token") {
      if (value.empty()) {
        *error = "--ingest-token must not be empty";
        return false;
      }
      ingest_token = std::string(value);
    } else if (argument == "--runtime-command") {
      if (value.empty()) {
        *error = "--runtime-command must not be empty";
        return false;
      }
      config->runtime_command = std::string(value);
    } else if (argument == "--runtime-arg") {
      config->runtime_args.emplace_back(value);
    } else if (argument == "--worktree-root") {
      if (value.empty()) {
        *error = "--worktree-root must not be empty";
        return false;
      }
      config->worktree_root = std::string(value);
    } else if (argument == "--repo") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0 ||
          equals + 1 >= value.size()) {
        *error = "--repo expects NAME=PATH";
        return false;
      }
      const std::string_view name = value.substr(0, equals);
      if (!common::IsValidMachineId(name)) {
        *error = "--repo name must match [A-Za-z0-9._-]+ and not start "
                 "with '.'";
        return false;
      }
      if (config->repos.contains(std::string(name))) {
        *error = "duplicate --repo name: " + std::string(name);
        return false;
      }
      config->repos[std::string(name)] = std::string(value.substr(equals + 1));
    } else if (argument == "--acp-runtime") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0 ||
          equals + 1 >= value.size()) {
        *error = "--acp-runtime expects NAME=COMMAND";
        return false;
      }
      const std::string_view name = value.substr(0, equals);
      if (!common::IsValidMachineId(name)) {
        *error = "--acp-runtime name must match [A-Za-z0-9._-]+ and not "
                 "start with '.'";
        return false;
      }
      const std::string runtime_name(name);
      if (config->acp_runtimes.contains(runtime_name)) {
        *error = "duplicate --acp-runtime name: " + runtime_name;
        return false;
      }
      AcpRuntimeConfig runtime;
      runtime.name = runtime_name;
      if (!ResolveRuntimeCommand(value.substr(equals + 1),
                                 &runtime.resolved_command, error)) {
        return false;
      }
      config->acp_runtimes[runtime_name] = std::move(runtime);
    } else if (argument == "--acp-runtime-arg") {
      const std::size_t equals = value.find('=');
      if (equals == std::string_view::npos || equals == 0) {
        *error = "--acp-runtime-arg expects NAME=VALUE";
        return false;
      }
      const std::string_view name = value.substr(0, equals);
      if (!common::IsValidMachineId(name)) {
        *error = "--acp-runtime-arg name must match [A-Za-z0-9._-]+ and "
                 "not start with '.'";
        return false;
      }
      pending_runtime_args[std::string(name)].emplace_back(
          value.substr(equals + 1));
    } else if (argument == "--pi-web-dir") {
      if (value.empty()) {
        *error = "--pi-web-dir must not be empty";
        return false;
      }
      config->pi_web_dir = std::string(value);
    } else if (argument == "--git-command") {
      if (value.empty()) {
        *error = "--git-command must not be empty";
        return false;
      }
      config->git_command = std::string(value);
    } else if (argument == "--task-poll-ms") {
      if (!ParseIntOption(value, kMinPollMs, kMaxPollMs,
                          &config->task_poll_ms)) {
        *error = "invalid --task-poll-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--lease-ttl-ms") {
      if (!ParseIntOption(value, kMinLeaseTtlMs, kMaxLeaseTtlMs,
                          &config->lease_ttl_ms)) {
        *error = "invalid --lease-ttl-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--task-request-timeout-ms") {
      if (!ParseIntOption(value, kMinRequestTimeoutMs,
                          kMaxRequestTimeoutMs,
                          &config->task_request_timeout_ms)) {
        *error = "invalid --task-request-timeout-ms: " +
                 std::string(value);
        return false;
      }
    } else if (argument == "--task-timeout-ms") {
      if (!ParseIntOption(value, 0, kMaxTaskTimeoutMs,
                          &config->task_timeout_ms)) {
        *error = "invalid --task-timeout-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--branch-report-ms") {
      if (!ParseIntOption(value, kMinBranchReportMs, kMaxBranchReportMs,
                          &config->branch_report_ms)) {
        *error = "invalid --branch-report-ms: " + std::string(value);
        return false;
      }
    } else if (argument == "--push-remote") {
      if (value.empty() || HasControlOrSpace(value)) {
        *error = "--push-remote must be a non-empty remote name";
        return false;
      }
      config->push_remote = std::string(value);
    } else if (argument == "--git-ssh-command") {
      if (value.empty() ||
          !std::filesystem::path(std::string(value)).is_absolute()) {
        *error = "--git-ssh-command must be an absolute path";
        return false;
      }
      config->git_ssh_command = std::string(value);
    } else if (argument == "--git-ssh-key") {
      if (value.empty() ||
          !std::filesystem::path(std::string(value)).is_absolute()) {
        *error = "--git-ssh-key must be an absolute path";
        return false;
      }
      config->git_ssh_key = std::string(value);
    } else if (argument == "--protected-branch") {
      if (value.empty()) {
        *error = "--protected-branch must not be empty";
        return false;
      }
      config->protected_branches.emplace_back(value);
    } else if (argument == "--network-allowlist") {
      if (value.empty()) {
        *error = "--network-allowlist must not be empty";
        return false;
      }
      config->network_allowlist.emplace_back(value);
    } else {
      *error = "unknown option: " + std::string(argument);
      return false;
    }
  }

  if (!has_hub_url) {
    *error = "--hub-url is required";
    return false;
  }
  if (!has_machine_id) {
    *error = "--machine-id is required";
    return false;
  }
  if (!has_token) {
    *error = "--token is required";
    return false;
  }
  if (config->hub_url.secure && !has_ca_bundle) {
    *error = "wss:// hub URL requires --ca-bundle";
    return false;
  }
  if (!config->hub_url.secure && has_ca_bundle) {
    *error = "--ca-bundle requires a wss:// hub URL";
    return false;
  }
  if (config->reconnect_min_ms > config->reconnect_max_ms) {
    *error = "--reconnect-min-ms must not exceed --reconnect-max-ms";
    return false;
  }
  if (!config->runtime_args.empty() && config->runtime_command.empty()) {
    *error = "--runtime-arg requires --runtime-command";
    return false;
  }
  for (auto& [name, args] : pending_runtime_args) {
    auto runtime = config->acp_runtimes.find(name);
    if (runtime == config->acp_runtimes.end()) {
      *error = "--acp-runtime-arg references unknown runtime: " + name;
      return false;
    }
    runtime->second.args = std::move(args);
  }
  if (config->git_ssh_command.empty() != config->git_ssh_key.empty()) {
    *error = "--git-ssh-command and --git-ssh-key must be provided together";
    return false;
  }
  if (!config->git_ssh_command.empty() && config->push_remote.empty()) {
    *error = "--git-ssh-command requires --push-remote";
    return false;
  }
  if (config->command == "run" && ingest_token.empty()) {
    *error = "--ingest-token is required for run";
    return false;
  }
  if (!ingest_token.empty()) {
    config->ingest_token_hash = common::Sha256Digest::Compute(ingest_token);
  }
  config->hostname = DetectHostname();
  config->os = DetectOs();
  config->arch = DetectArch();
  config->worker_version = common::kVersion;
  return true;
}

}  // namespace agent_hub::worker
