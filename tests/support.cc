#include "support.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>
#include <openssl/ssl.h>

#include "test_tls_pki.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace agent_hub::tests {

std::string g_hub_bin;
std::string g_worker_bin;
std::string g_node_bin;
std::string g_fake_acp_agent;

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;

constexpr auto kIoTimeout = std::chrono::seconds(5);

http::verb ParseMethod(std::string_view method) {
  if (method == "POST") {
    return http::verb::post;
  }
  if (method == "PUT") {
    return http::verb::put;
  }
  if (method == "DELETE") {
    return http::verb::delete_;
  }
  return http::verb::get;
}

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                       static_cast<int>(text.size()), nullptr,
                                       0);
  if (size <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      wide.data(), size);
  return wide;
}

std::wstring QuoteArgument(const std::wstring& argument) {
  if (argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    return argument;
  }
  std::wstring quoted = L"\"";
  for (auto it = argument.begin();; ++it) {
    std::size_t backslashes = 0;
    while (it != argument.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == argument.end()) {
      quoted.append(backslashes * 2, L'\\');
      break;
    }
    if (*it == L'"') {
      quoted.append(backslashes * 2 + 1, L'\\');
      quoted.push_back(L'"');
    } else {
      quoted.append(backslashes, L'\\');
      quoted.push_back(*it);
    }
  }
  quoted.push_back(L'"');
  return quoted;
}
#endif

http::request<http::string_body> BuildRequest(
    std::string_view method, const std::string& target,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers) {
  http::request<http::string_body> request{ParseMethod(method), target, 11};
  request.set(http::field::host, "127.0.0.1");
  request.set(http::field::user_agent, "agent-hub-test");
  for (const auto& header : headers) {
    request.set(header.first, header.second);
  }
  if (!body.empty()) {
    request.body() = body;
  }
  request.prepare_payload();
  request.keep_alive(false);
  return request;
}

template <typename Stream>
bool PerformRequest(Stream& stream,
                    const http::request<http::string_body>& request,
                    HttpResponse* out) {
  ErrorCode ec;
  http::write(stream, request, ec);
  if (ec) {
    return false;
  }
  beast::flat_buffer buffer;
  http::response<http::string_body> response;
  http::read(stream, buffer, response, ec);
  if (ec) {
    return false;
  }
  out->status = response.result_int();
  out->body = response.body();
  out->set_cookie.clear();
  const auto cookie_it = response.find(http::field::set_cookie);
  if (cookie_it != response.end()) {
    out->set_cookie = std::string(cookie_it->value());
  }
  out->content_type.clear();
  const auto content_type_it = response.find(http::field::content_type);
  if (content_type_it != response.end()) {
    out->content_type = std::string(content_type_it->value());
  }
  out->content_encoding.clear();
  const auto content_encoding_it =
      response.find(http::field::content_encoding);
  if (content_encoding_it != response.end()) {
    out->content_encoding = std::string(content_encoding_it->value());
  }
  out->etag.clear();
  const auto etag_it = response.find(http::field::etag);
  if (etag_it != response.end()) {
    out->etag = std::string(etag_it->value());
  }
  out->cache_control.clear();
  const auto cache_control_it =
      response.find(http::field::cache_control);
  if (cache_control_it != response.end()) {
    out->cache_control = std::string(cache_control_it->value());
  }
  out->vary.clear();
  const auto vary_it = response.find(http::field::vary);
  if (vary_it != response.end()) {
    out->vary = std::string(vary_it->value());
  }
  return true;
}

bool WriteFile(const std::string& path, std::string_view data) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const std::size_t written = std::fwrite(data.data(), 1, data.size(), file);
  const bool close_ok = std::fclose(file) == 0;
  return written == data.size() && close_ok;
}

bool ConfigureClientTlsContext(const std::string& ca_bundle_path,
                               const std::string& server_name,
                               ssl::context* context) {
  ErrorCode ec;
  context->set_options(ssl::context::default_workarounds |
                           ssl::context::no_sslv2 | ssl::context::no_sslv3 |
                           ssl::context::no_tlsv1 |
                           ssl::context::no_tlsv1_1,
                       ec);
  if (!ec) {
    context->set_verify_mode(ssl::verify_peer, ec);
  }
  if (!ec) {
    context->load_verify_file(ca_bundle_path, ec);
  }
  if (!ec) {
    context->set_verify_callback(ssl::host_name_verification(server_name),
                                 ec);
  }
  return !ec;
}

bool SetTlsServerName(SSL* handle, const std::string& server_name) {
  ErrorCode ip_ec;
  asio::ip::make_address(server_name, ip_ec);
  if (!ip_ec) {
    return true;
  }
  return SSL_set_tlsext_host_name(handle, server_name.c_str()) == 1;
}

}  // namespace

