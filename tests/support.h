#ifndef AGENT_HUB_TESTS_SUPPORT_H_
#define AGENT_HUB_TESTS_SUPPORT_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agent_hub::tests {

// Paths to the executables, provided as --hub-bin=PATH and
// --worker-bin=PATH by CTest. Optional Node and fake ACP agent paths come
// from --node-bin=PATH and --fake-acp=PATH.
extern std::string g_hub_bin;
extern std::string g_worker_bin;
extern std::string g_node_bin;
extern std::string g_fake_acp_agent;

struct HttpResponse {
  unsigned status = 0;
  std::string body;
  std::string set_cookie;
  std::string content_type;
  std::string content_encoding;
  std::string etag;
  std::string cache_control;
  std::string vary;
};

// Blocking HTTP/1.1 request against 127.0.0.1:port. Used by the black-box
// tests; closes the connection after one response.
bool HttpRequest(std::uint16_t port, std::string_view method,
                 const std::string& target, const std::string& body,
                 const std::vector<std::pair<std::string, std::string>>&
                     headers,
                 HttpResponse* out);

bool WaitForHealth(std::uint16_t port, std::chrono::milliseconds timeout);

bool HttpsRequest(
    std::uint16_t port, std::string_view method, const std::string& target,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>&
        headers,
    const std::string& ca_bundle_path, const std::string& server_name,
    HttpResponse* out);
bool WaitForTlsHealth(std::uint16_t port, const std::string& ca_bundle_path,
                      const std::string& server_name,
                      std::chrono::milliseconds timeout);

struct TestTlsFiles {
  std::string ca_cert;
  std::string server_cert;
  std::string server_key;
  std::string wrong_host_cert;
  std::string untrusted_ca_cert;
};

bool WriteTestTlsFiles(const std::string& directory, TestTlsFiles* out);

std::uint16_t PickFreePort();

// Minimal child-process helper so tests can drive the real hub binary on
// every OS without relying on a shell.
class ChildProcess {
 public:
  ChildProcess() = default;
  ~ChildProcess();

  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;

  bool Start(const std::vector<std::string>& args, const std::string& log_path);
  // Waits for the process to exit on its own within `timeout`. Returns true
  // and fills `exit_code` when it exited.
  bool WaitForExit(std::chrono::milliseconds timeout, int* exit_code);
  // Stops the process. `graceful` maps to SIGTERM on POSIX; Windows uses
  // TerminateProcess. Returns the exit code when available, else -1.
  int Stop(bool graceful);

 private:
#ifdef _WIN32
  void* process_ = nullptr;
#else
  int pid_ = -1;
#endif
};

std::string ReadFileOrEmpty(const std::string& path);

enum class WsRecvStatus { kFrame, kClosed, kTimeout };

// Blocking WebSocket client used to play the worker and browser roles
// through the public protocol.
class WsClient {
 public:
  WsClient();
  ~WsClient();

  WsClient(const WsClient&) = delete;
  WsClient& operator=(const WsClient&) = delete;

  // `receive_buffer_bytes` > 0 shrinks the client socket receive buffer
  // before connect so backpressure tests can stall the server quickly.
  bool Connect(std::uint16_t port, const std::string& target,
               const std::vector<std::pair<std::string, std::string>>& headers,
               std::size_t receive_buffer_bytes = 0);
  bool ConnectTls(
      std::uint16_t port, const std::string& target,
      const std::vector<std::pair<std::string, std::string>>& headers,
      const std::string& ca_bundle_path, const std::string& server_name);
  bool Send(const std::string& text);
  bool Recv(std::string* text);
  WsRecvStatus RecvFrame(std::string* text);
  void Close();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace agent_hub::tests

#endif  // AGENT_HUB_TESTS_SUPPORT_H_
