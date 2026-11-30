#pragma once
#include <functional>
#include <string>
#include <vector>

#include "config.hpp"
#include "http.hpp"
#include <nlohmann/json.hpp>

struct ToolCall {
  std::string id;
  std::string name;
  std::string arguments;  // raw JSON
};

struct ChatMessage {
  std::string role;  // system|user|assistant|tool
  std::string content;
  std::string tool_call_id;  // for role=tool
  std::vector<ToolCall> tool_calls;
};

struct StreamCallbacks {
  std::function<void(const std::string&)> on_content;
  std::function<void(const std::string&)> on_reasoning;
};

struct TokenUsage {
  int prompt = 0;
  int completion = 0;
  int total = 0;
};

struct TurnResult {
  std::string content;
  std::string reasoning;
  std::vector<ToolCall> tool_calls;
  std::string finish_reason;
  TokenUsage usage;
  bool canceled = false;
  std::string error;  // non-empty => request failed
};

class ApiClient {
 public:
  ApiClient(const std::string& base_url, const std::string& api_key,
            const std::string& model, int max_tokens = 0, double temperature = -1.0);

  std::vector<std::string> list_models(std::string* err);

  TurnResult stream_chat(const std::vector<ChatMessage>& messages,
                         const nlohmann::json& tools, StreamCallbacks& cb,
                         const CancelToken& cancel);

  const std::string& model() const { return model_; }
  void set_model(std::string m) { model_ = std::move(m); }
  void set_generation(int max_tokens, double temperature) {
    max_tokens_ = max_tokens;
    temperature_ = temperature;
  }
  // "auto" or "" omits reasoning_effort from the request (endpoint decides);
  // any other value is sent verbatim ("none" disables thinking).
  void set_thinking(std::string level) { thinking_level_ = std::move(level); }
  const std::string& thinking() const { return thinking_level_; }
  const std::string& base_url() const { return base_url_; }

 private:
  Url base_;
  std::string base_url_;
  std::string api_key_;
  std::string model_;
  int max_tokens_ = 0;
  double temperature_ = -1.0;
  std::string thinking_level_ = "auto";
  Headers auth_headers() const;
};

// Result of probing an endpoint for the thinking levels its template/model
// supports. `levels` lists them ordered low→high, excluding auto/none.
struct ThinkingCapabilities {
  std::vector<std::string> levels;
  bool supported = true;  // false: endpoint/model has no thinking at all
  std::string source;     // "llama.cpp" | "ollama" | "fallback"
};

// Best-effort probe of thinking support (GET /props for llama.cpp, POST
// /api/show for ollama). Falls back to a curated list when the endpoint
// cannot be probed or is unreachable. Never throws.
ThinkingCapabilities probe_thinking(const std::string& endpoint_url,
                                   const std::string& model,
                                   const std::string& api_key);

nlohmann::json search_tool_schema();
