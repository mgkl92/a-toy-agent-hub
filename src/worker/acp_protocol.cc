#include "worker/acp_protocol.h"

#include <limits>

#include <boost/json/object.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>

namespace agent_hub::worker::acp {
namespace {

std::string Serialize(const boost::json::value& value) {
  return boost::json::serialize(value);
}

bool GetString(const boost::json::object& object, std::string_view key,
               std::string* out) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return false;
  }
  *out = std::string(value->as_string());
  return true;
}

}  // namespace

boost::json::object EmptyParams() { return boost::json::object(); }

bool IsValidRpcId(const boost::json::value& id) {
  if (id.is_string()) {
    return true;
  }
  if (id.is_int64() || id.is_uint64()) {
    return true;
  }
  return false;
}

std::string RpcIdKey(const boost::json::value& id) { return Serialize(id); }

common::Result<std::string> RpcIdKeyChecked(const boost::json::value& id) {
  if (!IsValidRpcId(id)) {
    return common::Result<std::string>::Failure("invalid JSON-RPC id");
  }
  return common::Result<std::string>::Success(RpcIdKey(id));
}

common::Result<Frame> ParseFrame(std::string_view line) {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return common::Result<Frame>::Failure("empty JSON-RPC line");
  }
  if (line.size() > kMaxRpcLineBytes) {
    return common::Result<Frame>::Failure("JSON-RPC line exceeds limit");
  }
  boost::system::error_code ec;
  boost::json::value parsed = boost::json::parse(line, ec);
  if (ec) {
    return common::Result<Frame>::Failure("invalid JSON: " + ec.message());
  }
  if (!parsed.is_object()) {
    return common::Result<Frame>::Failure("JSON-RPC message must be an object");
  }
  const boost::json::object& object = parsed.as_object();
  std::string version;
  if (!GetString(object, "jsonrpc", &version) || version != kJsonRpcVersion) {
    return common::Result<Frame>::Failure("jsonrpc must be \"2.0\"");
  }
  Frame frame;
  const boost::json::value* id_value = object.if_contains("id");
  if (id_value != nullptr) {
    if (!IsValidRpcId(*id_value)) {
      return common::Result<Frame>::Failure("invalid JSON-RPC id");
    }
    frame.has_id = true;
    frame.id = *id_value;
    frame.id_key = RpcIdKey(*id_value);
  }
  const boost::json::value* method_value = object.if_contains("method");
  if (method_value != nullptr) {
    if (!method_value->is_string() || method_value->as_string().empty()) {
      return common::Result<Frame>::Failure("method must be a non-empty string");
    }
    frame.method = std::string(method_value->as_string());
    frame.kind = frame.has_id ? FrameKind::kRequest : FrameKind::kNotification;
    if (const boost::json::value* params = object.if_contains("params")) {
      if (!params->is_object()) {
        return common::Result<Frame>::Failure(
            "JSON-RPC params must be an object");
      }
      frame.has_params = true;
      frame.params = *params;
    }
    return common::Result<Frame>::Success(std::move(frame));
  }
  if (!frame.has_id) {
    return common::Result<Frame>::Failure(
        "JSON-RPC message requires method or response id");
  }
  const boost::json::value* result_value = object.if_contains("result");
  const boost::json::value* error_value = object.if_contains("error");
  if ((result_value == nullptr) == (error_value == nullptr)) {
    return common::Result<Frame>::Failure(
        "JSON-RPC response requires exactly one of result or error");
  }
  frame.kind = FrameKind::kResponse;
  if (result_value != nullptr) {
    frame.has_result = true;
    frame.result = *result_value;
    return common::Result<Frame>::Success(std::move(frame));
  }
  if (!error_value->is_object()) {
    return common::Result<Frame>::Failure("JSON-RPC error must be an object");
  }
  const boost::json::object& error_object = error_value->as_object();
  const boost::json::value* code = error_object.if_contains("code");
  const boost::json::value* message = error_object.if_contains("message");
  if (code == nullptr || (!code->is_int64() && !code->is_uint64()) ||
      message == nullptr || !message->is_string()) {
    return common::Result<Frame>::Failure("invalid JSON-RPC error object");
  }
  if (code->is_int64()) {
    if (code->get_int64() < std::numeric_limits<int>::min() ||
        code->get_int64() > std::numeric_limits<int>::max()) {
      return common::Result<Frame>::Failure("JSON-RPC error code out of range");
    }
    frame.error.code = static_cast<int>(code->get_int64());
  } else {
    if (code->get_uint64() > static_cast<std::uint64_t>(
                               std::numeric_limits<int>::max())) {
      return common::Result<Frame>::Failure("JSON-RPC error code out of range");
    }
    frame.error.code = static_cast<int>(code->get_uint64());
  }
  frame.error.message = std::string(message->as_string());
  if (const boost::json::value* data = error_object.if_contains("data")) {
    frame.error.data = *data;
  }
  frame.has_error = true;
  return common::Result<Frame>::Success(std::move(frame));
}

std::string BuildRequest(std::int64_t id, std::string_view method,
                         const boost::json::value& params) {
  boost::json::object object;
  object["jsonrpc"] = kJsonRpcVersion;
  object["id"] = id;
  object["method"] = method;
  object["params"] = params;
  return Serialize(object);
}

std::string BuildNotification(std::string_view method,
                              const boost::json::value& params) {
  boost::json::object object;
  object["jsonrpc"] = kJsonRpcVersion;
  object["method"] = method;
  object["params"] = params;
  return Serialize(object);
}

std::string BuildResult(const boost::json::value& id,
                        const boost::json::value& result) {
  boost::json::object object;
  object["jsonrpc"] = kJsonRpcVersion;
  object["id"] = id;
  object["result"] = result;
  return Serialize(object);
}

std::string BuildError(const boost::json::value& id, int code,
                       std::string_view message,
                       const boost::json::value* data) {
  boost::json::object error;
  error["code"] = code;
  error["message"] = message;
  if (data != nullptr) {
    error["data"] = *data;
  }
  boost::json::object object;
  object["jsonrpc"] = kJsonRpcVersion;
  object["id"] = id;
  object["error"] = std::move(error);
  return Serialize(object);
}

std::string BuildErrorForId(std::string_view serialized_id, int code,
                            std::string_view message) {
  boost::json::object error;
  error["code"] = code;
  error["message"] = message;
  boost::json::object object;
  object["jsonrpc"] = kJsonRpcVersion;
  object["id"] = nullptr;
  if (!serialized_id.empty()) {
    boost::system::error_code ec;
    boost::json::value parsed = boost::json::parse(serialized_id, ec);
    if (!ec && IsValidRpcId(parsed)) {
      object["id"] = parsed;
    }
  }
  object["error"] = std::move(error);
  return Serialize(object);
}

}  // namespace agent_hub::worker::acp
