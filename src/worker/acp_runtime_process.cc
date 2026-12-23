#include "worker/acp_runtime_process.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/write.hpp>
#include <boost/process/v2/default_launcher.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "worker/acp_protocol.h"

#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace bp = boost::process::v2;
using ErrorCode = boost::system::error_code;

constexpr std::size_t kReadChunkBytes = 16 * 1024;
constexpr std::size_t kMaxStderrLineBytes = 8 * 1024;
constexpr auto kExitGrace = std::chrono::milliseconds(500);

struct ProcessGroupInit {
#ifdef _WIN32
  ErrorCode on_setup(bp::windows::default_launcher& launcher,
                     const bp::filesystem::path&, const std::wstring&) {
    launcher.creation_flags |= CREATE_NEW_PROCESS_GROUP;
    return {};
  }
#else
  ErrorCode on_exec_setup(bp::posix::default_launcher&,
                          const bp::filesystem::path&,
                          const char* const*) {
    if (::setpgid(0, 0) != 0) {
      return ErrorCode(errno, boost::system::generic_category());
    }
    return {};
  }
#endif
};

std::vector<std::string> CurrentEnvironment() {
  std::vector<std::string> entries;
  for (const auto& entry : bp::environment::current()) {
    entries.push_back(entry.string());
  }
  return entries;
}

void ClosePipe(asio::readable_pipe& pipe) {
  ErrorCode ec;
  pipe.close(ec);
}

void ClosePipe(asio::writable_pipe& pipe) {
  ErrorCode ec;
  pipe.close(ec);
}

}  // namespace

AcpRuntimeProcess::AcpRuntimeProcess(Executor executor, Callbacks callbacks)
    : executor_(std::move(executor)),
      callbacks_(std::move(callbacks)),
      stdout_pipe_(executor_),
      stderr_pipe_(executor_),
      stdin_pipe_(executor_),
      exit_grace_timer_(executor_) {}

AcpRuntimeProcess::~AcpRuntimeProcess() {
  if (!exit_reported_) {
    TerminateNow();
  }
  ClosePipe(stdout_pipe_);
  ClosePipe(stderr_pipe_);
  ClosePipe(stdin_pipe_);
#ifdef _WIN32
  if (job_ != nullptr) {
    CloseHandle(job_);
    job_ = nullptr;
  }
#endif
}

bool AcpRuntimeProcess::IsRunning() const {
  return started_ && !wait_done_ && !terminating_ && !exit_reported_ &&
         process_ != nullptr;
}

bool AcpRuntimeProcess::IsTerminatingOrDone() const {
  return terminating_ || wait_done_ || exit_reported_;
}

