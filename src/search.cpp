#include "search.hpp"

#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>

using nlohmann::json;

namespace {

std::string decode_entities(const std::string& s) {
  static const std::pair<const char*, const char*> kEnts[] = {
      {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
      {"&#x27;", "'"}, {"&#39;", "'"}, {"&nbsp;", " "}, {"&mdash;", "-"},
      {"&ndash;", "-"}, {"&hellip;", "..."}, {"&#x2F;", "/"}, {"&#47;", "/"}};
  std::string out;
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] == '&') {
      bool replaced = false;
      for (auto& [e, r] : kEnts) {
        size_t el = std::char_traits<char>::length(e);
        if (s.compare(i, el, e) == 0) {
          out += r;
          i += el;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        // numeric entity &#123;
        auto semi = s.find(';', i);
        if (semi != std::string::npos && semi - i < 9) {
          std::string num = s.substr(i + 1, semi - i - 1);
          int base = 10;
          if (!num.empty() && num[0] == '#') {
            num.erase(0, 1);
            base = 16;
          }
          bool digits = !num.empty();
          for (char c : num)
            if (base == 10 ? !std::isdigit((unsigned char)c) : !std::isxdigit((unsigned char)c))
              digits = false;
          if (digits) {
            long cp = std::stol(num, nullptr, base);
            // encode as UTF-8
            if (cp < 0x80) out += char(cp);
            else if (cp < 0x800) {
              out += char(0xC0 | (cp >> 6));
              out += char(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
              out += char(0xE0 | (cp >> 12));
              out += char(0x80 | ((cp >> 6) & 0x3F));
              out += char(0x80 | (cp & 0x3F));
            } else {
              out += char(0xF0 | (cp >> 18));
              out += char(0x80 | ((cp >> 12) & 0x3F));
              out += char(0x80 | ((cp >> 6) & 0x3F));
              out += char(0x80 | (cp & 0x3F));
            }
            i = semi + 1;
            continue;
          }
        }
        out += s[i++];
      }
    } else {
      out += s[i++];
    }
  }
  return out;
}

std::string strip_html(const std::string& html) {
  std::string s;
  s.reserve(html.size());
  bool in_tag = false;
  for (char c : html) {
    if (c == '<')
      in_tag = true;
    else if (c == '>')
      in_tag = false;
    else if (!in_tag)
      s += c;
  }
  s = decode_entities(s);
  std::string out;
  bool in_ws = false;
  for (char c : s) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      if (!in_ws && !out.empty()) out += ' ';
      in_ws = true;
    } else {
      out += c;
      in_ws = false;
    }
  }
  return out;
}

// Truncate at a UTF-8 code point boundary.
std::string clip(const std::string& s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t cut = max_bytes;
  while (cut > 0 && (s[cut] & 0xC0) == 0x80) --cut;
  return s.substr(0, cut) + "...";
}

std::string unwrap_ddg_url(const std::string& href) {
  std::string url = href;
  if (url.rfind("//duckduckgo.com/l/", 0) == 0) url = "https:" + url;
  auto pos = url.find("uddg=");
  if (pos != std::string::npos) {
    auto end = url.find('&', pos);
    return url_decode(url.substr(pos + 5, end == std::string::npos ? std::string::npos
                                                                  : end - pos - 5));
  }
  return url;
}

std::vector<SearchResult> search_tavily(const std::string& query,
                                        const Config& cfg,
                                        const CancelToken& cancel) {
  Url base = parse_url("https://api.tavily.com");
  json body{{"api_key", cfg.tavily_api_key},
            {"query", query},
            {"max_results", cfg.search_max_results},
            {"include_answer", false}};
  auto r = http_post_json(base, "/search", {}, body.dump(), cancel);
  if (!r.ok) return {};
  try {
    json j = json::parse(r.body);
    std::vector<SearchResult> out;
    for (auto& item : j.value("results", json::array())) {
      out.push_back({item.value("title", ""), item.value("url", ""),
                     clip(item.value("content", ""), 400)});
    }
    return out;
  } catch (...) {
    return {};
  }
}

