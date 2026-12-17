#include "worker/gate_policy.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "common/strings.h"

namespace agent_hub::worker {
namespace {

using common::AsciiLower;

std::string CommandBasename(std::string_view command) {
  const std::size_t slash = command.find_last_of("/\\");
  std::string name =
      slash == std::string_view::npos
          ? std::string(command)
          : std::string(command.substr(slash + 1));
  name = AsciiLower(name);
  if (name.size() > 4 && name.ends_with(".exe")) {
    name.resize(name.size() - 4);
  }
  return name;
}

bool IsProtectedBranch(std::string_view branch,
                       const GatePolicyConfig& config) {
  for (const std::string& protected_name : config.protected_branches) {
    if (protected_name == branch) {
      return true;
    }
  }
  return false;
}

bool HostAllowed(std::string_view host,
                 const std::vector<std::string>& allowlist) {
  const std::string lower_host = AsciiLower(host);
  for (const std::string& pattern : allowlist) {
    const std::string lower_pattern = AsciiLower(pattern);
    if (lower_host == lower_pattern) {
      return true;
    }
    if (lower_pattern.size() > 2 && lower_pattern.starts_with("*.")) {
      const std::string suffix = lower_pattern.substr(1);
      if (lower_host.ends_with(suffix) &&
          lower_host.size() > suffix.size()) {
        return true;
      }
    }
  }
  return false;
}

std::string ExtractHost(std::string_view token) {
  std::string_view value = token;
  const std::size_t scheme = value.find("://");
  if (scheme != std::string_view::npos) {
    value = value.substr(scheme + 3);
  }
  const std::size_t slash = value.find('/');
  if (slash != std::string_view::npos) {
    value = value.substr(0, slash);
  }
  const std::size_t at = value.rfind('@');
  if (at != std::string_view::npos) {
    value = value.substr(at + 1);
  }
  if (!value.empty() && value.front() == '[') {
    const std::size_t close = value.find(']');
    if (close != std::string_view::npos) {
      return std::string(value.substr(1, close - 1));
    }
  }
  const std::size_t colon = value.find(':');
  if (colon != std::string_view::npos) {
    value = value.substr(0, colon);
  }
  return std::string(value);
}

bool IsShell(std::string_view base) {
  return base == "sh" || base == "bash" || base == "dash" ||
         base == "zsh" || base == "ksh" || base == "pwsh" ||
         base == "powershell" || base == "cmd";
}

bool IsNetworkTool(std::string_view base) {
  return base == "curl" || base == "wget" || base == "http" ||
         base == "https" || base == "ssh" || base == "scp" ||
         base == "sftp" || base == "nc" || base == "ncat" ||
         base == "netcat" || base == "telnet";
}

GateDecision EvaluateShellString(std::string_view script,
                                 const GatePolicyConfig& config) {
  const std::string lower = AsciiLower(script);
  if (lower.find("rm -rf") != std::string::npos ||
      lower.find("rm -fr") != std::string::npos ||
      lower.find("rm -r -f") != std::string::npos ||
      lower.find("rm --recursive --force") != std::string::npos) {
    return {true, "destructive shell command"};
  }
  if (lower.find("git push") != std::string::npos &&
      (lower.find("--force") != std::string::npos ||
       lower.find("--force-with-lease") != std::string::npos ||
       lower.find(" -f") != std::string::npos)) {
    return {true, "forced git push"};
  }
  for (const std::string& protected_name : config.protected_branches) {
    const std::string branch = AsciiLower(protected_name);
    if (lower.find("git push") != std::string::npos &&
        lower.find(" " + branch) != std::string::npos) {
      return {true, "push to protected branch " + protected_name};
    }
  }
  std::vector<std::string> tokens;
  std::string token;
  for (const char c : script) {
    if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '"' ||
        c == '\'' || c == ';' || c == '|' || c == '&' || c == '(' ||
        c == ')') {
      if (!token.empty()) {
        tokens.push_back(std::move(token));
        token.clear();
      }
    } else {
      token.push_back(c);
    }
  }
  if (!token.empty()) {
    tokens.push_back(std::move(token));
  }
  bool network_command = false;
  std::vector<std::string> hosts;
  for (const std::string& item : tokens) {
    const std::string lower_item = AsciiLower(item);
    if (IsNetworkTool(lower_item)) {
      network_command = true;
    }
    if (item.find("://") != std::string::npos) {
      hosts.push_back(ExtractHost(item));
    }
  }
  if (network_command) {
    if (config.network_allowlist.empty() || hosts.empty()) {
      return {true, "network egress in shell command"};
    }
    for (const std::string& host : hosts) {
      if (!HostAllowed(host, config.network_allowlist)) {
        return {true, "network egress to " + host};
      }
    }
  }
  return {};
}

GateDecision EvaluateGitPush(const std::vector<std::string>& args,
                             const GatePolicyConfig& config) {
  std::size_t push_index = args.size();
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (AsciiLower(args[i]) == "push") {
      push_index = i;
      break;
    }
  }
  if (push_index == args.size()) {
    return {};
  }
  bool forced = false;
  std::vector<std::string> positionals;
  bool skip_next = false;
  for (std::size_t i = push_index + 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    const std::string lower = AsciiLower(arg);
    if (skip_next) {
      skip_next = false;
      continue;
    }
    if (lower == "--repo" || lower == "--receive-pack" ||
        lower == "--exec" || lower == "--push-option" || lower == "-o") {
      skip_next = true;
      continue;
    }
    if (lower == "--force" || lower == "--force-with-lease" ||
        lower == "--force-if-includes" || lower == "-f" ||
        lower.starts_with("--force-with-lease=") ||
        (lower.starts_with("-") && !lower.starts_with("--") &&
         lower.find('f') != std::string::npos)) {
      forced = true;
      continue;
    }
    if (lower.starts_with("-")) {
      continue;
    }
    positionals.push_back(arg);
  }
  if (forced) {
    return {true, "forced git push"};
  }
  if (positionals.size() < 2) {
    return {};
  }
  for (std::size_t i = 1; i < positionals.size(); ++i) {
    std::string_view refspec = positionals[i];
    if (!refspec.empty() && refspec.front() == '+') {
      return {true, "forced git push"};
    }
    const std::size_t colon = refspec.rfind(':');
    std::string_view destination =
        colon == std::string_view::npos ? refspec : refspec.substr(colon + 1);
    if (destination.starts_with("refs/heads/")) {
      destination.remove_prefix(11);
    }
    if (destination.empty() || destination == "HEAD") {
      continue;
    }
    if (IsProtectedBranch(destination, config)) {
      return {true, "push to protected branch " + std::string(destination)};
    }
  }
  return {};
}

