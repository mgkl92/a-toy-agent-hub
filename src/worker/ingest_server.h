#ifndef AGENT_HUB_SRC_WORKER_INGEST_SERVER_H_
#define AGENT_HUB_SRC_WORKER_INGEST_SERVER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/http.hpp>
#include <boost/json/value.hpp>

#include "common/crypto.h"
#include "common/result.h"
#include "protocol/messages.h"
#include "worker/spool.h"

namespace agent_hub::worker {

// Loopback-only HTTP endpoint for local runtime hooks. Each accepted event is
// spooled with a worker-assigned monotonic per-session sequence number.
class IngestServer {
 public:
  using Executor = boost::asio::any_io_executor;
  using AppendCallback = std::function<common::Result<SpoolEvent>(
      std::string, std::string, boost::json::value)>;
  struct AttachRequest {
    std::string attach_code;
    std::string session_id;
    std::string runtime;
    std::string label;
  };
  using AttachCompletion =
      std::function<void(common::Result<protocol::TaskInfo>)>;
  using AttachCallback =
      std::function<void(AttachRequest, AttachCompletion)>;
  struct MessageRequest {
    std::string session_id;
    std::string target_machine_id;
    std::string target_session_id;
    std::string body;
  };
  using MessageCompletion =
      std::function<void(common::Result<protocol::AgentMessage>)>;
  using MessageCallback =
      std::function<void(MessageRequest, MessageCompletion)>;
  struct InboxFetchRequest {
    std::string session_id;
  };
  using InboxFetchCompletion =
      std::function<void(common::Result<protocol::AgentInbox>)>;
  using InboxFetchCallback =
      std::function<void(InboxFetchRequest, InboxFetchCompletion)>;
  struct InboxAckRequest {
    std::string session_id;
    std::int64_t message_id = 0;
  };
  using InboxAckCallback =
      std::function<void(InboxAckRequest, MessageCompletion)>;

  IngestServer(Executor executor, std::string bind_address, std::uint16_t port,
               common::Sha256Digest token_hash, AppendCallback append,
               AttachCallback attach = {}, MessageCallback message = {},
               InboxFetchCallback inbox_fetch = {},
               InboxAckCallback inbox_ack = {});
  ~IngestServer();

  IngestServer(const IngestServer&) = delete;
  IngestServer& operator=(const IngestServer&) = delete;

  bool Start(std::string* error);
  void Stop();

 private:
  boost::asio::awaitable<void> AcceptLoop();
  boost::asio::awaitable<void> HandleConnection(
      boost::asio::ip::tcp::socket socket);
  boost::asio::awaitable<boost::beast::http::response<
      boost::beast::http::string_body>>
  HandleRequest(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request);
  boost::asio::awaitable<boost::beast::http::response<
      boost::beast::http::string_body>>
  HandleAttachRequest(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request);
  boost::asio::awaitable<boost::beast::http::response<
      boost::beast::http::string_body>>
  HandleMessageRequest(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request);
  boost::asio::awaitable<boost::beast::http::response<
      boost::beast::http::string_body>>
  HandleInboxRequest(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request,
      std::string_view query);
  boost::asio::awaitable<boost::beast::http::response<
      boost::beast::http::string_body>>
  HandleInboxAckRequest(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request);
  bool IsAuthorized(
      const boost::beast::http::request<boost::beast::http::string_body>&
          request) const;

  Executor executor_;
  std::string bind_address_;
  std::uint16_t port_ = 0;
  common::Sha256Digest token_hash_;
  AppendCallback append_;
  AttachCallback attach_;
  MessageCallback message_;
  InboxFetchCallback inbox_fetch_;
  InboxAckCallback inbox_ack_;
  boost::asio::ip::tcp::acceptor acceptor_;
  bool started_ = false;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_INGEST_SERVER_H_
