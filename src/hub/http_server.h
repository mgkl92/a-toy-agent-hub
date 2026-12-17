#ifndef AGENT_HUB_SRC_HUB_HTTP_SERVER_H_
#define AGENT_HUB_SRC_HUB_HTTP_SERVER_H_

#include <cstddef>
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
  // Only loopback and Tailscale addresses are accepted.
  bool Start(std::string* error);

  // Stops accepting new connections, cancels timers and closes active
  // connections. The caller stops the io_context once ActiveConnections()
  // reaches zero or a grace period expires.
  void Stop();

  // Number of live HTTP/WebSocket connections tracked for shutdown.
  std::size_t ActiveConnections() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_HTTP_SERVER_H_
