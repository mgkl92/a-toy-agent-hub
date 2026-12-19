#include "hub/forge_client.h"

#include <charconv>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <openssl/ssl.h>

#include "common/version.h"
#include "protocol/messages.h"

namespace agent_hub::hub {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
namespace ssl = asio::ssl;

using tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;

constexpr auto kForgeRequestTimeout = std::chrono::seconds(10);
constexpr std::size_t kMaxForgeResponseBytes = 1024 * 1024;
constexpr std::size_t kMaxForgeTokenBytes = 4096;
constexpr std::size_t kMaxForgeErrorMessageBytes = 300;
constexpr std::size_t kMaxForgeUrlBytes = 2048;

struct ForgeUrl {
  bool tls = false;
  std::string host;
  std::string port;
  std::string host_header;
};

bool IsValidHostnameChar(char c) {
  const unsigned char byte = static_cast<unsigned char>(c);
  return (byte >= 'a' && byte <= 'z') ||
         (byte >= 'A' && byte <= 'Z') ||
         (byte >= '0' && byte <= '9') || c == '.' || c == '-' || c == '_';
}

bool IsValidIpv6HostChar(char c) {
  const unsigned char byte = static_cast<unsigned char>(c);
  return (byte >= '0' && byte <= '9') ||
         (byte >= 'a' && byte <= 'f') ||
         (byte >= 'A' && byte <= 'F') || c == ':' || c == '.';
}

bool IsLoopbackHost(std::string_view host) {
  if (host == "localhost" || host == "::1") {
    return true;
  }
  if (!host.starts_with("127.")) {
    return false;
  }
  for (const char c : host) {
    if (!((c >= '0' && c <= '9') || c == '.')) {
      return false;
    }
  }
  return true;
}

common::Result<ForgeUrl> ParseForgeUrl(std::string_view raw) {
  if (raw.empty() || raw.size() > kMaxForgeUrlBytes) {
    return common::Result<ForgeUrl>::Failure("URL is empty or too long");
  }
  const std::size_t scheme_end = raw.find("://");
  if (scheme_end == std::string_view::npos) {
    return common::Result<ForgeUrl>::Failure("URL must include a scheme");
  }
  const std::string_view scheme = raw.substr(0, scheme_end);
  bool tls = false;
  if (scheme == "https") {
    tls = true;
  } else if (scheme == "http") {
    tls = false;
  } else {
    return common::Result<ForgeUrl>::Failure(
        "URL scheme must be http or https");
  }
  std::string_view authority = raw.substr(scheme_end + 3);
  if (!authority.empty() && authority.back() == '/') {
    authority.remove_suffix(1);
  }
  if (authority.empty()) {
    return common::Result<ForgeUrl>::Failure("URL is missing a host");
  }
  if (authority.find_first_of("/?#@") != std::string_view::npos ||
      authority.find_first_of(" \t\r\n") != std::string_view::npos) {
    return common::Result<ForgeUrl>::Failure(
        "URL must be an origin without credentials, path, query or fragment");
  }

  std::string host;
  std::string port_text;
  std::string host_display;
  if (authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos || close <= 1) {
      return common::Result<ForgeUrl>::Failure("invalid bracketed host");
    }
    host = std::string(authority.substr(1, close - 1));
    host_display = "[" + host + "]";
    const std::string_view after = authority.substr(close + 1);
    if (!after.empty()) {
      if (after.front() != ':') {
        return common::Result<ForgeUrl>::Failure("invalid host or port");
      }
      port_text = std::string(after.substr(1));
    }
    if (host.find(':') == std::string::npos) {
      return common::Result<ForgeUrl>::Failure("invalid bracketed host");
    }
    for (const char c : host) {
      if (!IsValidIpv6HostChar(c)) {
        return common::Result<ForgeUrl>::Failure("invalid host");
      }
    }
  } else {
    const std::size_t colon = authority.find(':');
    if (colon != std::string_view::npos &&
        authority.find(':', colon + 1) != std::string_view::npos) {
      return common::Result<ForgeUrl>::Failure("invalid host or port");
    }
    host = std::string(colon == std::string_view::npos
                           ? authority
                           : authority.substr(0, colon));
    if (colon != std::string_view::npos) {
      port_text = std::string(authority.substr(colon + 1));
    }
    if (host.empty()) {
      return common::Result<ForgeUrl>::Failure("URL is missing a host");
    }
    for (const char c : host) {
      if (!IsValidHostnameChar(c)) {
        return common::Result<ForgeUrl>::Failure("invalid host");
      }
    }
    host_display = host;
  }

