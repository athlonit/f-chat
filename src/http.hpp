#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <string>

struct Url {
  bool tls = false;
  std::string host;
  int port = 443;
  std::string prefix;  // e.g. "/v1"
};

Url parse_url(const std::string& url);

struct CancelToken {
  std::atomic<bool> flag{false};
  bool canceled() const { return flag.load(); }
};

using Headers = std::map<std::string, std::string>;

struct HttpResult {
  bool ok = false;      // HTTP 2xx
  bool canceled = false;
  int status = 0;
  std::string body;
  std::string error;  // transport-level error (empty if status received)
};

// Streaming POST: on_chunk is called with raw response bytes as they arrive.
// Returns after the transfer completes, `alive` returns false, or transport
// fails. ok=true only for HTTP 200.
HttpResult http_post_sse(const Url& base, const std::string& path,
                         const Headers& headers, const std::string& body,
                         const std::function<void(const char*, size_t)>& on_chunk,
                         const CancelToken& cancel);

HttpResult http_get(const Url& base, const std::string& path,
                    const Headers& headers, const CancelToken& cancel = {});

HttpResult http_post_json(const Url& base, const std::string& path,
                          const Headers& headers, const std::string& body,
                          const CancelToken& cancel = {});

std::string url_encode(const std::string& s);
std::string url_decode(const std::string& s);
