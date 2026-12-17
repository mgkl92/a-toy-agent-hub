#include "worker/process_executor.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/process/v2/default_launcher.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/exit_code.hpp>
#include <boost/process/v2/pid.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/system/error_code.hpp>

#include "common/crypto.h"
#include "common/strings.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace bp = boost::process::v2;
using ErrorCode = boost::system::error_code;
using common::AsciiLower;

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                       static_cast<int>(text.size()), nullptr,
                                       0);
  if (size <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      wide.data(), size);
  return wide;
}
#endif

std::FILE* OpenBinaryFile(const std::filesystem::path& path,
                          bool for_write) {
#ifdef _WIN32
  const std::wstring wide = Utf8ToWide(path.string());
  return _wfopen(wide.c_str(), for_write ? L"wb" : L"rb");
#else
  return std::fopen(path.string().c_str(), for_write ? "wb" : "rb");
#endif
}

bool IsValidUtf8(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    std::size_t length = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      length = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      length = 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      length = 4;
    } else {
      return false;
    }
    if (i + length > text.size()) {
      return false;
    }
    for (std::size_t j = 1; j < length; ++j) {
      const unsigned char next = static_cast<unsigned char>(text[i + j]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
    }
    const unsigned char second = static_cast<unsigned char>(text[i + 1]);
    if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second >= 0xA0) ||
        (c == 0xF0 && second < 0x90) || (c == 0xF4 && second >= 0x90)) {
      return false;
    }
    i += length;
  }
  return true;
}

std::string SanitizeUtf8(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    std::size_t length = 0;
    if (c < 0x80) {
      out.push_back(text[i]);
      ++i;
      continue;
    }
    if (c >= 0xC2 && c <= 0xDF) {
      length = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      length = 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      length = 4;
    }
    bool valid = length != 0 && i + length <= text.size();
    if (valid) {
      const std::string_view candidate = text.substr(i, length);
      valid = IsValidUtf8(candidate) && candidate.size() == length;
    }
    if (valid) {
      out.append(text.substr(i, length));
      i += length;
    } else {
      out += "\xEF\xBF\xBD";
      ++i;
    }
  }
  return out;
}

std::string NormalizeOutputBytes(std::string_view bytes) {
  if (IsValidUtf8(bytes)) {
    return std::string(bytes);
  }
#ifdef _WIN32
  const int wide_length = MultiByteToWideChar(
      CP_ACP, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
  if (wide_length > 0) {
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    MultiByteToWideChar(CP_ACP, 0, bytes.data(),
                        static_cast<int>(bytes.size()), wide.data(),
                        wide_length);
    const int utf8_length =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, nullptr, 0,
                            nullptr, nullptr);
    if (utf8_length > 0) {
      std::string utf8(static_cast<std::size_t>(utf8_length), '\0');
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, utf8.data(),
                          utf8_length, nullptr, nullptr);
      if (IsValidUtf8(utf8)) {
        return utf8;
      }
    }
  }
#endif
  return SanitizeUtf8(bytes);
}

struct CapturedOutput {
  std::string text;
  bool truncated = false;
};

CapturedOutput ReadCapturedFile(const std::filesystem::path& path,
                                std::size_t max_bytes) {
  CapturedOutput output;
  std::FILE* file = OpenBinaryFile(path, false);
  if (file == nullptr) {
    return output;
  }
  std::string bytes(max_bytes + 1, '\0');
  const std::size_t read =
      std::fread(bytes.data(), 1, bytes.size(), file);
  std::fclose(file);
  std::error_code ec;
  std::filesystem::remove(path, ec);
  output.truncated = read > max_bytes;
  bytes.resize(std::min(read, max_bytes));
  output.text = NormalizeOutputBytes(bytes);
  return output;
}

bool MatchesEnvironmentKey(std::string_view entry, std::string_view key) {
  if (entry.size() <= key.size() || entry[key.size()] != '=') {
    return false;
  }
#ifdef _WIN32
  return AsciiLower(entry.substr(0, key.size())) == AsciiLower(key);
#else
  return entry.substr(0, key.size()) == key;
#endif
}

