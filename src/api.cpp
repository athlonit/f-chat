#include "api.hpp"

#include <sstream>
#include <unordered_set>

using nlohmann::json;

ThinkingCapabilities probe_thinking(const std::string& endpoint_url,
                                   const std::string& model,
                                   const std::string& api_key) {
  // Curated fallback: valid on vLLM, harmless elsewhere (unknown values are
  // ignored or answered with a 400 that surfaces as a normal error).
  auto fallback = [] {
    ThinkingCapabilities c;
    c.levels = {"minimal", "low", "medium", "high", "xhigh", "max"};
    c.supported = true;
    c.source = "fallback";
    return c;
  };

  auto root = parse_url(endpoint_url);
  if (root.prefix == "/v1") root.prefix = "";

  Headers h;
  if (!api_key.empty()) h["Authorization"] = "Bearer " + api_key;

  // llama.cpp: GET /props exposes the template's reasoning support.
  auto r = http_get(root, "/props", h);
  if (!r.ok && r.status == 0) return fallback();  // endpoint unreachable
  if (r.ok) {
    try {
      auto j = json::parse(r.body);
      if (j.contains("chat_template_caps") && j["chat_template_caps"].is_object()) {
        auto& caps = j["chat_template_caps"];
        json lv_j = caps.value("reasoning_effort_levels", json::array());
        json rej_j = caps.value("reasoning_effort_rejected", json::array());
        std::vector<std::string> supported;
        std::unordered_set<std::string> rejected;
        for (const auto& v : rej_j)
          if (v.is_string()) rejected.insert(v.get<std::string>());
        for (const auto& v : lv_j)
          if (v.is_string() && !rejected.count(v.get<std::string>()))
            supported.push_back(v.get<std::string>());
        ThinkingCapabilities c;
        c.levels = std::move(supported);
        c.supported = !c.levels.empty();
        c.source = "llama.cpp";
        return c;
      }
      // props answered but knows nothing about thinking: not llama.cpp.
    } catch (...) {
      // fall through
    }
  }

  // ollama: POST /api/show returns the model's thinking metadata.
  Headers ph = h;
  auto r2 = http_post_json(root, "/api/show", ph, json{{"model", model}}.dump());
  if (!r2.ok && r2.status == 0) return fallback();
  if (r2.ok) {
    try {
      auto j = json::parse(r2.body);
      if (j.contains("thinking") && j["thinking"].is_object()) {
        auto& t = j["thinking"];
        json vals = t.value("values", json::array());
        bool any_true = false;
        std::vector<std::string> named;
        for (const auto& v : vals) {
          if (v.is_boolean()) {
            if (v.get<bool>()) any_true = true;
          } else if (v.is_string()) {
            auto s = v.get<std::string>();
            if (!s.empty()) named.push_back(s);
          }
        }
        if (!any_true && named.empty()) {
          ThinkingCapabilities c;
          c.supported = false;
          c.source = "ollama";
          return c;
        }
        ThinkingCapabilities c;
        c.levels = std::move(named);
        c.supported = true;
        c.source = "ollama";
        return c;
      }
      // valid /api/show answer with no thinking block: no metadata.
      return fallback();
    } catch (...) {
      return fallback();
    }
  }

  return fallback();
}

nlohmann::json search_tool_schema() {
  return json::array({{{"type", "function"},
                       {"function",
                        {{"name", "web_search"},
                         {"description",
                          "Search the web for current information. Returns "
                          "numbered results with title, URL and snippet."},
                         {"parameters",
                          {{"type", "object"},
                           {"properties",
                            {{"query",
                              {{"type", "string"},
                               {"description", "Search query"}}}}},
                           {"required", json::array({"query"})}}}}}}});
}

ApiClient::ApiClient(const std::string& base_url, const std::string& api_key,
                     const std::string& model, int max_tokens, double temperature)
    : base_(parse_url(base_url)),
      base_url_(base_url),
      api_key_(api_key),
      model_(model),
      max_tokens_(max_tokens),
      temperature_(temperature) {}

Headers ApiClient::auth_headers() const {
  Headers h;
  if (!api_key_.empty()) h["Authorization"] = "Bearer " + api_key_;
  return h;
}

std::vector<std::string> ApiClient::list_models(std::string* err) {
  std::vector<std::string> out;
  auto r = http_get(base_, "/models", auth_headers());
  if (!r.ok) {
    if (err) *err = r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error;
    return out;
  }
  try {
    json j = json::parse(r.body);
    for (auto& m : j.value("data", json::array()))
      if (m.contains("id")) out.push_back(m["id"].get<std::string>());
  } catch (const std::exception& e) {
    if (err) *err = e.what();
  }
  return out;
}