GateDecision EvaluateDestructive(const std::string& base,
                                 const std::vector<std::string>& args) {
  if (base == "rm" || base == "rmdir" || base == "del" || base == "erase") {
    bool recursive = false;
    bool force = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
      const std::string lower = AsciiLower(args[i]);
      if (lower == "--recursive") {
        recursive = true;
      } else if (lower == "--force") {
        force = true;
      } else if (lower == "--no-preserve-root") {
        return {true, "destructive command " + base + " --no-preserve-root"};
      } else if (lower.starts_with("-") && !lower.starts_with("--")) {
        const std::string_view flags(lower.data() + 1, lower.size() - 1);
        for (const char flag : flags) {
          if (flag == 'r' || flag == 's') {
            recursive = true;
          }
          if (flag == 'f' || flag == 'q') {
            force = true;
          }
        }
      } else if ((base == "del" || base == "erase" || base == "rmdir") &&
                 lower.starts_with("/")) {
        const std::string_view flags(lower.data() + 1, lower.size() - 1);
        for (const char flag : flags) {
          if (flag == 's') {
            recursive = true;
          }
          if (flag == 'f' || flag == 'q') {
            force = true;
          }
        }
      }
    }
    if (recursive && force) {
      return {true, "destructive command " + base};
    }
    return {};
  }
  if (base == "mkfs" || base.starts_with("mkfs.")) {
    return {true, "destructive disk format command " + base};
  }
  if (base == "dd") {
    for (const std::string& arg : args) {
      if (AsciiLower(arg).starts_with("of=/dev/")) {
        return {true, "destructive dd write to device"};
      }
    }
    return {};
  }
  if (base == "shutdown" || base == "reboot" || base == "halt" ||
      base == "poweroff") {
    return {true, "destructive system power command " + base};
  }
  if (base == "git") {
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (AsciiLower(args[i]) == "clean") {
        bool force = false;
        for (std::size_t j = i + 1; j < args.size(); ++j) {
          const std::string lower = AsciiLower(args[j]);
          if (lower == "--force" ||
              (lower.starts_with("-") && !lower.starts_with("--") &&
               lower.find('f') != std::string::npos)) {
            force = true;
          }
        }
        if (force) {
          return {true, "destructive git clean"};
        }
        break;
      }
    }
  }
  return {};
}