std::vector<std::string> BuildEnvironment(
    const std::map<std::string, std::string>& overrides) {
  std::vector<std::string> entries;
  for (const auto& entry : bp::environment::current()) {
    entries.push_back(entry.string());
  }
  for (const auto& [key, value] : overrides) {
    const std::string assignment = key + "=" + value;
    bool replaced = false;
    for (std::string& entry : entries) {
      if (MatchesEnvironmentKey(entry, key)) {
        entry = assignment;
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      entries.push_back(assignment);
    }
  }
  return entries;
}

std::string ResolveExecutable(const std::string& command) {
  std::filesystem::path path(command);
  if (!path.has_parent_path()) {
    const bp::filesystem::path found = bp::environment::find_executable(
        bp::filesystem::path(command), bp::environment::current());
    if (!found.empty()) {
      return found.string();
    }
  }
  if (path.is_relative()) {
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    if (!ec) {
      return absolute.string();
    }
  }
  return path.string();
}

struct StdioInit {
#ifdef _WIN32
  HANDLE in_handle = nullptr;
  HANDLE out_handle = nullptr;
  HANDLE err_handle = nullptr;
  bool owns_in_handle = false;
  bool closed = false;

  StdioInit(HANDLE in, HANDLE out, HANDLE err, bool owns_in)
      : in_handle(in), out_handle(out), err_handle(err), owns_in_handle(owns_in) {}
  StdioInit(const StdioInit&) = delete;
  StdioInit& operator=(const StdioInit&) = delete;
  StdioInit(StdioInit&& other) noexcept
      : in_handle(other.in_handle),
        out_handle(other.out_handle),
        err_handle(other.err_handle),
        owns_in_handle(other.owns_in_handle) {
    other.owns_in_handle = false;
  }
  ~StdioInit() {
    if (owns_in_handle && in_handle != nullptr && in_handle != INVALID_HANDLE_VALUE) {
      CloseHandle(in_handle);
    }
  }

  ErrorCode on_setup(bp::windows::default_launcher& launcher,
                     const bp::filesystem::path&, const std::wstring&) {
    for (HANDLE handle : {in_handle, out_handle, err_handle}) {
      if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return ErrorCode(ERROR_INVALID_HANDLE, boost::system::system_category());
      }
      if (!::SetHandleInformation(handle, HANDLE_FLAG_INHERIT,
                                  HANDLE_FLAG_INHERIT)) {
        return ErrorCode(static_cast<int>(::GetLastError()),
                         boost::system::system_category());
      }
    }
    launcher.startup_info.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
    launcher.startup_info.StartupInfo.hStdInput = in_handle;
    launcher.startup_info.StartupInfo.hStdOutput = out_handle;
    launcher.startup_info.StartupInfo.hStdError = err_handle;
    launcher.inherited_handles.reserve(launcher.inherited_handles.size() + 3);
    launcher.inherited_handles.push_back(in_handle);
    launcher.inherited_handles.push_back(out_handle);
    launcher.inherited_handles.push_back(err_handle);
    return {};
  }
#else
  int in_fd = -1;
  int out_fd = -1;
  int err_fd = -1;

  StdioInit(int in, int out, int err) : in_fd(in), out_fd(out), err_fd(err) {}

  ErrorCode on_exec_setup(bp::posix::default_launcher&,
                          const bp::filesystem::path&,
                          const char* const*) {
    if (::dup2(in_fd, STDIN_FILENO) == -1 ||
        ::dup2(out_fd, STDOUT_FILENO) == -1 ||
        ::dup2(err_fd, STDERR_FILENO) == -1) {
      return ErrorCode(errno, boost::system::generic_category());
    }
    return {};
  }
#endif
};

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

struct RunningState {
  std::shared_ptr<bp::basic_process<asio::any_io_executor>> process;
  bool finished = false;
#ifdef _WIN32
  HANDLE job = nullptr;

  ~RunningState() { CloseJob(); }