bool AcpRuntimeProcess::Start(const std::string& executable,
                              const std::vector<std::string>& args,
                              const std::string& working_directory,
                              std::string* error) {
  if (started_) {
    if (error != nullptr) {
      *error = "runtime process already started";
    }
    return false;
  }
  if (executable.empty()) {
    if (error != nullptr) {
      *error = "runtime executable is empty";
    }
    return false;
  }
  std::vector<std::string> environment = CurrentEnvironment();
  bp::process_environment env_init(environment);
  bp::process_stdio stdio{stdin_pipe_, stdout_pipe_, stderr_pipe_};
  ErrorCode launch_ec;
  auto proc = bp::default_process_launcher()(
      executor_, launch_ec, bp::filesystem::path(executable), args,
      bp::process_start_dir(bp::filesystem::path(working_directory)), env_init,
      std::move(stdio), ProcessGroupInit{});
  if (launch_ec) {
    if (error != nullptr) {
      *error = "failed to launch runtime: " + launch_ec.message();
    }
    ClosePipe(stdout_pipe_);
    ClosePipe(stderr_pipe_);
    ClosePipe(stdin_pipe_);
    return false;
  }
  process_ =
      std::make_shared<bp::basic_process<Executor>>(std::move(proc));
#ifdef _WIN32
  job_ = CreateJobObjectW(nullptr, nullptr);
  if (job_ != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    const BOOL configured = SetInformationJobObject(
        job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    if (!configured ||
        !AssignProcessToJobObject(
            job_, reinterpret_cast<HANDLE>(process_->native_handle()))) {
      CloseHandle(job_);
      job_ = nullptr;
    }
  }
#else
  pid_ = process_->id();
#endif
  started_ = true;
  auto self = shared_from_this();
  asio::co_spawn(
      executor_,
      [self]() -> asio::awaitable<void> { co_await self->ReadStdoutLoop(); },
      asio::detached);
  asio::co_spawn(
      executor_,
      [self]() -> asio::awaitable<void> { co_await self->ReadStderrLoop(); },
      asio::detached);
  asio::co_spawn(
      executor_,
      [self]() -> asio::awaitable<void> { co_await self->WaitLoop(); },
      asio::detached);
  return true;
}

bool AcpRuntimeProcess::SendLine(std::string_view line) {
  if (!IsRunning() || stdin_closed_ || line.size() > acp::kMaxRpcLineBytes) {
    return false;
  }
  if (line.find('\n') != std::string_view::npos ||
      line.find('\r') != std::string_view::npos) {
    return false;
  }
  std::string frame(line);
  frame.push_back('\n');
  write_queue_.push_back(std::move(frame));
  if (!write_in_progress_) {
    write_in_progress_ = true;
    auto self = shared_from_this();
    asio::co_spawn(
        executor_,
        [self]() -> asio::awaitable<void> { co_await self->WriteLoop(); },
        asio::detached);
  }
  return true;
}

void AcpRuntimeProcess::CloseStdin() {
  if (stdin_closed_) {
    return;
  }
  stdin_closed_ = true;
  ClosePipe(stdin_pipe_);
}

void AcpRuntimeProcess::TerminateNow() {
  if (terminating_ || wait_done_ || exit_reported_) {
    return;
  }
  terminating_ = true;
  write_queue_.clear();
  CloseStdin();
#ifdef _WIN32
  if (job_ != nullptr && TerminateJobObject(job_, 1)) {
    return;
  }
  if (process_ != nullptr) {
    ErrorCode ec;
    process_->terminate(ec);
  }
#else
  if (pid_ > 0 && ::kill(-pid_, SIGKILL) == 0) {
    return;
  }
  if (pid_ > 0) {
    ::kill(pid_, SIGKILL);
  }
  if (process_ != nullptr) {
    ErrorCode ec;
    process_->terminate(ec);
  }
#endif
}

asio::awaitable<void> AcpRuntimeProcess::ReadStdoutLoop() {
  std::vector<char> buffer(kReadChunkBytes);
  while (!exit_reported_) {
    auto [ec, bytes] = co_await stdout_pipe_.async_read_some(
        asio::buffer(buffer), asio::as_tuple(asio::use_awaitable));
    if (ec) {
      if (ec == asio::error::operation_aborted || terminating_) {
        stdout_done_ = true;
        MaybeReportExit();
        co_return;
      }
      break;
    }
    if (exit_reported_ || close_requested_) {
      break;
    }
    for (std::size_t i = 0; i < bytes; ++i) {
      const char c = buffer[i];
      if (c == '\n') {
        if (line_buffer_.size() > acp::kMaxRpcLineBytes) {
          exit_message_ = "runtime JSON-RPC line exceeds limit";
          TerminateNow();
          line_buffer_.clear();
          break;
        }
        if (!line_buffer_.empty() && callbacks_.on_line) {
          callbacks_.on_line(line_buffer_);
        }
        line_buffer_.clear();
        continue;
      }
      if (c == '\r') {
        continue;
      }
      if (line_buffer_.size() <= acp::kMaxRpcLineBytes) {
        line_buffer_.push_back(c);
      }
    }
  }
  stdout_done_ = true;
  MaybeReportExit();
  co_return;
}

asio::awaitable<void> AcpRuntimeProcess::ReadStderrLoop() {
  std::vector<char> buffer(kReadChunkBytes);
  while (!exit_reported_) {
    auto [ec, bytes] = co_await stderr_pipe_.async_read_some(
        asio::buffer(buffer), asio::as_tuple(asio::use_awaitable));
    if (ec) {
      co_return;
    }
    if (exit_reported_ || close_requested_) {
      co_return;
    }
    for (std::size_t i = 0; i < bytes; ++i) {
      if (buffer[i] == '\n') {
        stderr_line_bytes_ = 0;
        stderr_line_truncated_ = false;
        continue;
      }
      if (stderr_line_bytes_ < kMaxStderrLineBytes) {
        ++stderr_line_bytes_;
      } else {
        stderr_line_truncated_ = true;
      }
    }
  }
}

asio::awaitable<void> AcpRuntimeProcess::WriteLoop() {
  while (!write_queue_.empty() && !stdin_closed_ && !terminating_ &&
         !exit_reported_) {
    std::string frame = std::move(write_queue_.front());
    write_queue_.pop_front();
    auto [ec, bytes] = co_await asio::async_write(
        stdin_pipe_, asio::buffer(frame), asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      write_queue_.clear();
      write_in_progress_ = false;
      co_return;
    }
  }
  write_in_progress_ = false;
}

asio::awaitable<void> AcpRuntimeProcess::WaitLoop() {
  auto [ec, exit_code] = co_await process_->async_wait(
      asio::as_tuple(asio::use_awaitable));
  wait_done_ = true;
  exit_code_ = exit_code;
  if (ec) {
    exit_message_ = "runtime wait failed: " + ec.message();
  } else if (exit_message_.empty()) {
    exit_message_ =
        "runtime process exited with code " + std::to_string(exit_code);
  }
  BeginExitGrace();
  co_return;
}

void AcpRuntimeProcess::BeginExitGrace() {
  if (exit_reported_) {
    return;
  }
  if (stdout_done_) {
    ReportExit(exit_code_, exit_message_);
    return;
  }
  exit_grace_timer_.expires_after(kExitGrace);
  auto self = shared_from_this();
  exit_grace_timer_.async_wait([self](const ErrorCode& ec) {
    if (ec || self->exit_reported_) {
      return;
    }
    self->ReportExit(self->exit_code_, self->exit_message_);
  });
}

void AcpRuntimeProcess::MaybeReportExit() {
  if (exit_reported_ || !wait_done_) {
    return;
  }
  if (stdout_done_) {
    exit_grace_timer_.cancel();
    ReportExit(exit_code_, exit_message_);
  }
}

void AcpRuntimeProcess::ReportExit(int exit_code, std::string message) {
  if (exit_reported_) {
    return;
  }
  exit_reported_ = true;
  close_requested_ = true;
  ClosePipe(stdout_pipe_);
  ClosePipe(stderr_pipe_);
  ClosePipe(stdin_pipe_);
  if (callbacks_.on_exit) {
    auto callback = callbacks_.on_exit;
    callback(exit_code, std::move(message));
  }
}

void AcpRuntimeProcess::ClosePipeHandles() {
  close_requested_ = true;
  ClosePipe(stdout_pipe_);
  ClosePipe(stderr_pipe_);
  ClosePipe(stdin_pipe_);
}

}  // namespace agent_hub::worker