  std::string port = tls ? "443" : "80";
  if (!port_text.empty()) {
    int parsed_port = 0;
    const auto [ptr, ec] =
        std::from_chars(port_text.data(),
                        port_text.data() + port_text.size(), parsed_port);
    if (ec != std::errc() || ptr != port_text.data() + port_text.size() ||
        parsed_port < 1 || parsed_port > 65535) {
      return common::Result<ForgeUrl>::Failure("invalid port");
    }
    port = port_text;
  }
  if (!tls && !IsLoopbackHost(host)) {
    return common::Result<ForgeUrl>::Failure(
        "http is only allowed for loopback forge hosts; use https");
  }
  ForgeUrl url;
  url.tls = tls;
  url.host = std::move(host);
  url.port = std::move(port);
  url.host_header = host_display;
  if (!port_text.empty()) {
    url.host_header += ":" + port_text;
  }
  return common::Result<ForgeUrl>::Success(std::move(url));
}

bool IsValidForgeNameSegment(std::string_view value) {
  if (value.empty() || value.size() > 100 || value == "." || value == "..") {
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

bool IsValidOwnerRepo(std::string_view value) {
  const std::size_t slash = value.find('/');
  if (slash == std::string_view::npos ||
      value.find('/', slash + 1) != std::string_view::npos) {
    return false;
  }
  return IsValidForgeNameSegment(value.substr(0, slash)) &&
         IsValidForgeNameSegment(value.substr(slash + 1));
}

std::string SanitizeForgeMessage(std::string_view text) {
  std::string out;
  out.reserve(std::min(text.size(), kMaxForgeErrorMessageBytes));
  for (const char c : text) {
    if (out.size() >= kMaxForgeErrorMessageBytes) {
      break;
    }
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f) {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string ExtractForgeErrorMessage(std::string_view body,
                                     std::string_view fallback) {
  auto parsed = protocol::ParseJson(body);
  if (parsed.ok() && parsed.value().is_object()) {
    const json::object& object = parsed.value().as_object();
    const json::value* message = object.if_contains("message");
    if (message != nullptr && message->is_string()) {
      const std::string sanitized =
          SanitizeForgeMessage(message->as_string());
      if (!sanitized.empty()) {
        return sanitized;
      }
    }
  }
  return std::string(fallback);
}

struct ForgeRequestContext {
  bool tls = false;
  std::string host;
  std::string port;
  std::string host_header;
  std::string token;
  std::shared_ptr<ssl::context> tls_context;
};

struct ForgeHttpResponse {
  unsigned status = 0;
  std::string body;
};

common::Result<ForgeHttpResponse> MapTransportError(const ErrorCode& ec,
                                                     std::string_view action) {
  if (ec == beast::error::timeout || ec == asio::error::timed_out) {
    return common::Result<ForgeHttpResponse>::Failure(
        "forge_timeout", "forge request timed out");
  }
  return common::Result<ForgeHttpResponse>::Failure(
      "forge_unavailable", std::string("forge ") + std::string(action) +
                               " failed: " + ec.message());
}

template <typename Stream>
asio::awaitable<common::Result<ForgeHttpResponse>> SendAndReadHttp(
    Stream& stream, const http::request<http::string_body>& request) {
  auto [write_ec, written] =
      co_await http::async_write(stream, request,
                                 asio::as_tuple(asio::use_awaitable));
  (void)written;
  if (write_ec) {
    co_return MapTransportError(write_ec, "request");
  }
  beast::flat_buffer buffer;
  http::response_parser<http::string_body> parser;
  parser.body_limit(kMaxForgeResponseBytes);
  auto [read_ec, bytes] =
      co_await http::async_read(stream, buffer, parser,
                                asio::as_tuple(asio::use_awaitable));
  (void)bytes;
  if (read_ec) {
    co_return MapTransportError(read_ec, "response");
  }
  http::response<http::string_body> response = parser.release();
  ForgeHttpResponse result;
  result.status = response.result_int();
  result.body = response.body();
  co_return common::Result<ForgeHttpResponse>::Success(std::move(result));
}

asio::awaitable<common::Result<ForgeHttpResponse>> PerformPlainHttp(
    const ForgeRequestContext& context,
    const http::request<http::string_body>& request) {
  const auto executor = co_await asio::this_coro::executor;
  tcp::resolver resolver(executor);
  auto [resolve_ec, endpoints] = co_await resolver.async_resolve(
      context.host, context.port, asio::as_tuple(asio::use_awaitable));
  if (resolve_ec) {
    co_return MapTransportError(resolve_ec, "resolve");
  }
  beast::tcp_stream stream(executor);
  stream.expires_after(kForgeRequestTimeout);
  auto [connect_ec, endpoint] = co_await stream.async_connect(
      endpoints, asio::as_tuple(asio::use_awaitable));
  (void)endpoint;
  if (connect_ec) {
    co_return MapTransportError(connect_ec, "connect");
  }
  auto result = co_await SendAndReadHttp(stream, request);
  ErrorCode close_ec;
  stream.socket().close(close_ec);
  co_return result;
}

asio::awaitable<common::Result<ForgeHttpResponse>> PerformTlsHttp(
    const ForgeRequestContext& context,
    const http::request<http::string_body>& request) {
  if (context.tls_context == nullptr) {
    co_return common::Result<ForgeHttpResponse>::Failure(
        "forge_unavailable", "forge TLS is not configured");
  }
  const auto executor = co_await asio::this_coro::executor;
  tcp::resolver resolver(executor);
  auto [resolve_ec, endpoints] = co_await resolver.async_resolve(
      context.host, context.port, asio::as_tuple(asio::use_awaitable));
  if (resolve_ec) {
    co_return MapTransportError(resolve_ec, "resolve");
  }
  ssl::stream<beast::tcp_stream> stream(executor, *context.tls_context);
  ErrorCode ip_ec;
  asio::ip::make_address(context.host, ip_ec);
  if (ip_ec &&
      SSL_set_tlsext_host_name(stream.native_handle(),
                               context.host.c_str()) != 1) {
    co_return common::Result<ForgeHttpResponse>::Failure(
        "forge_unavailable", "failed to set forge TLS server name");
  }
  beast::get_lowest_layer(stream).expires_after(kForgeRequestTimeout);
  auto [connect_ec, endpoint] =
      co_await beast::get_lowest_layer(stream).async_connect(
          endpoints, asio::as_tuple(asio::use_awaitable));
  (void)endpoint;
  if (connect_ec) {
    co_return MapTransportError(connect_ec, "connect");
  }
  beast::get_lowest_layer(stream).expires_after(kForgeRequestTimeout);
  auto [handshake_ec] = co_await stream.async_handshake(
      ssl::stream_base::client, asio::as_tuple(asio::use_awaitable));
  if (handshake_ec) {
    co_return common::Result<ForgeHttpResponse>::Failure(
        "forge_unavailable",
        "forge TLS handshake failed: " + handshake_ec.message());
  }
  beast::get_lowest_layer(stream).expires_after(kForgeRequestTimeout);
  auto result = co_await SendAndReadHttp(stream, request);
  ErrorCode close_ec;
  beast::get_lowest_layer(stream).socket().close(close_ec);
  co_return result;
}

asio::awaitable<common::Result<ForgeHttpResponse>> PerformHttp(
    ForgeRequestContext context, http::request<http::string_body> request) {
  if (context.tls) {
    co_return co_await PerformTlsHttp(context, request);
  }
  co_return co_await PerformPlainHttp(context, request);
}

common::Result<ForgePullRequest> ParseForgePullRequest(
    const std::string& response_body) {
  auto parsed = protocol::ParseJson(response_body);
  if (!parsed.ok() || !parsed.value().is_object()) {
    return common::Result<ForgePullRequest>::Failure(
        "invalid_forge_response", "forge response is not a JSON object");
  }
  const json::object& object = parsed.value().as_object();
  ForgePullRequest pull_request;
  const json::value* number = object.if_contains("number");
  if (number == nullptr || !number->is_int64() ||
      number->get_int64() < 1) {
    return common::Result<ForgePullRequest>::Failure(
        "invalid_forge_response", "forge response missing pull request number");
  }
  pull_request.number = number->get_int64();
  const json::value* url = object.if_contains("html_url");
  if (url == nullptr || !url->is_string() || url->as_string().empty() ||
      url->as_string().size() > 2048 ||
      !(url->as_string().starts_with("http://") ||
        url->as_string().starts_with("https://"))) {
    return common::Result<ForgePullRequest>::Failure(
        "invalid_forge_response", "forge response has invalid html_url");
  }
  pull_request.url = std::string(url->as_string());
  for (const char c : pull_request.url) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f) {
      return common::Result<ForgePullRequest>::Failure(
          "invalid_forge_response", "forge response html_url is malformed");
    }
  }
  const json::value* state = object.if_contains("state");
  if (state == nullptr || !state->is_string()) {
    return common::Result<ForgePullRequest>::Failure(
        "invalid_forge_response", "forge response missing state");
  }
  bool merged = false;
  const json::value* merged_value = object.if_contains("merged");
  if (merged_value != nullptr) {
    if (!merged_value->is_bool()) {
      return common::Result<ForgePullRequest>::Failure(
          "invalid_forge_response", "forge response merged field is invalid");
    }
    merged = merged_value->get_bool();
  }
  const std::string_view state_text = state->as_string();
  if (merged || state_text == "merged") {
    pull_request.state = "merged";
  } else if (state_text == "open") {
    pull_request.state = "open";
  } else if (state_text == "closed") {
    pull_request.state = "closed";
  } else {
    return common::Result<ForgePullRequest>::Failure(
        "invalid_forge_response",
        "forge response reported an unsupported pull request state");
  }
  const json::value* title = object.if_contains("title");
  if (title != nullptr) {
    if (!title->is_string()) {
      return common::Result<ForgePullRequest>::Failure(
          "invalid_forge_response", "forge response title field is invalid");
    }
    pull_request.title = std::string(title->as_string());
  }
  auto parse_ref = [&object](std::string_view key) -> std::string {
    const json::value* ref_object = object.if_contains(key);
    if (ref_object == nullptr || !ref_object->is_object()) {
      return {};
    }
    const json::value* ref = ref_object->as_object().if_contains("ref");
    if (ref == nullptr || !ref->is_string()) {
      return {};
    }
    return std::string(ref->as_string());
  };
  pull_request.head_branch = parse_ref("head");
  pull_request.base_branch = parse_ref("base");
  return common::Result<ForgePullRequest>::Success(std::move(pull_request));
}

common::Result<ForgeHttpResponse> CheckForgeStatus(
    common::Result<ForgeHttpResponse> response, bool create) {
  if (!response.ok()) {
    return response;
  }
  const ForgeHttpResponse& http_response = response.value();
  if ((create && (http_response.status == 200 ||
                  http_response.status == 201)) ||
      (!create && http_response.status == 200)) {
    return response;
  }
  if (http_response.status == 401 || http_response.status == 403) {
    return common::Result<ForgeHttpResponse>::Failure(
        "forge_unauthorized", "forge rejected credentials");
  }
  if (http_response.status == 404) {
    if (!create) {
      return common::Result<ForgeHttpResponse>::Failure(
          "pull_request_not_found", "pull request not found in forge");
    }
    const std::string message = ExtractForgeErrorMessage(
        http_response.body, "forge repository not found");
    return common::Result<ForgeHttpResponse>::Failure("forge_not_found",
                                                      message);
  }
  if (http_response.status >= 500) {
    return common::Result<ForgeHttpResponse>::Failure(
        "forge_unavailable",
        "forge returned HTTP " + std::to_string(http_response.status));
  }
  const std::string fallback =
      "forge rejected request (HTTP " + std::to_string(http_response.status) +
      ")";
  return common::Result<ForgeHttpResponse>::Failure(
      "forge_rejected",
      ExtractForgeErrorMessage(http_response.body, fallback));
}

}  // namespace

bool ValidateForgeConfig(const ForgeConfig& config, std::string* error) {
  const bool has_url = !config.url.empty();
  const bool has_token = !config.token.empty();
  const bool has_repos = !config.repos.empty();
  if (!has_url && !has_token && !has_repos) {
    return true;
  }
  if (!has_url || !has_token || !has_repos) {
    if (error != nullptr) {
      *error = "--forge-url, --forge-token and at least one --forge-repo are "
               "required together";
    }
    return false;
  }
  auto parsed_url = ParseForgeUrl(config.url);
  if (!parsed_url.ok()) {
    if (error != nullptr) {
      *error = "invalid --forge-url: " + parsed_url.error();
    }
    return false;
  }
  if (config.token.size() > kMaxForgeTokenBytes) {
    if (error != nullptr) {
      *error = "--forge-token is too long";
    }
    return false;
  }
  for (const char c : config.token) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte <= 0x20 || byte == 0x7f) {
      if (error != nullptr) {
        *error =
            "--forge-token must not contain whitespace or control characters";
      }
      return false;
    }
  }
  std::vector<std::string> seen_names;
  for (const ForgeRepoConfig& repo : config.repos) {
    if (!IsValidForgeNameSegment(repo.name)) {
      if (error != nullptr) {
        *error = "invalid forge repo name: " + repo.name;
      }
      return false;
    }
    if (!IsValidOwnerRepo(repo.owner_repo)) {
      if (error != nullptr) {
        *error = "invalid --forge-repo owner/repo: " + repo.owner_repo;
      }
      return false;
    }
    for (const std::string& seen : seen_names) {
      if (seen == repo.name) {
        if (error != nullptr) {
          *error = "duplicate forge repo name: " + repo.name;
        }
        return false;
      }
    }
    seen_names.push_back(repo.name);
  }
  return true;
}