  void CloseJob() {
    if (job != nullptr) {
      CloseHandle(job);
      job = nullptr;
    }
  }

  void Terminate() {
    if (finished) {
      return;
    }
    if (job != nullptr) {
      TerminateJobObject(job, 1);
      return;
    }
    if (process != nullptr) {
      ErrorCode ec;
      process->terminate(ec);
    }
  }
#else
  pid_t pid = -1;

  void Terminate() {
    if (finished) {
      return;
    }
    if (pid > 0 && ::kill(-pid, SIGKILL) == 0) {
      return;
    }
    if (pid > 0) {
      ::kill(pid, SIGKILL);
    }
    if (process != nullptr) {
      ErrorCode ec;
      process->terminate(ec);
    }
  }
#endif
};

struct TimeoutState {
  bool fired = false;
};

}  // namespace

ProcessExecutor::ProcessExecutor(Executor executor)
    : executor_(std::move(executor)) {}

asio::awaitable<OperationResult> ProcessExecutor::Run(
    Operation operation, std::shared_ptr<OperationControl> control) {
  OperationResult result;
  if (control != nullptr && control->cancelled()) {
    result.cancelled = true;
    result.error_code = "cancelled";
    result.error = "operation cancelled before launch";
    co_return result;
  }
  if (operation.argv.empty() || operation.argv.front().empty()) {
    result.error_code = "invalid_operation";
    result.error = "operation argv must not be empty";
    co_return result;
  }
  std::error_code fs_ec;
  std::filesystem::path working_directory;
  if (operation.working_directory.empty()) {
    working_directory = std::filesystem::current_path(fs_ec);
    if (fs_ec) {
      result.error_code = "invalid_working_directory";
      result.error = "failed to resolve current working directory";
      co_return result;
    }
  } else {
    working_directory = std::filesystem::path(operation.working_directory);
  }
  if (!std::filesystem::is_directory(working_directory, fs_ec)) {
    result.error_code = "invalid_working_directory";
    result.error = "working directory does not exist: " +
                   working_directory.string();
    co_return result;
  }

  std::error_code ec;
  std::filesystem::path temp_dir = std::filesystem::temp_directory_path(ec);
  if (ec) {
    temp_dir = std::filesystem::current_path(ec);
    if (ec) {
      temp_dir = ".";
    }
  }
  const std::string token = common::RandomHex(8);
  const std::filesystem::path stdout_path =
      temp_dir / ("agent_hub_op_" + token + ".out");
  const std::filesystem::path stderr_path =
      temp_dir / ("agent_hub_op_" + token + ".err");
  std::FILE* stdout_file = OpenBinaryFile(stdout_path, true);
  std::FILE* stderr_file = OpenBinaryFile(stderr_path, true);
  if (stdout_file == nullptr || stderr_file == nullptr) {
    if (stdout_file != nullptr) {
      std::fclose(stdout_file);
    }
    if (stderr_file != nullptr) {
      std::fclose(stderr_file);
    }
    std::filesystem::remove(stdout_path, ec);
    std::filesystem::remove(stderr_path, ec);
    result.error_code = "temp_file_failed";
    result.error = "failed to create temporary output files";
    co_return result;
  }

  const std::string executable = ResolveExecutable(operation.argv.front());
  std::vector<std::string> arguments(operation.argv.begin() + 1,
                                     operation.argv.end());
  const std::vector<std::string> environment =
      BuildEnvironment(operation.env_overrides);
  bp::process_environment env_init(environment);

  ErrorCode launch_ec;
#ifdef _WIN32
  HANDLE stdin_handle = ::CreateFileW(
      L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (stdin_handle == INVALID_HANDLE_VALUE) {
    std::fclose(stdout_file);
    std::fclose(stderr_file);
    std::filesystem::remove(stdout_path, ec);
    std::filesystem::remove(stderr_path, ec);
    result.error_code = "spawn_failed";
    result.error = "failed to open NUL for child stdin";
    co_return result;
  }
  const HANDLE stdout_handle =
      reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stdout_file)));
  const HANDLE stderr_handle =
      reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stderr_file)));
  StdioInit stdio_init(stdin_handle, stdout_handle, stderr_handle, true);
