// Parts of net.h shared by every backend.
#include "net.h"

#include <cstdio>
#include <cstdlib>

void HttpClient::SetPinnedCert(const std::string& sha256hex) {
  std::lock_guard<std::mutex> lk(pinMu_);
  pin_ = sha256hex;
}

std::string HttpClient::SeenCert() {
  std::lock_guard<std::mutex> lk(pinMu_);
  return seen_;
}

bool HttpClient::CheckCert(const uint8_t sha256[32], std::string* err) {
  char hex[65];
  for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", sha256[i]);
  std::lock_guard<std::mutex> lk(pinMu_);
  seen_ = hex;
  if (!pin_.empty() && pin_ != seen_) {
    if (err)
      *err = "The KVM's TLS certificate changed. If you reset or updated the KVM, clear the saved certificate in "
             "Settings; otherwise someone may be intercepting the connection.";
    return false;
  }
  return true;
}

bool ParseHostPort(const std::string& in, std::string* host, int* port) {
  std::string h = in;
  int p = 443;
  // Strip scheme and path if the user pasted a URL.
  if (auto i = h.find("://"); i != std::string::npos) h = h.substr(i + 3);
  if (auto i = h.find('/'); i != std::string::npos) h = h.substr(0, i);
  if (!h.empty() && h[0] == '[') {  // [IPv6]:port
    auto close = h.find(']');
    if (close == std::string::npos) return false;
    if (close + 1 < h.size() && h[close + 1] == ':') p = atoi(h.c_str() + close + 2);
    h = h.substr(1, close - 1);
  } else if (auto i = h.rfind(':'); i != std::string::npos && h.find(':') == i) {
    p = atoi(h.c_str() + i + 1);
    h = h.substr(0, i);
  }
  if (h.empty() || p <= 0 || p > 65535) return false;
  *host = h;
  *port = p;
  return true;
}