GateDecision EvaluateNetwork(const std::string& base,
                             const std::vector<std::string>& args,
                             const GatePolicyConfig& config) {
  if (!IsNetworkTool(base)) {
    return {};
  }
  std::vector<std::string> hosts;
  if (base == "curl" || base == "wget" || base == "http" || base == "https") {
    for (std::size_t i = 1; i < args.size(); ++i) {
      const std::string lower = AsciiLower(args[i]);
      if (lower == "--url" && i + 1 < args.size()) {
        hosts.push_back(ExtractHost(args[++i]));
      } else if (args[i].find("://") != std::string::npos) {
        hosts.push_back(ExtractHost(args[i]));
      }
    }
  } else if (base == "ssh" || base == "telnet") {
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (args[i].starts_with("-")) {
        const std::string lower = AsciiLower(args[i]);
        if (lower == "-p" || lower == "-i" || lower == "-l" ||
            lower == "-o" || lower == "-F" || lower == "-J") {
          ++i;
        }
        continue;
      }
      hosts.push_back(ExtractHost(args[i]));
      break;
    }
  } else if (base == "scp" || base == "sftp") {
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (args[i].starts_with("-")) {
        continue;
      }
      const std::size_t colon = args[i].find(':');
      if (colon != std::string::npos && colon > 0) {
        hosts.push_back(ExtractHost(args[i]));
      }
    }
  } else if (base == "nc" || base == "ncat" || base == "netcat") {
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (args[i].starts_with("-")) {
        continue;
      }
      hosts.push_back(ExtractHost(args[i]));
      break;
    }
  }
  hosts.erase(std::remove_if(hosts.begin(), hosts.end(),
                             [](const std::string& host) {
                               return host.empty();
                             }),
              hosts.end());
  if (hosts.empty()) {
    return {true, "network egress command " + base};
  }
  for (const std::string& host : hosts) {
    if (!HostAllowed(host, config.network_allowlist)) {
      return {true, "network egress to " + host};
    }
  }
  return {};
}

}  // namespace

ShellInvocation InspectShellInvocation(
    const std::vector<std::string>& argv) {
  ShellInvocation result;
  if (argv.empty()) {
    return result;
  }
  const std::string base = CommandBasename(argv.front());
  if (!IsShell(base)) {
    return result;
  }
  if (base == "pwsh" || base == "powershell") {
    result.capability = "shell:pwsh";
  } else {
    result.capability = "shell:" + base;
  }
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string lower = AsciiLower(argv[i]);
    if (lower == "-c" || lower == "/c" || lower == "-command" ||
        lower == "--command") {
      result.has_explicit_command = true;
      break;
    }
  }
  return result;
}

GateDecision EvaluateOperation(const std::vector<std::string>& argv,
                               const GatePolicyConfig& config) {
  if (argv.empty()) {
    return {};
  }
  const std::string base = CommandBasename(argv.front());
  if (IsShell(base)) {
    for (std::size_t i = 1; i < argv.size(); ++i) {
      const std::string lower = AsciiLower(argv[i]);
      if (lower == "-c" || lower == "/c" || lower == "-command" ||
          lower == "--command") {
        if (i + 1 < argv.size()) {
          GateDecision decision =
              EvaluateShellString(argv[i + 1], config);
          if (decision.requires_gate) {
            return decision;
          }
        }
      }
    }
  }
  if (base == "git") {
    GateDecision push = EvaluateGitPush(argv, config);
    if (push.requires_gate) {
      return push;
    }
  }
  GateDecision destructive = EvaluateDestructive(base, argv);
  if (destructive.requires_gate) {
    return destructive;
  }
  return EvaluateNetwork(base, argv, config);
}

}  // namespace agent_hub::worker
