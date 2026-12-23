#ifndef AGENT_HUB_SRC_WORKER_ACP_PROTOCOL_H_
#define AGENT_HUB_SRC_WORKER_ACP_PROTOCOL_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <boost/json/value.hpp>

#include "common/result.h"

namespace agent_hub::worker::acp {

inline constexpr std::string_view kJsonRpcVersion = "2.0";
inline constexpr std::size_t kMaxRpcLineBytes = 16 * 1024 * 1024;
inline constexpr int kErrParse = -32700;
inline constexpr int kErrInvalidRequest = -32600;
inline constexpr int kErrMethodNotFound = -32601;
inline constexpr int kErrInvalidParams = -32602;
inline constexpr int kErrInternal = -32603;

enum class FrameKind {
  kRequest,
  kNotification,
  kResponse,
  kInvalid,
};

struct RpcError {
  int code = 0;
  std::string message;
  std::optional<boost::json::value> data;
};

struct Frame {
  FrameKind kind = FrameKind::kInvalid;
  boost::json::value id;
  bool has_id = false;
  std::string id_key;
  std::string method;
  bool has_params = false;
  boost::json::value params;
  bool has_result = false;
  boost::json::value result;
  bool has_error = false;
  RpcError error;
};

bool IsValidRpcId(const boost::json::value& id);
std::string RpcIdKey(const boost::json::value& id);
common::Result<std::string> RpcIdKeyChecked(const boost::json::value& id);

common::Result<Frame> ParseFrame(std::string_view line);

std::string BuildRequest(std::int64_t id, std::string_view method,
                         const boost::json::value& params);
std::string BuildNotification(std::string_view method,
                              const boost::json::value& params);
std::string BuildResult(const boost::json::value& id,
                        const boost::json::value& result);
std::string BuildError(const boost::json::value& id, int code,
                       std::string_view message,
                       const boost::json::value* data = nullptr);
std::string BuildErrorForId(std::string_view serialized_id, int code,
                            std::string_view message);

boost::json::object EmptyParams();

}  // namespace agent_hub::worker::acp

#endif  // AGENT_HUB_SRC_WORKER_ACP_PROTOCOL_H_