bool HttpRequest(
    std::uint16_t port, std::string_view method, const std::string& target,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    HttpResponse* out) {
  asio::io_context io;
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address("127.0.0.1", ec);
  if (ec) {
    return false;
  }
  tcp::socket socket(io);
  socket.connect(tcp::endpoint(address, port), ec);
  if (ec) {
    return false;
  }
  beast::tcp_stream stream(std::move(socket));
  stream.expires_after(kIoTimeout);
  return PerformRequest(stream, BuildRequest(method, target, body, headers),
                        out);
}

bool HttpsRequest(
    std::uint16_t port, std::string_view method, const std::string& target,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& ca_bundle_path, const std::string& server_name,
    HttpResponse* out) {
  asio::io_context io;
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address("127.0.0.1", ec);
  if (ec) {
    return false;
  }
  ssl::context context(ssl::context::tls_client);
  if (!ConfigureClientTlsContext(ca_bundle_path, server_name, &context)) {
    return false;
  }
  tcp::socket socket(io);
  socket.connect(tcp::endpoint(address, port), ec);
  if (ec) {
    return false;
  }
  ssl::stream<beast::tcp_stream> stream(
      beast::tcp_stream(std::move(socket)), context);
  if (!SetTlsServerName(stream.native_handle(), server_name)) {
    return false;
  }
  beast::get_lowest_layer(stream).expires_after(kIoTimeout);
  stream.handshake(ssl::stream_base::client, ec);
  if (ec) {
    return false;
  }
  return PerformRequest(stream, BuildRequest(method, target, body, headers),
                        out);
}

bool WaitForHealth(std::uint16_t port, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    HttpResponse response;
    if (HttpRequest(port, "GET", "/healthz", "", {}, &response) &&
        response.status == 200) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

bool WaitForTlsHealth(std::uint16_t port, const std::string& ca_bundle_path,
                      const std::string& server_name,
                      std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    HttpResponse response;
    if (HttpsRequest(port, "GET", "/healthz", "", {}, ca_bundle_path,
                     server_name, &response) &&
        response.status == 200) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

bool WriteTestTlsFiles(const std::string& directory, TestTlsFiles* out) {
  out->ca_cert = directory + "/test-ca.pem";
  out->server_cert = directory + "/test-server.pem";
  out->server_key = directory + "/test-server.key";
  out->wrong_host_cert = directory + "/test-wrong-host.pem";
  out->untrusted_ca_cert = directory + "/test-untrusted-ca.pem";
  return WriteFile(out->ca_cert, test_tls_pki::kTestCaCertPem) &&
         WriteFile(out->server_cert, test_tls_pki::kTestServerCertPem) &&
         WriteFile(out->server_key, test_tls_pki::kTestServerKeyPem) &&
         WriteFile(out->wrong_host_cert,
                   test_tls_pki::kTestWrongHostCertPem) &&
         WriteFile(out->untrusted_ca_cert,
                   test_tls_pki::kTestUntrustedCaCertPem);
}

std::uint16_t PickFreePort() {
  asio::io_context io;
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address("127.0.0.1", ec);
  tcp::acceptor acceptor(io);
  acceptor.open(tcp::v4(), ec);
  if (ec) {
    return 0;
  }
  acceptor.set_option(asio::socket_base::reuse_address(true), ec);
  acceptor.bind(tcp::endpoint(address, 0), ec);
  if (ec) {
    return 0;
  }
  acceptor.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) {
    return 0;
  }
  return acceptor.local_endpoint(ec).port();
}

ChildProcess::~ChildProcess() { Stop(false); }

bool ChildProcess::Start(const std::vector<std::string>& args,
                         const std::string& log_path) {
  if (args.empty()) {
    return false;
  }
#ifdef _WIN32
  std::wstring command_line;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i > 0) {
      command_line.push_back(L' ');
    }
    command_line += QuoteArgument(Utf8ToWide(args[i]));
  }
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  const std::wstring wide_log_path = Utf8ToWide(log_path);
  HANDLE log_file = CreateFileW(
      wide_log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (log_file == INVALID_HANDLE_VALUE) {
    return false;
  }
  HANDLE nul_file = CreateFileW(L"NUL", GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &attributes, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = nul_file;
  startup.hStdOutput = log_file;
  startup.hStdError = log_file;
  PROCESS_INFORMATION info{};
  std::vector<wchar_t> mutable_command(command_line.begin(),
                                       command_line.end());
  mutable_command.push_back(L'\0');
  const BOOL ok = CreateProcessW(nullptr, mutable_command.data(), nullptr,
                                 nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                 nullptr, &startup, &info);
  CloseHandle(log_file);
  if (nul_file != INVALID_HANDLE_VALUE) {
    CloseHandle(nul_file);
  }
  if (!ok) {
    return false;
  }
  CloseHandle(info.hThread);
  process_ = info.hProcess;
  return true;
#else
  const pid_t pid = fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    const int log_fd =
        open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log_fd >= 0) {
      dup2(log_fd, STDOUT_FILENO);
      dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) {
        close(log_fd);
      }
    }
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      if (null_fd > STDERR_FILENO) {
        close(null_fd);
      }
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    execv(args[0].c_str(), argv.data());
    _exit(127);
  }
  pid_ = pid;
  return true;
