#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <nlohmann/json.hpp>

using nlohmann::json;

std::string Keybinds::label(int code) {
  if (code <= 0) return "none";
  if (code >= 1 && code <= 26) return std::string("Ctrl+") + char('A' + code - 1);
  if (code == 27) return "Esc";
  if (code == 32) return "Space";
  return std::string(1, static_cast<char>(code));
}

int Keybinds::parse(const std::string& raw) {
  std::string t = raw;
  while (!t.empty() && (t.front() == ' ' || t.front() == '<')) t.erase(t.begin());
  while (!t.empty() && (t.back() == ' ' || t.back() == '>')) t.pop_back();
  if (t.empty() || t == "none" || t == "off" || t == "0") return 0;

  std::string low;
  for (char c : t) low += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (low.rfind("ctrl+", 0) == 0) low.erase(0, 5);
  else if (low.rfind("ctrl-", 0) == 0) low.erase(0, 5);
  else if (low.size() == 3 && (low[0] == 'c' || low[0] == '^') && low[1] == '-')
    low.erase(0, 2);
  else if (low.size() == 2 && low[0] == '^') low.erase(0, 1);

  if (low.size() == 1) {
    char c = low[0];
    if (c >= 'a' && c <= 'z') return c - 'a' + 1;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 1;
    if (c >= '1' && c <= '9') return c - '0';  // Ctrl+1 .. Ctrl+9
    if (c == '[') return 27;
    if (c == '\\') return 28;
    if (c == ']') return 29;
    if (c == '^') return 30;
    if (c == '_') return 31;
  }
  return -1;  // not parseable
}

static const char* kDefaultSystemPrompt =
    "You are f-chat, a concise, capable agentic coding assistant in a terminal. "
    "You have tools: read_file, edit_file, write_file, run_shell, and web_search. "
    "Read files before editing them, prefer surgical edit_file changes over full "
    "rewrites, verify changes by building or running tests with run_shell, and "
    "keep responses concise and terminal-friendly.";

const std::string& default_system_prompt() {
  static const std::string s(kDefaultSystemPrompt);
  return s;
}

Config Config::load(const std::string& path) {
  Config cfg;
  cfg.system_prompt = kDefaultSystemPrompt;
  cfg.source_path = path.empty() ? config_path() : path;

  std::ifstream f(cfg.source_path);
  if (f) {
    try {
      json j = json::parse(f);
      if (j.contains("endpoint")) cfg.endpoint = j["endpoint"].get<std::string>();
      if (j.contains("model")) cfg.model = j["model"].get<std::string>();
      if (j.contains("api_key")) cfg.api_key = j["api_key"].get<std::string>();
      if (j.contains("ollama_endpoint"))
        cfg.ollama_endpoint = j["ollama_endpoint"].get<std::string>();
      if (j.contains("tavily_api_key"))
        cfg.tavily_api_key = j["tavily_api_key"].get<std::string>();
      if (j.contains("show_reasoning"))
        cfg.show_reasoning = j["show_reasoning"].get<bool>();
      if (j.contains("yolo"))
        cfg.yolo = j["yolo"].get<bool>();
      if (j.contains("max_tool_rounds"))
        cfg.max_tool_rounds = std::max(1, j["max_tool_rounds"].get<int>());
      if (j.contains("system_prompt"))
        cfg.system_prompt = j["system_prompt"].get<std::string>();
      if (j.contains("max_tokens")) cfg.max_tokens = std::max(0, j["max_tokens"].get<int>());
      if (j.contains("temperature")) cfg.temperature = j["temperature"].get<double>();
      if (j.contains("thinking_level") && j["thinking_level"].is_string()) {
        cfg.thinking_level = j["thinking_level"].get<std::string>();
        if (cfg.thinking_level.empty()) cfg.thinking_level = "auto";
      }
      if (j.contains("shell_timeout_sec"))
        cfg.shell_timeout_sec = std::clamp(j["shell_timeout_sec"].get<int>(), 1, 600);
      if (j.contains("search_max_results"))
        cfg.search_max_results = std::clamp(j["search_max_results"].get<int>(), 1, 10);
      if (j.contains("tools_enabled"))
        cfg.tools_enabled = j["tools_enabled"].get<bool>();
      if (j.contains("disabled_tools")) {
        if (j["disabled_tools"].is_array())
          for (auto& s : j["disabled_tools"].get<std::vector<std::string>>()) {
            if (!cfg.disabled_tools.empty()) cfg.disabled_tools += ",";
            cfg.disabled_tools += s;
          }
        else
          cfg.disabled_tools = j["disabled_tools"].get<std::string>();
      }
      if (j.contains("keys") && j["keys"].is_object()) {
        auto& k = j["keys"];
        auto bind = [&](const char* name, int& slot) {
          if (!k.contains(name)) return;
          int v = -1;
          if (k[name].is_number_integer())
            v = k[name].get<int>();
          else if (k[name].is_string())
            v = Keybinds::parse(k[name].get<std::string>());
          if (v >= 0) slot = v;
        };
        bind("menu", cfg.keys.menu);
        bind("editor", cfg.keys.editor);
        bind("reasoning", cfg.keys.reasoning);
        bind("model", cfg.keys.model);
      }
    } catch (...) {
      // malformed config file: keep defaults
    }
  }

  auto env = [](const char* name) -> std::string {
    const char* v = std::getenv(name);
    return v ? v : "";
  };
  if (auto v = env("FCHAT_URL"); !v.empty()) cfg.endpoint = v;
  if (auto v = env("FCHAT_MODEL"); !v.empty()) cfg.model = v;
  if (auto v = env("FCHAT_API_KEY"); !v.empty()) cfg.api_key = v;
  if (auto v = env("TAVILY_API_KEY"); !v.empty() && cfg.tavily_api_key.empty())
    cfg.tavily_api_key = v;

  return cfg;
}

