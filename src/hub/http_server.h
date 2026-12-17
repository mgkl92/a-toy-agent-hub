#ifndef AGENT_HUB_SRC_HUB_HTTP_SERVER_H_
#define AGENT_HUB_SRC_HUB_HTTP_SERVER_H_

#include <memory>
#include <string>

#include <boost/asio/io_context.hpp>

#include "hub/config.h"
#include "hub/store.h"

namespace agent_hub::hub {

// Serves the embedded WebUI, the HTTP JSON API and the two WebSocket
// endpoints (/ws/worker and /ws/ui) on one Asio io_context.
class HttpServer {
 public:
  HttpServer(boost::asio::io_context& io, HubConfig config, Store* store);
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // Binds and starts accepting. Returns false and fills `error` on failure.
  bool Start(std::string* error);

  // Stops accepting new connections. The caller is responsible for stopping
  // the io_context after a short grace period.
  void Stop();

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_HTTP_SERVER_H_
