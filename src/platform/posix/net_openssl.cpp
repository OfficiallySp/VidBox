// net.h on POSIX sockets + OpenSSL (Linux, macOS).
//
// Sockets are non-blocking. All TLS calls on one connection run under one mutex (an SSL object can't be used by
// two threads at once), and waiting for data happens outside it with poll(), so senders (HID input) are never
// held up by a receiver blocked on the network. A pipe wakes the receiver when the socket is closed.
#include "net.h"
#include "common.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

SSL_CTX* Context() {
  static SSL_CTX* ctx = [] {
    SSL_CTX* c = SSL_CTX_new(TLS_client_method());
    if (c) {
      SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
      // Self-signed device certificate: the chain can't be validated, so it is pinned instead (CheckCert).
      SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
      SSL_CTX_set_mode(c, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);
    }
    return c;
  }();
  return ctx;
}

std::string SslError(const char* what) {
  unsigned long e = ERR_get_error();
  char buf[256];
  if (e) ERR_error_string_n(e, buf, sizeof(buf));
  else snprintf(buf, sizeof(buf), "%s", strerror(errno));
  return std::string(what) + " failed (" + buf + ")";
}

int MsLeft(double deadline) { return std::max(0, int((deadline - NowSec()) * 1000.0)); }

// A TLS connection. Thread-safe for one reader plus any number of writers.
class Conn {
 public:
  ~Conn() {
    if (ssl_) SSL_free(ssl_);
    if (fd_ >= 0) close(fd_);
    if (wake_[0] >= 0) close(wake_[0]);
    if (wake_[1] >= 0) close(wake_[1]);
  }

  bool Open(const std::string& host, int port, std::string* err) {
    if (pipe(wake_) != 0) { *err = "pipe failed"; return false; }
    fcntl(wake_[0], F_SETFL, O_NONBLOCK);
    fcntl(wake_[1], F_SETFL, O_NONBLOCK);
    if (!ConnectTcp(host, port, err)) return false;
    SSL_CTX* ctx = Context();
    if (!ctx) { *err = "OpenSSL is unavailable"; return false; }
    ssl_ = SSL_new(ctx);
    SSL_set_fd(ssl_, fd_);
    unsigned char addr[16];
    bool literal = inet_pton(AF_INET, host.c_str(), addr) == 1 || inet_pton(AF_INET6, host.c_str(), addr) == 1;
    if (!literal) SSL_set_tlsext_host_name(ssl_, host.c_str());
    double deadline = NowSec() + 10.0;
    for (;;) {
      int r = SSL_connect(ssl_);
      if (r == 1) return true;
      int e = SSL_get_error(ssl_, r);
      if ((e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) || !WaitFd(e == SSL_ERROR_WANT_WRITE, MsLeft(deadline))) {
        *err = e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ? "TLS handshake timed out" : SslError("TLS handshake");
        return false;
      }
    }
  }

