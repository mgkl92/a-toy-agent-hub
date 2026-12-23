#ifndef AGENT_HUB_SRC_WORKER_WORKER_H_
#define AGENT_HUB_SRC_WORKER_WORKER_H_

#include <memory>
#include <string>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "worker/config.h"
#include "worker/ingest_server.h"
#include "worker/spool.h"

namespace agent_hub::worker {

class ConnectionControl;

// Owns the worker's spool, optional loopback ingestion endpoint and the
// outbound hub connection manager. Both loops share one strand so spool
// access is serialized without locks.
class WorkerRuntime {
 public:
  using Executor = boost::asio::any_io_executor;

  WorkerRuntime(boost::asio::io_context* io, WorkerConfig config);
  ~WorkerRuntime();

  WorkerRuntime(const WorkerRuntime&) = delete;
  WorkerRuntime& operator=(const WorkerRuntime&) = delete;

  // Opens the spool and, for `run`, binds the loopback ingestion listener.
  bool Start(std::string* error);
  boost::asio::awaitable<int> Run();
  void RequestStop();
  Executor executor() const;

 private:
  boost::asio::awaitable<int> RunOnce();
  boost::asio::awaitable<int> RunService();
  std::shared_ptr<ConnectionControl> CreateConnection(bool once);
  void WakeActiveConnection();

  WorkerConfig config_;
  boost::asio::strand<boost::asio::io_context::executor_type> strand_;
  Spool spool_;
  Spool item_spool_;
  std::unique_ptr<IngestServer> ingest_;
  std::shared_ptr<boost::asio::ssl::context> tls_context_;
  std::weak_ptr<ConnectionControl> active_connection_;
  boost::asio::steady_timer backoff_timer_;
  bool stop_requested_ = false;
  bool started_ = false;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_WORKER_H_
