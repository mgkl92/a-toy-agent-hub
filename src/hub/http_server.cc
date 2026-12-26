#include "hub/http_server.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <zlib.h>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/errc.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/http.h"
#include "common/path_glob.h"
#include "common/result.h"
#include "common/strings.h"
#include "common/time.h"
#include "common/version.h"
#include "hub/config.h"
#include "hub/forge_client.h"
#include "hub/git_hooks.h"
#include "hub/store.h"
#include "hub/web_assets.h"
#include "protocol/checkpoint.h"
#include "protocol/messages.h"

namespace agent_hub::hub {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
namespace websocket = beast::websocket;
namespace json = boost::json;

using tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;
using Executor = asio::any_io_executor;

constexpr std::uint64_t kMaxHeaderBytes = 8 * 1024;
constexpr std::uint64_t kMaxBodyBytes = 256 * 1024;
constexpr auto kHttpIdleTimeout = std::chrono::seconds(30);
constexpr auto kTlsHandshakeTimeout = std::chrono::seconds(10);
// Balance expiry responsiveness against idle database queue traffic.
constexpr auto kMaintenanceInterval = std::chrono::milliseconds(500);
constexpr std::int64_t kSessionTtlMs = 12LL * 60 * 60 * 1000;
constexpr std::size_t kMaxOutgoingFrames = 64;
constexpr int kDefaultEventLimit = 200;
constexpr int kMaxEventLimit = 500;
constexpr std::size_t kMaxPullRequestTitleBytes = 256;
constexpr std::size_t kMaxPullRequestBodyBytes = 64 * 1024;
constexpr auto kForgeWaitTimeout = std::chrono::seconds(15);
constexpr char kServerName[] = "agent-hub";
constexpr char kSessionCookieName[] = "agent_hub_session";

constexpr std::size_t kMinCompressBytes = 512;

std::string_view TrimAsciiWhitespace(std::string_view text) {
  while (!text.empty()) {
    const unsigned char front = static_cast<unsigned char>(text.front());
    if (front != ' ' && front != '\t' && front != '\r' && front != '\n') {
      break;
    }
    text.remove_prefix(1);
  }
  while (!text.empty()) {
    const unsigned char back = static_cast<unsigned char>(text.back());
    if (back != ' ' && back != '\t' && back != '\r' && back != '\n') {
      break;
    }
    text.remove_suffix(1);
  }
  return text;
}

bool AsciiEqualsIgnoreCase(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(left[i]);
    const unsigned char b = static_cast<unsigned char>(right[i]);
    const auto lower = [](unsigned char value) -> unsigned char {
      return value >= 'A' && value <= 'Z'
                 ? static_cast<unsigned char>(value - 'A' + 'a')
                 : value;
    };
    if (lower(a) != lower(b)) {
      return false;
    }
  }
  return true;
}

bool IsZeroQuality(std::string_view value) {
  bool saw_digit = false;
  bool saw_nonzero = false;
  for (const char c : value) {
    if (c == '.') {
      continue;
    }
    if (c < '0' || c > '9') {
      return true;
    }
    saw_digit = true;
    if (c != '0') {
      saw_nonzero = true;
    }
  }
  return !saw_digit || !saw_nonzero;
}

bool ClientAcceptsGzip(const http::request<http::string_body>& request) {
  const auto it = request.find(http::field::accept_encoding);
  if (it == request.end()) {
    return false;
  }
  std::string_view header = it->value();
  bool gzip_seen = false;
  bool gzip_allowed = false;
  bool wildcard_allowed = false;
  while (!header.empty()) {
    const std::size_t comma = header.find(',');
    const std::string_view item = TrimAsciiWhitespace(
        header.substr(0, comma == std::string_view::npos ? header.size()
                                                        : comma));
    if (comma == std::string_view::npos) {
      header = {};
    } else {
      header.remove_prefix(comma + 1);
    }
    if (item.empty()) {
      continue;
    }
    const std::size_t semicolon = item.find(';');
    const std::string_view coding = TrimAsciiWhitespace(
        item.substr(0, semicolon == std::string_view::npos
                           ? item.size()
                           : semicolon));
    bool quality_allowed = true;
    std::size_t pos = semicolon == std::string_view::npos
                          ? item.size()
                          : semicolon + 1;
    while (pos < item.size()) {
      const std::size_t next = item.find(';', pos);
      const std::string_view param = TrimAsciiWhitespace(item.substr(
          pos, next == std::string_view::npos ? item.size() - pos
                                              : next - pos));
      if (param.size() >= 2 && AsciiEqualsIgnoreCase(param.substr(0, 2),
                                                      "q=")) {
        quality_allowed =
            !IsZeroQuality(TrimAsciiWhitespace(param.substr(2)));
      }
      pos = next == std::string_view::npos ? item.size() : next + 1;
    }
    if (AsciiEqualsIgnoreCase(coding, "gzip")) {
      gzip_seen = true;
      gzip_allowed = quality_allowed;
    } else if (coding == "*") {
      wildcard_allowed = quality_allowed;
    }
  }
  return gzip_seen ? gzip_allowed : wildcard_allowed;
}

std::optional<std::string> GzipCompress(std::string_view input, int level) {
  if (input.size() > std::numeric_limits<uInt>::max()) {
    return std::nullopt;
  }
  z_stream stream{};
  if (deflateInit2(&stream, level, Z_DEFLATED, MAX_WBITS + 16, 8,
                   Z_DEFAULT_STRATEGY) != Z_OK) {
    return std::nullopt;
  }
  stream.next_in = reinterpret_cast<Bytef*>(
      const_cast<char*>(input.data()));
  stream.avail_in = static_cast<uInt>(input.size());
  const uLong bound =
      deflateBound(&stream, static_cast<uLong>(input.size()));
  std::string output;
  output.resize(static_cast<std::size_t>(bound));
  stream.next_out = reinterpret_cast<Bytef*>(output.data());
  stream.avail_out = static_cast<uInt>(output.size());
  const int result = deflate(&stream, Z_FINISH);
  if (result != Z_STREAM_END) {
    deflateEnd(&stream);
    return std::nullopt;
  }
  const std::size_t produced = output.size() - stream.avail_out;
  deflateEnd(&stream);
  output.resize(produced);
  return output;
}

http::response<http::string_body> MakeJsonResponse(
    http::status status, const json::value& body,
    const http::request<http::string_body>& request) {
  http::response<http::string_body> response = common::MakeJsonResponse(
      status, body, request, kServerName, request.keep_alive());
  response.set(http::field::vary, "Accept-Encoding");
  if (response.body().size() >= kMinCompressBytes &&
      ClientAcceptsGzip(request)) {
    auto compressed = GzipCompress(response.body(), Z_DEFAULT_COMPRESSION);
    if (compressed.has_value() && compressed->size() < response.body().size()) {
      response.body() = std::move(*compressed);
      response.set(http::field::content_encoding, "gzip");
      response.prepare_payload();
    }
  }
  return response;
}

http::response<http::string_body> MakeErrorResponse(
    http::status status, std::string_view code, std::string_view message,
    const http::request<http::string_body>& request) {
  return common::MakeErrorResponse(status, code, message, request, kServerName,
                                   request.keep_alive());
}

struct CachedAsset {
  std::string gzip_body;
  std::string etag_identity;
  std::string etag_gzip;
  std::string version;
};

CachedAsset BuildCachedAsset(std::string_view body, std::string_view version) {
  CachedAsset asset;
  const std::string hash = common::Sha256Digest::Compute(body).ToHex();
  asset.etag_identity = "\"" + hash + "\"";
  asset.version = std::string(version);
  auto compressed = GzipCompress(body, Z_BEST_COMPRESSION);
  if (compressed.has_value() && compressed->size() < body.size()) {
    asset.gzip_body = std::move(*compressed);
    asset.etag_gzip = "\"" + hash + "-gzip\"";
  }
  return asset;
}

void ReplaceAll(std::string* text, std::string_view from,
                std::string_view to) {
  std::size_t pos = 0;
  while ((pos = text->find(from, pos)) != std::string::npos) {
    text->replace(pos, from.size(), to);
    pos += to.size();
  }
}

std::string RewriteJsImports(
    std::string_view body,
    const std::map<std::string, std::string>& versions_by_filename) {
  std::string output(body);
  for (const auto& [filename, version] : versions_by_filename) {
    ReplaceAll(&output, "\"./" + filename + "\"",
               "\"./" + filename + "?v=" + version + "\"");
  }
  return output;
}

std::map<std::string, CachedAsset> BuildCachedConsoleAssets() {
  std::map<std::string, std::string> versions_by_path;
  std::map<std::string, std::string> versions_by_filename;
  for (const ConsoleAsset& asset : ConsoleAssets()) {
    const std::string hash =
        common::Sha256Digest::Compute(asset.body).ToHex();
    const std::string version = hash.substr(0, 16);
    versions_by_path.emplace(std::string(asset.path), version);
    const std::size_t slash = asset.path.rfind('/');
    const std::string_view filename =
        slash == std::string_view::npos ? asset.path
                                        : asset.path.substr(slash + 1);
    versions_by_filename.emplace(std::string(filename), version);
  }
  std::map<std::string, CachedAsset> cache;
  for (const ConsoleAsset& asset : ConsoleAssets()) {
    std::string body(asset.body);
    if (asset.path.ends_with(".js")) {
      body = RewriteJsImports(body, versions_by_filename);
    }
    cache.emplace(asset.path,
                   BuildCachedAsset(body, versions_by_path[std::string(asset.path)]));
  }
  return cache;
}

const std::map<std::string, CachedAsset>& CachedConsoleAssets() {
  static const std::map<std::string, CachedAsset> cache =
      BuildCachedConsoleAssets();
  return cache;
}

const CachedAsset* FindCachedConsoleAsset(std::string_view path) {
  const auto& cache = CachedConsoleAssets();
  const auto it = cache.find(std::string(path));
  return it == cache.end() ? nullptr : &it->second;
}

struct ConsoleIndexData {
  std::string html;
  CachedAsset cached;
};

ConsoleIndexData BuildConsoleIndexData() {
  ConsoleIndexData data;
  data.html = std::string(ConsoleIndexHtml());
  const std::size_t stylesheet = data.html.find("<link rel=\"stylesheet\"");
  if (stylesheet != std::string::npos) {
    const std::size_t end = data.html.find('>', stylesheet);
    if (end != std::string::npos &&
        std::string_view(data.html)
                .substr(stylesheet, end - stylesheet + 1)
                .find("/console/assets/app.css") != std::string_view::npos) {
      data.html.erase(stylesheet, end - stylesheet + 1);
    }
  }
  for (const ConsoleAsset& asset : ConsoleAssets()) {
    if (asset.path == "/console/assets/app.css") {
      continue;
    }
    const CachedAsset* cached = FindCachedConsoleAsset(asset.path);
    if (cached == nullptr) {
      continue;
    }
    ReplaceAll(&data.html, asset.path,
               std::string(asset.path) + "?v=" + cached->version);
  }
  const ConsoleAsset* css = FindConsoleAsset("/console/assets/app.css");
  if (css != nullptr) {
    const std::string style_tag =
        "<style>" + std::string(css->body) + "</style>";
    const std::size_t head_end = data.html.find("</head>");
    if (head_end == std::string::npos) {
      data.html += style_tag;
    } else {
      data.html.insert(head_end, style_tag);
    }
  }
  data.cached = BuildCachedAsset(
      data.html, common::Sha256Digest::Compute(data.html).ToHex().substr(0, 16));
  return data;
}

const ConsoleIndexData& ConsoleIndex() {
  static const ConsoleIndexData data = BuildConsoleIndexData();
  return data;
}

bool AssetVersionMatches(std::string_view target, std::string_view version) {
  const std::size_t query_start = target.find('?');
  if (query_start == std::string_view::npos) {
    return false;
  }
  std::string_view query = target.substr(query_start + 1);
  while (!query.empty()) {
    const std::size_t amp = query.find('&');
    const std::string_view part =
        query.substr(0, amp == std::string_view::npos ? query.size() : amp);
    if (part.starts_with("v=") && part.substr(2) == version) {
      return true;
    }
    if (amp == std::string_view::npos) {
      break;
    }
    query.remove_prefix(amp + 1);
  }
  return false;
}

bool IfNoneMatchMatches(std::string_view header, std::string_view etag) {
  while (!header.empty()) {
    const std::size_t comma = header.find(',');
    std::string_view candidate = TrimAsciiWhitespace(
        header.substr(0, comma == std::string_view::npos ? header.size()
                                                        : comma));
    if (comma == std::string_view::npos) {
      header = {};
    } else {
      header.remove_prefix(comma + 1);
    }
    if (candidate.size() >= 2 && candidate.substr(0, 2) == "W/") {
      candidate.remove_prefix(2);
    }
    if (candidate == "*" || candidate == etag) {
      return true;
    }
  }
  return false;
}

http::response<http::string_body> MakeAssetResponse(
    std::string_view body, std::string_view content_type,
    const CachedAsset* cache,
    const http::request<http::string_body>& request) {
  const bool use_gzip = cache != nullptr && !cache->gzip_body.empty() &&
                        ClientAcceptsGzip(request);
  const bool versioned =
      cache != nullptr && !cache->version.empty() &&
      AssetVersionMatches(request.target(), cache->version);
  const std::string_view cache_control =
      cache == nullptr
          ? "no-store"
          : (versioned ? "public, max-age=31536000, immutable" : "no-cache");
  if (cache != nullptr) {
    const std::string& etag =
        use_gzip ? cache->etag_gzip : cache->etag_identity;
    const auto inm = request.find(http::field::if_none_match);
    if (inm != request.end() && IfNoneMatchMatches(inm->value(), etag)) {
      http::response<http::string_body> response{
          http::status::not_modified, request.version()};
      response.set(http::field::server, kServerName);
      response.set(http::field::cache_control, cache_control);
      response.set(http::field::etag, etag);
      response.set(http::field::vary, "Accept-Encoding");
      response.keep_alive(request.keep_alive());
      response.prepare_payload();
      return response;
    }
  }
  http::response<http::string_body> response{http::status::ok,
                                             request.version()};
  response.set(http::field::server, kServerName);
  response.set(http::field::content_type, content_type);
  response.set(http::field::cache_control, cache_control);
  if (cache != nullptr) {
    response.set(http::field::etag,
                 use_gzip ? cache->etag_gzip : cache->etag_identity);
    response.set(http::field::vary, "Accept-Encoding");
  }
  if (use_gzip) {
    response.set(http::field::content_encoding, "gzip");
    response.body() = cache->gzip_body;
  } else {
    response.body() = std::string(body);
  }
  response.keep_alive(request.keep_alive());
  response.prepare_payload();
  return response;
}

// Parses a JSON object body. Never throws.
common::Result<json::object> ParseJsonObject(std::string_view text) {
  auto parsed = protocol::ParseJson(text);
  if (!parsed.ok()) {
    return common::Result<json::object>::Failure(parsed.error());
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return common::Result<json::object>::Failure(
        "body must be a JSON object");
  }
  return common::Result<json::object>::Success(
      std::move(value.as_object()));
}

common::Result<std::string> GetNonEmptyStringField(
    const json::object& object, std::string_view key) {
  auto value = protocol::GetStringField(object, key);
  if (!value.ok()) {
    return common::Result<std::string>::Failure(value.error());
  }
  if (value.value().empty()) {
    return common::Result<std::string>::Failure("field must not be empty: " +
                                                std::string(key));
  }
  return value;
}

common::Result<std::vector<std::string>> GetStringArrayField(
    const json::object& object, std::string_view key) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<std::vector<std::string>>::Failure(
        "missing array field: " + std::string(key));
  }
  if (!value->is_array()) {
    return common::Result<std::vector<std::string>>::Failure(
        "field is not an array: " + std::string(key));
  }
  std::vector<std::string> out;
  for (const json::value& item : value->get_array()) {
    if (!item.is_string()) {
      return common::Result<std::vector<std::string>>::Failure(
          std::string(key) + " entries must be strings");
    }
    if (item.as_string().empty()) {
      return common::Result<std::vector<std::string>>::Failure(
          std::string(key) + " entries must not be empty");
    }
    out.emplace_back(item.as_string());
  }
  return common::Result<std::vector<std::string>>::Success(std::move(out));
}

bool IsNotFoundMutationCode(std::string_view code) {
  return code == "task_not_found" || code == "lease_not_found" ||
         code == "gate_not_found" || code == "checkpoint_not_found";
}

bool IsValidResourceName(std::string_view value) {
  if (value.empty() || value.front() == '.') {
    return false;
  }
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '.' || c == '_' ||
          c == '-')) {
      return false;
    }
  }
  return true;
}

bool ParsePositiveId(std::string_view text, std::int64_t* id) {
  if (text.empty()) {
    return false;
  }
  std::int64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc() || ptr != text.data() + text.size() || value < 1) {
    return false;
  }
  *id = value;
  return true;
}

std::string_view MatchIdPath(std::string_view path, std::string_view prefix,
                             std::string_view suffix) {
  if (!path.starts_with(prefix) || !path.ends_with(suffix) ||
      path.size() <= prefix.size() + suffix.size()) {
    return {};
  }
  return path.substr(prefix.size(),
                     path.size() - prefix.size() - suffix.size());
}

http::response<http::string_body> MakeMutationFailureResponse(
    std::string_view code, std::string_view message,
    const http::request<http::string_body>& request,
    std::string_view log_context) {
  if (code.empty()) {
    LOG(ERROR) << log_context << ": " << message;
    return MakeErrorResponse(http::status::internal_server_error,
                             "store_error", log_context, request);
  }
  if (IsNotFoundMutationCode(code)) {
    return MakeErrorResponse(http::status::not_found, "not_found", message,
                             request);
  }
  if (code == "invalid_state" || code == "gate_expired") {
    return MakeErrorResponse(http::status::conflict, code, message, request);
  }
  return MakeErrorResponse(http::status::bad_request, code, message, request);
}

http::response<http::string_body> MakeCheckpointFailureResponse(
    std::string_view code, std::string_view message,
    const http::request<http::string_body>& request,
    std::string_view log_context) {
  if (code.empty() || IsNotFoundMutationCode(code) ||
      code == "invalid_state" || code == "gate_expired") {
    return MakeMutationFailureResponse(code, message, request, log_context);
  }
  if (code == "store_error" || code == "spool_error") {
    LOG(ERROR) << log_context << ": " << message;
    return MakeErrorResponse(http::status::internal_server_error,
                             "store_error", log_context, request);
  }
  if (code == "invalid_checkpoint" || code == "invalid_checkpoint_export" ||
      code == "invalid_checkpoint_import") {
    return MakeErrorResponse(http::status::bad_gateway,
                             "invalid_worker_response", message, request);
  }
  if (code == "session_unavailable" || code == "worker_offline") {
    return MakeErrorResponse(http::status::conflict, code, message, request);
  }
  if (code == "worker_timeout") {
    return MakeErrorResponse(http::status::gateway_timeout, code, message,
                             request);
  }
  if (code == "worker_busy") {
    return MakeErrorResponse(http::status::service_unavailable, code, message,
                             request);
  }
  if (code == "invalid_worker_response") {
    return MakeErrorResponse(http::status::bad_gateway, code, message,
                             request);
  }
  return MakeErrorResponse(http::status::bad_request, code, message, request);
}

http::response<http::string_body> MakeManagedSessionFailureResponse(
    std::string_view code, std::string_view message,
    const http::request<http::string_body>& request,
    std::string_view log_context) {
  if (code.empty() || code == "store_error") {
    LOG(ERROR) << log_context << ": " << message;
    return MakeErrorResponse(http::status::internal_server_error,
                             "store_error", log_context, request);
  }
  if (code == "session_not_found" || code == "machine_not_found" ||
      code == "history_not_found") {
    return MakeErrorResponse(http::status::not_found, code, message, request);
  }
  if (code == "invalid_state" || code == "session_busy" ||
      code == "machine_offline" || code == "worker_offline" ||
      code == "session_lost" || code == "history_session_active" ||
      code == protocol::kCapabilityNotSupported) {
    return MakeErrorResponse(http::status::conflict, code, message, request);
  }
  if (code == "worker_timeout") {
    return MakeErrorResponse(http::status::gateway_timeout, code, message,
                             request);
  }
  if (code == "worker_busy" || code == "history_unavailable") {
    return MakeErrorResponse(http::status::service_unavailable, code, message,
                             request);
  }
  if (code == "invalid_worker_response") {
    return MakeErrorResponse(http::status::bad_gateway, code, message,
                             request);
  }
  return MakeErrorResponse(http::status::bad_request, code, message, request);
}

http::response<http::string_body> MakeWorkspaceFailureResponse(
    std::string_view code, std::string_view message,
    const http::request<http::string_body>& request,
    std::string_view log_context,
    const json::object* extra = nullptr) {
  if (code.empty() || code == "store_error") {
    LOG(ERROR) << log_context << ": " << message;
    code = "store_error";
    message = log_context;
  }
  http::status status = http::status::bad_request;
  if (code == "store_error") {
    status = http::status::internal_server_error;
  } else if (code == "history_not_found") {
    status = http::status::not_found;
  } else if (code == "history_unavailable") {
    status = http::status::service_unavailable;
  } else if (code == "session_not_found" || code == "workspace_not_found") {
    status = http::status::not_found;
  } else if (code == "workspace_busy" || code == "workspace_not_ready" ||
             code == "invalid_state" || code == "session_busy" ||
             code == "worker_offline" || code == "machine_offline" ||
             code == protocol::kCapabilityNotSupported) {
    status = http::status::conflict;
  } else if (code == "worker_timeout") {
    status = http::status::gateway_timeout;
  } else if (code == "worker_busy") {
    status = http::status::service_unavailable;
  } else if (code == "invalid_worker_response") {
    status = http::status::bad_gateway;
  } else if (code == "file_too_large") {
    status = http::status::payload_too_large;
  } else if (code == "binary_file") {
    status = http::status::unprocessable_entity;
  }
  if (extra == nullptr) {
    return MakeErrorResponse(status, code, message, request);
  }
  json::object body = *extra;
  body["error"] = code;
  body["message"] = message;
  return MakeJsonResponse(status, json::value(std::move(body)), request);
}

std::string UrlDecode(std::string_view text);

struct WorkspaceQueryParams {
  std::string path;
  int depth = 1;
  int limit = 200;
};

struct PiWebHistoryQueryParams {
  std::string machine_id;
  int offset = 0;
  int limit = 0;
  std::int64_t before_offset = 0;
};