  // SHA-256 of the server certificate's DER encoding.
  bool CertHash(uint8_t out[32]) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    X509* cert = SSL_get1_peer_certificate(ssl_);
#else
    X509* cert = SSL_get_peer_certificate(ssl_);
#endif
    if (!cert) return false;
    unsigned int n = 0;
    bool ok = X509_digest(cert, EVP_sha256(), out, &n) == 1 && n == 32;
    X509_free(cert);
    return ok;
  }

  bool WriteAll(const void* data, size_t len, int timeoutMs) {
    const char* p = static_cast<const char*>(data);
    double deadline = NowSec() + timeoutMs / 1000.0;
    while (len > 0) {
      if (closed_) return false;
      int r, e;
      {
        std::lock_guard<std::mutex> lk(io_);
        r = SSL_write(ssl_, p, int(std::min<size_t>(len, 1 << 20)));
        e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl_, r);
      }
      if (r > 0) { p += r; len -= size_t(r); continue; }
      if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return false;
      if (!WaitFd(e == SSL_ERROR_WANT_WRITE, std::min(MsLeft(deadline), 100)) && NowSec() > deadline) return false;
    }
    return true;
  }

  // > 0: bytes read. 0: timed out or woken by Close. < 0: connection closed or failed.
  int ReadSome(void* buf, size_t cap, int timeoutMs) {
    double deadline = NowSec() + timeoutMs / 1000.0;
    for (;;) {
      if (closed_) return -1;
      int r, e;
      {
        std::lock_guard<std::mutex> lk(io_);
        r = SSL_read(ssl_, buf, int(std::min<size_t>(cap, 1 << 20)));
        e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl_, r);
      }
      if (r > 0) return r;
      if (e == SSL_ERROR_ZERO_RETURN) return -1;
      if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return -1;
      int left = MsLeft(deadline);
      if (left <= 0) return 0;
      if (!WaitFd(e == SSL_ERROR_WANT_WRITE, std::min(left, 1000)) && closed_) return -1;
    }
  }

  // Makes ReadSome/WriteAll return; the socket stays allocated until destruction.
  void Close() {
    if (closed_.exchange(true)) return;
    char c = 1;
    ssize_t ignored = write(wake_[1], &c, 1);
    (void)ignored;
    if (fd_ >= 0) shutdown(fd_, SHUT_RDWR);
  }
  bool Closed() const { return closed_; }

 private:
  bool ConnectTcp(const std::string& host, int port, std::string* err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string ps = std::to_string(port);
    int gr = getaddrinfo(host.c_str(), ps.c_str(), &hints, &res);
    if (gr != 0) { *err = std::string("Can't resolve ") + host + " (" + gai_strerror(gr) + ")"; return false; }
    *err = "Connection failed";
    for (addrinfo* a = res; a; a = a->ai_next) {
      int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd < 0) continue;
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
      int r = connect(fd, a->ai_addr, a->ai_addrlen);
      if (r != 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        r = poll(&p, 1, 5000);
        int soErr = 0;
        socklen_t sl = sizeof(soErr);
        if (r == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &sl) == 0 && soErr == 0) r = 0;
        else { *err = r == 0 ? "Connection timed out" : std::string("Connection failed (") + strerror(soErr ? soErr : errno) + ")"; r = -1; }
      } else if (r != 0) {
        *err = std::string("Connection failed (") + strerror(errno) + ")";
      }
      if (r == 0) { fd_ = fd; break; }
      close(fd);
    }
    freeaddrinfo(res);
    return fd_ >= 0;
  }

  // Waits for the socket (or the wake pipe). Returns false on timeout or wake.
  bool WaitFd(bool forWrite, int ms) {
    pollfd p[2] = {{fd_, short(forWrite ? POLLOUT : POLLIN), 0}, {wake_[0], POLLIN, 0}};
    int r = poll(p, 2, ms);
    if (r <= 0) return false;
    if (p[1].revents) return false;
    return true;
  }

  int fd_ = -1;
  int wake_[2] = {-1, -1};
  SSL* ssl_ = nullptr;
  std::mutex io_;
  std::atomic<bool> closed_{false};
};

std::string Lower(std::string s) {
  for (auto& c : s) c = char(tolower(static_cast<unsigned char>(c)));
  return s;
}

struct ResponseHead {
  int status = 0;
  std::string setCookie;
  long long contentLength = -1;
  bool chunked = false;
  std::string wsAccept;
};

// Reads the status line and headers; `rest` receives bytes read past them.
bool ReadHead(Conn& c, ResponseHead* h, std::string* rest, std::string* err) {
  std::string buf;
  char tmp[4096];
  size_t end;
  double deadline = NowSec() + 15.0;
  while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
    if (buf.size() > 65536) { *err = "Response header too large"; return false; }
    int n = c.ReadSome(tmp, sizeof(tmp), MsLeft(deadline));
    if (n <= 0) { *err = n == 0 ? "The KVM did not answer (timeout)" : "Connection closed by the KVM"; return false; }
    buf.append(tmp, size_t(n));
  }
  *rest = buf.substr(end + 4);
  std::string head = buf.substr(0, end);
  size_t pos = head.find("\r\n");
  std::string statusLine = head.substr(0, pos);
  size_t sp = statusLine.find(' ');
  if (sp == std::string::npos) { *err = "Malformed HTTP response"; return false; }
  h->status = atoi(statusLine.c_str() + sp + 1);
  while (pos != std::string::npos && pos < head.size()) {
    size_t next = head.find("\r\n", pos + 2);
    std::string line = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
    pos = next;
    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string name = Lower(line.substr(0, colon));
    std::string value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
    if (name == "set-cookie") h->setCookie += (h->setCookie.empty() ? "" : "\r\n") + value;
    else if (name == "content-length") h->contentLength = atoll(value.c_str());
    else if (name == "transfer-encoding") h->chunked = Lower(value).find("chunked") != std::string::npos;
    else if (name == "sec-websocket-accept") h->wsAccept = value;
  }
  return true;
}

