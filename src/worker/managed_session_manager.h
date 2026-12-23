#ifndef AGENT_HUB_SRC_WORKER_MANAGED_SESSION_MANAGER_H_
#define AGENT_HUB_SRC_WORKER_MANAGED_SESSION_MANAGER_H_

#include <functional>
#include <map>
#include <memory>
#include <string>

#include <boost/asio/any_io_executor.hpp>
#include <boost/json/object.hpp>

#include "common/result.h"
#include "protocol/messages.h"
#include "worker/config.h"
#include "worker/spool.h"

namespace agent_hub::worker {

class ManagedSessionHost;

// Hosts managed ACP sessions on a single worker connection. Commands are
// dispatched on the worker strand; item upserts are written to a dedicated
// durable outbox before being sent to the hub.
class ManagedSessionManager
    : public std::enable_shared_from_this<ManagedSessionManager> {
 public:
  using Executor = boost::asio::any_io_executor;
  using RequestCompletion =
      std::function<void(common::Result<boost::json::object>)>;

  struct Transport {
    std::function<void(std::string)> send_frame;
    std::function<void(std::string, std::string, RequestCompletion)>
        send_request;
  };

  using CreateCompletion =
      std::function<void(common::Result<protocol::ManagedSessionCreated>)>;
  using PromptCompletion = std::function<
      void(common::Result<protocol::ManagedSessionActionAccepted>)>;
  using CancelCompletion = std::function<
      void(common::Result<protocol::ManagedSessionActionAccepted>)>;
  using CloseCompletion =
      std::function<void(common::Result<protocol::ManagedSessionClosed>)>;

  ManagedSessionManager(Executor executor, const WorkerConfig* config,
                        Spool* item_outbox, Transport transport);
  ~ManagedSessionManager();

  ManagedSessionManager(const ManagedSessionManager&) = delete;
  ManagedSessionManager& operator=(const ManagedSessionManager&) = delete;

  void CreateSession(const protocol::ManagedSessionCreateRequest& request,
                     CreateCompletion complete);
  void Prompt(const protocol::ManagedSessionPromptRequest& request,
              PromptCompletion complete);
  void Cancel(const protocol::ManagedSessionCancelRequest& request,
              CancelCompletion complete);
  void Close(const protocol::ManagedSessionCloseRequest& request,
             CloseCompletion complete);
  void OnGateDecision(const protocol::GateInfo& gate);
  void OnItemAck(const protocol::SessionItemAck& ack);
  void ShutdownNow();

 private:
  friend class ManagedSessionHost;

  Executor executor_;
  const WorkerConfig* config_;
  Spool* item_outbox_;
  Transport transport_;
  std::map<std::string, std::shared_ptr<ManagedSessionHost>> sessions_;
  bool shutting_down_ = false;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_MANAGED_SESSION_MANAGER_H_