std::string Config::config_path() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  std::string dir = xdg && *xdg ? xdg : (std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/.config");
  return dir + "/f-chat/config.json";
}

bool in_tool_list(const std::string& csv, const std::string& name) {
  std::istringstream iss(csv);
  std::string item;
  while (std::getline(iss, item, ',')) {
    item.erase(std::remove_if(item.begin(), item.end(),
                              [](unsigned char c) { return c == ' ' || c == '\t'; }),
               item.end());
    if (item == name) return true;
  }
  return false;
}

bool Config::tool_enabled(const std::string& name) const {
  if (!allow_tools.empty()) return in_tool_list(allow_tools, name);
  if (!tools_enabled) return false;
  if (in_tool_list(deny_tools, name)) return false;
  return !in_tool_list(disabled_tools, name);
}

// Split a comma separated list into a JSON array for readability.
static json csv_to_array(const std::string& csv) {
  json out = json::array();
  std::istringstream iss(csv);
  std::string item;
  while (std::getline(iss, item, ',')) {
    item.erase(std::remove_if(item.begin(), item.end(),
                              [](unsigned char c) { return c == ' ' || c == '\t'; }),
               item.end());
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

bool Config::save() const {
  const std::string& path = source_path.empty() ? config_path() : source_path;
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);

  json j{
      {"endpoint", endpoint},
      {"model", model},
      {"api_key", api_key},
      {"ollama_endpoint", ollama_endpoint},
      {"tavily_api_key", tavily_api_key},
      {"show_reasoning", show_reasoning},
      {"yolo", yolo},
      {"max_tool_rounds", max_tool_rounds},
      {"max_tokens", max_tokens},
      {"temperature", temperature},
      {"thinking_level", thinking_level.empty() ? "auto" : thinking_level},
      {"shell_timeout_sec", shell_timeout_sec},
      {"search_max_results", search_max_results},
      {"tools_enabled", tools_enabled},
      {"disabled_tools", csv_to_array(disabled_tools)},
      {"system_prompt", system_prompt},
      {"keys",
       {{"menu", Keybinds::label(keys.menu)},
        {"editor", Keybinds::label(keys.editor)},
        {"reasoning", Keybinds::label(keys.reasoning)},
        {"model", Keybinds::label(keys.model)}}},
  };

  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f << j.dump(2) << "\n";
  f.flush();
  if (!f) return false;
  ::chmod(path.c_str(), 0600);  // may contain API keys
  return true;
}
