#pragma once
#include <string>

// Keyboard shortcuts, stored as control characters (e.g. 0x10 = Ctrl+P).
// Rebindable from the Ctrl+P settings menu; 0 disables a binding.
struct Keybinds {
  int menu = 0x10;       // Ctrl+P  settings menu
  int editor = 0x05;     // Ctrl+E  compose in $EDITOR
  int reasoning = 0x14;  // Ctrl+T  toggle reasoning
  int model = 0x0F;      // Ctrl+O  cycle model

  // Human readable form, e.g. "Ctrl+P".
  static std::string label(int code);
  // Parses "ctrl+p", "C-p", "<C-p>", a bare character, or "" / "none" (= 0).
  static int parse(const std::string& text);
};

struct Config {
  // Point this at any OpenAI-compatible endpoint (vLLM, llama.cpp, ollama, …)
  // via the Ctrl+P palette, "endpoint" in config.json, or FCHAT_URL.
  std::string endpoint = "http://localhost:11434/v1";
  std::string model = "auto";
  std::string api_key;
  std::string ollama_endpoint = "http://localhost:11434/v1";
  std::string tavily_api_key;
  bool show_reasoning = true;
  bool yolo = false;
  int max_tool_rounds = 40;
  std::string system_prompt;

  // Tool behaviour:
  //  - shell_timeout_sec: SIGTERM delay for run_shell
  //  - search_max_results: results returned by web_search (1..10)
  //  - tools_enabled: when false, no tools are offered to the model at all
  //  - disabled_tools: comma separated tool names to hide from the schema
  int shell_timeout_sec = 60;
  int search_max_results = 5;
  bool tools_enabled = true;
  std::string disabled_tools;

  // Generation params; 0 / negative mean "let the endpoint decide".
  int max_tokens = 0;
  double temperature = -1.0;

  // Reasoning effort. "auto" (also "") omits the reasoning_effort field
  // entirely, letting the endpoint/model decide; any other string is sent
  // verbatim as reasoning_effort ("none" disables thinking).
  std::string thinking_level = "auto";

  // Runtime-only scoping (CLI flags, never persisted). `allow_tools` is an
  // allow-list that wins over everything else; `deny_tools` subtracts.
  std::string allow_tools;
  std::string deny_tools;

  // Where load() read from; save() writes back to the same file.
  std::string source_path;

  Keybinds keys;

  // Load `path` (default: config_path()), then apply env overrides.
  static Config load(const std::string& path = "");
  static std::string config_path();

  // Write all keys back to source_path (creating the directory if needed).
  // Returns false if the file could not be written.
  bool save() const;

  // True if `name` survives tools_enabled / allow-list / deny-list / disabled.
  bool tool_enabled(const std::string& name) const;
};

// Comma-separated membership test used by the tool lists above.
bool in_tool_list(const std::string& csv, const std::string& name);

// Built-in system prompt, used as the default and by "reset" in the Ctrl+P menu.
const std::string& default_system_prompt();
