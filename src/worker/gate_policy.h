#ifndef AGENT_HUB_SRC_WORKER_GATE_POLICY_H_
#define AGENT_HUB_SRC_WORKER_GATE_POLICY_H_

#include <string>
#include <vector>

namespace agent_hub::worker {

struct GatePolicyConfig {
  std::vector<std::string> protected_branches;
  std::vector<std::string> network_allowlist;
};

struct GateDecision {
  bool requires_gate = false;
  std::string risk_reason;
};

struct ShellInvocation {
  std::string capability;
  bool has_explicit_command = false;
};

// Detects a shell argv invocation and checks whether it uses an explicit
// command-string option (-c, /c or -Command) rather than an implicit script.
ShellInvocation InspectShellInvocation(const std::vector<std::string>& argv);

// Classifies a proposed argv operation against the worker gate rules:
// destructive commands, forced pushes, pushes to protected branches and
// network egress outside the configured allowlist.
GateDecision EvaluateOperation(const std::vector<std::string>& argv,
                               const GatePolicyConfig& config);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_GATE_POLICY_H_