class ForgeClient::Impl {
 public:
  Impl(asio::io_context& io, ForgeConfig config) : io_(io) {
    auto parsed = ParseForgeUrl(config.url);
    if (!parsed.ok()) {
      init_error_ = parsed.error();
      return;
    }
    const ForgeUrl& url = parsed.value();
    context_.tls = url.tls;
    context_.host = url.host;
    context_.port = url.port;
    context_.host_header = url.host_header;
    context_.token = std::move(config.token);
    if (context_.tls) {
      auto tls_context = std::make_shared<ssl::context>(ssl::context::tls_client);
      ErrorCode ec;
      tls_context->set_options(ssl::context::default_workarounds |
                                   ssl::context::no_sslv2 |
                                   ssl::context::no_sslv3 |
                                   ssl::context::no_tlsv1 |
                                   ssl::context::no_tlsv1_1 |
                                   ssl::context::single_dh_use,
                               ec);
      if (!ec) {
        tls_context->set_verify_mode(ssl::verify_peer, ec);
      }
      if (!ec) {
        tls_context->set_default_verify_paths(ec);
      }
      if (!ec) {
        tls_context->set_verify_callback(
            ssl::host_name_verification(context_.host), ec);
      }
      if (ec) {
        init_error_ = "failed to configure forge TLS: " + ec.message();
        return;
      }
      context_.tls_context = std::move(tls_context);
    }
    ready_ = true;
  }

