#ifndef AGENT_HUB_SRC_COMMON_HTTP_H_
#define AGENT_HUB_SRC_COMMON_HTTP_H_

#include <string>
#include <string_view>
#include <utility>

#include <boost/beast/http.hpp>
#include <boost/json.hpp>

namespace agent_hub::common {

using HttpRequest =
    boost::beast::http::request<boost::beast::http::string_body>;
using HttpResponse =
    boost::beast::http::response<boost::beast::http::string_body>;

inline HttpResponse MakeJsonResponse(boost::beast::http::status status,
                                     const boost::json::value& body,
                                     const HttpRequest& request,
                                     std::string_view server_name,
                                     bool keep_alive) {
  HttpResponse response{status, request.version()};
  response.set(boost::beast::http::field::server,
               std::string(server_name));
  response.set(boost::beast::http::field::content_type,
               "application/json; charset=utf-8");
  response.body() = boost::json::serialize(body);
  response.keep_alive(keep_alive);
  response.prepare_payload();
  return response;
}

inline HttpResponse MakeErrorResponse(boost::beast::http::status status,
                                      std::string_view code,
                                      std::string_view message,
                                      const HttpRequest& request,
                                      std::string_view server_name,
                                      bool keep_alive) {
  boost::json::object body;
  body["error"] = code;
  body["message"] = message;
  return MakeJsonResponse(status, boost::json::value(std::move(body)),
                          request, server_name, keep_alive);
}

inline std::string ExtractBearerToken(const HttpRequest& request) {
  const auto it = request.find(boost::beast::http::field::authorization);
  if (it == request.end()) {
    return {};
  }
  const std::string_view header = it->value();
  constexpr std::string_view kPrefix = "Bearer ";
  if (header.size() <= kPrefix.size() ||
      header.substr(0, kPrefix.size()) != kPrefix) {
    return {};
  }
  return std::string(header.substr(kPrefix.size()));
}

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_HTTP_H_
