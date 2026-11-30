#include "http.hpp"

#include <cctype>
#include <httplib.h>
#include <memory>

Url parse_url(const std::string& url) {
  Url u;
  std::string s = url;
  if (s.rfind("https://", 0) == 0) {
    u.tls = true;
    u.port = 443;
    s = s.substr(8);
  } else if (s.rfind("http://", 0) == 0) {
    u.tls = false;
    u.port = 80;
    s = s.substr(7);
  }
  auto slash = s.find('/');
  std::string hostport = slash == std::string::npos ? s : s.substr(0, slash);
  u.prefix = slash == std::string::npos ? "" : s.substr(slash);
  if (!u.prefix.empty() && u.prefix.back() == '/') u.prefix.pop_back();
  auto colon = hostport.rfind(':');
  if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
    u.host = hostport.substr(0, colon);
    u.port = std::stoi(hostport.substr(colon + 1));
  } else {
    u.host = hostport;
  }
  return u;
}

static httplib::Headers to_httplib(const Headers& h) {
  httplib::Headers out;
  for (auto& [k, v] : h) out.insert({k, v});
  return out;
}

template <class Cli>
static void setup(Cli& cli) {
  cli.set_connection_timeout(10, 0);
  cli.set_read_timeout(600, 0);  // local models can take minutes to load
  cli.set_follow_location(true);
}

// httplib's SSLClient does not derive from Client; dispatch on scheme.
template <class Fn>
static HttpResult with_client(const Url& u, Fn&& fn) {
  if (u.tls) {
    httplib::SSLClient cli(u.host, u.port);
    setup(cli);
    return fn(cli);
  }
  httplib::Client cli(u.host, u.port);
  setup(cli);
  return fn(cli);
}

static HttpResult finish(const httplib::Result& res, const CancelToken& cancel) {
  HttpResult r;
  if (!res) {
    if (cancel.canceled())
      r.canceled = true;
    else
      r.error = httplib::to_string(res.error());
    return r;
  }
  r.status = res->status;
  r.ok = res->status >= 200 && res->status < 300;
  r.body = res->body;
  return r;
}

HttpResult http_post_sse(const Url& base, const std::string& path,
                         const Headers& headers, const std::string& body,
                         const std::function<void(const char*, size_t)>& on_chunk,
                         const CancelToken& cancel) {
  return with_client(base, [&](auto& cli) {
    std::string resp;
    auto res = cli.Post(base.prefix + path, to_httplib(headers), body,
                        "application/json", [&](const char* d, size_t n) {
                          if (cancel.canceled()) return false;
                          if (resp.size() < 65536) resp.append(d, n);
                          on_chunk(d, n);
                          return true;
                        });
    HttpResult r = finish(res, cancel);
    if (r.body.empty()) r.body = std::move(resp);
    return r;
  });
}

HttpResult http_get(const Url& base, const std::string& path,
                    const Headers& headers, const CancelToken& cancel) {
  return with_client(base, [&](auto& cli) {
    std::string body;
    auto res = cli.Get(base.prefix + path, to_httplib(headers),
                       [&](const char* d, size_t n) {
                         body.append(d, n);
                         return !cancel.canceled();
                       });
    HttpResult r = finish(res, cancel);
    if (!r.body.empty()) body = r.body;  // non-streaming fallback
    r.body = std::move(body);
    return r;
  });
}

HttpResult http_post_json(const Url& base, const std::string& path,
                          const Headers& headers, const std::string& body,
                          const CancelToken& cancel) {
  return with_client(base, [&](auto& cli) {
    std::string resp;
    auto res = cli.Post(base.prefix + path, to_httplib(headers), body,
                        "application/json", [&](const char* d, size_t n) {
                          resp.append(d, n);
                          return !cancel.canceled();
                        });
    HttpResult r = finish(res, cancel);
    if (!r.body.empty()) resp = r.body;
    r.body = std::move(resp);
    return r;
  });
}

std::string url_encode(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
      out += char(c);
    } else if (c == ' ') {
      out += '+';
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

std::string url_decode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(s[i + 1]) &&
        std::isxdigit(s[i + 2])) {
      out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else if (s[i] == '+') {
      out += ' ';
    } else {
      out += s[i];
    }
  }
  return out;
}