  void CreatePullRequest(std::string owner_repo,
                         ForgePullRequestCreate request,
                         ForgePullRequestCompletion complete) {
    if (!complete) {
      return;
    }
    if (!ready_) {
      complete(common::Result<ForgePullRequest>::Failure(
          "forge_unavailable", init_error_));
      return;
    }
    json::object body;
    body["title"] = request.title;
    body["body"] = request.body;
    body["head"] = request.head;
    body["base"] = request.base;
    const std::string target =
        "/api/v1/repos/" + owner_repo + "/pulls";
    Send(http::verb::post, target, protocol::SerializeJson(body),
         [complete = std::move(complete)](
             common::Result<ForgeHttpResponse> response) mutable {
           auto checked = CheckForgeStatus(std::move(response), true);
           if (!checked.ok()) {
             complete(common::Result<ForgePullRequest>::Failure(
                 checked.error_code(), checked.error()));
             return;
           }
           auto parsed = ParseForgePullRequest(checked.value().body);
           complete(std::move(parsed));
         });
  }

  void GetPullRequest(std::string owner_repo, std::int64_t number,
                      ForgePullRequestCompletion complete) {
    if (!complete) {
      return;
    }
    if (!ready_) {
      complete(common::Result<ForgePullRequest>::Failure(
          "forge_unavailable", init_error_));
      return;
    }
    const std::string target = "/api/v1/repos/" + owner_repo + "/pulls/" +
                               std::to_string(number);
    Send(http::verb::get, target, {},
         [complete = std::move(complete)](
             common::Result<ForgeHttpResponse> response) mutable {
           auto checked = CheckForgeStatus(std::move(response), false);
           if (!checked.ok()) {
             complete(common::Result<ForgePullRequest>::Failure(
                 checked.error_code(), checked.error()));
             return;
           }
           auto parsed = ParseForgePullRequest(checked.value().body);
           complete(std::move(parsed));
         });
  }