common::Result<PiWebHistoryQueryParams> ParsePiWebHistoryQuery(
    std::string_view query, int default_limit, int max_limit) {
  PiWebHistoryQueryParams params;
  params.limit = default_limit;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view part =
        query.substr(pos, amp == std::string_view::npos
                              ? std::string_view::npos
                              : amp - pos);
    pos = amp == std::string_view::npos ? query.size() : amp + 1;
    if (part.empty()) {
      continue;
    }
    const std::size_t equals = part.find('=');
    const std::string key = UrlDecode(part.substr(0, equals));
    const std::string value =
        equals == std::string_view::npos
            ? std::string()
            : UrlDecode(part.substr(equals + 1));
    if (key == "machine_id") {
      params.machine_id = value;
    } else if (key == "offset") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 0) {
        return common::Result<PiWebHistoryQueryParams>::Failure(
            "invalid offset");
      }
      params.offset = parsed;
    } else if (key == "limit") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1 || parsed > max_limit) {
        return common::Result<PiWebHistoryQueryParams>::Failure(
            "invalid limit");
      }
      params.limit = parsed;
    } else if (key == "before_offset") {
      if (value.empty()) {
        return common::Result<PiWebHistoryQueryParams>::Failure(
            "invalid before_offset");
      }
      std::int64_t parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 0) {
        return common::Result<PiWebHistoryQueryParams>::Failure(
            "invalid before_offset");
      }
      params.before_offset = parsed;
    }
  }
  if (!IsValidResourceName(params.machine_id)) {
    return common::Result<PiWebHistoryQueryParams>::Failure(
        "machine_id is required");
  }
  return common::Result<PiWebHistoryQueryParams>::Success(
      std::move(params));
}

common::Result<WorkspaceQueryParams> ParseWorkspaceQuery(
    std::string_view query) {
  WorkspaceQueryParams params;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view part =
        query.substr(pos, amp == std::string_view::npos
                              ? std::string_view::npos
                              : amp - pos);
    pos = amp == std::string_view::npos ? query.size() : amp + 1;
    if (part.empty()) {
      continue;
    }
    const std::size_t equals = part.find('=');
    const std::string key = UrlDecode(part.substr(0, equals));
    const std::string value =
        equals == std::string_view::npos
            ? std::string()
            : UrlDecode(part.substr(equals + 1));
    if (key == "path") {
      params.path = value;
    } else if (key == "depth") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1 || parsed > protocol::kMaxWorkspaceTreeDepth) {
        return common::Result<WorkspaceQueryParams>::Failure(
            "invalid depth");
      }
      params.depth = parsed;
    } else if (key == "limit") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1 || parsed > protocol::kMaxWorkspaceTreeEntries) {
        return common::Result<WorkspaceQueryParams>::Failure(
            "invalid limit");
      }
      params.limit = parsed;
    }
  }
  if (params.path.size() > protocol::kMaxWorkspacePathBytes) {
    return common::Result<WorkspaceQueryParams>::Failure("path is too long");
  }
  return common::Result<WorkspaceQueryParams>::Success(std::move(params));
}

http::response<http::string_body> MakeForgeFailureResponse(
    std::string_view code, std::string_view message,
    const http::request<http::string_body>& request,
    std::string_view log_context) {
  if (code.empty() || code == "store_error") {
    LOG(ERROR) << log_context << ": " << message;
    return MakeErrorResponse(http::status::internal_server_error,
                             "store_error", log_context, request);
  }
  if (code == "task_not_found" || code == "pull_request_not_found") {
    return MakeErrorResponse(http::status::not_found, "not_found",
                             message.empty() ? "not found" : message,
                             request);
  }
  if (code == "forge_not_found") {
    return MakeErrorResponse(http::status::not_found, code, message,
                             request);
  }
  if (code == "forge_not_configured" || code == "pull_request_exists" ||
      code == "invalid_state" || code == "forge_rejected") {
    return MakeErrorResponse(http::status::conflict, code, message, request);
  }
  if (code == "forge_timeout") {
    return MakeErrorResponse(http::status::gateway_timeout, code, message,
                             request);
  }
  if (code == "forge_unauthorized" || code == "forge_unavailable" ||
      code == "invalid_forge_response") {
    return MakeErrorResponse(http::status::bad_gateway, code, message,
                             request);
  }
  return MakeErrorResponse(http::status::bad_request, code, message, request);
}

const ForgeRepoConfig* FindForgeRepo(const ForgeConfig& forge,
                                     std::string_view name) {
  for (const ForgeRepoConfig& repo : forge.repos) {
    if (repo.name == name) {
      return &repo;
    }
  }
  return nullptr;
}

std::string ExtractCookie(const http::request<http::string_body>& request,
                          std::string_view name) {
  const auto it = request.find(http::field::cookie);
  if (it == request.end()) {
    return {};
  }
  std::string_view header = it->value();
  while (!header.empty()) {
    const std::size_t semicolon = header.find(';');
    std::string_view part = header.substr(0, semicolon);
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
      part.remove_prefix(1);
    }
    if (part.size() > name.size() &&
        part.substr(0, name.size()) == name && part[name.size()] == '=') {
      return std::string(part.substr(name.size() + 1));
    }
    if (semicolon == std::string_view::npos) {
      break;
    }
    header.remove_prefix(semicolon + 1);
  }
  return {};
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::string UrlDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c == '%' && i + 2 < text.size()) {
      const int high = HexValue(text[i + 1]);
      const int low = HexValue(text[i + 2]);
      if (high >= 0 && low >= 0) {
        out.push_back(static_cast<char>((high << 4) | low));
        i += 2;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

struct QueryParams {
  int limit = kDefaultEventLimit;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::int64_t after_seq = 0;
  std::string q;
};

common::Result<QueryParams> ParseQueryParams(std::string_view query) {
  QueryParams params;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view part =
        query.substr(pos, amp == std::string_view::npos
                              ? std::string_view::npos
                              : amp - pos);
    pos = amp == std::string_view::npos ? query.size() : amp + 1;
    if (part.empty()) {
      continue;
    }
    const std::size_t equals = part.find('=');
    const std::string key = UrlDecode(part.substr(0, equals));
    const std::string value =
        equals == std::string_view::npos
            ? std::string()
            : UrlDecode(part.substr(equals + 1));
    if (key == "limit") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1) {
        return common::Result<QueryParams>::Failure("invalid limit");
      }
      params.limit = std::min(parsed, kMaxEventLimit);
    } else if (key == "task_id") {
      std::int64_t parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1) {
        return common::Result<QueryParams>::Failure("invalid task_id");
      }
      params.task_id = parsed;
    } else if (key == "after_seq") {
      if (value.empty()) {
        return common::Result<QueryParams>::Failure("invalid after_seq");
      }
      std::int64_t parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 0) {
        return common::Result<QueryParams>::Failure("invalid after_seq");
      }
      params.after_seq = parsed;
    } else if (key == "machine_id") {
      params.machine_id = value;
    } else if (key == "session_id") {
      params.session_id = value;
    } else if (key == "q") {
      params.q = value;
    }
  }
  return common::Result<QueryParams>::Success(std::move(params));
}

// In-memory browser sessions for the single operator identity. Restarting the
// hub invalidates browser logins; that is intentional for this "toy" scope.
class CookieSessions {
 public:
  std::string Create() {
    std::string token = common::RandomHex(32);
    if (token.empty()) {
      return {};
    }
    const std::int64_t expiry_ms = common::NowMillis() + kSessionTtlMs;
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeExpiredLocked(common::NowMillis());
    sessions_[token] = expiry_ms;
    return token;
  }

  bool Validate(std::string_view token) {
    if (token.empty()) {
      return false;
    }
    const std::int64_t now_ms = common::NowMillis();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(std::string(token));
    if (it == sessions_.end()) {
      return false;
    }
    if (it->second <= now_ms) {
      sessions_.erase(it);
      return false;
    }
    return true;
  }

 private:
  void PurgeExpiredLocked(std::int64_t now_ms) {
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      if (it->second <= now_ms) {
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::mutex mutex_;
  std::unordered_map<std::string, std::int64_t> sessions_;
};

struct Subscriber {
  std::function<void(const std::string&)> deliver;
};

// Fans WebUI notifications out to authenticated browser connections. Holds
// only weak references so a closed tab is collected on the next broadcast.
class Broadcaster {
 public:
  void Subscribe(const std::shared_ptr<Subscriber>& subscriber) {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.push_back(subscriber);
  }

  void Broadcast(const std::string& frame) {
    std::vector<std::shared_ptr<Subscriber>> live;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = subscribers_.begin();
      while (it != subscribers_.end()) {
        if (auto subscriber = it->lock()) {
          live.push_back(std::move(subscriber));
          ++it;
        } else {
          it = subscribers_.erase(it);
        }
      }
    }
    for (const auto& subscriber : live) {
      if (subscriber->deliver) {
        subscriber->deliver(frame);
      }
    }
  }

  void NotifyTask(std::int64_t task_id) {
    Broadcast(protocol::BuildTaskNotification(task_id));
  }

  void NotifyLease(std::int64_t lease_id) {
    Broadcast(protocol::BuildLeaseNotification(lease_id));
  }

  void NotifyGate(std::int64_t gate_id) {
    Broadcast(protocol::BuildGateNotification(gate_id));
  }

  void NotifyCheckpoint(std::int64_t checkpoint_id) {
    Broadcast(protocol::BuildCheckpointNotification(checkpoint_id));
  }

  void NotifyAlert(std::int64_t alert_id) {
    Broadcast(protocol::BuildAlertNotification(alert_id));
  }

  void NotifyAgentMessage(std::int64_t message_id) {
    Broadcast(protocol::BuildAgentMessageNotification(message_id));
  }

  void NotifyManagedSession(std::string_view session_id) {
    Broadcast(protocol::BuildManagedSessionNotification(session_id));
  }

  void NotifySessionItem(const std::string& session_id,
                         const protocol::SessionItem& item) {
    Broadcast(protocol::BuildSessionItemNotification(session_id, item));
  }

  void NotifySessionDelta(const protocol::SessionDelta& delta) {
    Broadcast(protocol::BuildSessionDelta(delta));
  }

 private:
  std::mutex mutex_;
  std::vector<std::weak_ptr<Subscriber>> subscribers_;
};

// Type-erased WebSocket layer so plain and TLS connections share the
// same lifecycle code.
class WsStream {
 public:
  virtual ~WsStream() = default;

  virtual asio::awaitable<ErrorCode> Accept(
      const http::request<http::string_body>& request) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncRead(
      beast::flat_buffer& buffer) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncWrite(
      asio::const_buffer buffer) = 0;
  virtual bool GotText() const = 0;
  virtual tcp::socket& LowestSocket() = 0;
};

template <typename Layer>
class WsStreamImpl final : public WsStream {
 public:
  explicit WsStreamImpl(websocket::stream<Layer> ws)
      : ws_(std::move(ws)) {}

  asio::awaitable<ErrorCode> Accept(
      const http::request<http::string_body>& request) override {
    ws_.set_option(
        websocket::stream_base::timeout::suggested(beast::role_type::server));
    auto [ec] = co_await ws_.async_accept(
        request, asio::as_tuple(asio::use_awaitable));
    if (!ec) {
      ws_.text(true);
      beast::get_lowest_layer(ws_.next_layer()).expires_never();
    }
    co_return ec;
  }

  asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncRead(
      beast::flat_buffer& buffer) override {
    auto [ec, bytes] = co_await ws_.async_read(
        buffer, asio::as_tuple(asio::use_awaitable));
    co_return std::make_tuple(ec, bytes);
  }

  asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncWrite(
      asio::const_buffer buffer) override {
    auto [ec, bytes] = co_await ws_.async_write(
        buffer, asio::as_tuple(asio::use_awaitable));
    co_return std::make_tuple(ec, bytes);
  }

  bool GotText() const override { return ws_.got_text(); }

  tcp::socket& LowestSocket() override {
    return beast::get_lowest_layer(ws_.next_layer()).socket();
  }

 private:
  websocket::stream<Layer> ws_;
};

// Shared lifecycle for worker and browser WebSocket connections: outbound
// queue bounded by kMaxOutgoingFrames, wake timer, sender pump, receiver loop
// and idempotent close. All state is touched only on `executor`.
class WsConnectionBase : public std::enable_shared_from_this<WsConnectionBase> {
 public:
  WsConnectionBase(std::shared_ptr<WsStream> ws_in, Executor ex)
      : ws(std::move(ws_in)), executor(std::move(ex)), wake(executor) {}
  virtual ~WsConnectionBase() = default;

  // Must run on `executor`.
  void PushFrame(std::string frame) {
    if (closing) {
      return;
    }
    if (outgoing.size() >= kMaxOutgoingFrames) {
      Shutdown();
      return;
    }
    outgoing.push_back(std::move(frame));
    wake.cancel();
  }

  // Must run on `executor`. Lets already queued frames flush, then closes.
  void RequestCloseAfterFlush() {
    if (closing) {
      return;
    }
    closing = true;
    wake.cancel();
  }

  // Must run on `executor`. Cancels timers, drops queued frames and closes the
  // socket immediately.
  void Shutdown() {
    closing = true;
    outgoing.clear();
    wake.cancel();
    CloseSocket();
  }

  void CloseFromReceiver() { Shutdown(); }

  // Must run on `executor`.
  void CloseSocket() {
    if (ws == nullptr) {
      return;
    }
    ErrorCode ec;
    tcp::socket& socket = ws->LowestSocket();
    socket.shutdown(tcp::socket::shutdown_send, ec);
    socket.close(ec);
  }

  asio::awaitable<void> SenderLoop() {
    auto self = shared_from_this();
    for (;;) {
      if (!self->outgoing.empty()) {
        std::string frame = std::move(self->outgoing.front());
        self->outgoing.pop_front();
        auto [ec, bytes] = co_await self->ws->AsyncWrite(
            asio::buffer(frame));
        (void)bytes;
        if (ec) {
          break;
        }
        continue;
      }
      if (self->closing) {
        break;
      }
      self->wake.expires_at(std::chrono::steady_clock::time_point::max());
      auto [ec] =
          co_await self->wake.async_wait(asio::as_tuple(asio::use_awaitable));
      if (ec && ec != asio::error::operation_aborted) {
        break;
      }
    }
    self->CloseFromReceiver();
  }

  asio::awaitable<void> ReceiverLoop() {
    auto self = shared_from_this();
    beast::flat_buffer buffer;
    for (;;) {
      auto [ec, bytes] = co_await self->ws->AsyncRead(buffer);
      (void)bytes;
      if (ec) {
        if (ec != websocket::error::closed &&
            ec != asio::error::operation_aborted) {
          LOG(WARNING) << "websocket read failed: " << ec.message();
        }
        break;
      }
      const bool is_text = self->ws->GotText();
      std::string text = beast::buffers_to_string(buffer.data());
      buffer.consume(buffer.size());
      self->HandleIncoming(text, is_text);
    }
    self->CloseFromReceiver();
  }

  std::shared_ptr<WsStream> ws;
  Executor executor;
  bool closing = false;
  std::deque<std::string> outgoing;
  asio::steady_timer wake;

 protected:
  virtual void HandleIncoming(std::string_view /*text*/, bool /*is_text*/) {}
};

using WorkerRequestCompletion =
    std::function<void(common::Result<boost::json::object>)>;

// One worker WebSocket connection. Store completions hop back to `executor`.
struct WorkerConnection : public WsConnectionBase {
  Store* store;
  std::shared_ptr<Broadcaster> broadcaster;
  std::string machine_id;
  std::string connection_id;
  common::Sha256Digest token_hash;
  bool registered = false;
  std::atomic<bool> ready_for_pushes{false};
  std::map<std::string, WorkerRequestCompletion> pending_requests;
  std::function<void(const std::string&, const std::string&)>
      push_to_machine;

  WorkerConnection(
      std::shared_ptr<WsStream> ws_in, Executor ex, Store* store_in,
      std::shared_ptr<Broadcaster> broadcaster_in, std::string machine_id_in,
      std::string connection_id_in,
      common::Sha256Digest token_hash_in,
      std::function<void(const std::string&, const std::string&)>
          push_to_machine_in = {})
      : WsConnectionBase(std::move(ws_in), std::move(ex)),
        store(store_in),
        broadcaster(std::move(broadcaster_in)),
        machine_id(std::move(machine_id_in)),
        connection_id(std::move(connection_id_in)),
        token_hash(std::move(token_hash_in)),
        push_to_machine(std::move(push_to_machine_in)) {}

  void SendError(std::string_view code, std::string_view message,
                 std::string_view correlation_id = {}) {
    LOG(WARNING) << "worker protocol error: machine_id=" << machine_id
                 << " code=" << code << " message=" << message;
    PushFrame(protocol::BuildError(code, message, correlation_id));
  }

  void HandleIncoming(std::string_view text, bool is_text) override {
    if (!is_text) {
      SendError("binary_not_supported", "worker frames must be text");
      return;
    }
    HandleFrame(text);
  }

  void SendRequest(std::string correlation_id, std::string frame,
                   WorkerRequestCompletion complete) {
    if (closing || !registered || !ready_for_pushes.load()) {
      if (complete) {
        complete(common::Result<boost::json::object>::Failure(
            "worker_offline", "worker is not connected"));
      }
      return;
    }
    if (pending_requests.size() >= 32) {
      if (complete) {
        complete(common::Result<boost::json::object>::Failure(
            "worker_busy", "too many outstanding hub requests"));
      }
      return;
    }
    pending_requests[std::move(correlation_id)] = std::move(complete);
    PushFrame(std::move(frame));
  }

  void CancelRequest(const std::string& correlation_id) {
    pending_requests.erase(correlation_id);
  }

  void FailPendingRequests() {
    auto pending = std::move(pending_requests);
    pending_requests.clear();
    for (auto& [correlation_id, complete] : pending) {
      (void)correlation_id;
      if (complete) {
        complete(common::Result<boost::json::object>::Failure(
            "worker_offline", "worker disconnected"));
      }
    }
  }

  void HandleFrame(std::string_view text) {
    auto parsed = protocol::ParseJson(text);
    if (!parsed.ok()) {
      SendError("bad_json", parsed.error());
      return;
    }
    json::value value = std::move(parsed).TakeValue();
    auto type_result = protocol::GetMessageType(value);
    if (!type_result.ok()) {
      SendError("invalid_message", type_result.error());
      return;
    }
    const json::object& object = value.as_object();
    auto correlation_result = protocol::GetCorrelationId(object);
    if (!correlation_result.ok()) {
      SendError("invalid_correlation_id", correlation_result.error());
      return;
    }
    const std::string_view type = type_result.value();
    const std::string& correlation_id = correlation_result.value();
    if (type == protocol::message_type::kCheckpointExported ||
        type == protocol::message_type::kCheckpointImported ||
        type == protocol::message_type::kManagedSessionCreated ||
        type == protocol::message_type::kManagedSessionPromptAccepted ||
        type == protocol::message_type::kManagedSessionCancelAccepted ||
        type == protocol::message_type::kManagedSessionClosed ||
        type == protocol::message_type::kWorkspaceListed ||
        type == protocol::message_type::kWorkspaceReadResult ||
        type == protocol::message_type::kWorkspaceGitStatusResult ||
        type == protocol::message_type::kWorkspaceGitDiffResult ||
        type == protocol::message_type::kWorkspaceRemoved ||
        type == protocol::message_type::kPiWebHistoryListed ||
        type == protocol::message_type::kPiWebHistoryReadResult) {
      if (!RequireRegistered(type, correlation_id)) {
        return;
      }
      if (correlation_id.empty()) {
        SendError("invalid_response",
                  "worker response requires correlation_id");
        return;
      }
      auto pending = pending_requests.find(correlation_id);
      if (pending == pending_requests.end()) {
        LOG(WARNING) << "worker response for unknown correlation_id="
                     << correlation_id << " type=" << type;
        return;
      }
      auto complete = std::move(pending->second);
      pending_requests.erase(pending);
      if (complete) {
        complete(common::Result<boost::json::object>::Success(object));
      }
      return;
    }
    if (type == protocol::message_type::kHello) {
      HandleHello(object, correlation_id);
    } else if (type == protocol::message_type::kHeartbeat) {
      HandleHeartbeat(object, correlation_id);
    } else if (type == protocol::message_type::kEvents) {
      HandleEvents(object, correlation_id);
    } else if (type == protocol::message_type::kError) {
      HandleWorkerError(object, correlation_id);
    } else if (type == protocol::message_type::kTaskClaim) {
      HandleTaskClaim(object, correlation_id);
    } else if (type == protocol::message_type::kTaskUpdate) {
      HandleTaskUpdate(object, correlation_id);
    } else if (type == protocol::message_type::kLeaseAcquire) {
      HandleLeaseAcquire(object, correlation_id);
    } else if (type == protocol::message_type::kLeaseRenew) {
      HandleLeaseRenew(object, correlation_id);
    } else if (type == protocol::message_type::kLeaseRelease) {
      HandleLeaseRelease(object, correlation_id);
    } else if (type == protocol::message_type::kGateRequest) {
      HandleGateRequest(object, correlation_id);
    } else if (type == protocol::message_type::kSessionItemUpsert) {
      HandleSessionItemUpsert(object, correlation_id);
    } else if (type == protocol::message_type::kSessionDelta) {
      HandleSessionDelta(object, correlation_id);
    } else if (type == protocol::message_type::kSessionTurnCompleted) {
      HandleSessionTurnCompleted(object, correlation_id);
    } else if (type == protocol::message_type::kSessionLost) {
      HandleSessionLost(object, correlation_id);
    } else if (type == protocol::message_type::kPermissionRequest) {
      HandlePermissionRequest(object, correlation_id);
    } else if (type == protocol::message_type::kAttachSession) {
      HandleAttachSession(object, correlation_id);
    } else if (type == protocol::message_type::kAgentMessageSend) {
      HandleAgentMessageSend(object, correlation_id);
    } else if (type == protocol::message_type::kAgentInboxFetch) {
      HandleAgentInboxFetch(object, correlation_id);
    } else if (type == protocol::message_type::kAgentMessageConsume) {
      HandleAgentMessageConsume(object, correlation_id);
    } else {
      SendError("unknown_type",
                "unsupported message type: " + std::string(type),
                correlation_id);
    }
  }

  void HandleHello(const json::object& object,
                   std::string_view correlation_id) {
    if (registered) {
      SendError("unexpected_message", "hello already received",
                correlation_id);
      return;
    }
    auto parsed = protocol::ParseHello(object);
    if (!parsed.ok()) {
      SendError("invalid_hello", parsed.error(), correlation_id);
      return;
    }
    protocol::Hello hello = std::move(parsed).TakeValue();
    if (hello.protocol_version != protocol::kProtocolVersion) {
      SendError("unsupported_version",
                "hub requires protocol version " +
                    std::to_string(protocol::kProtocolVersion),
                correlation_id);
      RequestCloseAfterFlush();
      return;
    }
    if (hello.machine_id != machine_id) {
      SendError("machine_mismatch",
                "hello machine_id does not match the token", correlation_id);
      RequestCloseAfterFlush();
      return;
    }
    registered = true;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->UpsertMachine(
        hello, token_hash,
        [self, hello, correlation = std::move(correlation)](ErrorCode ec) {
          asio::post(self->executor, [self, ec, hello,
                                      correlation]() {
            if (ec) {
              if (ec == boost::system::errc::make_error_code(
                            boost::system::errc::permission_denied)) {
                self->SendError("machine_revoked",
                                "machine token has been revoked",
                                correlation);
                self->RequestCloseAfterFlush();
              } else {
                self->SendError("store_error", "failed to register machine",
                                correlation);
              }
              return;
            }
            self->PushFrame(
                protocol::BuildWelcome(self->machine_id, correlation));
            self->ready_for_pushes.store(true);
            if (self->broadcaster != nullptr) {
              self->broadcaster->Broadcast(
                  protocol::BuildMachineNotification(self->machine_id));
            }
            self->store->PendingAgentMessagesForMachineAsync(
                self->machine_id,
                [self](common::Result<std::vector<protocol::AgentMessage>>
                           result) {
                  if (!result.ok()) {
                    LOG(WARNING)
                        << "failed to load pending agent messages: "
                        << result.error();
                    return;
                  }
                  asio::post(
                      self->executor,
                      [self, result = std::move(result)]() {
                        if (!result.ok()) {
                          return;
                        }
                        for (const protocol::AgentMessage& message :
                             result.value()) {
                          self->PushFrame(protocol::BuildAgentMessage(
                              protocol::AgentMessageToJson(message)));
                        }
                      });
                });
          });
        });
  }