bool ReadBody(Conn& c, const ResponseHead& h, std::string rest, std::string* body) {
  char tmp[16384];
  double deadline = NowSec() + 15.0;
  auto more = [&]() {
    int n = c.ReadSome(tmp, sizeof(tmp), MsLeft(deadline));
    if (n <= 0) return false;
    rest.append(tmp, size_t(n));
    return true;
  };
  if (h.chunked) {
    for (;;) {
      size_t eol;
      while ((eol = rest.find("\r\n")) == std::string::npos) if (!more()) return false;
      long long size = strtoll(rest.c_str(), nullptr, 16);
      rest.erase(0, eol + 2);
      if (size <= 0) return true;
      while (rest.size() < size_t(size) + 2) if (!more()) return false;
      body->append(rest, 0, size_t(size));
      rest.erase(0, size_t(size) + 2);
    }
  }
  if (h.contentLength >= 0) {
    while (rest.size() < size_t(h.contentLength)) if (!more()) return false;
    body->assign(rest, 0, size_t(h.contentLength));
    return true;
  }
  while (more()) {}  // until the server closes (we send Connection: close)
  *body = rest;
  return true;
}

// ------------------------------------------------------------------ WebSocket

class SslWebSocket : public WebSocket {
 public:
  SslWebSocket(std::unique_ptr<Conn> c, std::string pending) : c_(std::move(c)), rx_(std::move(pending)) {}
  ~SslWebSocket() override { Close(); }

  bool SendBinary(const void* data, size_t len) override { return SendFrame(0x2, data, len); }
  bool SendText(const std::string& s) override { return SendFrame(0x1, s.data(), s.size()); }

  Msg Receive(std::vector<uint8_t>& out) override {
    out.clear();
    int msgType = -1;
    for (;;) {
      if (c_->Closed()) return Msg::Closed;
      uint8_t opcode;
      bool fin;
      std::string payload;
      int r = NextFrame(&opcode, &fin, &payload);
      if (r < 0) { out.clear(); return c_->Closed() ? Msg::Closed : Msg::Error; }
      if (r == 0) continue;  // timeout: keep waiting
      switch (opcode) {
        case 0x8:  // close
          SendFrame(0x8, payload.data(), std::min<size_t>(payload.size(), 2));
          Close();
          return Msg::Closed;
        case 0x9:  // ping
          SendFrame(0xA, payload.data(), payload.size());
          continue;
        case 0xA:  // pong
          continue;
        case 0x1: case 0x2:
          msgType = opcode;
          out.assign(payload.begin(), payload.end());
          break;
        case 0x0:  // continuation
          if (msgType < 0) continue;
          out.insert(out.end(), payload.begin(), payload.end());
          break;
        default:
          continue;
      }
      if (fin) return msgType == 0x1 ? Msg::Text : Msg::Binary;
    }
  }

  void Close() override { c_->Close(); }
  bool IsOpen() const override { return !c_->Closed(); }

 private:
  bool SendFrame(uint8_t opcode, const void* data, size_t len) {
    if (c_->Closed()) return false;
    std::string f;
    f.reserve(len + 14);
    f += char(0x80 | opcode);
    if (len < 126) f += char(0x80 | len);
    else if (len < 65536) { f += char(0x80 | 126); f += char(len >> 8); f += char(len & 255); }
    else { f += char(0x80 | 127); for (int i = 7; i >= 0; --i) f += char((uint64_t(len) >> (8 * i)) & 255); }
    uint8_t mask[4];
    if (RAND_bytes(mask, 4) != 1) { uint32_t r = uint32_t(NowSec() * 1e6); memcpy(mask, &r, 4); }
    f.append(reinterpret_cast<char*>(mask), 4);
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) f += char(p[i] ^ mask[i & 3]);
    std::lock_guard<std::mutex> lk(sendMu_);  // keeps frames whole when several threads send
    return c_->WriteAll(f.data(), f.size(), 5000);
  }

  // 1: a frame. 0: nothing yet (timeout). -1: closed or failed.
  int NextFrame(uint8_t* opcode, bool* fin, std::string* payload) {
    for (;;) {
      if (rx_.size() >= 2) {
        const uint8_t* b = reinterpret_cast<const uint8_t*>(rx_.data());
        size_t hdr = 2;
        uint64_t len = b[1] & 0x7F;
        bool masked = b[1] & 0x80;
        if (len == 126) { hdr = 4; if (rx_.size() >= 4) len = (uint64_t(b[2]) << 8) | b[3]; }
        else if (len == 127) {
          hdr = 10;
          if (rx_.size() >= 10) { len = 0; for (int i = 0; i < 8; ++i) len = (len << 8) | b[2 + i]; }
        }
        if (masked) hdr += 4;
        if (len > (64ull << 20)) return -1;  // nothing legitimate is this big
        if (rx_.size() >= hdr && rx_.size() >= hdr + len) {
          *fin = b[0] & 0x80;
          *opcode = b[0] & 0x0F;
          payload->assign(rx_, hdr, size_t(len));
          if (masked) {
            const uint8_t* m = b + hdr - 4;
            for (size_t i = 0; i < payload->size(); ++i) (*payload)[i] = char((*payload)[i] ^ m[i & 3]);
          }
          rx_.erase(0, hdr + size_t(len));
          return 1;
        }
      }
      char tmp[65536];
      int n = c_->ReadSome(tmp, sizeof(tmp), 1000);
      if (n < 0) return -1;
      if (n == 0) return 0;
      rx_.append(tmp, size_t(n));
    }
  }

  std::unique_ptr<Conn> c_;
  std::string rx_;
  std::mutex sendMu_;
};

}  // namespace