 private:
  using HttpCompletion =
      std::function<void(common::Result<ForgeHttpResponse>)>;

  void Send(http::verb verb, std::string target, std::string body,
            HttpCompletion complete) {
    http::request<http::string_body> request{verb, target, 11};
    request.set(http::field::host, context_.host_header);
    request.set(http::field::user_agent,
                std::string("agent-hub/") + common::kVersion);
    request.set(http::field::authorization, "token " + context_.token);
    request.set(http::field::accept, "application/json");
    if (!body.empty()) {
      request.set(http::field::content_type, "application/json");
      request.body() = std::move(body);
    }
    request.keep_alive(false);
    request.set(http::field::connection, "close");
    request.prepare_payload();
    ForgeRequestContext context = context_;
    asio::co_spawn(
        io_,
        RunRequest(std::move(context), std::move(request),
                   std::move(complete)),
        asio::detached);
  }

  static asio::awaitable<void> RunRequest(
      ForgeRequestContext context, http::request<http::string_body> request,
      HttpCompletion complete) {
    auto result = co_await PerformHttp(std::move(context), std::move(request));
    if (complete) {
      complete(std::move(result));
    }
  }

  asio::io_context& io_;
  ForgeRequestContext context_;
  bool ready_ = false;
  std::string init_error_;
};

ForgeClient::ForgeClient(asio::io_context& io, ForgeConfig config)
    : impl_(std::make_unique<Impl>(io, std::move(config))) {}

ForgeClient::~ForgeClient() = default;

void ForgeClient::CreatePullRequest(std::string owner_repo,
                                    ForgePullRequestCreate request,
                                    ForgePullRequestCompletion complete) {
  impl_->CreatePullRequest(std::move(owner_repo), std::move(request),
                           std::move(complete));
}

void ForgeClient::GetPullRequest(std::string owner_repo, std::int64_t number,
                                 ForgePullRequestCompletion complete) {
  impl_->GetPullRequest(std::move(owner_repo), number, std::move(complete));
}

}  // namespace agent_hub::hub