  bool RequireRegistered(std::string_view type,
                         std::string_view correlation_id) {
    if (registered) {
      return true;
    }
    SendError("not_registered",
              "hello required before " + std::string(type), correlation_id);
    return false;
  }

  template <typename T>
  void HandleStoreError(const common::Result<T>& result,
                        std::string_view fallback_message,
                        std::string_view correlation_id) {
    if (result.error_code().empty()) {
      LOG(ERROR) << fallback_message << ": " << result.error();
      SendError("store_error", fallback_message, correlation_id);
      return;
    }
    SendError(result.error_code(), result.error(), correlation_id);
  }

  void HandleTaskClaim(const json::object& object,
                       std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kTaskClaim,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseTaskClaim(object);
    if (!parsed.ok()) {
      SendError("invalid_task", parsed.error(), correlation_id);
      return;
    }
    protocol::TaskClaimRequest request = std::move(parsed).TakeValue();
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->ClaimTaskAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation)](
            common::Result<TaskRecord> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation]() {
                if (!result.ok()) {
                  self->HandleStoreError(result, "failed to claim task",
                                         correlation);
                  return;
                }
                const TaskRecord& task = result.value();
                self->PushFrame(protocol::BuildTaskClaimed(
                    TaskToJson(task), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyTask(task.id);
                }
                LOG(INFO) << "task claimed: task_id=" << task.id
                          << " machine_id=" << self->machine_id;
              });
        });
  }

  void HandleTaskUpdate(const json::object& object,
                        std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kTaskUpdate,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseTaskUpdate(object);
    if (!parsed.ok()) {
      SendError("invalid_task", parsed.error(), correlation_id);
      return;
    }
    protocol::TaskUpdateRequest request = std::move(parsed).TakeValue();
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->UpdateTaskStateAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation)](
            common::Result<TaskUpdateResult> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation]() {
                if (!result.ok()) {
                  self->HandleStoreError(result, "failed to update task",
                                         correlation);
                  return;
                }
                const TaskUpdateResult& update = result.value();
                self->PushFrame(protocol::BuildTaskUpdated(
                    TaskToJson(update.task), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyTask(update.task.id);
                  for (const LeaseRecord& lease : update.released_leases) {
                    self->broadcaster->NotifyLease(lease.id);
                  }
                }
                LOG(INFO) << "task updated: task_id=" << update.task.id
                          << " state=" << update.task.state;
              });
        });
  }

  void HandleLeaseAcquire(const json::object& object,
                          std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kLeaseAcquire,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseLeaseAcquire(object);
    if (!parsed.ok()) {
      SendError("invalid_lease", parsed.error(), correlation_id);
      return;
    }
    protocol::LeaseAcquireRequest request = std::move(parsed).TakeValue();
    const std::int64_t task_id = request.task_id;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->AcquireLeaseAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation), task_id](
            common::Result<LeaseRecord> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation, task_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(result, "failed to acquire lease",
                                         correlation);
                  return;
                }
                const LeaseRecord& lease = result.value();
                self->PushFrame(protocol::BuildLeaseGranted(
                    LeaseToJson(lease), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyLease(lease.id);
                }
                LOG(INFO) << "lease granted: lease_id=" << lease.id
                          << " task_id=" << task_id
                          << " holder=" << lease.holder_machine;
              });
        });
  }

  void HandleLeaseRenew(const json::object& object,
                        std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kLeaseRenew,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseLeaseRenew(object);
    if (!parsed.ok()) {
      SendError("invalid_lease", parsed.error(), correlation_id);
      return;
    }
    protocol::LeaseRenewRequest request = std::move(parsed).TakeValue();
    const std::int64_t lease_id = request.lease_id;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->RenewLeaseAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation), lease_id](
            common::Result<LeaseRecord> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation, lease_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(result, "failed to renew lease",
                                         correlation);
                  return;
                }
                const LeaseRecord& lease = result.value();
                self->PushFrame(protocol::BuildLeaseRenewed(
                    LeaseToJson(lease), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyLease(lease.id);
                }
                LOG(INFO) << "lease renewed: lease_id=" << lease_id
                          << " task_id=" << lease.task_id;
              });
        });
  }

  void HandleLeaseRelease(const json::object& object,
                          std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kLeaseRelease,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseLeaseRelease(object);
    if (!parsed.ok()) {
      SendError("invalid_lease", parsed.error(), correlation_id);
      return;
    }
    protocol::LeaseReleaseRequest request = std::move(parsed).TakeValue();
    const std::int64_t lease_id = request.lease_id;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->ReleaseLeaseAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation), lease_id](
            common::Result<LeaseRecord> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation, lease_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(result, "failed to release lease",
                                         correlation);
                  return;
                }
                const LeaseRecord& lease = result.value();
                self->PushFrame(protocol::BuildLeaseReleased(
                    LeaseToJson(lease), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyLease(lease.id);
                }
                LOG(INFO) << "lease released: lease_id=" << lease_id
                          << " task_id=" << lease.task_id;
              });
        });
  }

  void HandleAttachSession(const json::object& object,
                           std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kAttachSession,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseAttachSession(object);
    if (!parsed.ok()) {
      SendError("invalid_request", parsed.error(), correlation_id);
      return;
    }
    protocol::AttachSessionRequest request = std::move(parsed).TakeValue();
    const std::string session_id = request.session_id;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->AttachTaskAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation), session_id](
            common::Result<TaskRecord> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation,
               session_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(result,
                                         "failed to attach session",
                                         correlation);
                  return;
                }
                const TaskRecord& task = result.value();
                self->PushFrame(protocol::BuildSessionAttached(
                    TaskToJson(task), session_id, correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyTask(task.id);
                }
                LOG(INFO) << "session attached: task_id=" << task.id
                          << " machine_id=" << self->machine_id
                          << " session_id=" << session_id;
              });
        });
  }

  void HandleAgentMessageSend(const json::object& object,
                              std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kAgentMessageSend,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseAgentMessageSend(object);
    if (!parsed.ok()) {
      SendError("invalid_message", parsed.error(), correlation_id);
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->SendAgentMessageAsync(
        machine_id, std::move(parsed).TakeValue(),
        [self, correlation = std::move(correlation)](
            common::Result<protocol::AgentMessage> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to send agent message", correlation);
                  return;
                }
                const protocol::AgentMessage& message = result.value();
                const boost::json::object message_json =
                    protocol::AgentMessageToJson(message);
                self->PushFrame(protocol::BuildAgentMessageSent(
                    message_json, correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyAgentMessage(message.id);
                }
                if (self->push_to_machine) {
                  self->push_to_machine(
                      message.to_machine_id,
                      protocol::BuildAgentMessage(message_json));
                }
                LOG(INFO) << "agent message queued: message_id=" << message.id
                          << " from_machine_id=" << message.from_machine_id
                          << " to_machine_id=" << message.to_machine_id;
              });
        });
  }

  void HandleAgentInboxFetch(const json::object& object,
                             std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kAgentInboxFetch,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseAgentInboxFetch(object);
    if (!parsed.ok()) {
      SendError("invalid_message", parsed.error(), correlation_id);
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    const std::string session_id = parsed.value().session_id;
    store->ListAgentInboxAsync(
        machine_id, session_id,
        [self, correlation = std::move(correlation), session_id](
            common::Result<std::vector<protocol::AgentMessage>> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation, session_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to load agent inbox", correlation);
                  return;
                }
                protocol::AgentInbox inbox;
                inbox.session_id = session_id;
                inbox.messages = result.value();
                self->PushFrame(
                    protocol::BuildAgentInbox(inbox, correlation));
              });
        });
  }

  void HandleAgentMessageConsume(const json::object& object,
                                 std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kAgentMessageConsume,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseAgentMessageConsume(object);
    if (!parsed.ok()) {
      SendError("invalid_message", parsed.error(), correlation_id);
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    const std::string session_id = parsed.value().session_id;
    const std::int64_t message_id = parsed.value().message_id;
    store->ConsumeAgentMessageAsync(
        machine_id, session_id, message_id,
        [self, correlation = std::move(correlation)](
            common::Result<protocol::AgentMessage> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to consume agent message",
                      correlation);
                  return;
                }
                const protocol::AgentMessage& message = result.value();
                const boost::json::object message_json =
                    protocol::AgentMessageToJson(message);
                self->PushFrame(protocol::BuildAgentMessageConsumed(
                    message_json, correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyAgentMessage(message.id);
                }
                LOG(INFO) << "agent message consumed: message_id="
                          << message.id
                          << " to_machine_id=" << message.to_machine_id
                          << " to_session_id=" << message.to_session_id;
              });
        });
  }

  void HandleGateRequest(const json::object& object,
                         std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kGateRequest,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseGateRequest(object);
    if (!parsed.ok()) {
      SendError("invalid_gate", parsed.error(), correlation_id);
      return;
    }
    protocol::GateRequest request = std::move(parsed).TakeValue();
    const std::int64_t task_id = request.task_id;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->RequestGateAsync(
        machine_id, std::move(request),
        [self, correlation = std::move(correlation), task_id](
            common::Result<GatePendingResult> result) {
          asio::post(
              self->executor,
              [self, result = std::move(result), correlation, task_id]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to request gate", correlation);
                  return;
                }
                const GatePendingResult& pending = result.value();
                self->PushFrame(protocol::BuildGatePending(
                    GateToJson(pending.gate), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyGate(pending.gate.id);
                  self->broadcaster->NotifyTask(task_id);
                }
                LOG(INFO) << "gate requested: gate_id=" << pending.gate.id
                          << " task_id=" << task_id;
              });
        });
  }

  void HandleSessionItemUpsert(const json::object& object,
                               std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kSessionItemUpsert,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseSessionItemUpsert(object);
    if (!parsed.ok()) {
      SendError("invalid_session_item", parsed.error(), correlation_id);
      return;
    }
    auto upsert =
        std::make_shared<protocol::SessionItemUpsert>(std::move(parsed).TakeValue());
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->UpsertSessionItemAsync(
        machine_id, *upsert,
        [self, upsert, correlation = std::move(correlation)](
            common::Result<protocol::SessionItemAck> result) {
          asio::post(
              self->executor,
              [self, upsert = std::move(upsert), result = std::move(result),
               correlation = std::move(correlation)]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to upsert session item", correlation);
                  return;
                }
                self->PushFrame(protocol::BuildSessionItemAck(
                    result.value(), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifySessionItem(upsert->session_id,
                                                       upsert->item);
                }
              });
        });
  }

  void HandleSessionDelta(const json::object& object,
                          std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kSessionDelta,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseSessionDelta(object);
    if (!parsed.ok()) {
      SendError("invalid_session_delta", parsed.error(), correlation_id);
      return;
    }
    if (broadcaster != nullptr) {
      broadcaster->NotifySessionDelta(parsed.value());
    }
  }

  void HandleSessionTurnCompleted(const json::object& object,
                                  std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kSessionTurnCompleted,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseSessionTurnCompleted(object);
    if (!parsed.ok()) {
      SendError("invalid_turn_completed", parsed.error(), correlation_id);
      return;
    }
    auto completed =
        std::make_shared<protocol::SessionTurnCompleted>(
            std::move(parsed).TakeValue());
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    store->CompleteManagedTurnAsync(
        machine_id, *completed,
        [self, completed](common::Result<ManagedSessionRecord> result) {
          asio::post(
              self->executor,
              [self, completed = std::move(completed),
               result = std::move(result)]() {
                if (!result.ok()) {
                  LOG(WARNING)
                      << "failed to complete managed turn: session_id="
                      << completed->session_id
                      << " turn_id=" << completed->turn_id
                      << " error_code=" << result.error_code()
                      << " error=" << result.error();
                  return;
                }
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyManagedSession(
                      completed->session_id);
                }
              });
        });
  }

  void HandleSessionLost(const json::object& object,
                         std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kSessionLost,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParseSessionLost(object);
    if (!parsed.ok()) {
      SendError("invalid_session_lost", parsed.error(), correlation_id);
      return;
    }
    auto lost = std::make_shared<protocol::SessionLost>(
        std::move(parsed).TakeValue());
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    store->MarkManagedSessionLostAsync(
        machine_id, *lost,
        [self, lost](common::Result<ManagedSessionRecord> result) {
          asio::post(self->executor,
                     [self, lost = std::move(lost),
                      result = std::move(result)]() {
                       if (!result.ok()) {
                         LOG(WARNING)
                             << "failed to mark managed session lost: "
                             << "session_id=" << lost->session_id
                             << " error_code=" << result.error_code()
                             << " error=" << result.error();
                         return;
                       }
                       if (self->broadcaster != nullptr) {
                         self->broadcaster->NotifyManagedSession(
                             lost->session_id);
                       }
                     });
        });
  }

  void HandlePermissionRequest(const json::object& object,
                               std::string_view correlation_id) {
    if (!RequireRegistered(protocol::message_type::kPermissionRequest,
                           correlation_id)) {
      return;
    }
    auto parsed = protocol::ParsePermissionRequest(object);
    if (!parsed.ok()) {
      SendError("invalid_permission_request", parsed.error(),
                correlation_id);
      return;
    }
    auto request = std::make_shared<protocol::PermissionRequest>(
        std::move(parsed).TakeValue());
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->RequestSessionPermissionAsync(
        machine_id, *request,
        [self, request, correlation = std::move(correlation)](
            common::Result<GatePendingResult> result) {
          asio::post(
              self->executor,
              [self, request = std::move(request), result = std::move(result),
               correlation = std::move(correlation)]() {
                if (!result.ok()) {
                  self->HandleStoreError(
                      result, "failed to request permission gate",
                      correlation);
                  return;
                }
                const GatePendingResult& pending = result.value();
                self->PushFrame(protocol::BuildGatePending(
                    GateToJson(pending.gate), correlation));
                if (self->broadcaster != nullptr) {
                  self->broadcaster->NotifyGate(pending.gate.id);
                  self->broadcaster->NotifyManagedSession(
                      request->session_id);
                }
                LOG(INFO) << "permission gate requested: gate_id="
                          << pending.gate.id
                          << " session_id=" << request->session_id;
              });
        });
  }

  void HandleWorkerError(const json::object& object,
                         std::string_view correlation_id) {
    auto error = protocol::ParseError(object);
    if (!error.ok()) {
      SendError("invalid_message", error.error(), correlation_id);
      return;
    }
    LOG(WARNING) << "worker reported error: machine_id=" << machine_id
                 << " code=" << error.value().code
                 << " message=" << error.value().message;
    if (!registered) {
      RequestCloseAfterFlush();
      return;
    }
    if (!correlation_id.empty()) {
      auto pending = pending_requests.find(std::string(correlation_id));
      if (pending != pending_requests.end()) {
        auto complete = std::move(pending->second);
        pending_requests.erase(pending);
        if (complete) {
          complete(common::Result<boost::json::object>::Failure(
              error.value().code, error.value().message));
        }
      }
    }
  }

  void HandleHeartbeat(const json::object& /*object*/,
                       std::string_view correlation_id) {
    if (!registered) {
      SendError("not_registered", "hello required before heartbeat",
                correlation_id);
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->TouchMachine(
        machine_id, common::NowMillis(),
        [self, correlation = std::move(correlation)](ErrorCode ec) {
          if (!ec) {
            return;
          }
          asio::post(self->executor, [self, correlation]() {
            self->SendError("store_error", "failed to record heartbeat",
                            correlation);
          });
        });
  }

  void HandleEvents(const json::object& object,
                    std::string_view correlation_id) {
    if (!registered) {
      SendError("not_registered", "hello required before events",
                correlation_id);
      return;
    }
    auto parsed = protocol::ParseEventBatch(object);
    if (!parsed.ok()) {
      SendError("invalid_events", parsed.error(), correlation_id);
      return;
    }
    protocol::EventBatch batch = std::move(parsed).TakeValue();
    if (batch.events.empty()) {
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->RecordEventBatch(
        machine_id, std::move(batch.events),
        [self, correlation = std::move(correlation)](
            ErrorCode ec, EventBatchResult result) {
          asio::post(
              self->executor,
              [self, ec, result = std::move(result),
               correlation]() mutable {
                if (ec) {
                  self->SendError("store_error", "failed to record events",
                                  correlation);
                  return;
                }
                for (const CursorAck& ack : result.acks) {
                  self->PushFrame(protocol::BuildCursorAck(
                      ack.session_id, ack.acked_seq, correlation));
                }
                if (self->broadcaster != nullptr) {
                  for (const AcceptedEvent& accepted : result.accepted) {
                    self->broadcaster->Broadcast(
                        protocol::BuildEventNotification(
                            self->machine_id, accepted.id, accepted.session_id,
                            accepted.seq, accepted.event_type,
                            accepted.payload, accepted.received_at_ms));
                  }
                  for (const std::int64_t message_id :
                       result.delivered_agent_messages) {
                    self->broadcaster->NotifyAgentMessage(message_id);
                  }
                }
              });
        });
  }
};

// One authenticated browser WebSocket connection. Incoming browser frames are
// consumed and ignored; outgoing frames share the bounded queue above.
struct UiConnection : public WsConnectionBase {
  std::shared_ptr<Subscriber> subscriber;

  UiConnection(std::shared_ptr<WsStream> ws_in, Executor ex)
      : WsConnectionBase(std::move(ws_in), std::move(ex)) {}
};

// Awaits a Store completion (which is posted from the io_context to the
// connection executor) on an Asio timer without blocking the io_context.
template <typename T>
struct AsyncWaiter {
  common::Result<T> result;
  bool ready = false;
  asio::steady_timer timer;

  explicit AsyncWaiter(const Executor& executor) : timer(executor) {}
};

template <typename T, typename StartFn>
asio::awaitable<common::Result<T>> RunAsyncWithTimeout(
    const Executor& executor, StartFn start,
    std::chrono::steady_clock::duration timeout, std::string_view timeout_code,
    std::string_view timeout_message) {
  auto waiter = std::make_shared<AsyncWaiter<T>>(executor);
  std::function<void(common::Result<T>)> complete =
      [waiter, executor](common::Result<T> result) {
        asio::post(executor,
                   [waiter, result = std::move(result)]() mutable {
                     waiter->result = std::move(result);
                     waiter->ready = true;
                     waiter->timer.cancel();
                   });
      };
  start(std::move(complete));
  if (timeout.count() > 0) {
    waiter->timer.expires_after(timeout);
  } else {
    waiter->timer.expires_at(std::chrono::steady_clock::time_point::max());
  }
  co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
  if (!waiter->ready) {
    if (timeout.count() > 0) {
      co_return common::Result<T>::Failure(std::string(timeout_code),
                                           std::string(timeout_message));
    }
    co_return common::Result<T>::Failure("operation cancelled");
  }
  co_return std::move(waiter->result);
}

template <typename T, typename StartFn>
asio::awaitable<common::Result<T>> RunAsync(const Executor& executor,
                                            StartFn start) {
  co_return co_await RunAsyncWithTimeout<T>(
      executor, std::move(start), std::chrono::steady_clock::duration::zero(),
      {}, {});
}

bool IsAllowedBindAddress(const asio::ip::address& address) {
  if (address.is_loopback()) {
    return true;
  }
  if (address.is_v4()) {
    // Tailscale IPv4 addresses live in 100.64.0.0/10 (CGNAT space).
    const auto bytes = address.to_v4().to_bytes();
    return bytes[0] == 100 && (bytes[1] & 0xC0) == 64;
  }
  if (address.is_v6()) {
    // Tailscale IPv6 addresses live in fd7a:115c:a1e0::/48.
    const auto bytes = address.to_v6().to_bytes();
    return bytes[0] == 0xfd && bytes[1] == 0x7a && bytes[2] == 0x11 &&
           bytes[3] == 0x5c && bytes[4] == 0xa1 && bytes[5] == 0xe0;
  }
  return false;
}

// Tracks live HTTP and WebSocket connections so shutdown can cancel every
// socket and wait for connection handlers to unwind. Each registration is
// owned by the connection handler coroutine; the registry keeps weak refs.
struct ConnectionRegistration {
  Executor executor;
  std::function<void()> cancel;
};

class ConnectionRegistry {
 public:
  std::shared_ptr<ConnectionRegistration> Add(Executor executor,
                                              std::function<void()> cancel) {
    auto registration = std::make_shared<ConnectionRegistration>(
        ConnectionRegistration{std::move(executor), std::move(cancel)});
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back(registration);
    return registration;
  }

  void ShutdownAll() {
    std::vector<std::shared_ptr<ConnectionRegistration>> live;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = entries_.begin();
      while (it != entries_.end()) {
        if (auto registration = it->lock()) {
          live.push_back(std::move(registration));
          ++it;
        } else {
          it = entries_.erase(it);
        }
      }
    }
    for (const auto& registration : live) {
      asio::post(registration->executor, [registration]() {
        if (registration->cancel) {
          registration->cancel();
        }
      });
    }
  }

  std::size_t ActiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& entry : entries_) {
      if (!entry.expired()) {
        ++count;
      }
    }
    return count;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::weak_ptr<ConnectionRegistration>> entries_;
};

struct SnapshotRoute {
  std::string_view path;
  void (*start)(Store* store, std::int64_t now_ms, const QueryParams& params,
                Store::SnapshotCompletion complete);
};

void StartSnapshotMachines(Store* store, std::int64_t now_ms,
                           const QueryParams& /*params*/,
                           Store::SnapshotCompletion complete) {
  store->SnapshotMachinesAsync(now_ms, std::move(complete));
}

void StartSnapshotManagedSessions(Store* store, std::int64_t /*now_ms*/,
                                  const QueryParams& /*params*/,
                                  Store::SnapshotCompletion complete) {
  store->SnapshotManagedSessionsAsync(std::move(complete));
}

void StartSnapshotSessions(Store* store, std::int64_t /*now_ms*/,
                           const QueryParams& /*params*/,
                           Store::SnapshotCompletion complete) {
  store->SnapshotSessionsAsync(std::move(complete));
}

void StartSnapshotEvents(Store* store, std::int64_t /*now_ms*/,
                         const QueryParams& params,
                         Store::SnapshotCompletion complete) {
  EventQuery query;
  query.limit = params.limit;
  query.machine_id = params.machine_id;
  query.session_id = params.session_id;
  query.task_id = params.task_id;
  query.search = params.q;
  store->SnapshotEventsAsync(std::move(query), std::move(complete));
}