#endif
}

bool ChildProcess::WaitForExit(std::chrono::milliseconds timeout,
                               int* exit_code) {
#ifdef _WIN32
  if (process_ == nullptr) {
    return false;
  }
  HANDLE process = static_cast<HANDLE>(process_);
  DWORD wait_ms = 0;
  if (timeout.count() > 0) {
    wait_ms = static_cast<DWORD>(timeout.count());
  }
  if (WaitForSingleObject(process, wait_ms) != WAIT_OBJECT_0) {
    return false;
  }
  DWORD code = 0;
  GetExitCodeProcess(process, &code);
  CloseHandle(process);
  process_ = nullptr;
  if (exit_code != nullptr) {
    *exit_code = static_cast<int>(code);
  }
  return true;
#else
  if (pid_ <= 0) {
    return false;
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  int status = 0;
  for (;;) {
    const pid_t result = waitpid(pid_, &status, WNOHANG);
    if (result == pid_) {
      pid_ = -1;
      if (exit_code != nullptr) {
        *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      }
      return true;
    }
    if (result < 0) {
      pid_ = -1;
      return false;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
#endif
}

int ChildProcess::Stop(bool graceful) {
#ifdef _WIN32
  (void)graceful;
  if (process_ == nullptr) {
    return -1;
  }
  HANDLE process = static_cast<HANDLE>(process_);
  TerminateProcess(process, 0);
  WaitForSingleObject(process, 5000);
  DWORD exit_code = 0;
  GetExitCodeProcess(process, &exit_code);
  CloseHandle(process);
  process_ = nullptr;
  return static_cast<int>(exit_code);
#else
  if (pid_ <= 0) {
    return -1;
  }
  const int signal_number = graceful ? SIGTERM : SIGKILL;
  kill(pid_, signal_number);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  int status = 0;
  for (;;) {
    const pid_t result = waitpid(pid_, &status, WNOHANG);
    if (result == pid_) {
      break;
    }
    if (result < 0) {
      pid_ = -1;
      return -1;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      kill(pid_, SIGKILL);
      waitpid(pid_, &status, 0);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  pid_ = -1;
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  return -1;
#endif
}

std::string ReadFileOrEmpty(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return {};
  }
  std::string content;
  char buffer[4096];
  std::size_t bytes = 0;
  while ((bytes = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    content.append(buffer, bytes);
  }
  std::fclose(file);
  return content;
}

namespace {

class WsClientStream {
 public:
  virtual ~WsClientStream() = default;
  virtual void ExpireAfter(std::chrono::milliseconds timeout) = 0;
  virtual void Write(asio::const_buffer buffer, ErrorCode* ec) = 0;
  virtual void Read(beast::flat_buffer& buffer, ErrorCode* ec) = 0;
  virtual void Close() = 0;
};

template <typename Layer>
class WsClientStreamImpl final : public WsClientStream {
 public:
  explicit WsClientStreamImpl(websocket::stream<Layer> ws)
      : ws_(std::move(ws)) {}

  void ExpireAfter(std::chrono::milliseconds timeout) override {
    beast::get_lowest_layer(ws_.next_layer()).expires_after(timeout);
  }

  void Write(asio::const_buffer buffer, ErrorCode* ec) override {
    ws_.write(buffer, *ec);
  }

  void Read(beast::flat_buffer& buffer, ErrorCode* ec) override {
    ws_.read(buffer, *ec);
  }

  void Close() override {
    ErrorCode ec;
    ExpireAfter(std::chrono::milliseconds(500));
    ws_.close(websocket::close_code::normal, ec);
  }

 private:
  websocket::stream<Layer> ws_;
};

tcp::socket ConnectToPort(asio::io_context& io, std::uint16_t port,
                          std::size_t receive_buffer_bytes, ErrorCode* ec) {
  const asio::ip::address address =
      asio::ip::make_address("127.0.0.1", *ec);
  tcp::socket socket(io);
  if (*ec) {
    return socket;
  }
  if (receive_buffer_bytes > 0) {
    socket.open(tcp::v4(), *ec);
    if (*ec) {
      return socket;
    }
    socket.set_option(
        asio::socket_base::receive_buffer_size(
            static_cast<int>(receive_buffer_bytes)),
        *ec);
    if (*ec) {
      return socket;
    }
  }
  socket.connect(tcp::endpoint(address, port), *ec);
  return socket;
}

template <typename Layer>
std::unique_ptr<WsClientStream> HandshakeClientWebSocket(
    Layer layer,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& host_header, const std::string& target) {
  using WsType = websocket::stream<Layer>;
  auto ws = std::make_unique<WsType>(std::move(layer));
  ws->set_option(websocket::stream_base::decorator(
      [headers](websocket::request_type& request) {
        for (const auto& header : headers) {
          request.set(header.first, header.second);
        }
      }));
  ErrorCode ec;
  ws->handshake(host_header, target, ec);
  if (ec) {
    return nullptr;
  }
  return std::make_unique<WsClientStreamImpl<Layer>>(std::move(*ws));
}

}  // namespace

struct WsClient::Impl {
  asio::io_context io;
  std::unique_ptr<ssl::context> tls_context;
  std::unique_ptr<WsClientStream> ws;
  beast::flat_buffer buffer;
};

WsClient::WsClient() : impl_(std::make_unique<Impl>()) {}

WsClient::~WsClient() { Close(); }

bool WsClient::Connect(
    std::uint16_t port, const std::string& target,
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::size_t receive_buffer_bytes) {
  Close();
  impl_->io.restart();
  ErrorCode ec;
  tcp::socket socket =
      ConnectToPort(impl_->io, port, receive_buffer_bytes, &ec);
  if (ec) {
    return false;
  }
  beast::tcp_stream stream(std::move(socket));
  stream.expires_after(kIoTimeout);
  auto ws = HandshakeClientWebSocket(
      std::move(stream), headers,
      "127.0.0.1:" + std::to_string(port), target);
  if (ws == nullptr) {
    return false;
  }
  impl_->ws = std::move(ws);
  return true;
}

bool WsClient::ConnectTls(
    std::uint16_t port, const std::string& target,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& ca_bundle_path, const std::string& server_name) {
  Close();
  impl_->io.restart();
  auto context = std::make_unique<ssl::context>(ssl::context::tls_client);
  if (!ConfigureClientTlsContext(ca_bundle_path, server_name,
                                 context.get())) {
    return false;
  }
  ErrorCode ec;
  tcp::socket socket = ConnectToPort(impl_->io, port, 0, &ec);
  if (ec) {
    return false;
  }
  ssl::stream<beast::tcp_stream> stream(
      beast::tcp_stream(std::move(socket)), *context);
  if (!SetTlsServerName(stream.native_handle(), server_name)) {
    return false;
  }
  beast::get_lowest_layer(stream).expires_after(kIoTimeout);
  stream.handshake(ssl::stream_base::client, ec);
  if (ec) {
    return false;
  }
  auto ws = HandshakeClientWebSocket(
      std::move(stream), headers,
      "127.0.0.1:" + std::to_string(port), target);
  if (ws == nullptr) {
    return false;
  }
  impl_->tls_context = std::move(context);
  impl_->ws = std::move(ws);
  return true;
}

bool WsClient::Send(const std::string& text) {
  if (impl_->ws == nullptr) {
    return false;
  }
  ErrorCode ec;
  impl_->ws->ExpireAfter(kIoTimeout);
  impl_->ws->Write(asio::buffer(text), &ec);
  return !ec;
}

bool WsClient::Recv(std::string* text) {
  return RecvFrame(text) == WsRecvStatus::kFrame;
}

WsRecvStatus WsClient::RecvFrame(std::string* text) {
  if (impl_->ws == nullptr) {
    return WsRecvStatus::kClosed;
  }
  impl_->buffer.consume(impl_->buffer.size());
  ErrorCode ec;
  impl_->ws->ExpireAfter(kIoTimeout);
  impl_->ws->Read(impl_->buffer, &ec);
  if (ec) {
    if (ec == beast::error::timeout || ec == asio::error::timed_out) {
      return WsRecvStatus::kTimeout;
    }
    return WsRecvStatus::kClosed;
  }
  *text = beast::buffers_to_string(impl_->buffer.data());
  return WsRecvStatus::kFrame;
}

void WsClient::Close() {
  if (impl_->ws != nullptr) {
    impl_->ws->Close();
    impl_->ws.reset();
  }
  impl_->tls_context.reset();
}

}  // namespace agent_hub::tests
