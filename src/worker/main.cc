#include <csignal>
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
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/logging.h"
#include "worker/config.h"
#ifdef _WIN32
#include "worker/windows_service.h"
#endif
#include "worker/worker.h"

namespace asio = boost::asio;

int main(int argc, char** argv) {
#ifdef _WIN32
  if (argc >= 2 && std::string_view(argv[1]) == "service") {
    return agent_hub::worker::RunWindowsService(argc, argv);
  }
#endif
  agent_hub::common::InitLogging(argv[0]);

  agent_hub::worker::WorkerConfig config;
  bool help = false;
  std::string error;
  if (!agent_hub::worker::ParseWorkerArgs(argc, argv, &config, &help,
                                          &error)) {
    std::fprintf(stderr, "error: %s\n\n%s", error.c_str(),
                 agent_hub::worker::kWorkerUsage);
    return 2;
  }
  if (help) {
    std::fputs(agent_hub::worker::kWorkerUsage, stdout);
    return 0;
  }

  asio::io_context io;
  agent_hub::worker::WorkerRuntime runtime(&io, std::move(config));
  if (!runtime.Start(&error)) {
    LOG(ERROR) << "failed to start worker: " << error;
    return 1;
  }

  asio::signal_set signals(io, SIGINT);
#ifndef _WIN32
  signals.add(SIGTERM);
#endif
  signals.async_wait(
      [&runtime, &signals, &io](const boost::system::error_code& ec,
                                int signal_number) {
        if (ec) {
          return;
        }
        LOG(INFO) << "received signal " << signal_number << ", stopping";
        runtime.RequestStop();
        signals.async_wait(
            [&io](const boost::system::error_code& second_ec,
                  int second_signal) {
              if (second_ec) {
                return;
              }
              LOG(WARNING) << "received second signal " << second_signal
                           << ", forcing shutdown";
              io.stop();
            });
      });

  int exit_code = 1;
  asio::co_spawn(
      runtime.executor(),
      [&runtime, &signals, &io, &exit_code]() -> asio::awaitable<void> {
        exit_code = co_await runtime.Run();
        signals.cancel();
        io.stop();
      },
      asio::detached);
  io.run();
  return exit_code;
}