void StartSnapshotTasks(Store* store, std::int64_t /*now_ms*/,
                        const QueryParams& /*params*/,
                        Store::SnapshotCompletion complete) {
  store->SnapshotTasksAsync(std::move(complete));
}

void StartSnapshotLeases(Store* store, std::int64_t /*now_ms*/,
                         const QueryParams& /*params*/,
                         Store::SnapshotCompletion complete) {
  store->SnapshotLeasesAsync(std::move(complete));
}

void StartSnapshotGates(Store* store, std::int64_t /*now_ms*/,
                        const QueryParams& /*params*/,
                        Store::SnapshotCompletion complete) {
  store->SnapshotGatesAsync(std::move(complete));
}

void StartSnapshotCheckpoints(Store* store, std::int64_t /*now_ms*/,
                              const QueryParams& /*params*/,
                              Store::SnapshotCompletion complete) {
  store->SnapshotCheckpointsAsync(std::move(complete));
}

void StartSnapshotAlerts(Store* store, std::int64_t /*now_ms*/,
                         const QueryParams& params,
                         Store::SnapshotCompletion complete) {
  store->SnapshotAlertsAsync(params.limit, std::move(complete));
}

void StartSnapshotMessages(Store* store, std::int64_t /*now_ms*/,
                           const QueryParams& /*params*/,
                           Store::SnapshotCompletion complete) {
  store->SnapshotAgentMessagesAsync(std::move(complete));
}

constexpr SnapshotRoute kSnapshotRoutes[] = {
    {"/api/machines", &StartSnapshotMachines},
    {"/api/managed-sessions", &StartSnapshotManagedSessions},
    {"/api/sessions", &StartSnapshotSessions},
    {"/api/events", &StartSnapshotEvents},
    {"/api/tasks", &StartSnapshotTasks},
    {"/api/leases", &StartSnapshotLeases},
    {"/api/gates", &StartSnapshotGates},
    {"/api/checkpoints", &StartSnapshotCheckpoints},
    {"/api/alerts", &StartSnapshotAlerts},
    {"/api/messages", &StartSnapshotMessages},
};

const SnapshotRoute* FindSnapshotRoute(std::string_view path) {
  for (const SnapshotRoute& route : kSnapshotRoutes) {
    if (route.path == path) {
      return &route;
    }
  }
  return nullptr;
}

asio::awaitable<common::Result<boost::json::value>> RunSnapshot(
    const Executor& executor, Store* store, const SnapshotRoute& route,
    std::int64_t now_ms, QueryParams params) {
  co_return co_await RunAsync<boost::json::value>(
      executor,
      [store, route = &route, now_ms, params = std::move(params)](
          Store::SnapshotCompletion complete) mutable {
        route->start(store, now_ms, params, std::move(complete));
      });
}

struct ManagedSessionProvisionOptions {
  std::string machine_id;
  std::string runtime;
  std::string workspace_kind = "git";
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::string resume_history_session_id;
};

}  // namespace

class HttpServer::Impl {
 public:
  Impl(asio::io_context& io, HubConfig config, Store* store)
      : io_(io),
        maintenance_timer_(io),
        config_(std::move(config)),
        store_(store),
        broadcaster_(std::make_shared<Broadcaster>()) {
    for (const GitRepoConfig& repo : config_.git_repos) {
      git_audit_cursors_.push_back({repo, 0, 0});
    }
    if (config_.forge.Enabled()) {
      forge_client_ =
          std::make_unique<ForgeClient>(io_, config_.forge);
    }
  }

  bool Start(std::string* error);
  void Stop();
  std::size_t ActiveConnections() const { return connections_.ActiveCount(); }

 private:
  asio::awaitable<void> AcceptLoop(std::shared_ptr<tcp::acceptor> acceptor);
  template <typename Layer>
  asio::awaitable<void> ServeHttp(
      std::shared_ptr<Layer> stream,
      std::shared_ptr<ConnectionRegistration> registration);
  asio::awaitable<void> HandlePlainConnection(
      std::shared_ptr<beast::tcp_stream> stream);
  asio::awaitable<void> HandleTlsConnection(
      std::shared_ptr<ssl::stream<beast::tcp_stream>> stream);
  template <typename Layer>
  asio::awaitable<void> HandleUpgrade(std::shared_ptr<Layer> stream,
                                      http::request<http::string_body> request);
  template <typename Stream>
  asio::awaitable<void> RejectUpgrade(
      Stream& stream, const http::request<http::string_body>& request,
      http::status status, std::string_view code, std::string_view message);