#else
  const int stdin_fd = ::open("/dev/null", O_RDONLY);
  if (stdin_fd < 0) {
    std::fclose(stdout_file);
    std::fclose(stderr_file);
    std::filesystem::remove(stdout_path, ec);
    std::filesystem::remove(stderr_path, ec);
    result.error_code = "spawn_failed";
    result.error = "failed to open /dev/null for child stdin";
    co_return result;
  }
  StdioInit stdio_init(stdin_fd, ::fileno(stdout_file),
                       ::fileno(stderr_file));
#endif
  auto proc = bp::default_process_launcher()(
      executor_, launch_ec, bp::filesystem::path(executable), arguments,
      bp::process_start_dir(bp::filesystem::path(working_directory.string())),
      env_init, std::move(stdio_init), ProcessGroupInit{});
#ifndef _WIN32
  ::close(stdin_fd);
#endif
  if (launch_ec) {
    std::fclose(stdout_file);
    std::fclose(stderr_file);
    std::filesystem::remove(stdout_path, ec);
    std::filesystem::remove(stderr_path, ec);
    result.error_code = "spawn_failed";
    result.error = launch_ec.message();
    co_return result;
  }
  result.launched = true;

  auto state = std::make_shared<RunningState>();
  state->process =
      std::make_shared<bp::basic_process<asio::any_io_executor>>(
          std::move(proc));
#ifdef _WIN32
  state->job = CreateJobObjectW(nullptr, nullptr);
  if (state->job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    const BOOL configured = SetInformationJobObject(
        state->job, JobObjectExtendedLimitInformation, &limits,
        sizeof(limits));
    if (!configured ||
        !AssignProcessToJobObject(
            state->job,
            reinterpret_cast<HANDLE>(state->process->native_handle()))) {
      state->CloseJob();
    }
  }
#else
  state->pid = state->process->id();
#endif
  if (control != nullptr) {
    control->cancel_callback_ = [state]() { state->Terminate(); };
    if (control->cancel_requested_) {
      state->Terminate();
    }
  }

  auto timeout_state = std::make_shared<TimeoutState>();
  asio::steady_timer timeout_timer(executor_);
  if (operation.timeout_ms > 0) {
    timeout_timer.expires_after(
        std::chrono::milliseconds(operation.timeout_ms));
    timeout_timer.async_wait(
        [state, timeout_state](const ErrorCode& timer_ec) {
          if (timer_ec || state->finished) {
            return;
          }
          timeout_state->fired = true;
          state->Terminate();
        });
  }

  auto [wait_ec, exit_code] =
      co_await state->process->async_wait(asio::as_tuple(asio::use_awaitable));
  state->finished = true;
  timeout_timer.cancel();
  if (control != nullptr) {
    control->cancel_callback_ = nullptr;
  }

  std::fclose(stdout_file);
  std::fclose(stderr_file);
  CapturedOutput stdout_capture =
      ReadCapturedFile(stdout_path, operation.max_output_bytes);
  CapturedOutput stderr_capture =
      ReadCapturedFile(stderr_path, operation.max_output_bytes);
  result.stdout_text = std::move(stdout_capture.text);
  result.stdout_truncated = stdout_capture.truncated;
  result.stderr_text = std::move(stderr_capture.text);
  result.stderr_truncated = stderr_capture.truncated;
  result.exit_code = exit_code;
  result.cancelled = control != nullptr && control->cancelled();
  result.timed_out = !result.cancelled && timeout_state->fired;
  if (result.cancelled) {
    result.error_code = "cancelled";
    result.error = "operation cancelled";
  } else if (result.timed_out) {
    result.error_code = "timeout";
    result.error = "operation timed out";
  } else if (wait_ec) {
    result.error_code = "wait_failed";
    result.error = wait_ec.message();
  }
  co_return result;
}

}  // namespace agent_hub::worker