std::vector<SearchResult> search_ddg(const std::string& query,
                                     const CancelToken& cancel) {
  Url base = parse_url("https://lite.duckduckgo.com");
  Headers hdr{{"User-Agent", "Mozilla/5.0 (X11; Linux x86_64; rv:109.0) "
                              "Gecko/20100101 Firefox/115.0"}};
  auto r = http_get(base, "/lite/?q=" + url_encode(query), hdr, cancel);
  if (!r.ok) return {};

  std::vector<SearchResult> out;
  std::regex href_re(R"(href=['"]([^'"]*)['"])");
  std::regex snip_re(R"(<td[^>]*class=['"]result-snippet['"][^>]*>([\s\S]*?)</td>)");

  // Attribute order can vary; match anchors by class then pull href from the tag.
  std::regex anchor_re(R"(<a\b([^>]*)>([\s\S]*?)</a>)");
  std::vector<std::pair<std::string, std::string>> links;
  for (auto it = std::sregex_iterator(r.body.begin(), r.body.end(), anchor_re);
       it != std::sregex_iterator(); ++it) {
    std::string attrs = (*it)[1];
    if (attrs.find("result-link") == std::string::npos) continue;
    std::smatch hm;
    if (!std::regex_search(attrs, hm, href_re)) continue;
    links.push_back({unwrap_ddg_url(hm[1]), strip_html((*it)[2])});
  }
  std::vector<std::string> snippets;
  for (auto it = std::sregex_iterator(r.body.begin(), r.body.end(), snip_re);
       it != std::sregex_iterator(); ++it)
    snippets.push_back(strip_html((*it)[1]));

  for (size_t i = 0; i < links.size() && i < 5; ++i) {
    SearchResult sr;
    sr.url = links[i].first;
    sr.title = links[i].second;
    if (i < snippets.size()) sr.snippet = clip(snippets[i], 300);
    out.push_back(std::move(sr));
  }
  return out;
}

std::vector<SearchResult> search_wikipedia(const std::string& query,
                                           const CancelToken& cancel) {
  Url base = parse_url("https://en.wikipedia.org");
  Headers hdr{{"User-Agent", "f-chat/0.1 (personal terminal chat client)"}};
  auto r = http_get(base,
                    "/w/api.php?action=query&list=search&format=json&srlimit=3"
                    "&srsearch=" +
                        url_encode(query),
                    hdr, cancel);
  if (!r.ok) return {};
  std::vector<SearchResult> out;
  try {
    json j = json::parse(r.body);
    for (auto& hit : j["query"]["search"]) {
      std::string title = hit.value("title", "");
      SearchResult sr;
      sr.title = title;
      sr.snippet = clip(strip_html(hit.value("snippet", "")), 300);
      auto s = http_get(base, "/api/rest_v1/page/summary/" + url_encode(title),
                        hdr, cancel);
      if (s.ok) {
        json sj = json::parse(s.body);
        sr.snippet = clip(sj.value("extract", sr.snippet), 400);
        sr.url = sj["content_urls"]["desktop"].value("page",
                                                     "https://en.wikipedia.org/wiki/" +
                                                         url_encode(title));
      } else {
        sr.url = "https://en.wikipedia.org/wiki/" + url_encode(title);
      }
      out.push_back(std::move(sr));
      if (cancel.canceled()) break;
    }
  } catch (...) {
  }
  return out;
}

}  // namespace

std::vector<SearchResult> web_search(const std::string& query, const Config& cfg,
                                     const CancelToken& cancel,
                                     std::string* backend) {
  auto note = [&](const char* b) {
    if (backend) *backend = b;
  };
  if (!cfg.tavily_api_key.empty()) {
    auto res = search_tavily(query, cfg, cancel);
    if (!res.empty()) {
      note("tavily");
      return res;
    }
  }
  if (!cancel.canceled()) {
    auto res = search_ddg(query, cancel);
    if (!res.empty()) {
      note("duckduckgo");
      return res;
    }
  }
  if (!cancel.canceled()) {
    auto res = search_wikipedia(query, cancel);
    if (!res.empty()) note("wikipedia");
    return res;
  }
  return {};
}

std::string format_results(const std::string& query,
                           const std::vector<SearchResult>& results,
                           const std::string& backend) {
  std::ostringstream os;
  if (results.empty()) {
    os << "Web search for \"" << query << "\" returned no results (backend: "
       << backend << ").";
    return os.str();
  }
  os << "Web search results for \"" << query << "\" (via " << backend << "):\n";
  int i = 1;
  for (auto& r : results) {
    os << i++ << ". " << r.title << "\n   " << r.url << "\n";
    if (!r.snippet.empty()) os << "   " << r.snippet << "\n";
  }
  return os.str();
}