  asio::awaitable<http::response<http::string_body>> RouteHttp(
      const http::request<http::string_body>& request);
  http::response<http::string_body> HandleLogin(
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleRevokeMachine(
      std::string machine_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCreateTask(
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleGetTask(
      std::int64_t task_id, const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleRotateAttachCode(
      std::int64_t task_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCancelTask(
      std::int64_t task_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleSendOperatorMessage(
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCreatePullRequest(
      std::int64_t task_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleRefreshPullRequest(
      std::int64_t task_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleRevokeLease(
      std::int64_t lease_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleDecideGate(
      std::int64_t gate_id, bool approve,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleExportCheckpoint(
      std::int64_t task_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleImportCheckpoint(
      std::int64_t checkpoint_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCreateManagedSession(
      const http::request<http::string_body>& request);
  asio::awaitable<common::Result<MachineRecord>>
  ValidateManagedSessionTarget(
      const Executor& executor,
      const ManagedSessionProvisionOptions& options);
  asio::awaitable<common::Result<ManagedSessionRecord>>
  ProvisionManagedSession(const Executor& executor,
                          const ManagedSessionProvisionOptions& options);
  asio::awaitable<common::Result<ManagedSessionTurnRecord>>
  StartManagedTurn(const Executor& executor, std::string session_id,
                   std::string prompt);
  asio::awaitable<void> CancelManagedTurnBestEffort(
      const Executor& executor, const std::string& session_id);
  asio::awaitable<http::response<http::string_body>> HandleGetManagedSession(
      const std::string& session_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandlePromptManagedSession(
      const std::string& session_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCancelManagedSession(
      const std::string& session_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleCloseManagedSession(
      const std::string& session_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleListManagedSessionItems(const std::string& session_id,
                                std::string_view query,
                                const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleListWorkspaceFiles(const std::string& session_id,
                           std::string_view query,
                           const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleReadWorkspaceFile(const std::string& session_id,
                          std::string_view query,
                          const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleGetWorkspaceGitStatus(
      const std::string& session_id, std::string_view query,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleGetWorkspaceGitDiff(
      const std::string& session_id, std::string_view query,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleRemoveManagedWorkspace(
      const std::string& session_id,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleListPiWebHistory(
      std::string_view query,
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>>
  HandleReadPiWebHistory(
      const std::string& session_id, std::string_view query,
      const http::request<http::string_body>& request);
  asio::awaitable<common::Result<boost::json::object>> SendWorkerRequest(
      const Executor& waiting_executor,
      std::shared_ptr<WorkerConnection> worker, std::string frame,
      std::string correlation_id,
      std::chrono::milliseconds timeout = std::chrono::seconds(10));
  std::shared_ptr<WorkerConnection> FindReadyWorkerForMachine(
      const std::string& machine_id);
  asio::awaitable<void> MaintenanceLoop();
  void HandleExpirations(const ExpireResult& result);
  void PollGitHookAudits();
  bool IsOperatorAuthorized(
      const http::request<http::string_body>& request);
  bool FindWorkerCredential(std::string_view token,
                            WorkerCredential* credential);
  void RegisterWorker(const std::shared_ptr<WorkerConnection>& worker);
  bool UnregisterWorker(
      const std::shared_ptr<WorkerConnection>& worker);
  std::vector<std::shared_ptr<WorkerConnection>> CollectWorkersForMachine(
      const std::string& machine_id);
  void DisconnectRevokedWorkers(const std::string& machine_id);
  void PushFrameToMachine(const std::string& machine_id,
                          const std::string& frame);
  void PushLeaseEnded(const LeaseRecord& lease);
  void PushGateDecision(const GateRecord& gate);

  asio::io_context& io_;
  asio::steady_timer maintenance_timer_;
  HubConfig config_;
  std::atomic<bool> stopping_{false};
  Store* store_;
  std::shared_ptr<Broadcaster> broadcaster_;
  std::unique_ptr<ForgeClient> forge_client_;
  CookieSessions cookie_sessions_;
  std::shared_ptr<tcp::acceptor> acceptor_;
  std::shared_ptr<ssl::context> ssl_context_;
  ConnectionRegistry connections_;
  std::mutex workers_mutex_;
  std::vector<std::weak_ptr<WorkerConnection>> workers_;

  struct GitAuditCursor {
    GitRepoConfig repo;
    std::uint64_t offset = 0;
    std::int64_t line_number = 0;
  };
  std::vector<GitAuditCursor> git_audit_cursors_;
};

bool HttpServer::Impl::Start(std::string* error) {
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address(config_.bind_address, ec);
  if (ec) {
    if (error != nullptr) {
      *error = "invalid bind address: " + ec.message();
    }
    return false;
  }
  if (!IsAllowedBindAddress(address)) {
    if (error != nullptr) {
      *error = "refusing to bind to " + config_.bind_address +
               ": only loopback and Tailscale addresses are allowed";
    }
    return false;
  }
  if (!config_.tls_cert_path.empty()) {
    auto context = std::make_shared<ssl::context>(ssl::context::tls_server);
    context->set_options(ssl::context::default_workarounds |
                             ssl::context::no_sslv2 |
                             ssl::context::no_sslv3 |
                             ssl::context::no_tlsv1 |
                             ssl::context::no_tlsv1_1 |
                             ssl::context::single_dh_use,
                         ec);
    if (!ec) {
      context->use_certificate_chain_file(config_.tls_cert_path, ec);
    }
    if (!ec) {
      context->use_private_key_file(config_.tls_key_path,
                                    ssl::context::pem, ec);
    }
    if (ec) {
      if (error != nullptr) {
        *error = "failed to configure TLS: " + ec.message();
      }
      return false;
    }
    ssl_context_ = std::move(context);
  }
  const tcp::endpoint endpoint(address, config_.port);
  auto acceptor = std::make_shared<tcp::acceptor>(io_);
  acceptor->open(endpoint.protocol(), ec);
  if (!ec) {
    acceptor->set_option(asio::socket_base::reuse_address(true), ec);
  }
  if (!ec) {
    acceptor->bind(endpoint, ec);
  }
  if (!ec) {
    acceptor->listen(asio::socket_base::max_listen_connections, ec);
  }
  if (ec) {
    if (error != nullptr) {
      *error = "failed to listen on " + config_.bind_address + ":" +
               std::to_string(config_.port) + ": " + ec.message();
    }
    acceptor->close();
    return false;
  }
  acceptor_ = acceptor;
  asio::co_spawn(io_, AcceptLoop(acceptor), asio::detached);
  asio::co_spawn(io_, MaintenanceLoop(), asio::detached);
  return true;
}

void HttpServer::Impl::Stop() {
  stopping_.store(true);
  maintenance_timer_.cancel();
  if (acceptor_ != nullptr) {
    ErrorCode ec;
    acceptor_->close(ec);
  }
  connections_.ShutdownAll();
}

asio::awaitable<void> HttpServer::Impl::AcceptLoop(
    std::shared_ptr<tcp::acceptor> acceptor) {
  for (;;) {
    auto [ec, socket] =
        co_await acceptor->async_accept(asio::as_tuple(asio::use_awaitable));
    if (ec) {
      if (ec == asio::error::operation_aborted ||
          ec == asio::error::bad_descriptor) {
        co_return;
      }
      LOG(WARNING) << "accept failed: " << ec.message();
      continue;
    }
    asio::strand<asio::io_context::executor_type> strand =
        asio::make_strand(io_.get_executor());
    if (ssl_context_ != nullptr) {
      auto stream = std::make_shared<ssl::stream<beast::tcp_stream>>(
          beast::tcp_stream(std::move(socket)), *ssl_context_);
      asio::co_spawn(strand, HandleTlsConnection(std::move(stream)),
                     asio::detached);
    } else {
      auto stream = std::make_shared<beast::tcp_stream>(std::move(socket));
      asio::co_spawn(strand, HandlePlainConnection(std::move(stream)),
                     asio::detached);
    }
  }
}

template <typename Layer>
asio::awaitable<void> HttpServer::Impl::ServeHttp(
    std::shared_ptr<Layer> stream,
    std::shared_ptr<ConnectionRegistration> registration) {
  (void)registration;
  beast::flat_buffer buffer;
  for (;;) {
    http::request_parser<http::string_body> parser;
    parser.body_limit(kMaxBodyBytes);
    parser.header_limit(kMaxHeaderBytes);
    beast::get_lowest_layer(*stream).expires_after(kHttpIdleTimeout);
    auto [ec, bytes] = co_await http::async_read(
        *stream, buffer, parser, asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      co_return;
    }
    http::request<http::string_body> request = parser.release();
    if (websocket::is_upgrade(request)) {
      co_await HandleUpgrade(stream, std::move(request));
      co_return;
    }
    http::response<http::string_body> response = co_await RouteHttp(request);
    const bool keep_alive = response.keep_alive();
    beast::get_lowest_layer(*stream).expires_after(kHttpIdleTimeout);
    auto [write_ec, written] = co_await http::async_write(
        *stream, response, asio::as_tuple(asio::use_awaitable));
    (void)written;
    if (write_ec || !keep_alive) {
      co_return;
    }
  }
}

asio::awaitable<void> HttpServer::Impl::HandlePlainConnection(
    std::shared_ptr<beast::tcp_stream> stream) {
  const Executor executor = co_await asio::this_coro::executor;
  auto registration = connections_.Add(
      executor, [weak = std::weak_ptr<beast::tcp_stream>(stream)]() {
        if (auto locked = weak.lock()) {
          ErrorCode ec;
          beast::get_lowest_layer(*locked).socket().close(ec);
        }
      });
  co_await ServeHttp(std::move(stream), std::move(registration));
}

asio::awaitable<void> HttpServer::Impl::HandleTlsConnection(
    std::shared_ptr<ssl::stream<beast::tcp_stream>> stream) {
  const Executor executor = co_await asio::this_coro::executor;
  auto registration = connections_.Add(
      executor,
      [weak = std::weak_ptr<ssl::stream<beast::tcp_stream>>(stream)]() {
        if (auto locked = weak.lock()) {
          ErrorCode ec;
          beast::get_lowest_layer(*locked).socket().close(ec);
        }
      });
  beast::get_lowest_layer(*stream).expires_after(kTlsHandshakeTimeout);
  auto [ec] = co_await stream->async_handshake(
      ssl::stream_base::server, asio::as_tuple(asio::use_awaitable));
  if (ec) {
    LOG(WARNING) << "TLS handshake failed: " << ec.message();
    ErrorCode close_ec;
    beast::get_lowest_layer(*stream).socket().close(close_ec);
    co_return;
  }
  beast::get_lowest_layer(*stream).expires_never();
  co_await ServeHttp(std::move(stream), std::move(registration));
}

template <typename Stream>
asio::awaitable<void> HttpServer::Impl::RejectUpgrade(
    Stream& stream, const http::request<http::string_body>& request,
    http::status status, std::string_view code, std::string_view message) {
  http::response<http::string_body> response =
      MakeErrorResponse(status, code, message, request);
  response.keep_alive(false);
  response.set(http::field::connection, "close");
  beast::get_lowest_layer(stream).expires_after(kHttpIdleTimeout);
  co_await http::async_write(stream, response,
                             asio::as_tuple(asio::use_awaitable));
}

template <typename Layer>
asio::awaitable<void> HttpServer::Impl::HandleUpgrade(
    std::shared_ptr<Layer> stream,
    http::request<http::string_body> request) {
  std::string_view target = request.target();
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    target = target.substr(0, query_pos);
  }
  const Executor executor = co_await asio::this_coro::executor;

  if (target == "/ws/worker") {
    WorkerCredential credential;
    if (!FindWorkerCredential(common::ExtractBearerToken(request),
                              &credential)) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "unauthorized",
                             "valid worker bearer token required");
      co_return;
    }
    auto revoked = co_await RunAsync<bool>(
        executor,
        [this, machine_id = credential.machine_id,
         token_hash = credential.token_hash](Store::BoolCompletion complete) {
          store_->IsMachineRevokedAsync(machine_id, token_hash,
                                        std::move(complete));
        });
    if (!revoked.ok()) {
      co_await RejectUpgrade(*stream, request,
                             http::status::internal_server_error,
                             "store_error", "failed to check revocation");
      co_return;
    }
    if (revoked.value()) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "token_revoked",
                             "worker token has been revoked");
      co_return;
    }
    auto ws = std::make_shared<WsStreamImpl<Layer>>(
        websocket::stream<Layer>(std::move(*stream)));
    stream.reset();
    auto upgrade_registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsStream>(ws)]() {
          if (auto locked = weak.lock()) {
            ErrorCode ec;
            locked->LowestSocket().close(ec);
          }
        });
    ErrorCode accept_ec = co_await ws->Accept(request);
    if (accept_ec) {
      co_return;
    }
    auto connection = std::make_shared<WorkerConnection>(
        std::move(ws), executor, store_, broadcaster_, credential.machine_id,
        common::RandomHex(16), credential.token_hash,
        [this](const std::string& machine_id, const std::string& frame) {
          PushFrameToMachine(machine_id, frame);
        });
    auto registration = connections_.Add(
        executor,
        [weak = std::weak_ptr<WsConnectionBase>(connection)]() {
          if (auto locked = weak.lock()) {
            locked->Shutdown();
          }
        });
    upgrade_registration.reset();
    RegisterWorker(connection);
    (void)registration;
    LOG(INFO) << "worker connected: machine_id=" << credential.machine_id;
    asio::co_spawn(executor, connection->SenderLoop(), asio::detached);
    co_await connection->ReceiverLoop();
    connection->ready_for_pushes.store(false);
    connection->FailPendingRequests();
    LOG(INFO) << "worker disconnected: machine_id=" << credential.machine_id;
    const bool other_worker = UnregisterWorker(connection);
    const std::string connection_id = connection->connection_id;
    auto lost_sessions = co_await RunAsync<std::vector<std::string>>(
        executor,
        [this, machine_id = credential.machine_id,
         connection_id](Store::ResultCompletion<std::vector<std::string>>
                            complete) {
          store_->MarkConnectionManagedSessionsLostAsync(
              machine_id, connection_id, std::move(complete));
        });
    if (lost_sessions.ok()) {
      for (const std::string& session_id : lost_sessions.value()) {
        broadcaster_->NotifyManagedSession(session_id);
        LOG(INFO) << "managed session lost on disconnect: session_id="
                  << session_id
                  << " machine_id=" << credential.machine_id;
      }
    } else if (lost_sessions.error_code().empty()) {
      LOG(WARNING) << "failed to mark managed sessions lost: "
                   << lost_sessions.error();
    }
    if (!other_worker) {
      auto release = co_await RunAsync<LeaseReleaseResult>(
          executor,
          [this, machine_id = credential.machine_id](
              Store::ResultCompletion<LeaseReleaseResult> complete) {
            store_->ReleaseLeasesForMachineAsync(machine_id,
                                                 std::move(complete));
          });
      if (!release.ok()) {
        if (release.error_code().empty()) {
          LOG(WARNING) << "failed to release leases for "
                       << credential.machine_id << ": " << release.error();
        }
      } else {
        for (const LeaseRecord& lease : release.value().released_leases) {
          broadcaster_->NotifyLease(lease.id);
          LOG(INFO) << "lease released on disconnect: lease_id=" << lease.id
                    << " machine_id=" << lease.holder_machine;
        }
        for (const std::int64_t task_id : release.value().failed_tasks) {
          broadcaster_->NotifyTask(task_id);
          LOG(INFO) << "attach task failed on disconnect: task_id=" << task_id
                    << " machine_id=" << credential.machine_id;
        }
      }
    }
    co_return;
  }

  if (target == "/ws/ui") {
    if (!cookie_sessions_.Validate(
            ExtractCookie(request, kSessionCookieName))) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "unauthorized", "operator login required");
      co_return;
    }
    auto ws = std::make_shared<WsStreamImpl<Layer>>(
        websocket::stream<Layer>(std::move(*stream)));
    stream.reset();
    auto upgrade_registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsStream>(ws)]() {
          if (auto locked = weak.lock()) {
            ErrorCode ec;
            locked->LowestSocket().close(ec);
          }
        });
    ErrorCode accept_ec = co_await ws->Accept(request);
    if (accept_ec) {
      co_return;
    }
    auto ui = std::make_shared<UiConnection>(std::move(ws), executor);
    auto registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsConnectionBase>(ui)]() {
          if (auto locked = weak.lock()) {
            locked->Shutdown();
          }
        });
    upgrade_registration.reset();
    (void)registration;
    ui->subscriber = std::make_shared<Subscriber>();
    std::weak_ptr<UiConnection> weak_ui = ui;
    ui->subscriber->deliver = [weak_ui](const std::string& frame) {
      auto connection = weak_ui.lock();
      if (connection == nullptr) {
        return;
      }
      asio::post(connection->executor, [connection, frame]() {
        connection->PushFrame(frame);
      });
    };
    broadcaster_->Subscribe(ui->subscriber);
    asio::co_spawn(executor, ui->SenderLoop(), asio::detached);
    co_await ui->ReceiverLoop();
    co_return;
  }

  co_await RejectUpgrade(*stream, request, http::status::not_found,
                         "not_found", "unknown websocket endpoint");
}

bool HttpServer::Impl::IsOperatorAuthorized(
    const http::request<http::string_body>& request) {
  return cookie_sessions_.Validate(
      ExtractCookie(request, kSessionCookieName));
}

bool HttpServer::Impl::FindWorkerCredential(std::string_view token,
                                            WorkerCredential* credential) {
  if (token.empty()) {
    return false;
  }
  const common::Sha256Digest digest = common::Sha256Digest::Compute(token);
  for (const WorkerCredential& candidate : config_.worker_credentials) {
    if (digest.ConstantTimeEquals(candidate.token_hash)) {
      *credential = candidate;
      return true;
    }
  }
  return false;
}

http::response<http::string_body> HttpServer::Impl::HandleLogin(
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_json",
                             parsed.error(), request);
  }
  const json::object object = std::move(parsed).TakeValue();
  const json::value* token_value = object.if_contains("token");
  if (token_value == nullptr || !token_value->is_string()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_request",
                             "token is required", request);
  }
  const common::Sha256Digest presented_hash =
      common::Sha256Digest::Compute(token_value->as_string());
  if (!presented_hash.ConstantTimeEquals(config_.operator_token_hash)) {
    LOG(WARNING) << "operator login rejected";
    return MakeErrorResponse(http::status::unauthorized, "invalid_token",
                             "invalid operator token", request);
  }
  const std::string session_token = cookie_sessions_.Create();
  if (session_token.empty()) {
    return MakeErrorResponse(http::status::internal_server_error,
                             "internal_error", "failed to create session",
                             request);
  }
  json::object body;
  body["ok"] = true;
  http::response<http::string_body> response = MakeJsonResponse(
      http::status::ok, json::value(std::move(body)), request);
  std::string cookie = std::string(kSessionCookieName) + "=" +
                       session_token +
                       "; HttpOnly; SameSite=Strict; Path=/; Max-Age=43200";
  if (!config_.tls_cert_path.empty()) {
    cookie += "; Secure";
  }
  response.set(http::field::set_cookie, cookie);
  return response;
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRevokeMachine(
    std::string machine_id, const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<bool>(
      executor, [this, machine_id](Store::BoolCompletion complete) {
        store_->RevokeMachineAsync(machine_id, std::move(complete));
      });
  if (!result.ok()) {
    LOG(ERROR) << "revoke failed: " << result.error();
    co_return MakeErrorResponse(http::status::internal_server_error,
                                "store_error", "revoke failed", request);
  }
  if (!result.value()) {
    co_return MakeErrorResponse(http::status::not_found, "not_found",
                                "machine not found", request);
  }
  LOG(INFO) << "revoked machine token: machine_id=" << machine_id;
  DisconnectRevokedWorkers(machine_id);
  broadcaster_->Broadcast(protocol::BuildMachineNotification(machine_id));
  json::object body;
  body["ok"] = true;
  body["machine_id"] = machine_id;
  body["revoked"] = true;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

void HttpServer::Impl::RegisterWorker(
    const std::shared_ptr<WorkerConnection>& worker) {
  std::lock_guard<std::mutex> lock(workers_mutex_);
  workers_.push_back(worker);
}

bool HttpServer::Impl::UnregisterWorker(
    const std::shared_ptr<WorkerConnection>& worker) {
  std::lock_guard<std::mutex> lock(workers_mutex_);
  bool other_worker = false;
  auto it = workers_.begin();
  while (it != workers_.end()) {
    auto existing = it->lock();
    if (existing == nullptr) {
      it = workers_.erase(it);
      continue;
    }
    if (existing.get() == worker.get()) {
      it = workers_.erase(it);
      continue;
    }
    if (existing->machine_id == worker->machine_id) {
      other_worker = true;
    }
    ++it;
  }
  return other_worker;
}

std::vector<std::shared_ptr<WorkerConnection>>
HttpServer::Impl::CollectWorkersForMachine(const std::string& machine_id) {
  std::vector<std::shared_ptr<WorkerConnection>> targets;
  std::lock_guard<std::mutex> lock(workers_mutex_);
  auto it = workers_.begin();
  while (it != workers_.end()) {
    auto worker = it->lock();
    if (worker == nullptr) {
      it = workers_.erase(it);
      continue;
    }
    if (worker->machine_id == machine_id) {
      targets.push_back(std::move(worker));
    }
    ++it;
  }
  return targets;
}

void HttpServer::Impl::DisconnectRevokedWorkers(const std::string& machine_id) {
  const auto targets = CollectWorkersForMachine(machine_id);
  for (const auto& worker : targets) {
    asio::post(worker->executor, [worker]() {
      worker->PushFrame(protocol::BuildError("machine_revoked",
                                             "machine token has been revoked"));
      worker->RequestCloseAfterFlush();
    });
  }
}

void HttpServer::Impl::PushFrameToMachine(const std::string& machine_id,
                                          const std::string& frame) {
  const auto targets = CollectWorkersForMachine(machine_id);
  for (const auto& worker : targets) {
    if (!worker->ready_for_pushes.load()) {
      continue;
    }
    asio::post(worker->executor, [worker, frame]() {
      worker->PushFrame(frame);
    });
  }
}

// Sends the lease_revoked frame for any lease that stopped being active
// (state released, expired or revoked).
void HttpServer::Impl::PushLeaseEnded(const LeaseRecord& lease) {
  PushFrameToMachine(lease.holder_machine,
                     protocol::BuildLeaseRevoked(LeaseToJson(lease)));
}

void HttpServer::Impl::PushGateDecision(const GateRecord& gate) {
  PushFrameToMachine(gate.machine_id,
                     protocol::BuildGateDecision(GateToJson(gate)));
}

void HttpServer::Impl::PollGitHookAudits() {
  for (GitAuditCursor& cursor : git_audit_cursors_) {
    const std::uint64_t start_offset = cursor.offset;
    const std::int64_t start_line = cursor.line_number;
    std::vector<std::string> lines;
    const std::string audit_path = GitHookAuditPath(cursor.repo.path);
    if (!ReadGitHookAuditLines(audit_path, &cursor.offset, &lines)) {
      LOG(WARNING) << "failed to read git hook audit file for repo "
                   << cursor.repo.name;
      continue;
    }
    std::int64_t line_number = cursor.line_number;
    bool all_queued = true;
    for (const std::string& line : lines) {
      ++line_number;
      GitHookAuditRecord record;
      if (!ParseGitHookAuditLine(cursor.repo.name, line, &record)) {
        LOG(WARNING) << "invalid git hook audit record for repo "
                     << cursor.repo.name;
        continue;
      }
      auto broadcaster = broadcaster_;
      if (!store_->RecordGitAuditEventAsync(
              cursor.repo.name, line_number, record.event_type,
              boost::json::value(std::move(record.payload)),
              [broadcaster](ErrorCode ec, GitAuditEventResult result) {
                if (ec) {
                  LOG(WARNING) << "failed to record git hook audit event: "
                               << ec.message();
                  return;
                }
                if (result.inserted && broadcaster != nullptr) {
                  broadcaster->Broadcast(protocol::BuildEventNotification(
                      kGitHookSyntheticMachine, result.event.id,
                      result.event.session_id, result.event.seq,
                      result.event.event_type, result.event.payload,
                      result.event.received_at_ms));
                }
              })) {
        all_queued = false;
        break;
      }
    }
    if (!all_queued) {
      cursor.offset = start_offset;
      cursor.line_number = start_line;
      break;
    }
    cursor.line_number = line_number;
  }
}

asio::awaitable<void> HttpServer::Impl::MaintenanceLoop() {
  for (;;) {
    if (stopping_.load()) {
      co_return;
    }
    maintenance_timer_.expires_after(kMaintenanceInterval);
    auto [ec] = co_await maintenance_timer_.async_wait(
        asio::as_tuple(asio::use_awaitable));
    if (ec || stopping_.load()) {
      co_return;
    }
    PollGitHookAudits();
    const Executor executor = co_await asio::this_coro::executor;
    auto result = co_await RunAsync<ExpireResult>(
        executor,
        [this](Store::ResultCompletion<ExpireResult> complete) {
          store_->ExpireLedgerAsync(common::NowMillis(), std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!result.ok()) {
      if (result.error_code().empty()) {
        LOG(WARNING) << "lease/gate expiry sweep failed: " << result.error();
      }
      continue;
    }
    HandleExpirations(result.value());
    const std::int64_t retention_ms = config_.event_retention_ms;
    auto pruned = co_await RunAsync<int>(
        executor,
        [this, retention_ms](Store::ResultCompletion<int> complete) {
          store_->PruneEventsAsync(common::NowMillis(), retention_ms,
                                   std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!pruned.ok()) {
      if (pruned.error_code().empty()) {
        LOG(WARNING) << "event retention sweep failed: " << pruned.error();
      }
    } else if (pruned.value() > 0) {
      LOG(INFO) << "pruned expired events: count=" << pruned.value();
    }
    const std::int64_t message_retention_ms = config_.message_retention_ms;
    auto pruned_messages = co_await RunAsync<int>(
        executor,
        [this, message_retention_ms](Store::ResultCompletion<int> complete) {
          store_->PruneAgentMessagesAsync(common::NowMillis(),
                                          message_retention_ms,
                                          std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!pruned_messages.ok()) {
      if (pruned_messages.error_code().empty()) {
        LOG(WARNING) << "message retention sweep failed: "
                     << pruned_messages.error();
      }
    } else if (pruned_messages.value() > 0) {
      LOG(INFO) << "pruned consumed agent messages: count="
                << pruned_messages.value();
    }
    const std::int64_t alert_retention_ms = config_.alert_retention_ms;
    auto pruned_alerts = co_await RunAsync<int>(
        executor,
        [this, alert_retention_ms](Store::ResultCompletion<int> complete) {
          store_->PruneAlertsAsync(common::NowMillis(), alert_retention_ms,
                                   std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!pruned_alerts.ok()) {
      if (pruned_alerts.error_code().empty()) {
        LOG(WARNING) << "alert retention sweep failed: "
                     << pruned_alerts.error();
      }
    } else if (pruned_alerts.value() > 0) {
      LOG(INFO) << "pruned resolved alerts: count="
                << pruned_alerts.value();
    }
    const std::int64_t session_item_retention_ms =
        config_.session_item_retention_ms;
    auto pruned_items = co_await RunAsync<int>(
        executor,
        [this, session_item_retention_ms](
            Store::ResultCompletion<int> complete) {
          store_->PruneSessionItemsAsync(common::NowMillis(),
                                         session_item_retention_ms,
                                         std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!pruned_items.ok()) {
      if (pruned_items.error_code().empty()) {
        LOG(WARNING) << "session item retention sweep failed: "
                     << pruned_items.error();
      }
    } else if (pruned_items.value() > 0) {
      LOG(INFO) << "pruned terminal session items: count="
                << pruned_items.value();
    }
    auto alerts = co_await RunAsync<std::vector<AlertRecord>>(
        executor,
        [this](Store::ResultCompletion<std::vector<AlertRecord>> complete) {
          store_->EvaluateAlertsAsync(common::NowMillis(),
                                      std::move(complete));
        });
    if (stopping_.load()) {
      co_return;
    }
    if (!alerts.ok()) {
      if (alerts.error_code().empty()) {
        LOG(WARNING) << "alert evaluation sweep failed: " << alerts.error();
      }
      continue;
    }
    for (const AlertRecord& alert : alerts.value()) {
      broadcaster_->NotifyAlert(alert.id);
    }
  }
}

void HttpServer::Impl::HandleExpirations(const ExpireResult& result) {
  for (const GateRecord& gate : result.gates) {
    broadcaster_->NotifyGate(gate.id);
    if (gate.task_id > 0) {
      broadcaster_->NotifyTask(gate.task_id);
    } else if (!gate.session_id.empty()) {
      broadcaster_->NotifyManagedSession(gate.session_id);
    }
    PushGateDecision(gate);
    LOG(INFO) << "gate expired: gate_id=" << gate.id
              << " task_id=" << gate.task_id
              << " session_id=" << gate.session_id
              << " state=" << gate.state;
  }
  for (const LeaseRecord& lease : result.leases) {
    broadcaster_->NotifyLease(lease.id);
    PushLeaseEnded(lease);
    LOG(INFO) << "lease " << lease.state << ": lease_id=" << lease.id
              << " task_id=" << lease.task_id;
  }
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCreateTask(
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                parsed.error(), request);
  }
  const json::object object = std::move(parsed).TakeValue();
  NewTask task;
  auto title = GetNonEmptyStringField(object, "title");
  if (!title.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                title.error(), request);
  }
  task.title = std::move(title).TakeValue();
  auto goal = GetNonEmptyStringField(object, "goal");
  if (!goal.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                goal.error(), request);
  }
  task.goal = std::move(goal).TakeValue();
  auto repo = GetNonEmptyStringField(object, "repo");
  if (!repo.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                repo.error(), request);
  }
  task.repo = std::move(repo).TakeValue();
  auto base_ref = GetNonEmptyStringField(object, "base_ref");
  if (!base_ref.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                base_ref.error(), request);
  }
  task.base_ref = std::move(base_ref).TakeValue();
  const bool has_machine_field = object.if_contains("machine_id") != nullptr;
  const bool has_runtime_field = object.if_contains("runtime") != nullptr;
  std::string execution_mode =
      (has_machine_field || has_runtime_field)
          ? std::string(protocol::kExecutionModeManaged)
          : std::string(protocol::kExecutionModeLaunch);
  const json::value* mode_value = object.if_contains("execution_mode");
  if (mode_value != nullptr) {
    if (!mode_value->is_string()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "execution_mode must be a string", request);
    }
    execution_mode = std::string(mode_value->as_string());
    if (execution_mode != protocol::kExecutionModeLaunch &&
        execution_mode != protocol::kExecutionModeAttach &&
        execution_mode != protocol::kExecutionModeManaged) {
      co_return MakeErrorResponse(
          http::status::bad_request, "invalid_request",
          "execution_mode must be launch, attach or managed", request);
    }
  }
  task.execution_mode = execution_mode;
  const bool managed_mode =
      execution_mode == protocol::kExecutionModeManaged;
  std::string managed_machine_id;
  std::string managed_runtime;
  if (managed_mode) {
    auto machine_id = GetNonEmptyStringField(object, "machine_id");
    if (!machine_id.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  machine_id.error(), request);
    }
    auto runtime = GetNonEmptyStringField(object, "runtime");
    if (!runtime.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  runtime.error(), request);
    }
    if (!IsValidResourceName(machine_id.value()) ||
        !IsValidResourceName(runtime.value())) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "machine_id or runtime is invalid", request);
    }
    if (!IsValidResourceName(task.repo) || task.base_ref.empty() ||
        task.base_ref.size() > 256) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "git workspace requires repo and base_ref",
                                  request);
    }
    if (task.goal.size() > protocol::kMaxPromptBytes) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "prompt exceeds maximum size", request);
    }
    managed_machine_id = machine_id.value();
    managed_runtime = runtime.value();
    if (object.if_contains("required_capabilities") != nullptr) {
      auto capabilities = GetStringArrayField(object, "required_capabilities");
      if (!capabilities.ok()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request", capabilities.error(),
                                    request);
      }
      task.required_capabilities = std::move(capabilities).TakeValue();
    }
    if (object.if_contains("path_scope") != nullptr) {
      auto path_scope = GetStringArrayField(object, "path_scope");
      if (!path_scope.ok()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request", path_scope.error(),
                                    request);
      }
      if (path_scope.value().empty()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "path_scope must not be empty", request);
      }
      for (const std::string& glob : path_scope.value()) {
        std::string glob_error;
        if (!common::ValidatePathGlob(glob, &glob_error)) {
          co_return MakeErrorResponse(http::status::bad_request,
                                      "invalid_path_glob", glob_error,
                                      request);
        }
      }
      task.path_scope = std::move(path_scope).TakeValue();
    } else {
      task.path_scope = {"**"};
    }
  } else {
    auto capabilities = GetStringArrayField(object, "required_capabilities");
    if (!capabilities.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  capabilities.error(), request);
    }
    task.required_capabilities = std::move(capabilities).TakeValue();
    auto path_scope = GetStringArrayField(object, "path_scope");
    if (!path_scope.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  path_scope.error(), request);
    }
    if (path_scope.value().empty()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "path_scope must not be empty", request);
    }
    for (const std::string& glob : path_scope.value()) {
      std::string glob_error;
      if (!common::ValidatePathGlob(glob, &glob_error)) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_path_glob", glob_error, request);
      }
    }
    task.path_scope = std::move(path_scope).TakeValue();
  }
  std::string attach_code;
  if (execution_mode == protocol::kExecutionModeAttach) {
    attach_code = common::RandomHex(16);
    task.attach_code_hash =
        common::Sha256Digest::Compute(attach_code).ToHex();
  }
  const Executor executor = co_await asio::this_coro::executor;
  ManagedSessionProvisionOptions provision_options;
  if (managed_mode) {
    provision_options.machine_id = managed_machine_id;
    provision_options.runtime = managed_runtime;
    provision_options.workspace_kind = "git";
    provision_options.repo = task.repo;
    provision_options.base_ref = task.base_ref;
    auto target =
        co_await ValidateManagedSessionTarget(executor, provision_options);
    if (!target.ok()) {
      co_return MakeManagedSessionFailureResponse(
          target.error_code(), target.error(), request,
          "managed task launch failed");
    }
  }
  auto result = co_await RunAsync<TaskRecord>(
      executor,
      [this, task = std::move(task)](
          Store::ResultCompletion<TaskRecord> complete) mutable {
        store_->CreateTaskAsync(std::move(task), std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request, "task creation failed");
  }
  const TaskRecord created = result.value();
  if (!managed_mode) {
    broadcaster_->NotifyTask(created.id);
    LOG(INFO) << "created task: task_id=" << created.id
              << " repo=" << created.repo;
    json::object body;
    body["ok"] = true;
    body["task"] = TaskToJson(created);
    if (!attach_code.empty()) {
      body["attach_code"] = attach_code;
    }
    co_return MakeJsonResponse(http::status::ok,
                               json::value(std::move(body)), request);
  }
  provision_options.branch = "agent/" + managed_machine_id + "-" +
                             std::to_string(created.id);
  auto provisioned =
      co_await ProvisionManagedSession(executor, provision_options);
  if (!provisioned.ok()) {
    auto failed = co_await RunAsync<TaskRecord>(
        executor,
        [this, task_id = created.id](
            Store::ResultCompletion<TaskRecord> complete) {
          store_->UpdateManagedTaskStateAsync(task_id, "failed",
                                              std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyTask(created.id);
    }
    co_return MakeManagedSessionFailureResponse(
        provisioned.error_code(), provisioned.error(), request,
        "managed task launch failed");
  }
  const ManagedSessionRecord session = provisioned.value();
  auto linked = co_await RunAsync<TaskRecord>(
      executor,
      [this, task_id = created.id, session_id = session.session_id](
          Store::ResultCompletion<TaskRecord> complete) {
        store_->LinkManagedTaskAsync(task_id, session_id,
                                     std::move(complete));
      });
  if (!linked.ok()) {
    auto failed = co_await RunAsync<TaskRecord>(
        executor,
        [this, task_id = created.id](
            Store::ResultCompletion<TaskRecord> complete) {
          store_->UpdateManagedTaskStateAsync(task_id, "failed",
                                              std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyTask(created.id);
    }
    co_return MakeManagedSessionFailureResponse(
        linked.error_code(), linked.error(), request,
        "managed task launch failed");
  }
  broadcaster_->NotifyTask(created.id);
  auto turn =
      co_await StartManagedTurn(executor, session.session_id, created.goal);
  if (!turn.ok()) {
    auto failed = co_await RunAsync<TaskRecord>(
        executor,
        [this, task_id = created.id](
            Store::ResultCompletion<TaskRecord> complete) {
          store_->UpdateManagedTaskStateAsync(task_id, "failed",
                                              std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyTask(created.id);
    }
    co_return MakeManagedSessionFailureResponse(
        turn.error_code(), turn.error(), request,
        "managed task launch failed");
  }
  auto refreshed_task = co_await RunAsync<TaskRecord>(
      executor,
      [this, task_id = created.id](
          Store::ResultCompletion<TaskRecord> complete) {
        store_->GetTaskAsync(task_id, std::move(complete));
      });
  auto session_detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id = session.session_id](
          Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  LOG(INFO) << "created managed task: task_id=" << created.id
            << " session_id=" << session.session_id;
  json::object body;
  body["ok"] = true;
  body["task"] = TaskToJson(refreshed_task.ok() ? refreshed_task.value()
                                                : linked.value());
  if (session_detail.ok()) {
    body["session"] = ManagedSessionDetailToJson(session_detail.value());
    body["workspace"] =
        WorkspaceToJson(session_detail.value().session.workspace);
  } else {
    body["session"] = ManagedSessionToJson(session);
    body["workspace"] = WorkspaceToJson(session.workspace);
  }
  body["session_id"] = session.session_id;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleGetTask(
    std::int64_t task_id, const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<TaskDetailRecord>(
      executor,
      [this, task_id](Store::ResultCompletion<TaskDetailRecord> complete) {
        store_->GetTaskDetailAsync(task_id, std::move(complete));
      });
  if (!result.ok()) {
    if (result.error_code() == "task_not_found") {
      co_return MakeErrorResponse(http::status::not_found, "task_not_found",
                                  result.error(), request);
    }
    LOG(ERROR) << "task detail lookup failed: " << result.error();
    co_return MakeErrorResponse(http::status::internal_server_error,
                                "store_error", "task detail lookup failed",
                                request);
  }
  co_return MakeJsonResponse(http::status::ok,
                             TaskDetailToJson(result.value()), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRotateAttachCode(
    std::int64_t task_id,
    const http::request<http::string_body>& request) {
  const std::string attach_code = common::RandomHex(16);
  const std::string attach_code_hash =
      common::Sha256Digest::Compute(attach_code).ToHex();
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<TaskRecord>(
      executor,
      [this, task_id, attach_code_hash](
          Store::ResultCompletion<TaskRecord> complete) {
        store_->RotateAttachCodeAsync(task_id, attach_code_hash,
                                      std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request,
        "attach code rotation failed");
  }
  const TaskRecord& task = result.value();
  broadcaster_->NotifyTask(task.id);
  LOG(INFO) << "rotated attach code: task_id=" << task.id;
  json::object body;
  body["ok"] = true;
  body["task"] = TaskToJson(task);
  body["attach_code"] = attach_code;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCancelTask(
    std::int64_t task_id, const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<TaskCancelResult>(
      executor,
      [this, task_id](Store::ResultCompletion<TaskCancelResult> complete) {
        store_->CancelTaskAsync(task_id, std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request,
        "task cancellation failed");
  }
  const TaskCancelResult& cancelled = result.value();
  broadcaster_->NotifyTask(cancelled.task.id);
  for (const LeaseRecord& lease : cancelled.released_leases) {
    broadcaster_->NotifyLease(lease.id);
    PushLeaseEnded(lease);
  }
  for (const GateRecord& gate : cancelled.denied_gates) {
    broadcaster_->NotifyGate(gate.id);
    PushGateDecision(gate);
  }
  if (cancelled.task.execution_mode == protocol::kExecutionModeManaged &&
      !cancelled.task.owner_session.empty()) {
    co_await CancelManagedTurnBestEffort(executor,
                                         cancelled.task.owner_session);
  }
  LOG(INFO) << "cancelled task: task_id=" << cancelled.task.id;
  json::object body;
  body["ok"] = true;
  body["task"] = TaskToJson(cancelled.task);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleSendOperatorMessage(
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                parsed.error(), request);
  }
  const json::object& object = parsed.value();
  auto target_machine_id =
      GetNonEmptyStringField(object, "target_machine_id");
  if (!target_machine_id.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                target_machine_id.error(), request);
  }
  if (!common::IsValidMachineId(target_machine_id.value())) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "target_machine_id is invalid", request);
  }
  auto target_session_id =
      GetNonEmptyStringField(object, "target_session_id");
  if (!target_session_id.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                target_session_id.error(), request);
  }
  auto body = GetNonEmptyStringField(object, "body");
  if (!body.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                body.error(), request);
  }
  if (body.value().size() > protocol::kMaxAgentMessageBodyBytes) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "body exceeds maximum size", request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  std::string target_machine = std::move(target_machine_id).TakeValue();
  std::string target_session = std::move(target_session_id).TakeValue();
  std::string body_text = std::move(body).TakeValue();
  auto result = co_await RunAsync<protocol::AgentMessage>(
      executor,
      [this, target_machine = std::move(target_machine),
       target_session = std::move(target_session),
       body_text = std::move(body_text)](
          Store::ResultCompletion<protocol::AgentMessage> complete) mutable {
        store_->SendOperatorMessageAsync(
            std::move(target_machine), std::move(target_session),
            std::move(body_text), std::move(complete));
      });
  if (!result.ok()) {
    if (result.error_code() == "machine_not_found") {
      co_return MakeErrorResponse(http::status::not_found, "machine_not_found",
                                  result.error(), request);
    }
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request,
        "operator message send failed");
  }
  const protocol::AgentMessage& message = result.value();
  const json::object message_json = protocol::AgentMessageToJson(message);
  broadcaster_->NotifyAgentMessage(message.id);
  PushFrameToMachine(message.to_machine_id,
                     protocol::BuildAgentMessage(message_json));
  LOG(INFO) << "operator message queued: message_id=" << message.id
            << " to_machine_id=" << message.to_machine_id
            << " to_session_id=" << message.to_session_id;
  json::object response_body;
  response_body["ok"] = true;
  response_body["message"] = message_json;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(response_body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCreatePullRequest(
    std::int64_t task_id, const http::request<http::string_body>& request) {
  if (!config_.forge.Enabled() || forge_client_ == nullptr) {
    co_return MakeForgeFailureResponse(
        "forge_not_configured", "forge integration is not configured",
        request, "pull request creation failed");
  }
  std::string title_override;
  bool has_title = false;
  std::string body_override;
  bool has_body = false;
  if (!request.body().empty()) {
    auto parsed = ParseJsonObject(request.body());
    if (!parsed.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                  parsed.error(), request);
    }
    const json::object& object = parsed.value();
    if (const json::value* title = object.if_contains("title");
        title != nullptr) {
      if (!title->is_string() || title->as_string().empty()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "title must be a non-empty string",
                                    request);
      }
      if (title->as_string().size() > kMaxPullRequestTitleBytes) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "title is too long", request);
      }
      title_override = std::string(title->as_string());
      has_title = true;
    }
    if (const json::value* body = object.if_contains("body");
        body != nullptr) {
      if (!body->is_string()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "body must be a string", request);
      }
      if (body->as_string().size() > kMaxPullRequestBodyBytes) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "body is too long", request);
      }
      body_override = std::string(body->as_string());
      has_body = true;
    }
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto task_result = co_await RunAsync<TaskRecord>(
      executor, [this, task_id](Store::ResultCompletion<TaskRecord> complete) {
        store_->GetTaskAsync(task_id, std::move(complete));
      });
  if (!task_result.ok()) {
    co_return MakeForgeFailureResponse(
        task_result.error_code(), task_result.error(), request,
        "pull request task lookup failed");
  }
  const TaskRecord& task = task_result.value();
  const ForgeRepoConfig* repo_mapping =
      FindForgeRepo(config_.forge, task.repo);
  if (repo_mapping == nullptr) {
    co_return MakeForgeFailureResponse(
        "forge_not_configured",
        "task repo is not mapped to a forge repository", request,
        "pull request creation failed");
  }
  if (task.pull_request.has_value()) {
    co_return MakeForgeFailureResponse(
        "pull_request_exists", "task already has a pull request", request,
        "pull request creation failed");
  }
  if (task.branch.empty()) {
    co_return MakeForgeFailureResponse("invalid_state",
                                       "task has no branch yet", request,
                                       "pull request creation failed");
  }
  const std::string owner_repo = repo_mapping->owner_repo;
  const std::string requested_title =
      has_title ? title_override : task.title;
  const std::string requested_base =
      task.base_ref.empty() ? std::string("main") : task.base_ref;
  ForgePullRequestCreate forge_request;
  forge_request.title = requested_title;
  forge_request.body =
      has_body ? body_override
               : "Task #" + std::to_string(task.id) + ": " + task.goal;
  forge_request.head = task.branch;
  forge_request.base = requested_base;
  auto forge_result = co_await RunAsyncWithTimeout<ForgePullRequest>(
      executor,
      [client = forge_client_.get(), owner_repo, forge_request](
          ForgePullRequestCompletion complete) mutable {
        client->CreatePullRequest(owner_repo, std::move(forge_request),
                                  std::move(complete));
      },
      kForgeWaitTimeout, "forge_timeout", "timed out waiting for forge");
  if (!forge_result.ok()) {
    LOG(WARNING) << "pull request creation failed: task_id=" << task_id
                 << " code=" << forge_result.error_code()
                 << " error=" << forge_result.error();
    co_return MakeForgeFailureResponse(forge_result.error_code(),
                                       forge_result.error(), request,
                                       "pull request creation failed");
  }
  const ForgePullRequest created = forge_result.value();
  if (created.state != "open") {
    co_return MakeForgeFailureResponse(
        "invalid_forge_response",
        "forge created pull request is not open", request,
        "pull request creation failed");
  }
  const std::string pr_title =
      created.title.empty() ? requested_title : created.title;
  const std::string head_branch =
      created.head_branch.empty() ? task.branch : created.head_branch;
  const std::string base_branch =
      created.base_branch.empty() ? requested_base : created.base_branch;
  const std::int64_t pr_number = created.number;
  const std::string pr_url = created.url;
  auto saved = co_await RunAsync<TaskRecord>(
      executor,
      [this, task_id, pr_number, pr_url, pr_title, head_branch, base_branch](
          Store::ResultCompletion<TaskRecord> complete) mutable {
        store_->CreatePullRequestAsync(
            task_id, pr_number, std::move(pr_url), std::move(pr_title),
            std::move(head_branch), std::move(base_branch),
            std::move(complete));
      });
  if (!saved.ok()) {
    LOG(WARNING) << "failed to link forge pull request: task_id=" << task_id
                 << " pr=" << pr_number << " code=" << saved.error_code()
                 << " error=" << saved.error();
    co_return MakeForgeFailureResponse(saved.error_code(), saved.error(),
                                       request,
                                       "pull request linking failed");
  }
  const TaskRecord& updated = saved.value();
  broadcaster_->NotifyTask(updated.id);
  LOG(INFO) << "created pull request: task_id=" << updated.id
            << " pr=" << pr_number << " url=" << pr_url;
  json::object body;
  body["ok"] = true;
  if (updated.pull_request.has_value()) {
    body["pull_request"] = PullRequestToJson(*updated.pull_request);
  } else {
    body["pull_request"] = nullptr;
  }
  body["task"] = TaskToJson(updated);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRefreshPullRequest(
    std::int64_t task_id, const http::request<http::string_body>& request) {
  if (!config_.forge.Enabled() || forge_client_ == nullptr) {
    co_return MakeForgeFailureResponse(
        "forge_not_configured", "forge integration is not configured",
        request, "pull request refresh failed");
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto task_result = co_await RunAsync<TaskRecord>(
      executor, [this, task_id](Store::ResultCompletion<TaskRecord> complete) {
        store_->GetTaskAsync(task_id, std::move(complete));
      });
  if (!task_result.ok()) {
    co_return MakeForgeFailureResponse(
        task_result.error_code(), task_result.error(), request,
        "pull request task lookup failed");
  }
  const TaskRecord& task = task_result.value();
  if (!task.pull_request.has_value()) {
    co_return MakeForgeFailureResponse(
        "pull_request_not_found", "task has no pull request", request,
        "pull request refresh failed");
  }
  const ForgeRepoConfig* repo_mapping =
      FindForgeRepo(config_.forge, task.repo);
  if (repo_mapping == nullptr) {
    co_return MakeForgeFailureResponse(
        "forge_not_configured",
        "task repo is not mapped to a forge repository", request,
        "pull request refresh failed");
  }
  const std::string owner_repo = repo_mapping->owner_repo;
  const std::int64_t pr_number = task.pull_request->number;
  auto forge_result = co_await RunAsyncWithTimeout<ForgePullRequest>(
      executor,
      [client = forge_client_.get(), owner_repo, pr_number](
          ForgePullRequestCompletion complete) mutable {
        client->GetPullRequest(owner_repo, pr_number, std::move(complete));
      },
      kForgeWaitTimeout, "forge_timeout", "timed out waiting for forge");
  if (!forge_result.ok()) {
    LOG(WARNING) << "pull request refresh failed: task_id=" << task_id
                 << " pr=" << pr_number
                 << " code=" << forge_result.error_code()
                 << " error=" << forge_result.error();
    co_return MakeForgeFailureResponse(forge_result.error_code(),
                                       forge_result.error(), request,
                                       "pull request refresh failed");
  }
  const ForgePullRequest current = forge_result.value();
  PullRequestStateUpdate update;
  update.url = current.url;
  update.state = current.state;
  update.title = current.title;
  update.head_branch = current.head_branch;
  update.base_branch = current.base_branch;
  auto saved = co_await RunAsync<TaskRecord>(
      executor,
      [this, task_id, update = std::move(update)](
          Store::ResultCompletion<TaskRecord> complete) mutable {
        store_->RefreshPullRequestAsync(task_id, std::move(update),
                                        std::move(complete));
      });
  if (!saved.ok()) {
    co_return MakeForgeFailureResponse(saved.error_code(), saved.error(),
                                       request, "pull request refresh failed");
  }
  const TaskRecord& updated = saved.value();
  bool changed = false;
  if (updated.pull_request.has_value()) {
    const PullRequestRecord& before = *task.pull_request;
    const PullRequestRecord& after = *updated.pull_request;
    changed = before.number != after.number || before.url != after.url ||
              before.state != after.state || before.title != after.title ||
              before.head_branch != after.head_branch ||
              before.base_branch != after.base_branch ||
              before.merged_at_ms != after.merged_at_ms;
  }
  if (changed) {
    broadcaster_->NotifyTask(updated.id);
  }
  LOG(INFO) << "refreshed pull request: task_id=" << updated.id
            << " pr=" << pr_number
            << " state=" << (updated.pull_request.has_value()
                                  ? updated.pull_request->state
                                  : std::string("missing"));
  json::object body;
  body["ok"] = true;
  if (updated.pull_request.has_value()) {
    body["pull_request"] = PullRequestToJson(*updated.pull_request);
  } else {
    body["pull_request"] = nullptr;
  }
  body["task"] = TaskToJson(updated);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRevokeLease(
    std::int64_t lease_id, const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<LeaseRecord>(
      executor,
      [this, lease_id](Store::ResultCompletion<LeaseRecord> complete) {
        store_->RevokeLeaseAsync(lease_id, std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request, "lease revoke failed");
  }
  const LeaseRecord& lease = result.value();
  broadcaster_->NotifyLease(lease.id);
  PushLeaseEnded(lease);
  LOG(INFO) << "lease revoke processed: lease_id=" << lease.id
            << " task_id=" << lease.task_id << " state=" << lease.state;
  json::object body;
  body["ok"] = true;
  body["lease"] = LeaseToJson(lease);
  body["revoked"] = lease.state == "revoked";
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<common::Result<MachineRecord>>
HttpServer::Impl::ValidateManagedSessionTarget(
    const Executor& executor, const ManagedSessionProvisionOptions& options) {
  auto machine = co_await RunAsync<MachineRecord>(
      executor,
      [this, machine_id = options.machine_id](
          Store::ResultCompletion<MachineRecord> complete) {
        store_->GetMachineAsync(machine_id, std::move(complete));
      });
  if (!machine.ok()) {
    co_return common::Result<MachineRecord>::Failure(
        machine.error_code(), machine.error());
  }
  bool runtime_available = false;
  for (const protocol::RuntimeDescriptor& descriptor :
       machine.value().runtimes) {
    if (descriptor.name == options.runtime && descriptor.available) {
      runtime_available = true;
      break;
    }
  }
  if (!runtime_available) {
    co_return common::Result<MachineRecord>::Failure(
        "runtime_unavailable", "runtime is not available on machine");
  }
  if (options.workspace_kind == "git") {
    bool repo_available = false;
    for (const protocol::RepositoryDescriptor& descriptor :
         machine.value().repositories) {
      if (descriptor.name == options.repo) {
        repo_available = true;
        break;
      }
    }
    if (!repo_available) {
      co_return common::Result<MachineRecord>::Failure(
          "repository_unavailable",
          "repository is not advertised by machine");
    }
  }
  auto worker = FindReadyWorkerForMachine(options.machine_id);
  if (worker == nullptr) {
    co_return common::Result<MachineRecord>::Failure(
        "machine_offline", "machine has no online worker");
  }
  co_return common::Result<MachineRecord>::Success(machine.value());
}

asio::awaitable<common::Result<ManagedSessionRecord>>
HttpServer::Impl::ProvisionManagedSession(
    const Executor& executor, const ManagedSessionProvisionOptions& options) {
  auto target = co_await ValidateManagedSessionTarget(executor, options);
  if (!target.ok()) {
    co_return common::Result<ManagedSessionRecord>::Failure(
        target.error_code(), target.error());
  }
  if (!options.resume_history_session_id.empty()) {
    bool resume_supported = false;
    for (const protocol::RuntimeDescriptor& descriptor :
         target.value().runtimes) {
      if (descriptor.name == options.runtime && descriptor.available) {
        resume_supported =
            protocol::EffectiveSessionCapabilities(
                descriptor.adapter, descriptor.capabilities)
                .resume_history;
        break;
      }
    }
    if (!resume_supported) {
      co_return common::Result<ManagedSessionRecord>::Failure(
          std::string(protocol::kCapabilityNotSupported),
          "runtime adapter does not advertise resume_history");
    }
  }
  auto worker = FindReadyWorkerForMachine(options.machine_id);
  if (worker == nullptr) {
    co_return common::Result<ManagedSessionRecord>::Failure(
        "machine_offline", "machine has no online worker");
  }
  const std::string session_id = "sess-" + common::RandomHex(8);
  if (session_id == "sess-") {
    co_return common::Result<ManagedSessionRecord>::Failure(
        "store_error", "failed to allocate session id");
  }
  CreateManagedSessionInput input;
  input.session_id = session_id;
  input.machine_id = options.machine_id;
  input.connection_id = worker->connection_id;
  input.workspace_kind = options.workspace_kind;
  input.repo = options.repo;
  input.base_ref = options.base_ref;
  input.runtime = options.runtime;
  input.runtime_protocol_version = protocol::kAcpProtocolVersion;
  input.resume_history_session_id = options.resume_history_session_id;
  for (const protocol::RuntimeDescriptor& descriptor :
       target.value().runtimes) {
    if (descriptor.name == options.runtime && descriptor.available) {
      input.adapter = protocol::EffectiveAdapter(descriptor.adapter);
      input.capabilities = protocol::EffectiveSessionCapabilities(
          descriptor.adapter, descriptor.capabilities);
      break;
    }
  }
  auto created = co_await RunAsync<ManagedSessionRecord>(
      executor,
      [this, input = std::move(input)](
          Store::ResultCompletion<ManagedSessionRecord> complete) mutable {
        store_->CreateManagedSessionProvisioningAsync(std::move(input),
                                                      std::move(complete));
      });
  if (!created.ok()) {
    co_return common::Result<ManagedSessionRecord>::Failure(
        created.error_code(), created.error());
  }
  const ManagedSessionRecord provisioning = created.value();
  broadcaster_->NotifyManagedSession(session_id);
  protocol::ManagedSessionCreateRequest worker_request;
  worker_request.session_id = session_id;
  worker_request.workspace_id = provisioning.workspace_id;
  worker_request.workspace_kind = options.workspace_kind;
  worker_request.repo = options.repo;
  worker_request.base_ref = options.base_ref;
  worker_request.branch = options.branch;
  worker_request.runtime = options.runtime;
  worker_request.resume_history_session_id = options.resume_history_session_id;
  const std::string correlation = "create-" + session_id;
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildManagedSessionCreate(worker_request, correlation),
      correlation, std::chrono::seconds(30));
  if (!worker_result.ok()) {
    const std::string fail_code = worker_result.error_code().empty()
                                      ? "worker_failed"
                                      : worker_result.error_code();
    auto failed = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id, fail_code,
         fail_message = worker_result.error()](
            Store::ResultCompletion<ManagedSessionRecord> complete) {
          store_->FailManagedSessionProvisioningAsync(
              session_id, fail_code, fail_message, std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyManagedSession(session_id);
    }
    co_return common::Result<ManagedSessionRecord>::Failure(
        worker_result.error_code(), worker_result.error());
  }
  auto worker_created =
      protocol::ParseManagedSessionCreated(worker_result.value());
  if (!worker_created.ok()) {
    const std::string message = worker_created.error();
    auto failed = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id, message](
            Store::ResultCompletion<ManagedSessionRecord> complete) {
          store_->FailManagedSessionProvisioningAsync(
              session_id, "invalid_worker_response", message,
              std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyManagedSession(session_id);
    }
    co_return common::Result<ManagedSessionRecord>::Failure(
        "invalid_worker_response", message);
  }
  const protocol::ManagedSessionCreated& worker_session =
      worker_created.value();
  if (worker_session.session_id != session_id ||
      worker_session.workspace_id != provisioning.workspace_id ||
      worker_session.workspace_kind != options.workspace_kind ||
      worker_session.repo != options.repo ||
      worker_session.base_ref != options.base_ref ||
      worker_session.runtime != options.runtime ||
      (!options.branch.empty() &&
       worker_session.branch != options.branch)) {
    const std::string message =
        "worker managed session result does not match request";
    auto failed = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id, message](
            Store::ResultCompletion<ManagedSessionRecord> complete) {
          store_->FailManagedSessionProvisioningAsync(
              session_id, "invalid_worker_response", message,
              std::move(complete));
        });
    if (failed.ok()) {
      broadcaster_->NotifyManagedSession(session_id);
    }
    co_return common::Result<ManagedSessionRecord>::Failure(
        "invalid_worker_response", message);
  }
  CompleteManagedSessionInput complete_input;
  complete_input.session_id = session_id;
  complete_input.workspace_kind = worker_session.workspace_kind;
  complete_input.branch = worker_session.branch;
  complete_input.head_commit = worker_session.head_commit;
  complete_input.runtime_protocol_version =
      worker_session.runtime_protocol_version;
  complete_input.agent_name = worker_session.agent_name;
  complete_input.agent_version = worker_session.agent_version;
  auto ready = co_await RunAsync<ManagedSessionRecord>(
      executor,
      [this, complete_input = std::move(complete_input)](
          Store::ResultCompletion<ManagedSessionRecord> complete) mutable {
        store_->CompleteManagedSessionProvisioningAsync(
            std::move(complete_input), std::move(complete));
      });
  if (!ready.ok()) {
    co_return common::Result<ManagedSessionRecord>::Failure(
        ready.error_code(), ready.error());
  }
  broadcaster_->NotifyManagedSession(session_id);
  LOG(INFO) << "managed session created: session_id=" << session_id
            << " machine_id=" << ready.value().machine_id
            << " runtime=" << ready.value().runtime
            << " workspace_id=" << ready.value().workspace_id;
  co_return common::Result<ManagedSessionRecord>::Success(ready.value());
}

asio::awaitable<common::Result<ManagedSessionTurnRecord>>
HttpServer::Impl::StartManagedTurn(const Executor& executor,
                                  std::string session_id, std::string prompt) {
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](
          Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        detail.error_code(), detail.error());
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.can_prompt) {
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        std::string(protocol::kCapabilityNotSupported),
        "session adapter does not support prompts");
  }
  if (session.state == "running" || session.state == "waiting_gate") {
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        "session_busy", "session already has an active turn");
  }
  if (session.state != "idle") {
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        "invalid_state", "session is " + session.state);
  }
  auto turn_result = co_await RunAsync<ManagedSessionTurnRecord>(
      executor,
      [this, session_id](
          Store::ResultCompletion<ManagedSessionTurnRecord> complete) {
        store_->StartManagedTurnAsync(session_id, std::move(complete));
      });
  if (!turn_result.ok()) {
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        turn_result.error_code(), turn_result.error());
  }
  const ManagedSessionTurnRecord turn = turn_result.value();
  broadcaster_->NotifyManagedSession(session_id);
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr || worker->connection_id != session.connection_id) {
    auto aborted = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id, turn_id = turn.turn_id](
            Store::ResultCompletion<ManagedSessionRecord> complete) {
          store_->AbortManagedTurnStartAsync(
              session_id, turn_id, "worker_offline", "worker is not connected",
              std::move(complete));
        });
    if (aborted.ok()) {
      broadcaster_->NotifyManagedSession(session_id);
    }
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        "worker_offline", "worker is not connected");
  }
  protocol::ManagedSessionPromptRequest worker_request;
  worker_request.session_id = session_id;
  worker_request.turn_id = turn.turn_id;
  worker_request.prompt = std::move(prompt);
  const std::string correlation =
      "prompt-" + session_id + "-" + turn.turn_id;
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildManagedSessionPrompt(worker_request, correlation),
      correlation);
  auto fail_turn = [&](std::string_view code,
                       std::string_view message) -> asio::awaitable<void> {
    const std::string fail_code =
        code.empty() ? std::string("worker_error") : std::string(code);
    auto aborted = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id, turn_id = turn.turn_id, fail_code,
         fail_message = std::string(message)](
            Store::ResultCompletion<ManagedSessionRecord> complete) mutable {
          store_->AbortManagedTurnStartAsync(
              session_id, turn_id, fail_code, fail_message,
              std::move(complete));
        });
    if (aborted.ok()) {
      broadcaster_->NotifyManagedSession(session_id);
    } else {
      LOG(WARNING) << "failed to abort managed turn start: session_id="
                   << session_id << " turn_id=" << turn.turn_id
                   << " error=" << aborted.error();
    }
    co_return;
  };
  if (!worker_result.ok()) {
    const std::string error_code = worker_result.error_code();
    const std::string error_message = worker_result.error();
    co_await fail_turn(error_code, error_message);
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        error_code, error_message);
  }
  auto accepted =
      protocol::ParseManagedSessionPromptAccepted(worker_result.value());
  if (!accepted.ok() || accepted.value().session_id != session_id ||
      accepted.value().turn_id != turn.turn_id) {
    const std::string message =
        accepted.ok() ? "worker prompt acceptance does not match request"
                      : accepted.error();
    co_await fail_turn("invalid_worker_response", message);
    co_return common::Result<ManagedSessionTurnRecord>::Failure(
        "invalid_worker_response", message);
  }
  LOG(INFO) << "managed session prompt accepted: session_id=" << session_id
            << " turn_id=" << turn.turn_id;
  co_return common::Result<ManagedSessionTurnRecord>::Success(turn);
}