// ------------------------------------------------------------------ HttpClient

struct HttpClient::Impl {
  std::mutex mu;
  std::string host;
  int port = 443;

  // Connects and checks the certificate pin before anything (the password) is sent.
  std::unique_ptr<Conn> Connect(HttpClient* owner, std::string* err, bool* certMismatch) {
    std::string h;
    int p;
    {
      std::lock_guard<std::mutex> lk(mu);
      h = host;
      p = port;
    }
    if (h.empty()) { *err = "No host"; return nullptr; }
    auto c = std::make_unique<Conn>();
    if (!c->Open(h, p, err)) return nullptr;
    uint8_t hash[32];
    if (!c->CertHash(hash)) { *err = "Could not read the KVM's TLS certificate"; return nullptr; }
    if (!owner->CheckCert(hash, err)) {
      if (certMismatch) *certMismatch = true;
      return nullptr;
    }
    return c;
  }

  std::string HostHeader() {
    std::lock_guard<std::mutex> lk(mu);
    std::string h = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    return port == 443 ? h : h + ":" + std::to_string(port);
  }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

bool HttpClient::SetHost(const std::string& hostAndPort) {
  std::string h;
  int p = 443;
  if (!ParseHostPort(hostAndPort, &h, &p)) return false;
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->host = h;
  impl_->port = p;
  return true;
}

HttpResponse HttpClient::Request(const char* method, const std::string& path, const std::string& body,
                                 const std::string& contentType, const std::string& token) {
  HttpResponse r;
  std::unique_ptr<Conn> c = impl_->Connect(this, &r.error, &r.certMismatch);
  if (!c) return r;
  std::string req = std::string(method) + " " + path + " HTTP/1.1\r\nHost: " + impl_->HostHeader() +
                    "\r\nUser-Agent: VidBox/1.0\r\nAccept: */*\r\nConnection: close\r\n";
  if (!contentType.empty()) req += "Content-Type: " + contentType + "\r\n";
  if (!token.empty()) req += "token: " + token + "\r\nCookie: auth_token=" + token + "\r\n";
  req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
  req += body;
  bool sent = c->WriteAll(req.data(), req.size(), 10000);
  SecureZero(req.data(), req.size());  // may hold the password
  if (!sent) { r.error = "Sending the request failed"; return r; }
  ResponseHead h;
  std::string rest;
  if (!ReadHead(*c, &h, &rest, &r.error)) return r;
  r.status = h.status;
  r.setCookie = h.setCookie;
  if (!ReadBody(*c, h, std::move(rest), &r.body)) r.error = "The response was cut off";
  return r;
}

std::shared_ptr<WebSocket> HttpClient::OpenWebSocket(const std::string& path, std::string* err, bool* certMismatch) {
  if (certMismatch) *certMismatch = false;
  std::string e;
  std::unique_ptr<Conn> c = impl_->Connect(this, &e, certMismatch);
  if (!c) { if (err) *err = e; return nullptr; }
  uint8_t keyRaw[16];
  if (RAND_bytes(keyRaw, sizeof(keyRaw)) != 1) for (auto& k : keyRaw) k = uint8_t(rand());
  std::string key = Base64Encode(keyRaw, sizeof(keyRaw));
  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + impl_->HostHeader() +
                    "\r\nUser-Agent: VidBox/1.0\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n\r\n";
  if (!c->WriteAll(req.data(), req.size(), 10000)) { if (err) *err = "WebSocket handshake failed"; return nullptr; }
  ResponseHead h;
  std::string rest;
  if (!ReadHead(*c, &h, &rest, &e)) { if (err) *err = "WebSocket handshake: " + e; return nullptr; }
  if (h.status != 101) {
    if (err) *err = "WebSocket rejected (HTTP " + std::to_string(h.status) + ")";
    return nullptr;
  }
  std::string expect = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t sha[SHA_DIGEST_LENGTH];
  SHA1(reinterpret_cast<const unsigned char*>(expect.data()), expect.size(), sha);
  if (h.wsAccept != Base64Encode(sha, sizeof(sha))) {
    if (err) *err = "WebSocket handshake: bad accept key";
    return nullptr;
  }
  return std::make_shared<SslWebSocket>(std::move(c), std::move(rest));
}
