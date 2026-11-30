#pragma once
// HTTPS and WebSocket client for the KVM.
//   Windows       platform/win32/net_winhttp.cpp (WinHTTP)
//   Linux, macOS  platform/posix/net_openssl.cpp (sockets + OpenSSL)
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct HttpResponse {
  int status = 0;
  std::string body;
  std::string setCookie;  // raw Set-Cookie header(s)
  std::string error;      // transport error (empty on success)
  bool certMismatch = false;
};

class WebSocket {
 public:
  enum class Msg { Binary, Text, Closed, Error };
  virtual ~WebSocket() = default;
  // Thread-safe; may be called while another thread is blocked in Receive.
  virtual bool SendBinary(const void* data, size_t len) = 0;
  virtual bool SendText(const std::string& s) = 0;
  // Blocks until a complete message is received.
  virtual Msg Receive(std::vector<uint8_t>& out) = 0;
  // Thread-safe; makes a blocked Receive return Closed.
  virtual void Close() = 0;
  virtual bool IsOpen() const = 0;
};

// The KVM uses a self-signed certificate, so it is accepted on first use and its SHA-256 fingerprint (of the DER
// encoding) pinned afterwards, like SSH.
class HttpClient {
 public:
  HttpClient();
  ~HttpClient();
  bool SetHost(const std::string& hostAndPort);
  void SetPinnedCert(const std::string& sha256hex);
  std::string SeenCert();

  HttpResponse Request(const char* method, const std::string& pathAndQuery, const std::string& body = {},
                       const std::string& contentType = {}, const std::string& token = {});
  // nullptr on failure (`err`, and `certMismatch` when the pin didn't match).
  std::shared_ptr<WebSocket> OpenWebSocket(const std::string& pathAndQuery, std::string* err, bool* certMismatch);

  // Records the server's certificate hash and checks it against the pin. Used by the backends.
  bool CheckCert(const uint8_t sha256[32], std::string* err);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
  std::mutex pinMu_;
  std::string pin_;
  std::string seen_;
};

// "host[:port]" from what the user typed (a URL is accepted). The port defaults to 443.
bool ParseHostPort(const std::string& in, std::string* host, int* port);
