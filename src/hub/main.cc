#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/logging.h"
#include "common/version.h"
#include "hub/config.h"
#include "hub/http_server.h"
#include "hub/store.h"

namespace agent_hub::hub {
namespace {

constexpr char kUsage[] =
    "Usage: agent_hubd [options]\n"
    "\n"
    "Options:\n"
    "  --bind ADDRESS           Address to listen on (default: 127.0.0.1)\n"
    "  --port PORT              TCP port to listen on (default: 8787)\n"
    "  --db PATH                SQLite database path (default: "
    "agent_hub.sqlite3)\n"
    "  --operator-token TOKEN   Token for operator WebUI login (required)\n"
    "  --worker-token ID=TOKEN  Register a worker credential; repeatable "
    "(at least one required)\n"
    "  --help                   Show this help\n";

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
      WorkerCredential credential;
      credential.machine_id = std::string(value.substr(0, equals));
      credential.token_sha256_hex =
          common::Sha256Hex(value.substr(equals + 1));
      config->worker_credentials.push_back(std::move(credential));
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
  config->operator_token_sha256_hex = common::Sha256Hex(operator_token);
  return true;
}

}  // namespace
}  // namespace agent_hub::hub

int main(int argc, char** argv) {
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

  boost::asio::io_context io;
  agent_hub::hub::Store store(&io, config.db_path);
  if (!store.Open(&error)) {
    LOG(ERROR) << "failed to open store: " << error;
    return 1;
  }

  LOG(INFO) << "agent hub " << agent_hub::common::kVersion << " listening on "
            << config.bind_address << ":" << config.port
            << " (db: " << config.db_path << ")";
  agent_hub::hub::HttpServer server(io, std::move(config), &store);
  if (!server.Start(&error)) {
    LOG(ERROR) << "failed to start hub: " << error;
    store.Close();
    return 1;
  }

  boost::asio::signal_set signals(io, SIGINT);
#ifndef _WIN32
  signals.add(SIGTERM);
#endif
  signals.async_wait([&server, &io](const boost::system::error_code& ec,
                                    int signal_number) {
    if (ec) {
      return;
    }
    LOG(INFO) << "received signal " << signal_number << ", shutting down";
    server.Stop();
    auto timer = std::make_shared<boost::asio::steady_timer>(
        io, std::chrono::milliseconds(100));
    timer->async_wait(
        [&io](const boost::system::error_code&) { io.stop(); });
  });

  io.run();
  store.Close();
  return 0;
}
