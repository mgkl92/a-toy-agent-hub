#include "worker/acp_client_connection.h"

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include <boost/asio/error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json/object.hpp>
#include <glog/logging.h>

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;

}  // namespace

AcpClientConnection::AcpClientConnection(Executor executor, Callbacks callbacks)
    : executor_(std::move(executor)), callbacks_(std::move(callbacks)) {}

AcpClientConnection::~AcpClientConnection() {
  if (process_ != nullptr) {
    process_->TerminateNow();
  }
}

bool AcpClientConnection::StartRuntime(
    const std::string& executable, const std::vector<std::string>& args,
    const std::string& working_directory, std::string* error) {
  if (process_ != nullptr || closed_) {
    if (error != nullptr) {
      *error = "runtime already started or connection closed";
    }
    return false;
  }
  auto weak_self = weak_from_this();
  AcpRuntimeProcess::Callbacks runtime_callbacks;
  runtime_callbacks.on_line = [weak_self](std::string_view line) {
    if (auto self = weak_self.lock()) {
      self->OnLine(line);
    }
  };
  runtime_callbacks.on_exit = [weak_self](int exit_code, std::string message) {
    if (auto self = weak_self.lock()) {
      self->OnProcessExit(exit_code, std::move(message));
    }
  };
  process_ = std::make_shared<AcpRuntimeProcess>(executor_,
                                                 std::move(runtime_callbacks));
  if (!process_->Start(executable, args, working_directory, error)) {
    process_.reset();
    return false;
  }
  return true;
}

bool AcpClientConnection::Request(std::string method,
                                  boost::json::value params, int timeout_ms,
                                  ResponseCallback callback) {
  if (closed_ || process_ == nullptr || !process_->IsRunning()) {
    return false;
  }
  const std::int64_t id = next_id_++;
  boost::json::value id_value(id);
  const std::string id_key = acp::RpcIdKey(id_value);
  const std::string frame =
      acp::BuildRequest(id, method, params);
  auto pending = std::make_shared<Pending>(executor_, std::move(callback));
  pending_[id_key] = pending;
  if (timeout_ms > 0) {
    pending->timer.expires_after(std::chrono::milliseconds(timeout_ms));
    auto weak_self = weak_from_this();
    pending->timer.async_wait([weak_self, id_key,
                               pending](const boost::system::error_code& ec) {
      if (ec) {
        return;
      }
      auto self = weak_self.lock();
      if (self == nullptr) {
        return;
      }
      auto it = self->pending_.find(id_key);
      if (it == self->pending_.end() || it->second != pending ||
          !pending->active) {
        return;
      }
      pending->active = false;
      self->pending_.erase(it);
      if (pending->callback) {
        Response response;
        response.timed_out = true;
        response.failure_code = "timeout";
        response.failure_message = "ACP request timed out";
        auto callback = std::move(pending->callback);
        callback(std::move(response));
      }
    });
  }
  if (!process_->SendLine(frame)) {
    auto it = pending_.find(id_key);
    if (it != pending_.end()) {
      pending->active = false;
      pending_.erase(it);
    }
    pending->timer.cancel();
    return false;
  }
  return true;
}

bool AcpClientConnection::Notify(std::string_view method,
                                 boost::json::value params) {
  if (closed_ || process_ == nullptr || !process_->IsRunning()) {
    return false;
  }
  return process_->SendLine(acp::BuildNotification(method, params));
}

bool AcpClientConnection::SendResult(const boost::json::value& id,
                                     const boost::json::value& result) {
  if (closed_ || process_ == nullptr || !process_->IsRunning()) {
    return false;
  }
  return process_->SendLine(acp::BuildResult(id, result));
}

bool AcpClientConnection::SendError(const boost::json::value& id, int code,
                                    std::string_view message) {
  if (closed_ || process_ == nullptr || !process_->IsRunning()) {
    return false;
  }
  return process_->SendLine(acp::BuildError(id, code, message));
}

void AcpClientConnection::Shutdown() {
  if (closed_) {
    return;
  }
  closed_ = true;
  FailPending("transport_closed", "connection closed", false, true, false);
  if (process_ != nullptr) {
    process_->TerminateNow();
  }
}

bool AcpClientConnection::IsClosed() const { return closed_; }

void AcpClientConnection::OnLine(std::string_view line) {
  if (closed_) {
    return;
  }
  auto parsed = acp::ParseFrame(line);
  if (!parsed.ok()) {
    ProtocolFailure("invalid JSON-RPC frame: " + parsed.error());
    return;
  }
  acp::Frame frame = std::move(parsed).TakeValue();
  switch (frame.kind) {
    case acp::FrameKind::kResponse:
      CompleteResponse(frame);
      return;
    case acp::FrameKind::kNotification:
      if (callbacks_.on_notification) {
        callbacks_.on_notification(frame);
      }
      return;
    case acp::FrameKind::kRequest:
      if (callbacks_.on_request) {
        callbacks_.on_request(frame);
      } else {
        SendError(frame.id, acp::kErrMethodNotFound, "method not found");
      }
      return;
    case acp::FrameKind::kInvalid:
      ProtocolFailure("invalid JSON-RPC frame");
      return;
  }
}

void AcpClientConnection::CompleteResponse(const acp::Frame& frame) {
  auto it = pending_.find(frame.id_key);
  if (it == pending_.end()) {
    return;
  }
  auto pending = it->second;
  if (!pending->active) {
    return;
  }
  pending->active = false;
  pending->timer.cancel();
  pending_.erase(it);
  if (!pending->callback) {
    return;
  }
  Response response;
  if (frame.has_error) {
    response.failure_code = "rpc_error";
    response.error_code = frame.error.code;
    response.error_message = frame.error.message;
    response.failure_message = frame.error.message;
  } else {
    response.ok = true;
    response.result = frame.result;
  }
  auto callback = std::move(pending->callback);
  callback(std::move(response));
}

void AcpClientConnection::OnProcessExit(int exit_code, std::string message) {
  if (closed_) {
    return;
  }
  closed_ = true;
  (void)exit_code;
  FailPending("transport_closed", message, false, true, false);
  if (callbacks_.on_closed) {
    callbacks_.on_closed("runtime_exited", message);
  }
}

void AcpClientConnection::ProtocolFailure(std::string message) {
  if (closed_) {
    return;
  }
  closed_ = true;
  if (process_ != nullptr) {
    process_->TerminateNow();
  }
  FailPending("protocol_error", message, false, false, true);
  if (callbacks_.on_closed) {
    callbacks_.on_closed("protocol_error", message);
  }
}

void AcpClientConnection::FailPending(std::string failure_code,
                                      std::string failure_message,
                                      bool timed_out, bool transport_closed,
                                      bool protocol_error) {
  auto pending = std::move(pending_);
  pending_.clear();
  for (auto& [key, entry] : pending) {
    (void)key;
    if (entry == nullptr || !entry->active) {
      continue;
    }
    entry->active = false;
    entry->timer.cancel();
    if (!entry->callback) {
      continue;
    }
    Response response;
    response.timed_out = timed_out;
    response.transport_closed = transport_closed;
    response.protocol_error = protocol_error;
    response.failure_code = failure_code;
    response.failure_message = failure_message;
    auto callback = std::move(entry->callback);
    callback(std::move(response));
  }
}

}  // namespace agent_hub::worker