asio::awaitable<void> HttpServer::Impl::CancelManagedTurnBestEffort(
    const Executor& executor, const std::string& session_id) {
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](
          Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return;
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.can_cancel) {
    co_return;
  }
  if ((session.state != "running" && session.state != "waiting_gate") ||
      session.active_turn_id.empty()) {
    co_return;
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr || worker->connection_id != session.connection_id) {
    co_return;
  }
  protocol::ManagedSessionCancelRequest worker_request;
  worker_request.session_id = session_id;
  worker_request.turn_id = session.active_turn_id;
  const std::string correlation =
      "cancel-" + session_id + "-" + session.active_turn_id;
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildManagedSessionCancel(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    LOG(WARNING) << "best-effort managed cancel failed: session_id="
                 << session_id << " error=" << worker_result.error();
    co_return;
  }
  auto accepted =
      protocol::ParseManagedSessionCancelAccepted(worker_result.value());
  if (!accepted.ok() || accepted.value().session_id != session_id ||
      accepted.value().turn_id != session.active_turn_id) {
    LOG(WARNING) << "best-effort managed cancel response mismatch: session_id="
                 << session_id;
  }
  co_return;
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCreateManagedSession(
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                parsed.error(), request);
  }
  const json::object object = std::move(parsed).TakeValue();
  auto machine_id = GetNonEmptyStringField(object, "machine_id");
  if (!machine_id.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                machine_id.error(), request);
  }
  auto runtime = GetNonEmptyStringField(object, "runtime");
  if (!runtime.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                runtime.error(), request);
  }
  std::string workspace_kind = "git";
  if (const json::value* kind_value = object.if_contains("workspace_kind")) {
    if (!kind_value->is_string()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "workspace_kind must be a string", request);
    }
    workspace_kind = std::string(kind_value->as_string());
  }
  std::string repo;
  if (const json::value* repo_value = object.if_contains("repo")) {
    if (!repo_value->is_string()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "repo must be a string", request);
    }
    repo = std::string(repo_value->as_string());
  }
  std::string base_ref;
  if (const json::value* base_ref_value = object.if_contains("base_ref")) {
    if (!base_ref_value->is_string()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "base_ref must be a string", request);
    }
    base_ref = std::string(base_ref_value->as_string());
  }
  if (!IsValidResourceName(machine_id.value()) ||
      !IsValidResourceName(runtime.value())) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "machine_id or runtime is invalid", request);
  }
  std::string resume_history_session_id;
  if (const json::value* resume_value =
          object.if_contains("resume_history_session_id")) {
    if (!resume_value->is_string()) {
      co_return MakeErrorResponse(
          http::status::bad_request, "invalid_request",
          "resume_history_session_id must be a string", request);
    }
    resume_history_session_id = std::string(resume_value->as_string());
    if (resume_history_session_id.size() > 128 ||
        !IsValidResourceName(resume_history_session_id)) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "resume_history_session_id is invalid",
                                  request);
    }
  }
  if (workspace_kind == "git") {
    if (!IsValidResourceName(repo) || base_ref.empty() ||
        base_ref.size() > 256) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                  "git workspace requires repo and base_ref",
                                  request);
    }
  } else if (workspace_kind == "scratch") {
    if (!repo.empty() || !base_ref.empty()) {
      co_return MakeErrorResponse(
          http::status::bad_request, "invalid_request",
          "scratch workspace must not specify repo or base_ref", request);
    }
  } else {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "workspace_kind must be git or scratch",
                                request);
  }
  ManagedSessionProvisionOptions options;
  options.machine_id = machine_id.value();
  options.runtime = runtime.value();
  options.workspace_kind = workspace_kind;
  options.repo = repo;
  options.base_ref = base_ref;
  options.resume_history_session_id = resume_history_session_id;
  const Executor executor = co_await asio::this_coro::executor;
  auto provisioned = co_await ProvisionManagedSession(executor, options);
  if (!provisioned.ok()) {
    co_return MakeManagedSessionFailureResponse(
        provisioned.error_code(), provisioned.error(), request,
        "managed session create failed");
  }
  json::object body;
  body["ok"] = true;
  body["session"] = ManagedSessionToJson(provisioned.value());
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleGetManagedSession(
    const std::string& session_id,
    const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeManagedSessionFailureResponse(
        result.error_code(), result.error(), request,
        "managed session lookup failed");
  }
  co_return MakeJsonResponse(
      http::status::ok,
      json::value(ManagedSessionDetailToJson(result.value())), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandlePromptManagedSession(
    const std::string& session_id,
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                parsed.error(), request);
  }
  auto prompt = GetNonEmptyStringField(parsed.value(), "prompt");
  if (!prompt.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                prompt.error(), request);
  }
  if (prompt.value().size() > protocol::kMaxPromptBytes) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "prompt exceeds maximum size", request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto turn = co_await StartManagedTurn(executor, session_id, prompt.value());
  if (!turn.ok()) {
    co_return MakeManagedSessionFailureResponse(
        turn.error_code(), turn.error(), request,
        "managed session prompt failed");
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["turn_id"] = turn.value().turn_id;
  body["turn"] = ManagedSessionTurnToJson(turn.value());
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCancelManagedSession(
    const std::string& session_id,
    const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeManagedSessionFailureResponse(
        detail.error_code(), detail.error(), request,
        "managed session cancel failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.can_cancel) {
    co_return MakeErrorResponse(http::status::conflict,
                                protocol::kCapabilityNotSupported,
                                "session adapter does not support cancel",
                                request);
  }
  if ((session.state != "running" && session.state != "waiting_gate") ||
      session.active_turn_id.empty()) {
    co_return MakeErrorResponse(http::status::conflict, "invalid_state",
                                "session has no active turn", request);
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr || worker->connection_id != session.connection_id) {
    co_return MakeManagedSessionFailureResponse(
        "worker_offline", "worker is not connected", request,
        "managed session cancel failed");
  }
  protocol::ManagedSessionCancelRequest worker_request;
  worker_request.session_id = session_id;
  worker_request.turn_id = session.active_turn_id;
  const std::string correlation =
      "cancel-" + session_id + "-" + session.active_turn_id;
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildManagedSessionCancel(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeManagedSessionFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "managed session cancel failed");
  }
  auto accepted =
      protocol::ParseManagedSessionCancelAccepted(worker_result.value());
  if (!accepted.ok() || accepted.value().session_id != session_id ||
      accepted.value().turn_id != session.active_turn_id) {
    const std::string message =
        accepted.ok() ? "worker cancel acceptance does not match request"
                      : accepted.error();
    co_return MakeManagedSessionFailureResponse(
        "invalid_worker_response", message, request,
        "managed session cancel failed");
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["turn_id"] = session.active_turn_id;
  body["accepted"] = true;
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleCloseManagedSession(
    const std::string& session_id,
    const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeManagedSessionFailureResponse(
        detail.error_code(), detail.error(), request,
        "managed session close failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.can_close) {
    co_return MakeErrorResponse(http::status::conflict,
                                protocol::kCapabilityNotSupported,
                                "session adapter does not support closing",
                                request);
  }
  ManagedSessionRecord closed = session;
  if (session.state != "closed") {
    auto closed_result = co_await RunAsync<ManagedSessionRecord>(
        executor,
        [this, session_id](
            Store::ResultCompletion<ManagedSessionRecord> complete) {
          store_->CloseManagedSessionAsync(session_id, std::move(complete));
        });
    if (!closed_result.ok()) {
      co_return MakeManagedSessionFailureResponse(
          closed_result.error_code(), closed_result.error(), request,
          "managed session close failed");
    }
    closed = closed_result.value();
    broadcaster_->NotifyManagedSession(session_id);
    auto worker = FindReadyWorkerForMachine(session.machine_id);
    if (worker != nullptr && worker->connection_id == session.connection_id) {
      protocol::ManagedSessionCloseRequest worker_request;
      worker_request.session_id = session_id;
      const std::string correlation = "close-" + session_id;
      auto worker_result = co_await SendWorkerRequest(
          executor, worker,
          protocol::BuildManagedSessionClose(worker_request, correlation),
          correlation);
      if (!worker_result.ok()) {
        LOG(WARNING) << "worker close request failed: session_id="
                     << session_id
                     << " error_code=" << worker_result.error_code()
                     << " error=" << worker_result.error();
      } else {
        auto worker_closed =
            protocol::ParseManagedSessionClosed(worker_result.value());
        if (!worker_closed.ok() ||
            worker_closed.value().session_id != session_id) {
          LOG(WARNING) << "worker close response invalid: session_id="
                       << session_id;
        }
      }
    }
  }
  json::object body;
  body["ok"] = true;
  body["session"] = ManagedSessionToJson(closed);
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleListManagedSessionItems(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParseQueryParams(query);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_query",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeManagedSessionFailureResponse(
        detail.error_code(), detail.error(), request,
        "managed session items lookup failed");
  }
  const ManagedSessionRecord& session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.streaming_items) {
    co_return MakeErrorResponse(
        http::status::conflict, protocol::kCapabilityNotSupported,
        "session adapter does not expose streaming items", request);
  }
  const std::int64_t after_seq = params.value().after_seq;
  const int limit = params.value().limit;
  auto result = co_await RunAsync<SessionItemPage>(
      executor,
      [this, session_id, after_seq, limit](
          Store::ResultCompletion<SessionItemPage> complete) {
        store_->ListSessionItemsAsync(session_id, after_seq, limit,
                                      std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeManagedSessionFailureResponse(
        result.error_code(), result.error(), request,
        "managed session items lookup failed");
  }
  const SessionItemPage& page = result.value();
  json::array items;
  for (const SessionItemRecord& item : page.items) {
    items.push_back(SessionItemRecordToJson(item));
  }
  json::object body;
  body["ok"] = true;
  body["items"] = std::move(items);
  body["next_cursor"] = page.next_cursor;
  body["has_more"] = page.has_more;
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleListWorkspaceFiles(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParseWorkspaceQuery(query);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeWorkspaceFailureResponse(
        detail.error_code(), detail.error(), request,
        "workspace file list failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.workspace_files) {
    co_return MakeWorkspaceFailureResponse(
        protocol::kCapabilityNotSupported,
        "session adapter does not support workspace files", request,
        "workspace file list failed");
  }
  if (session.workspace.state != "ready") {
    co_return MakeWorkspaceFailureResponse(
        "workspace_not_ready", "workspace is " + session.workspace.state,
        request, "workspace file list failed");
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "workspace file list failed");
  }
  protocol::WorkspaceListRequest worker_request;
  worker_request.workspace_id = session.workspace_id;
  worker_request.workspace_kind = session.workspace.kind;
  worker_request.repo = session.workspace.repo;
  worker_request.path = params.value().path;
  worker_request.depth = params.value().depth;
  worker_request.limit = params.value().limit;
  const std::string correlation =
      "files-" + session_id + "-" + common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildWorkspaceList(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "workspace file list failed");
  }
  auto parsed = protocol::ParseWorkspaceListed(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "workspace file list failed");
  }
  const protocol::WorkspaceListResult& result = parsed.value();
  if (result.workspace_id != session.workspace_id) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker workspace list result does not match request", request,
        "workspace file list failed");
  }
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "workspace file list failed");
  }
  json::array entries;
  for (const protocol::WorkspaceEntry& entry : result.entries) {
    json::object entry_object;
    entry_object["path"] = entry.path;
    entry_object["name"] = entry.name;
    entry_object["type"] = entry.type;
    entry_object["size"] = entry.size;
    entry_object["symlink"] = entry.symlink;
    entries.push_back(std::move(entry_object));
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["workspace_id"] = session.workspace_id;
  body["path"] = result.path;
  body["depth"] = result.depth;
  body["limit"] = result.entry_limit;
  body["entry_limit"] = result.entry_limit;
  body["truncated"] = result.truncated;
  body["entries"] = std::move(entries);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleReadWorkspaceFile(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParseWorkspaceQuery(query);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                params.error(), request);
  }
  if (params.value().path.empty()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "path is required", request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeWorkspaceFailureResponse(
        detail.error_code(), detail.error(), request,
        "workspace file read failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.workspace_files) {
    co_return MakeWorkspaceFailureResponse(
        protocol::kCapabilityNotSupported,
        "session adapter does not support workspace files", request,
        "workspace file read failed");
  }
  if (session.workspace.state != "ready") {
    co_return MakeWorkspaceFailureResponse(
        "workspace_not_ready", "workspace is " + session.workspace.state,
        request, "workspace file read failed");
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "workspace file read failed");
  }
  protocol::WorkspaceReadRequest worker_request;
  worker_request.workspace_id = session.workspace_id;
  worker_request.workspace_kind = session.workspace.kind;
  worker_request.repo = session.workspace.repo;
  worker_request.path = params.value().path;
  const std::string correlation =
      "file-" + session_id + "-" + common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildWorkspaceRead(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "workspace file read failed");
  }
  auto parsed = protocol::ParseWorkspaceReadResult(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "workspace file read failed");
  }
  const protocol::WorkspaceReadResult& result = parsed.value();
  if (result.workspace_id != session.workspace_id) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker workspace read result does not match request", request,
        "workspace file read failed");
  }
  if (!result.ok) {
    json::object extra;
    extra["ok"] = false;
    extra["session_id"] = session_id;
    extra["workspace_id"] = session.workspace_id;
    extra["path"] = result.path;
    extra["size"] = result.size;
    extra["encoding"] = result.encoding;
    extra["binary"] = result.binary;
    extra["too_large"] = result.too_large;
    extra["truncated"] = result.truncated;
    extra["max_bytes"] = result.max_bytes;
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "workspace file read failed", &extra);
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["workspace_id"] = session.workspace_id;
  body["path"] = result.path;
  body["size"] = result.size;
  body["encoding"] = result.encoding;
  body["binary"] = result.binary;
  body["too_large"] = result.too_large;
  body["truncated"] = result.truncated;
  body["max_bytes"] = result.max_bytes;
  body["content"] = result.content;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleGetWorkspaceGitStatus(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParseWorkspaceQuery(query);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeWorkspaceFailureResponse(
        detail.error_code(), detail.error(), request,
        "workspace git status failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.workspace_git) {
    co_return MakeWorkspaceFailureResponse(
        protocol::kCapabilityNotSupported,
        "session adapter does not support workspace git", request,
        "workspace git status failed");
  }
  if (session.workspace.state != "ready") {
    co_return MakeWorkspaceFailureResponse(
        "workspace_not_ready", "workspace is " + session.workspace.state,
        request, "workspace git status failed");
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "workspace git status failed");
  }
  protocol::WorkspaceGitStatusRequest worker_request;
  worker_request.workspace_id = session.workspace_id;
  worker_request.workspace_kind = session.workspace.kind;
  worker_request.repo = session.workspace.repo;
  worker_request.path = params.value().path;
  const std::string correlation =
      "git-status-" + session_id + "-" + common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildWorkspaceGitStatus(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "workspace git status failed");
  }
  auto parsed =
      protocol::ParseWorkspaceGitStatusResult(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "workspace git status failed");
  }
  const protocol::WorkspaceGitStatusResult& result = parsed.value();
  if (result.workspace_id != session.workspace_id) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker workspace git status result does not match request", request,
        "workspace git status failed");
  }
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "workspace git status failed");
  }
  json::array entries;
  for (const protocol::WorkspaceGitStatusEntry& entry : result.entries) {
    json::object entry_object;
    entry_object["path"] = entry.path;
    entry_object["state"] = entry.state;
    if (!entry.index_status.empty()) {
      entry_object["index_status"] = entry.index_status;
    }
    if (!entry.worktree_status.empty()) {
      entry_object["worktree_status"] = entry.worktree_status;
    }
    if (!entry.original_path.empty()) {
      entry_object["original_path"] = entry.original_path;
    }
    entry_object["untracked"] = entry.untracked;
    entries.push_back(std::move(entry_object));
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["workspace_id"] = session.workspace_id;
  body["path"] = result.path;
  body["clean"] = result.clean;
  body["truncated"] = result.truncated;
  body["entries"] = std::move(entries);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleGetWorkspaceGitDiff(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParseWorkspaceQuery(query);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeWorkspaceFailureResponse(
        detail.error_code(), detail.error(), request,
        "workspace git diff failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.workspace_git) {
    co_return MakeWorkspaceFailureResponse(
        protocol::kCapabilityNotSupported,
        "session adapter does not support workspace git", request,
        "workspace git diff failed");
  }
  if (session.workspace.state != "ready") {
    co_return MakeWorkspaceFailureResponse(
        "workspace_not_ready", "workspace is " + session.workspace.state,
        request, "workspace git diff failed");
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "workspace git diff failed");
  }
  protocol::WorkspaceGitDiffRequest worker_request;
  worker_request.workspace_id = session.workspace_id;
  worker_request.workspace_kind = session.workspace.kind;
  worker_request.repo = session.workspace.repo;
  worker_request.path = params.value().path;
  const std::string correlation =
      "git-diff-" + session_id + "-" + common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildWorkspaceGitDiff(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "workspace git diff failed");
  }
  auto parsed = protocol::ParseWorkspaceGitDiffResult(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "workspace git diff failed");
  }
  const protocol::WorkspaceGitDiffResult& result = parsed.value();
  if (result.workspace_id != session.workspace_id) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker workspace git diff result does not match request", request,
        "workspace git diff failed");
  }
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "workspace git diff failed");
  }
  json::array untracked;
  for (const std::string& path : result.untracked) {
    untracked.push_back(json::value(path));
  }
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["workspace_id"] = session.workspace_id;
  body["path"] = result.path;
  body["diff"] = result.diff;
  body["truncated"] = result.truncated;
  body["has_changes"] = result.has_changes;
  body["max_bytes"] = result.max_bytes;
  body["untracked"] = std::move(untracked);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRemoveManagedWorkspace(
    const std::string& session_id,
    const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto detail = co_await RunAsync<ManagedSessionDetail>(
      executor,
      [this, session_id](Store::ResultCompletion<ManagedSessionDetail> complete) {
        store_->GetManagedSessionAsync(session_id, std::move(complete));
      });
  if (!detail.ok()) {
    co_return MakeWorkspaceFailureResponse(
        detail.error_code(), detail.error(), request,
        "workspace removal failed");
  }
  const ManagedSessionRecord session = detail.value().session;
  const protocol::SessionCapabilities capabilities =
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities);
  if (!capabilities.workspace_remove) {
    co_return MakeWorkspaceFailureResponse(
        protocol::kCapabilityNotSupported,
        "session adapter does not support workspace removal", request,
        "workspace removal failed");
  }
  auto removable = co_await RunAsync<WorkspaceRecord>(
      executor,
      [this, workspace_id = session.workspace_id](
          Store::ResultCompletion<WorkspaceRecord> complete) {
        store_->CheckWorkspaceRemovableAsync(workspace_id,
                                             std::move(complete));
      });
  if (!removable.ok()) {
    co_return MakeWorkspaceFailureResponse(
        removable.error_code(), removable.error(), request,
        "workspace removal failed");
  }
  auto worker = FindReadyWorkerForMachine(session.machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "workspace removal failed");
  }
  protocol::WorkspaceRemoveRequest worker_request;
  worker_request.workspace_id = session.workspace_id;
  worker_request.workspace_kind = session.workspace.kind;
  worker_request.repo = session.workspace.repo;
  const std::string correlation =
      "workspace-remove-" + session_id + "-" + common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildWorkspaceRemove(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "workspace removal failed");
  }
  auto parsed = protocol::ParseWorkspaceRemoved(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "workspace removal failed");
  }
  const protocol::WorkspaceRemoveResult& result = parsed.value();
  if (result.workspace_id != session.workspace_id ||
      result.workspace_kind != session.workspace.kind) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker workspace removal result does not match request", request,
        "workspace removal failed");
  }
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "workspace removal failed");
  }
  auto marked = co_await RunAsync<WorkspaceRecord>(
      executor,
      [this, workspace_id = session.workspace_id](
          Store::ResultCompletion<WorkspaceRecord> complete) {
        store_->MarkWorkspaceRemovedAsync(workspace_id, std::move(complete));
      });
  if (!marked.ok()) {
    co_return MakeWorkspaceFailureResponse(
        marked.error_code(), marked.error(), request,
        "workspace removal failed");
  }
  ManagedSessionRecord updated_session = session;
  updated_session.workspace = marked.value();
  broadcaster_->NotifyManagedSession(session_id);
  LOG(INFO) << "workspace removed: session_id=" << session_id
            << " workspace_id=" << session.workspace_id
            << " kind=" << session.workspace.kind;
  json::object body;
  body["ok"] = true;
  body["session_id"] = session_id;
  body["workspace_id"] = session.workspace_id;
  body["workspace"] = WorkspaceToJson(marked.value());
  body["session"] = ManagedSessionToJson(updated_session);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleListPiWebHistory(
    std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParsePiWebHistoryQuery(
      query, protocol::kDefaultPiWebHistoryListLimit,
      protocol::kMaxPiWebHistoryListLimit);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_query",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto worker = FindReadyWorkerForMachine(params.value().machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "Pi Web history list failed");
  }
  protocol::PiWebHistoryListRequest worker_request;
  worker_request.offset = params.value().offset;
  worker_request.limit = params.value().limit;
  const std::string correlation =
      "history-list-" + params.value().machine_id + "-" +
      common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildPiWebHistoryList(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "Pi Web history list failed");
  }
  auto parsed =
      protocol::ParsePiWebHistoryListed(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "Pi Web history list failed");
  }
  const protocol::PiWebHistoryListResult& result = parsed.value();
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "Pi Web history list failed");
  }
  json::array sessions;
  for (const protocol::PiWebHistorySession& session : result.sessions) {
    json::object entry;
    entry["session_id"] = session.session_id;
    entry["title"] = session.title;
    entry["preview"] = session.preview;
    entry["working_dir"] = session.working_dir;
    entry["message_count"] = session.message_count;
    entry["created_at_ms"] = session.created_at_ms;
    entry["modified_at_ms"] = session.modified_at_ms;
    sessions.push_back(std::move(entry));
  }
  json::object body;
  body["ok"] = true;
  body["machine_id"] = params.value().machine_id;
  body["offset"] = result.offset;
  body["limit"] = result.limit;
  body["total"] = result.total;
  body["has_more"] = result.has_more;
  body["sessions"] = std::move(sessions);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleReadPiWebHistory(
    const std::string& session_id, std::string_view query,
    const http::request<http::string_body>& request) {
  auto params = ParsePiWebHistoryQuery(
      query, protocol::kDefaultPiWebHistoryMessageLimit,
      protocol::kMaxPiWebHistoryMessageLimit);
  if (!params.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_query",
                                params.error(), request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto worker = FindReadyWorkerForMachine(params.value().machine_id);
  if (worker == nullptr) {
    co_return MakeWorkspaceFailureResponse(
        "worker_offline", "machine has no online worker", request,
        "Pi Web history read failed");
  }
  protocol::PiWebHistoryReadRequest worker_request;
  worker_request.session_id = session_id;
  worker_request.before_offset = params.value().before_offset;
  worker_request.limit = params.value().limit;
  const std::string correlation =
      "history-read-" + params.value().machine_id + "-" +
      common::RandomHex(6);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker,
      protocol::BuildPiWebHistoryRead(worker_request, correlation),
      correlation);
  if (!worker_result.ok()) {
    co_return MakeWorkspaceFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "Pi Web history read failed");
  }
  auto parsed =
      protocol::ParsePiWebHistoryReadResult(worker_result.value());
  if (!parsed.ok()) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response", parsed.error(), request,
        "Pi Web history read failed");
  }
  const protocol::PiWebHistoryReadResult& result = parsed.value();
  if (!result.ok) {
    co_return MakeWorkspaceFailureResponse(
        result.code, result.message, request,
        "Pi Web history read failed");
  }
  if (result.session_id != session_id) {
    co_return MakeWorkspaceFailureResponse(
        "invalid_worker_response",
        "worker history read result does not match request", request,
        "Pi Web history read failed");
  }
  json::array messages;
  for (const protocol::PiWebHistoryMessage& message : result.messages) {
    json::object entry;
    entry["message_id"] = message.message_id;
    entry["role"] = message.role;
    entry["text"] = message.text;
    entry["thinking"] = message.thinking;
    entry["tool_name"] = message.tool_name;
    entry["tool_call_id"] = message.tool_call_id;
    entry["is_error"] = message.is_error;
    entry["truncated"] = message.truncated;
    entry["timestamp_ms"] = message.timestamp_ms;
    messages.push_back(std::move(entry));
  }
  json::object body;
  body["ok"] = true;
  body["machine_id"] = params.value().machine_id;
  body["session_id"] = session_id;
  body["title"] = result.title;
  body["working_dir"] = result.working_dir;
  body["message_count"] = result.message_count;
  body["next_before_offset"] = result.next_before_offset;
  body["has_more"] = result.has_more;
  body["messages"] = std::move(messages);
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleDecideGate(
    std::int64_t gate_id, bool approve,
    const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<GateDecisionResult>(
      executor, [this, gate_id, approve](
                    Store::ResultCompletion<GateDecisionResult> complete) {
        store_->DecideGateAsync(gate_id, approve, std::move(complete));
      });
  if (!result.ok()) {
    co_return MakeMutationFailureResponse(
        result.error_code(), result.error(), request, "gate decision failed");
  }
  const GateDecisionResult& decided = result.value();
  if (decided.gate.task_id > 0) {
    broadcaster_->NotifyTask(decided.task.id);
  } else if (!decided.gate.session_id.empty()) {
    broadcaster_->NotifyManagedSession(decided.gate.session_id);
  }
  broadcaster_->NotifyGate(decided.gate.id);
  PushGateDecision(decided.gate);
  for (const LeaseRecord& lease : decided.released_leases) {
    broadcaster_->NotifyLease(lease.id);
    PushLeaseEnded(lease);
  }
  LOG(INFO) << (approve ? "approved" : "denied")
            << " gate: gate_id=" << decided.gate.id
            << " task_id=" << decided.gate.task_id
            << " session_id=" << decided.gate.session_id;
  json::object body;
  body["ok"] = true;
  body["gate"] = GateToJson(decided.gate);
  if (decided.gate.task_id > 0) {
    body["task"] = TaskToJson(decided.task);
  } else {
    body["task"] = nullptr;
  }
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

std::shared_ptr<WorkerConnection>
HttpServer::Impl::FindReadyWorkerForMachine(const std::string& machine_id) {
  for (const auto& worker : CollectWorkersForMachine(machine_id)) {
    if (worker->ready_for_pushes.load()) {
      return worker;
    }
  }
  return nullptr;
}

asio::awaitable<common::Result<json::object>>
HttpServer::Impl::SendWorkerRequest(const Executor& waiting_executor,
                                    std::shared_ptr<WorkerConnection> worker,
                                    std::string frame,
                                    std::string correlation_id,
                                    std::chrono::milliseconds timeout) {
  if (worker == nullptr) {
    co_return common::Result<json::object>::Failure(
        "worker_offline", "machine has no online worker");
  }
  std::weak_ptr<WorkerConnection> weak_worker = worker;
  const std::string request_correlation_id = correlation_id;
  auto result = co_await RunAsyncWithTimeout<json::object>(
      waiting_executor,
      [worker, request_correlation_id, frame = std::move(frame)](
          WorkerRequestCompletion complete) mutable {
        asio::post(worker->executor,
                   [worker, request_correlation_id, frame = std::move(frame),
                    complete = std::move(complete)]() mutable {
                     worker->SendRequest(request_correlation_id,
                                         std::move(frame),
                                         std::move(complete));
                   });
      },
      timeout, "worker_timeout",
      "timed out waiting for worker response");
  if (!result.ok() && result.error_code() == "worker_timeout") {
    asio::post(worker->executor,
               [weak_worker, request_correlation_id]() {
                 if (auto locked = weak_worker.lock()) {
                   locked->CancelRequest(request_correlation_id);
                 }
               });
  }
  co_return result;
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleExportCheckpoint(
    std::int64_t task_id, const http::request<http::string_body>& request) {
  std::string system_prompt;
  if (!request.body().empty()) {
    auto parsed_body = ParseJsonObject(request.body());
    if (!parsed_body.ok()) {
      co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                  parsed_body.error(), request);
    }
    const json::value* prompt =
        parsed_body.value().if_contains("system_prompt");
    if (prompt != nullptr) {
      if (!prompt->is_string()) {
        co_return MakeErrorResponse(http::status::bad_request,
                                    "invalid_request",
                                    "system_prompt must be a string", request);
      }
      system_prompt = std::string(prompt->as_string());
    }
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto source = co_await RunAsync<CheckpointExportSource>(
      executor,
      [this, task_id](Store::ResultCompletion<CheckpointExportSource>
                          complete) {
        store_->PrepareCheckpointExportAsync(task_id, std::move(complete));
      });
  if (!source.ok()) {
    co_return MakeCheckpointFailureResponse(
        source.error_code(), source.error(), request,
        "checkpoint export preparation failed");
  }
  auto worker = FindReadyWorkerForMachine(source.value().machine_id);
  if (worker == nullptr) {
    co_return MakeCheckpointFailureResponse(
        "worker_offline", "source machine has no online worker", request,
        "checkpoint export failed");
  }
  protocol::CheckpointExportRequest export_request;
  export_request.task_id = source.value().task_id;
  export_request.session_id = source.value().session_id;
  export_request.system_prompt = system_prompt;
  export_request.events = source.value().events;
  const std::string correlation_id =
      "checkpoint-export-" + common::RandomHex(8);
  const std::string frame =
      protocol::BuildCheckpointExportRequest(export_request, correlation_id);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker, frame, correlation_id);
  if (!worker_result.ok()) {
    co_return MakeCheckpointFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "checkpoint export failed");
  }
  auto exported = protocol::ParseCheckpointExported(worker_result.value());
  if (!exported.ok()) {
    LOG(ERROR) << "invalid checkpoint_exported response: "
               << exported.error();
    co_return MakeCheckpointFailureResponse(
        "invalid_worker_response", "invalid checkpoint_exported response",
        request, "checkpoint export failed");
  }
  if (!exported.value().ok) {
    co_return MakeCheckpointFailureResponse(
        exported.value().code, exported.value().message, request,
        "worker checkpoint export failed");
  }
  auto validated =
      protocol::ValidateNeutralCheckpoint(exported.value().checkpoint);
  if (!validated.ok()) {
    LOG(ERROR) << "worker produced invalid checkpoint: " << validated.error();
    co_return MakeCheckpointFailureResponse(
        "invalid_worker_response", validated.error(), request,
        "checkpoint export failed");
  }
  if (validated.value().task_id != task_id ||
      validated.value().source_machine != source.value().machine_id ||
      validated.value().dropped_fields_note !=
          exported.value().dropped_fields_note) {
    LOG(ERROR) << "worker checkpoint does not match the export request";
    co_return MakeCheckpointFailureResponse(
        "invalid_worker_response",
        "worker checkpoint does not match the export request", request,
        "checkpoint export failed");
  }
  NewCheckpoint new_checkpoint;
  new_checkpoint.task_id = task_id;
  new_checkpoint.source_machine = source.value().machine_id;
  new_checkpoint.payload = exported.value().checkpoint;
  new_checkpoint.dropped_fields_note =
      validated.value().dropped_fields_note;
  auto created = co_await RunAsync<CheckpointRecord>(
      executor,
      [this, new_checkpoint = std::move(new_checkpoint)](
          Store::ResultCompletion<CheckpointRecord> complete) mutable {
        store_->CreateCheckpointAsync(std::move(new_checkpoint),
                                      std::move(complete));
      });
  if (!created.ok()) {
    co_return MakeCheckpointFailureResponse(
        created.error_code(), created.error(), request,
        "checkpoint creation failed");
  }
  broadcaster_->NotifyCheckpoint(created.value().id);
  LOG(INFO) << "checkpoint exported: checkpoint_id=" << created.value().id
            << " task_id=" << task_id
            << " source_machine=" << source.value().machine_id
            << " events=" << export_request.events.size();
  json::object body;
  body["ok"] = true;
  body["checkpoint"] = CheckpointToJson(created.value());
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleImportCheckpoint(
    std::int64_t checkpoint_id,
    const http::request<http::string_body>& request) {
  auto parsed_body = ParseJsonObject(request.body());
  if (!parsed_body.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_json",
                                parsed_body.error(), request);
  }
  auto machine_id = protocol::GetStringField(parsed_body.value(), "machine_id");
  if (!machine_id.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                machine_id.error(), request);
  }
  if (!common::IsValidMachineId(machine_id.value())) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "machine_id is invalid", request);
  }
  const Executor executor = co_await asio::this_coro::executor;
  auto record = co_await RunAsync<CheckpointRecord>(
      executor,
      [this, checkpoint_id](Store::ResultCompletion<CheckpointRecord>
                                complete) {
        store_->GetCheckpointAsync(checkpoint_id, std::move(complete));
      });
  if (!record.ok()) {
    co_return MakeCheckpointFailureResponse(
        record.error_code(), record.error(), request,
        "checkpoint lookup failed");
  }
  if (!record.value().payload.is_object()) {
    co_return MakeErrorResponse(http::status::internal_server_error,
                                "invalid_checkpoint",
                                "stored checkpoint payload is not an object",
                                request);
  }
  auto validated = protocol::ValidateNeutralCheckpoint(
      record.value().payload.as_object());
  if (!validated.ok()) {
    co_return MakeErrorResponse(http::status::internal_server_error,
                                "invalid_checkpoint", validated.error(),
                                request);
  }
  if (validated.value().task_id != record.value().task_id ||
      validated.value().source_machine != record.value().source_machine ||
      validated.value().dropped_fields_note !=
          record.value().dropped_fields_note) {
    co_return MakeErrorResponse(
        http::status::internal_server_error, "invalid_checkpoint",
        "stored checkpoint metadata does not match its payload", request);
  }
  auto worker = FindReadyWorkerForMachine(machine_id.value());
  if (worker == nullptr) {
    co_return MakeCheckpointFailureResponse(
        "worker_offline", "destination machine has no online worker",
        request, "checkpoint import failed");
  }
  protocol::CheckpointImportRequest import_request;
  import_request.checkpoint_id = record.value().id;
  import_request.task_id = record.value().task_id;
  import_request.source_machine = record.value().source_machine;
  import_request.checkpoint = record.value().payload;
  const std::string correlation_id =
      "checkpoint-import-" + common::RandomHex(8);
  const std::string frame =
      protocol::BuildCheckpointImportRequest(import_request, correlation_id);
  auto worker_result = co_await SendWorkerRequest(
      executor, worker, frame, correlation_id);
  if (!worker_result.ok()) {
    co_return MakeCheckpointFailureResponse(
        worker_result.error_code(), worker_result.error(), request,
        "checkpoint import failed");
  }
  auto imported = protocol::ParseCheckpointImported(worker_result.value());
  if (!imported.ok()) {
    LOG(ERROR) << "invalid checkpoint_imported response: "
               << imported.error();
    co_return MakeCheckpointFailureResponse(
        "invalid_worker_response", "invalid checkpoint_imported response",
        request, "checkpoint import failed");
  }
  if (!imported.value().ok) {
    co_return MakeCheckpointFailureResponse(
        imported.value().code, imported.value().message, request,
        "worker checkpoint import failed");
  }
  if (imported.value().dropped_fields_note !=
      validated.value().dropped_fields_note) {
    LOG(ERROR) << "worker checkpoint import note does not match the stored "
                  "checkpoint";
    co_return MakeCheckpointFailureResponse(
        "invalid_worker_response",
        "worker checkpoint note does not match the stored checkpoint",
        request, "checkpoint import failed");
  }
  LOG(INFO) << "checkpoint imported: checkpoint_id=" << record.value().id
            << " task_id=" << record.value().task_id
            << " machine_id=" << machine_id.value()
            << " session_id=" << imported.value().session_id;
  json::object body;
  body["ok"] = true;
  body["checkpoint_id"] = record.value().id;
  body["task_id"] = record.value().task_id;
  body["source_machine"] = record.value().source_machine;
  body["machine_id"] = machine_id.value();
  body["session_id"] = imported.value().session_id;
  body["dropped_fields_note"] = validated.value().dropped_fields_note;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::RouteHttp(const http::request<http::string_body>& request) {
  const std::string_view target = request.target();
  std::string_view path = target;
  std::string_view query;
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    path = target.substr(0, query_pos);
    query = target.substr(query_pos + 1);
  }
  const bool is_get = request.method() == http::verb::get;
  const bool is_post = request.method() == http::verb::post;
  const bool is_delete = request.method() == http::verb::delete_;

  if (is_get && path == "/healthz") {
    json::object body;
    body["status"] = "ok";
    body["version"] = common::kVersion;
    co_return MakeJsonResponse(http::status::ok,
                               json::value(std::move(body)), request);
  }

  if (path == "/") {
    if (!is_get) {
      co_return MakeErrorResponse(http::status::method_not_allowed,
                                  "method_not_allowed", "GET required",
                                  request);
    }
    co_return MakeAssetResponse(ConsoleIndex().html,
                                "text/html; charset=utf-8",
                                &ConsoleIndex().cached, request);
  }

  if (path == "/console" || path.starts_with("/console/")) {
    if (!is_get) {
      co_return MakeErrorResponse(http::status::method_not_allowed,
                                  "method_not_allowed", "GET required",
                                  request);
    }
    if (const ConsoleAsset* asset = FindConsoleAsset(path)) {
      co_return MakeAssetResponse(
          asset->body, asset->content_type,
          FindCachedConsoleAsset(asset->path), request);
    }
    if (path.starts_with("/console/assets")) {
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "asset not found", request);
    }
    co_return MakeAssetResponse(ConsoleIndex().html,
                                "text/html; charset=utf-8",
                                &ConsoleIndex().cached, request);
  }

  if (is_post && path == "/api/login") {
    co_return HandleLogin(request);
  }

  if (path.starts_with("/api/")) {
    if (!IsOperatorAuthorized(request)) {
      co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                  "operator login required", request);
    }
    if (is_post && path == "/api/managed-sessions") {
      co_return co_await HandleCreateManagedSession(request);
    }
    if (is_post && path.starts_with("/api/managed-sessions/")) {
      std::string_view suffix;
      if (path.ends_with("/prompt")) {
        suffix = "/prompt";
      } else if (path.ends_with("/cancel")) {
        suffix = "/cancel";
      } else if (path.ends_with("/close")) {
        suffix = "/close";
      } else if (path.ends_with("/workspace/remove")) {
        suffix = "/workspace/remove";
      } else if (path.ends_with("/workspace")) {
        suffix = "/workspace";
      }
      if (!suffix.empty()) {
        const std::string_view session_id =
            MatchIdPath(path, "/api/managed-sessions/", suffix);
        if (IsValidResourceName(session_id)) {
          const std::string id(session_id);
          if (suffix == "/prompt") {
            co_return co_await HandlePromptManagedSession(id, request);
          }
          if (suffix == "/cancel") {
            co_return co_await HandleCancelManagedSession(id, request);
          }
          if (suffix == "/close") {
            co_return co_await HandleCloseManagedSession(id, request);
          }
          co_return co_await HandleRemoveManagedWorkspace(id, request);
        }
      }
      co_return MakeErrorResponse(http::status::not_found,
                                  "session_not_found",
                                  "managed session not found", request);
    }
    if (is_delete && path.starts_with("/api/managed-sessions/")) {
      std::string_view suffix;
      if (path.ends_with("/workspace/remove")) {
        suffix = "/workspace/remove";
      } else if (path.ends_with("/workspace")) {
        suffix = "/workspace";
      }
      if (!suffix.empty()) {
        const std::string_view session_id =
            MatchIdPath(path, "/api/managed-sessions/", suffix);
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleRemoveManagedWorkspace(
              std::string(session_id), request);
        }
      }
      co_return MakeErrorResponse(http::status::not_found,
                                  "session_not_found",
                                  "managed session not found", request);
    }
    if (is_get && path.starts_with("/api/managed-sessions/")) {
      if (path.ends_with("/items")) {
        const std::string_view session_id =
            MatchIdPath(path, "/api/managed-sessions/", "/items");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleListManagedSessionItems(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      const std::string_view prefix = "/api/managed-sessions/";
      if (path.ends_with("/workspace/git/status")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/workspace/git/status");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleGetWorkspaceGitStatus(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/workspace/git/diff")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/workspace/git/diff");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleGetWorkspaceGitDiff(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/workspace/files")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/workspace/files");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleListWorkspaceFiles(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/workspace/file")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/workspace/file");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleReadWorkspaceFile(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/git/status")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/git/status");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleGetWorkspaceGitStatus(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/git/diff")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/git/diff");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleGetWorkspaceGitDiff(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/files")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/files");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleListWorkspaceFiles(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      if (path.ends_with("/file")) {
        const std::string_view session_id =
            MatchIdPath(path, prefix, "/file");
        if (IsValidResourceName(session_id)) {
          co_return co_await HandleReadWorkspaceFile(
              std::string(session_id), query, request);
        }
        co_return MakeErrorResponse(http::status::not_found,
                                    "session_not_found",
                                    "managed session not found", request);
      }
      const std::string_view session_id =
          path.substr(std::string_view("/api/managed-sessions/").size());
      if (IsValidResourceName(session_id)) {
        co_return co_await HandleGetManagedSession(std::string(session_id),
                                                   request);
      }
      co_return MakeErrorResponse(http::status::not_found,
                                  "session_not_found",
                                  "managed session not found", request);
    }
    if (is_post && path.starts_with("/api/machines/") &&
        path.ends_with("/revoke")) {
      const std::string_view machine_id =
          MatchIdPath(path, "/api/machines/", "/revoke");
      if (!machine_id.empty() &&
          machine_id.find('/') == std::string_view::npos) {
        co_return co_await HandleRevokeMachine(std::string(machine_id),
                                               request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "machine not found", request);
    }
    if (is_post && path == "/api/messages") {
      co_return co_await HandleSendOperatorMessage(request);
    }
    if (is_post && path == "/api/tasks") {
      co_return co_await HandleCreateTask(request);
    }
    if (is_post && path.starts_with("/api/tasks/") &&
        path.ends_with("/cancel")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(MatchIdPath(path, "/api/tasks/", "/cancel"),
                          &task_id)) {
        co_return co_await HandleCancelTask(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "task not found", request);
    }
    if (is_post && path.starts_with("/api/tasks/") &&
        path.ends_with("/pull-request/refresh")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(
              MatchIdPath(path, "/api/tasks/", "/pull-request/refresh"),
              &task_id)) {
        co_return co_await HandleRefreshPullRequest(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "task not found", request);
    }
    if (is_post && path.starts_with("/api/tasks/") &&
        path.ends_with("/pull-request")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(
              MatchIdPath(path, "/api/tasks/", "/pull-request"),
              &task_id)) {
        co_return co_await HandleCreatePullRequest(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "task not found", request);
    }
    if (is_post && path.starts_with("/api/tasks/") &&
        path.ends_with("/attach-code")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(MatchIdPath(path, "/api/tasks/", "/attach-code"),
                          &task_id)) {
        co_return co_await HandleRotateAttachCode(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "task not found", request);
    }
    if (is_post && path.starts_with("/api/tasks/") &&
        path.ends_with("/checkpoint")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(MatchIdPath(path, "/api/tasks/", "/checkpoint"),
                          &task_id)) {
        co_return co_await HandleExportCheckpoint(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "task not found", request);
    }
    if (is_post && path.starts_with("/api/checkpoints/") &&
        path.ends_with("/import")) {
      std::int64_t checkpoint_id = 0;
      if (ParsePositiveId(
              MatchIdPath(path, "/api/checkpoints/", "/import"),
              &checkpoint_id)) {
        co_return co_await HandleImportCheckpoint(checkpoint_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "checkpoint not found", request);
    }
    if (is_post && path.starts_with("/api/leases/") &&
        path.ends_with("/revoke")) {
      std::int64_t lease_id = 0;
      if (ParsePositiveId(MatchIdPath(path, "/api/leases/", "/revoke"),
                          &lease_id)) {
        co_return co_await HandleRevokeLease(lease_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "lease not found", request);
    }
    if (is_post && path.starts_with("/api/gates/")) {
      std::string_view suffix;
      bool approve = false;
      if (path.ends_with("/approve")) {
        suffix = "/approve";
        approve = true;
      } else if (path.ends_with("/deny")) {
        suffix = "/deny";
      }
      if (!suffix.empty()) {
        std::int64_t gate_id = 0;
        if (ParsePositiveId(MatchIdPath(path, "/api/gates/", suffix),
                            &gate_id)) {
          co_return co_await HandleDecideGate(gate_id, approve, request);
        }
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "gate not found", request);
    }
    if (is_get && path.starts_with("/api/tasks/")) {
      std::int64_t task_id = 0;
      if (ParsePositiveId(
              std::string_view(path).substr(std::string_view("/api/tasks/").size()),
              &task_id)) {
        co_return co_await HandleGetTask(task_id, request);
      }
      co_return MakeErrorResponse(http::status::not_found, "task_not_found",
                                  "task not found", request);
    }
    if (is_get && path == "/api/history/sessions") {
      co_return co_await HandleListPiWebHistory(query, request);
    }
    if (is_get && path.starts_with("/api/history/sessions/") &&
        path.ends_with("/messages")) {
      const std::string_view session_id =
          MatchIdPath(path, "/api/history/sessions/", "/messages");
      if (IsValidResourceName(session_id)) {
        co_return co_await HandleReadPiWebHistory(std::string(session_id),
                                                  query, request);
      }
      co_return MakeErrorResponse(http::status::not_found,
                                  "history_not_found",
                                  "Pi Web history session not found",
                                  request);
    }
    if (is_get) {
      const SnapshotRoute* route = FindSnapshotRoute(path);
      if (route != nullptr) {
        auto params = ParseQueryParams(query);
        if (!params.ok()) {
          co_return MakeErrorResponse(http::status::bad_request,
                                      "invalid_query", params.error(),
                                      request);
        }
        const Executor executor = co_await asio::this_coro::executor;
        auto result =
            co_await RunSnapshot(executor, store_, *route, common::NowMillis(),
                                 params.value());
        if (!result.ok()) {
          LOG(ERROR) << "snapshot failed: " << result.error();
          co_return MakeErrorResponse(http::status::internal_server_error,
                                      "store_error", "snapshot failed",
                                      request);
        }
        co_return MakeJsonResponse(http::status::ok, result.value(), request);
      }
    }
    co_return MakeErrorResponse(http::status::not_found, "not_found",
                                "unknown API route", request);
  }

  co_return MakeErrorResponse(http::status::not_found, "not_found",
                              "not found", request);
}

HttpServer::HttpServer(asio::io_context& io, HubConfig config, Store* store)
    : impl_(std::make_unique<Impl>(io, std::move(config), store)) {}

HttpServer::~HttpServer() = default;

bool HttpServer::Start(std::string* error) { return impl_->Start(error); }

void HttpServer::Stop() { impl_->Stop(); }

std::size_t HttpServer::ActiveConnections() const {
  return impl_->ActiveConnections();
}

}  // namespace agent_hub::hub