TurnResult ApiClient::stream_chat(const std::vector<ChatMessage>& messages,
                                  const json& tools, StreamCallbacks& cb,
                                  const CancelToken& cancel) {
  TurnResult tr;

  json body;
  body["model"] = model_;
  body["stream"] = true;
  body["stream_options"] = {{"include_usage", true}};
  json msgs = json::array();
  for (auto& m : messages) {
    json jm{{"role", m.role}};
    if (m.role == "tool") {
      jm["tool_call_id"] = m.tool_call_id;
      jm["content"] = m.content;
    } else if (!m.tool_calls.empty()) {
      jm["content"] = m.content.empty() ? json(nullptr) : json(m.content);
      json tcs = json::array();
      for (auto& tc : m.tool_calls)
        tcs.push_back({{"id", tc.id},
                       {"type", "function"},
                       {"function", {{"name", tc.name}, {"arguments", tc.arguments}}}});
      jm["tool_calls"] = tcs;
    } else {
      jm["content"] = m.content;
    }
    msgs.push_back(jm);
  }
  body["messages"] = msgs;
  if (max_tokens_ > 0) body["max_tokens"] = max_tokens_;
  if (temperature_ >= 0.0) body["temperature"] = temperature_;
  if (!tools.empty()) {
    body["tools"] = tools;
    body["tool_choice"] = "auto";
  }
  if (!thinking_level_.empty() && thinking_level_ != "auto")
    body["reasoning_effort"] = thinking_level_;

  Headers h = auth_headers();
  h["Accept"] = "text/event-stream";  // Content-Type set by http_post_sse

  // SSE line buffer + tool-call accumulation by index.
  std::string buf;
  struct Acc {
    std::string id, name, args;
  };
  std::map<int, Acc> acc;

  auto handle_line = [&](const std::string& line) {
    if (line.empty() || line[0] == ':') return;  // keep-alive comment
    std::string payload;
    if (line.rfind("data:", 0) == 0) {
      payload = line.substr(5);
      if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
    } else {
      return;
    }
    if (payload == "[DONE]") return;
    json j;
    try {
      j = json::parse(payload);
    } catch (...) {
      return;
    }
    if (j.contains("error")) {
      auto& e = j["error"];
      tr.error = e.is_string() ? e.get<std::string>()
                               : (e.is_object() ? e.value("message", "error")
                                                : "server error");
      return;
    }
    if (j.contains("usage") && j["usage"].is_object()) {
      auto& u = j["usage"];
      if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer())
        tr.usage.prompt = u["prompt_tokens"].get<int>();
      if (u.contains("completion_tokens") && u["completion_tokens"].is_number_integer())
        tr.usage.completion = u["completion_tokens"].get<int>();
      if (u.contains("total_tokens") && u["total_tokens"].is_number_integer())
        tr.usage.total = u["total_tokens"].get<int>();
    }
    if (!j.contains("choices") || j["choices"].empty()) return;
    auto& ch = j["choices"][0];
    if (ch.contains("finish_reason") && !ch["finish_reason"].is_null())
      tr.finish_reason = ch["finish_reason"].get<std::string>();
    if (!ch.contains("delta")) return;
    auto& d = ch["delta"];
    if (d.contains("content") && d["content"].is_string()) {
      const std::string& piece = d["content"].get_ref<const std::string&>();
      tr.content += piece;
      if (cb.on_content) cb.on_content(piece);
    }
    for (const char* rk : {"reasoning", "reasoning_content"}) {
      if (d.contains(rk) && d[rk].is_string()) {
        const std::string& piece = d[rk].get_ref<const std::string&>();
        tr.reasoning += piece;
        if (cb.on_reasoning) cb.on_reasoning(piece);
      }
    }
    if (d.contains("tool_calls")) {
      for (auto& tc : d["tool_calls"]) {
        int idx = tc.value("index", 0);
        auto& a = acc[idx];
        if (tc.contains("id") && !tc["id"].is_null()) a.id = tc["id"].get<std::string>();
        if (tc.contains("function")) {
          auto& f = tc["function"];
          if (f.contains("name") && !f["name"].is_null())
            a.name = f["name"].get<std::string>();
          if (f.contains("arguments") && !f["arguments"].is_null())
            a.args += f["arguments"].get<std::string>();
        }
      }
    }
  };

  // error_handler::replace: history can carry invalid UTF-8 from tool/file
  // output; a strict dump() would throw and wedge every later turn.
  auto r = http_post_sse(base_, "/chat/completions", h,
                         body.dump(-1, ' ', false, json::error_handler_t::replace),
                         [&](const char* data, size_t n) {
                           buf.append(data, n);
                           size_t nl;
                           while ((nl = buf.find('\n')) != std::string::npos) {
                             std::string line = buf.substr(0, nl);
                             buf.erase(0, nl + 1);
                             if (!line.empty() && line.back() == '\r') line.pop_back();
                             handle_line(line);
                           }
                         },
                         cancel);

  if (r.canceled) {
    tr.canceled = true;
    // keep whatever content arrived
  } else if (!r.ok) {
    if (!tr.error.empty()) {
      // server error already captured from SSE payload
    } else if (!r.body.empty()) {
      try {
        json ej = json::parse(r.body);
        tr.error = ej.contains("error")
                       ? (ej["error"].is_string()
                              ? ej["error"].get<std::string>()
                              : ej["error"].value("message", ej.dump()))
                       : r.body;
      } catch (...) {
        tr.error = r.body;
      }
      if (tr.error.size() > 400) tr.error = tr.error.substr(0, 400);
    } else {
      tr.error = r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error;
    }
    return tr;
  }

  for (auto& [idx, a] : acc) {
    if (a.name.empty() && a.args.empty()) continue;
    ToolCall tc;
    tc.id = a.id.empty() ? ("call_" + std::to_string(idx)) : a.id;
    tc.name = a.name;
    tc.arguments = a.args;
    tr.tool_calls.push_back(std::move(tc));
  }
  return tr;
}
