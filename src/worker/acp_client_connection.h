#ifndef AGENT_HUB_SRC_WORKER_ACP_CLIENT_CONNECTION_H_
#define AGENT_HUB_SRC_WORKER_ACP_CLIENT_CONNECTION_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json/value.hpp>

#include "worker/acp_protocol.h"
#include "worker/acp_runtime_process.h"

namespace agent_hub::worker {

// ACP client endpoint speaking JSON-RPC 2.0 over a runtime process's stdio.
// Requests use connection-local integer IDs; inbound runtime responses are
// matched by canonical serialized ID.
class AcpClientConnection
    : public std::enable_shared_from_this<AcpClientConnection> {
 public:
  using Executor = boost::asio::any_io_executor;

  struct Response {
    bool ok = false;
    bool timed_out = false;
    bool transport_closed = false;
    bool protocol_error = false;
    std::string failure_code;
    std::string failure_message;
    boost::json::value result;
    int error_code = 0;
    std::string error_message;
  };
  using ResponseCallback = std::function<void(Response)>;

  struct Callbacks {
    std::function<void(const acp::Frame&)> on_notification;
    std::function<void(const acp::Frame&)> on_request;
    std::function<void(std::string_view reason, std::string_view message)>
        on_closed;
  };

  AcpClientConnection(Executor executor, Callbacks callbacks);
  ~AcpClientConnection();

  AcpClientConnection(const AcpClientConnection&) = delete;
  AcpClientConnection& operator=(const AcpClientConnection&) = delete;

  bool StartRuntime(const std::string& executable,
                    const std::vector<std::string>& args,
                    const std::string& working_directory,
                    std::string* error);

  bool Request(std::string method, boost::json::value params, int timeout_ms,
               ResponseCallback callback);
  bool Notify(std::string_view method, boost::json::value params);
  bool SendResult(const boost::json::value& id,
                  const boost::json::value& result);
  bool SendError(const boost::json::value& id, int code,
                 std::string_view message);

  void Shutdown();
  bool IsClosed() const;
  AcpRuntimeProcess* process() const { return process_.get(); }

 private:
  struct Pending {
    ResponseCallback callback;
    boost::asio::steady_timer timer;
    bool active = true;

    Pending(Executor executor, ResponseCallback cb)
        : callback(std::move(cb)), timer(std::move(executor)) {}
  };

  void OnLine(std::string_view line);
  void OnProcessExit(int exit_code, std::string message);
  void ProtocolFailure(std::string message);
  void FailPending(std::string failure_code, std::string failure_message,
                   bool timed_out, bool transport_closed,
                   bool protocol_error);
  void CompleteResponse(const acp::Frame& frame);

  Executor executor_;
  Callbacks callbacks_;
  std::shared_ptr<AcpRuntimeProcess> process_;
  std::map<std::string, std::shared_ptr<Pending>> pending_;
  std::int64_t next_id_ = 1;
  bool closed_ = false;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_ACP_CLIENT_CONNECTION_H_
