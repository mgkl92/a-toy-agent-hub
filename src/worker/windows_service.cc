#include "worker/windows_service.h"

#ifdef _WIN32

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winsvc.h>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <glog/logging.h>

#include "common/logging.h"
#include "worker/config.h"
#include "worker/worker.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
constexpr DWORD kServiceWaitHintMs = 30000;

struct ServiceState {
  std::mutex mutex;
  SERVICE_STATUS_HANDLE status_handle = nullptr;
  SERVICE_STATUS status{};
  WorkerRuntime* runtime = nullptr;
  bool stop_requested = false;
  int exit_code = 0;
  std::string service_name;
  std::wstring wide_service_name;
  WorkerConfig config;
};

ServiceState g_service_state;

bool IsHelpOption(std::string_view value) {
  return value == "-h" || value == "--help";
}

bool IsValidServiceName(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  const auto is_alnum = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
  };
  if (!is_alnum(name.front())) {
    return false;
  }
  for (const char c : name) {
    if (!is_alnum(c) && c != '.' && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

std::wstring AsciiToWide(std::string_view text) {
  std::wstring result;
  result.reserve(text.size());
  for (const char c : text) {
    result.push_back(
        static_cast<wchar_t>(static_cast<unsigned char>(c)));
  }
  return result;
}

void SetExitCode(int exit_code) {
  std::lock_guard<std::mutex> lock(g_service_state.mutex);
  g_service_state.exit_code = exit_code;
}

void ReportStatus(DWORD current_state, DWORD win32_exit_code,
                  DWORD service_specific_exit_code, DWORD checkpoint,
                  DWORD wait_hint) {
  ServiceState& state = g_service_state;
  std::lock_guard<std::mutex> lock(state.mutex);
  state.status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  state.status.dwCurrentState = current_state;
  state.status.dwControlsAccepted =
      current_state == SERVICE_RUNNING
          ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN)
          : 0;
  state.status.dwWin32ExitCode = win32_exit_code;
  state.status.dwServiceSpecificExitCode = service_specific_exit_code;
  state.status.dwCheckPoint = checkpoint;
  state.status.dwWaitHint = wait_hint;
  if (state.status_handle != nullptr) {
    SetServiceStatus(state.status_handle, &state.status);
  }
}

DWORD WINAPI ServiceControlHandler(DWORD control, DWORD event_type,
                                   LPVOID event_data, LPVOID context) {
  (void)event_type;
  (void)event_data;
  (void)context;
  ServiceState& state = g_service_state;
  if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.status.dwCurrentState == SERVICE_STOPPED ||
        state.status.dwCurrentState == SERVICE_STOP_PENDING) {
      return NO_ERROR;
    }
    state.stop_requested = true;
    state.status.dwCurrentState = SERVICE_STOP_PENDING;
    state.status.dwControlsAccepted = 0;
    state.status.dwWin32ExitCode = NO_ERROR;
    state.status.dwServiceSpecificExitCode = 0;
    state.status.dwCheckPoint += 1;
    state.status.dwWaitHint = kServiceWaitHintMs;
    if (state.status_handle != nullptr) {
      SetServiceStatus(state.status_handle, &state.status);
    }
    if (state.runtime != nullptr) {
      state.runtime->RequestStop();
    }
    return NO_ERROR;
  }
  if (control == SERVICE_CONTROL_INTERROGATE) {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.status_handle != nullptr) {
      SetServiceStatus(state.status_handle, &state.status);
    }
    return NO_ERROR;
  }
  return ERROR_CALL_NOT_IMPLEMENTED;
}

void WINAPI ServiceMain(DWORD argc, LPWSTR* argv) {
  (void)argc;
  (void)argv;
  ServiceState& state = g_service_state;
  const SERVICE_STATUS_HANDLE handle = RegisterServiceCtrlHandlerExW(
      state.wide_service_name.c_str(), &ServiceControlHandler, nullptr);
  if (handle == nullptr) {
    LOG(ERROR) << "RegisterServiceCtrlHandlerEx failed: " << GetLastError();
    SetExitCode(1);
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.status_handle = handle;
  }
  ReportStatus(SERVICE_START_PENDING, NO_ERROR, 0, 1, kServiceWaitHintMs);
  LOG(INFO) << "starting native Windows service " << state.service_name;

  WorkerConfig config;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    config = std::move(state.config);
  }
  asio::io_context io;
  WorkerRuntime runtime(&io, std::move(config));
  std::string error;
  if (!runtime.Start(&error)) {
    LOG(ERROR) << "failed to start worker service: " << error;
    SetExitCode(1);
    ReportStatus(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, 1, 0, 0);
    return;
  }
  bool stop_requested = false;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.runtime = &runtime;
    stop_requested = state.stop_requested;
  }
  ReportStatus(SERVICE_RUNNING, NO_ERROR, 0, 0, 0);
  if (stop_requested) {
    runtime.RequestStop();
  }

  int worker_exit_code = 1;
  asio::co_spawn(
      runtime.executor(),
      [&runtime, &worker_exit_code, &io]() -> asio::awaitable<void> {
        worker_exit_code = co_await runtime.Run();
        io.stop();
      },
      asio::detached);
  io.run();
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.runtime = nullptr;
  }
  SetExitCode(worker_exit_code);
  LOG(INFO) << "worker service exiting with code " << worker_exit_code;
  if (worker_exit_code == 0) {
    ReportStatus(SERVICE_STOPPED, NO_ERROR, 0, 0, 0);
  } else {
    ReportStatus(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR,
                 static_cast<DWORD>(worker_exit_code), 0, 0);
  }
}

}  // namespace

