#ifndef AGENT_HUB_SRC_WORKER_ACP_RUNTIME_PROCESS_H_
#define AGENT_HUB_SRC_WORKER_ACP_RUNTIME_PROCESS_H_

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/writable_pipe.hpp>
#include <boost/process/v2/process.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace agent_hub::worker {

// Owns one ACP runtime child process with bidirectional stdio pipes. Reads
// newline-delimited UTF-8 frames from stdout, drains stderr with bounded
// buffering, and reports one exit notification after the process exits and
// stdout has been drained (or a short grace period elapsed).
class AcpRuntimeProcess
    : public std::enable_shared_from_this<AcpRuntimeProcess> {
 public:
  using Executor = boost::asio::any_io_executor;

  struct Callbacks {
    std::function<void(std::string_view line)> on_line;
    std::function<void(int exit_code, std::string message)> on_exit;
  };

  AcpRuntimeProcess(Executor executor, Callbacks callbacks);
  ~AcpRuntimeProcess();

  AcpRuntimeProcess(const AcpRuntimeProcess&) = delete;
  AcpRuntimeProcess& operator=(const AcpRuntimeProcess&) = delete;

  bool Start(const std::string& executable,
             const std::vector<std::string>& args,
             const std::string& working_directory, std::string* error);
  bool SendLine(std::string_view line);
  void CloseStdin();
  void TerminateNow();
  bool IsRunning() const;

 private:
  boost::asio::awaitable<void> ReadStdoutLoop();
  boost::asio::awaitable<void> ReadStderrLoop();
  boost::asio::awaitable<void> WriteLoop();
  boost::asio::awaitable<void> WaitLoop();
  void MaybeReportExit();
  void BeginExitGrace();
  void ReportExit(int exit_code, std::string message);
  void ClosePipeHandles();
  bool IsTerminatingOrDone() const;

  Executor executor_;
  Callbacks callbacks_;
  boost::asio::readable_pipe stdout_pipe_;
  boost::asio::readable_pipe stderr_pipe_;
  boost::asio::writable_pipe stdin_pipe_;
  boost::asio::steady_timer exit_grace_timer_;
  std::shared_ptr<boost::process::v2::basic_process<Executor>> process_;
  std::deque<std::string> write_queue_;
  bool write_in_progress_ = false;
  bool stdin_closed_ = false;
  bool started_ = false;
  bool wait_done_ = false;
  bool stdout_done_ = false;
  bool exit_reported_ = false;
  bool terminating_ = false;
  bool close_requested_ = false;
  int exit_code_ = -1;
  std::string exit_message_;
  std::string line_buffer_;
  std::size_t stderr_line_bytes_ = 0;
  bool stderr_line_truncated_ = false;
#ifdef _WIN32
  HANDLE job_ = nullptr;
#else
  int pid_ = -1;
#endif
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_ACP_RUNTIME_PROCESS_H_
