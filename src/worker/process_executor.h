#ifndef AGENT_HUB_SRC_WORKER_PROCESS_EXECUTOR_H_
#define AGENT_HUB_SRC_WORKER_PROCESS_EXECUTOR_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>

namespace agent_hub::worker {

// Represents one structured operation: an argv array (never a shell string),
// working directory, environment overrides and optional timeout.
struct Operation {
  std::vector<std::string> argv;
  std::string working_directory;
  std::map<std::string, std::string> env_overrides;
  std::int64_t timeout_ms = 0;
  std::size_t max_output_bytes = 64 * 1024;
};

struct OperationResult {
  bool launched = false;
  bool timed_out = false;
  bool cancelled = false;
  int exit_code = -1;
  std::string error_code;
  std::string error;
  std::string stdout_text;
  std::string stderr_text;
  bool stdout_truncated = false;
  bool stderr_truncated = false;

  bool ok() const {
    return launched && !timed_out && !cancelled && error_code.empty();
  }
};

// Cancellation handle shared between the task loop and a running operation.
// Methods are called from the owning strand only.
class OperationControl {
 public:
  void Cancel() {
    if (cancel_requested_) {
      return;
    }
    cancel_requested_ = true;
    if (cancel_callback_) {
      cancel_callback_();
    }
  }

  bool cancelled() const { return cancel_requested_; }

 private:
  friend class ProcessExecutor;
  std::function<void()> cancel_callback_;
  bool cancel_requested_ = false;
};

// Launches structured operations through Boost.Process v2 and waits for them
// asynchronously on the caller's executor. Termination kills the whole process
// tree (process group on POSIX, job object on Windows).
class ProcessExecutor {
 public:
  using Executor = boost::asio::any_io_executor;

  explicit ProcessExecutor(Executor executor);

  boost::asio::awaitable<OperationResult> Run(
      Operation operation, std::shared_ptr<OperationControl> control);

 private:
  Executor executor_;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_PROCESS_EXECUTOR_H_