int RunWindowsService(int argc, char** argv) {
  if (argc >= 3 && IsHelpOption(argv[2])) {
    std::fputs(kWorkerUsage, stdout);
    return 0;
  }
  if (argc < 4) {
    std::fprintf(stderr,
                 "error: service requires <service-name> "
                 "<working-directory>\n\n%s",
                 kWorkerUsage);
    return 2;
  }
  const std::string_view service_name = argv[2];
  if (!IsValidServiceName(service_name)) {
    std::fprintf(stderr, "error: invalid service name: %s\n\n%s",
                 std::string(service_name).c_str(), kWorkerUsage);
    return 2;
  }
  const std::string_view working_directory = argv[3];
  const std::filesystem::path working_path{
      std::string(working_directory)};
  if (working_directory.empty() || !working_path.is_absolute()) {
    std::fprintf(stderr,
                 "error: service working directory must be an absolute "
                 "path: %s\n",
                 std::string(working_directory).c_str());
    return 2;
  }

  std::error_code ec;
  std::filesystem::current_path(working_path, ec);
  if (ec) {
    std::fprintf(stderr, "error: failed to set service working directory: %s\n",
                 ec.message().c_str());
    return 1;
  }
  const std::filesystem::path log_directory = working_path / "logs";
  std::filesystem::create_directories(log_directory, ec);
  if (ec) {
    std::fprintf(stderr, "error: failed to create log directory: %s\n",
                 ec.message().c_str());
    return 1;
  }
  const std::string stdout_path =
      (log_directory / "worker.out.log").string();
  const std::string stderr_path =
      (log_directory / "worker.err.log").string();
  if (std::freopen(stdout_path.c_str(), "ab", stdout) == nullptr) {
    std::fprintf(stderr, "error: failed to redirect stdout to %s\n",
                 stdout_path.c_str());
    return 1;
  }
  if (std::freopen(stderr_path.c_str(), "ab", stderr) == nullptr) {
    std::fprintf(stderr, "error: failed to redirect stderr to %s\n",
                 stderr_path.c_str());
    return 1;
  }
  common::InitLogging(argv[0]);

  std::vector<std::string> owned_args;
  owned_args.reserve(static_cast<std::size_t>(argc));
  owned_args.emplace_back(argv[0] == nullptr ? "agent_worker" : argv[0]);
  owned_args.emplace_back("run");
  for (int i = 4; i < argc; ++i) {
    owned_args.emplace_back(argv[i]);
  }
  std::vector<char*> parse_argv;
  parse_argv.reserve(owned_args.size());
  for (std::string& argument : owned_args) {
    parse_argv.push_back(argument.data());
  }
  WorkerConfig config;
  bool help = false;
  std::string error;
  if (!ParseWorkerArgs(static_cast<int>(parse_argv.size()),
                       parse_argv.data(), &config, &help, &error)) {
    std::fprintf(stderr, "error: %s\n\n%s", error.c_str(), kWorkerUsage);
    LOG(ERROR) << "invalid worker service configuration: " << error;
    return 2;
  }
  if (help) {
    std::fputs(kWorkerUsage, stdout);
    return 0;
  }

  ServiceState& state = g_service_state;
  state.service_name = std::string(service_name);
  state.wide_service_name = AsciiToWide(service_name);
  state.config = std::move(config);
  SERVICE_TABLE_ENTRYW table[] = {
      {state.wide_service_name.data(), &ServiceMain},
      {nullptr, nullptr},
  };
  if (!StartServiceCtrlDispatcherW(table)) {
    const DWORD error_code = GetLastError();
    LOG(ERROR) << "StartServiceCtrlDispatcher failed: " << error_code;
    std::fprintf(stderr,
                 "error: not started by the Windows Service Control Manager "
                 "(error %lu)\n",
                 static_cast<unsigned long>(error_code));
    return 1;
  }
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.exit_code;
}

}  // namespace agent_hub::worker

#else  // _WIN32

namespace agent_hub::worker {

int RunWindowsService(int argc, char** argv) {
  (void)argc;
  (void)argv;
  return 2;
}

}  // namespace agent_hub::worker

#endif  // _WIN32
